/*
 * Draw with translated vertex and fragment programs, and compare every pixel
 * with the interpreter: the interface to the renderer, the order of the
 * components (all of them distinct) and the read of the pixel for blending.
 * The programs are written here.
 *
 *   VK_ICD_FILENAMES=... usse-draw [-o DIRECTORY]
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../isa.h"
#include "../numeric.h"
#include "assemble.h"
#include "vk.h"

#define SIZE            64
#define VERTEX_CODE     0xfe000000u
#define FRAGMENT_CODE   0xf9000000u
#define VERTEX_WORDS    8       /* x y z w, u v, colour, 0 */
#define CLEARED         0x04030201u

typedef struct {
    const char *name;
    uint64_t code[7];
    unsigned inputs;
    UsseInput input[2];
    bool reads;
    uint32_t colour[2];     /* of the two rectangles, one on the other */
    uint32_t first;         /* the first pixel, worked out by hand; 0: not */
    bool vertex_loops;      /* for ever, and the pixel program too if "stuck" */
    bool stuck;
    bool uniform;           /* every pixel is as the first, and the interpreter,
                             * which does no derivatives, is not asked */
    bool minified;          /* a sampler that gives texels only if minified */
} Case;

static Gpu gpu;
static uint64_t vertex_code[3];
static Memory status;
static VkSampler minifier;
static const char *keep;

static bool read_vertex(void *opaque, uint32_t address, uint32_t *word)
{
    unsigned n = (address - VERTEX_CODE) / 4;

    if (*(const bool *)opaque && n / 2 == 1) {
        n += 2;                 /* the branch, instead of EMIT */
    }
    *word = n < 6 ? vertex_code[n / 2] >> (n % 2 * 32) : 0;
    return n < 6;
}

static bool read_fragment(void *opaque, uint32_t address, uint32_t *word)
{
    const Case *c = opaque;
    unsigned n = (address - FRAGMENT_CODE) / 4;

    *word = n < 14 ? c->code[n / 2] >> (n % 2 * 32) : 0;
    return n < 14;
}

static uint32_t *translate(const UsseConfig *config, const char *name,
                           size_t *count, UsseReflection *r)
{
    UsseError e;
    uint32_t *words;

    if (!usse_translate(config, &words, count, r, &e)) {
        fprintf(stderr, "%s: %08x: %s\n", name, e.address, e.reason);
        exit(3);
    }
    if (keep) {
        char path[512];
        FILE *f;

        snprintf(path, sizeof(path), "%s/draw-%s-%d.spv", keep, name,
                 config->stage);
        f = fopen(path, "wb");
        if (f) {
            fwrite(words, 4, *count, f);
            fclose(f);
        }
    }
    return words;
}

/* ---- what is expected ---- */

static bool sample(Cpu *cpu, int state, const float at[2], int lod,
                   const float level[4], float texel[4])
{
    (void)level;
    if (!test_sample(false, at, texel)) {
        *(bool *)cpu->opaque = true;
    }
    return state == 0 && (lod == 0 || lod == 3);
}

static uint32_t expected(const Case *c, const Program *p, const uint32_t *sa,
                         unsigned x, unsigned y, bool *edge)
{
    /* slot 0, and slot 1: the position as a direction */
    float uv[3] = { (x + 0.5f) / SIZE, (y + 0.5f) / SIZE, 0 };
    float way[3] = { uv[0] * 2 - 1, uv[1] * 2 - 1, 0.5f };
    uint32_t pixel = CLEARED, constants[8];
    UsseError e;

    if (c->uniform) {
        return c->first;
    }
    memcpy(constants, sa, sizeof(constants));
    for (int layer = 0; layer < 2; layer++) {
        uint32_t pa[USSE_MAX_REGS] = { 0 };
        static Cpu cpu;

        for (unsigned n = 0; n < c->inputs; n++) {
            const UsseInput *in = &c->input[n];
            float f[4] = { uv[0], uv[1] };

            for (int k = 0; k < 4 && in->slot == USSE_SLOT_COLOUR; k++) {
                f[k] = f32_from_scaled(c->colour[layer] >> (8 * k) & 0xff, 0,
                                       1 / 255.0f);
            }
            if (in->sampled &&
                !test_sample(in->cube, in->slot ? way : uv, f)) {
                *edge = true;
            }
            for (int k = 0; k < in->components; k++) {
                uint32_t *to = &pa[in->reg];

                if (in->format == USSE_U8) {
                    to[0] |= scaled_from_f32(f[k], 0, 1, 255) << (8 * k);
                } else if (in->format == USSE_F16) {
                    to[k / 2] |= f16_from_f32(f[k]) << (k % 2 * 16);
                } else if (in->format == USSE_F32) {
                    to[k] = bits_from_f32(f[k]);
                } else {
                    uint32_t v = scaled_from_f32(f[k], 0, 1, 255);

                    to[0] |= v << (10 * k);
                    to[1] |= k == 3 ? v >> 2 : 0;
                }
            }
        }
        memset(&cpu, 0, sizeof(cpu));
        cpu.o[0] = pixel;
        cpu.pa = pa;
        cpu.pa_words = USSE_MAX_REGS;
        cpu.sa = constants;
        cpu.sa_words = 8;
        cpu.sample = sample;
        cpu.opaque = edge;
        if (!usse_run(p, &cpu, &e)) {
            if (c->stuck && !strcmp(e.reason, "program does not end")) {
                continue;
            }
            fprintf(stderr, "%s: %s\n", c->name, e.reason);
            exit(3);
        }
        pixel = cpu.killed ? pixel : cpu.o[0];
    }
    return pixel;
}

/* ---- drawing ---- */

static unsigned draw(const Case *c, Memory *vertices, Memory *constants,
                     Memory *copy, Image *target)
{
    VkDescriptorSetLayoutBinding regs[4] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL },
        { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL },
        { USSE_BINDING_STATUS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
          VK_SHADER_STAGE_ALL } };
    VkDescriptorSetLayoutBinding tex = { 0,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_ALL };
    VkDescriptorSetLayoutBinding pix = { 0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
        VK_SHADER_STAGE_ALL };
    VkDescriptorSetLayoutCreateInfo lci[3] = {
        { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
          .bindingCount = 4, .pBindings = regs },
        { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
          .bindingCount = 1, .pBindings = &tex },
        { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
          .bindingCount = 1, .pBindings = &pix } };
    VkDescriptorSetLayout layouts[3];
    VkPushConstantRange push = { VK_SHADER_STAGE_VERTEX_BIT, 0, 32 };
    VkPipelineLayoutCreateInfo plci = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 3,
        .pSetLayouts = layouts, .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push };
    VkPipelineLayout layout;
    VkDescriptorPoolSize sizes[3] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 } };
    VkDescriptorPoolCreateInfo dpci = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 3,
        .poolSizeCount = 3, .pPoolSizes = sizes };
    VkDescriptorPool pool;
    VkDescriptorSetAllocateInfo dai = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 3,
        .pSetLayouts = layouts };
    VkDescriptorSet sets[3];
    /* the vertex program's constants are other ones than the fragment's */
    VkDescriptorBufferInfo bi[4] = { { vertices->buffer, 0, VK_WHOLE_SIZE },
                                     { vertices->buffer, 0, VK_WHOLE_SIZE },
                                     { constants->buffer, 0, VK_WHOLE_SIZE },
                                     { status.buffer, 0, VK_WHOLE_SIZE } };
    VkDescriptorImageInfo ti = { c->minified ? minifier : gpu.sampler, c->input[0].cube
                                              ? gpu.cube.view : gpu.plane.view,
                                 VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorImageInfo pi = { VK_NULL_HANDLE, target->view,
                                 VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint =
                                     VK_PIPELINE_BIND_POINT_GRAPHICS };
    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                    .subpassCount = 1, .pSubpasses = &sub };
    VkRenderPass pass;
    VkFramebufferCreateInfo fci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .width = SIZE, .height = SIZE, .layers = 1 };
    VkFramebuffer framebuffer;
    UsseConfig vc = { .stage = USSE_VERTEX, .address = VERTEX_CODE,
                      .code_base = VERTEX_CODE, .read = read_vertex,
                      .opaque = (void *)&c->vertex_loops,
                      .primary_words = VERTEX_WORDS, .varyings = 3,
                      .varying = { { 0, 4, 2, USSE_F32 }, { 1, 0, 3, USSE_F32 },
                                   { USSE_SLOT_COLOUR, 6, 4, USSE_U8 } } };
    UsseConfig fc = { .stage = USSE_FRAGMENT, .address = FRAGMENT_CODE,
                      .code_base = FRAGMENT_CODE, .read = read_fragment,
                      .opaque = (void *)c, .inputs = c->inputs,
                      .pixel = USSE_PIXEL_INTERLOCK };
    VkPipelineShaderStageCreateInfo stages[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .pName = "main" },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .pName = "main" } };
    VkPipelineVertexInputStateCreateInfo vi = {
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport viewport = { 0, 0, SIZE, SIZE, 0, 1 };
    VkRect2D scissor = { { 0, 0 }, { SIZE, SIZE } };
    VkPipelineViewportStateCreateInfo vp = {
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1,
        .pScissors = &scissor };
    VkPipelineRasterizationStateCreateInfo rs = {
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo ms = {
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkGraphicsPipelineCreateInfo gpci = {
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
        .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms };
    VkPipeline pipeline;
    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderArea = scissor };
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { SIZE, SIZE, 1 } };
    VkClearColorValue clear = { .uint32 = { CLEARED } };
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    static const float viewport_constants[8] = { 1, 1, 1, 0, 0, 0, 0, 0 };
    static const float corner[6][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 },
                                        { 0, 1 }, { 1, 0 }, { 1, 1 } };
    uint32_t *v = vertices->map, *words;
    const uint32_t *got = copy->map;
    UsseReflection r;
    VkCommandBuffer cmd;
    size_t count;
    unsigned wrong = 0, edges = 0;
    Program program;
    UsseError e;

    memcpy(fc.input, c->input, sizeof(c->input));
    for (int n = 0; n < 12; n++, v += VERTEX_WORDS) {
        const float *k = corner[n % 6];
        float f[6] = { k[0] * 2 - 1, k[1] * 2 - 1, 0.5f, 1, k[0], k[1] };

        memcpy(v, f, sizeof(f));
        v[6] = c->colour[n / 6];
        v[7] = 0;
    }
    for (int n = 0; n < 3; n++) {
        VK(vkCreateDescriptorSetLayout(gpu.device, &lci[n], NULL, &layouts[n]));
    }
    VK(vkCreatePipelineLayout(gpu.device, &plci, NULL, &layout));
    VK(vkCreateDescriptorPool(gpu.device, &dpci, NULL, &pool));
    dai.descriptorPool = pool;
    VK(vkAllocateDescriptorSets(gpu.device, &dai, sets));
    VkWriteDescriptorSet w[3] = {
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[0],
          .descriptorCount = 4,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          .pBufferInfo = bi },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[1],
          .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          .pImageInfo = &ti },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[2],
          .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
          .pImageInfo = &pi } };
    vkUpdateDescriptorSets(gpu.device, 3, w, 0, NULL);
    VK(vkCreateRenderPass(gpu.device, &rpci, NULL, &pass));
    fci.renderPass = pass;
    VK(vkCreateFramebuffer(gpu.device, &fci, NULL, &framebuffer));

    words = translate(&vc, c->name, &count, &r);
    stages[0].module = gpu_shader(&gpu, words, count);
    free(words);
    words = translate(&fc, c->name, &count, &r);
    stages[1].module = gpu_shader(&gpu, words, count);
    free(words);
    if (r.reads_pixel != c->reads) {
        printf("%s: reads_pixel is wrong\n", c->name);
        wrong++;
    }
    gpci.layout = layout;
    gpci.renderPass = pass;
    VK(vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 1, &gpci, NULL,
                                 &pipeline));

    cmd = gpu_begin(&gpu);
    image_barrier(&gpu, target, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_GENERAL);
    vkCmdClearColorImage(cmd, target->image, VK_IMAGE_LAYOUT_GENERAL, &clear, 1,
                         &all);
    image_barrier(&gpu, target, VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_GENERAL);
    rbi.renderPass = pass;
    rbi.framebuffer = framebuffer;
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 3,
                            sets, 0, NULL);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32,
                       viewport_constants);
    vkCmdDraw(cmd, 12, 1, 0, 0);        /* both rectangles in one draw */
    vkCmdEndRenderPass(cmd);
    image_barrier(&gpu, target, VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_GENERAL);
    vkCmdCopyImageToBuffer(cmd, target->image, VK_IMAGE_LAYOUT_GENERAL,
                           copy->buffer, 1, &region);
    *(uint32_t *)status.map = 0;
    gpu_submit(&gpu);
    if (*(uint32_t *)status.map != (c->vertex_loops || c->stuck)) {
        printf("%s: status %u\n", c->name, *(uint32_t *)status.map);
        wrong++;
    }

    if (!usse_load(FRAGMENT_CODE, FRAGMENT_CODE, read_fragment, (void *)c,
                   &program, &e)) {
        exit(3);
    }
    for (unsigned y = 0; y < SIZE; y++) {
        for (unsigned x = 0; x < SIZE; x++) {
            bool edge = false;
            uint32_t want = expected(c, &program, constants->map, x, y, &edge);

            edges += edge;
            if (!edge && got[y * SIZE + x] != want && !wrong++) {
                printf("%s: pixel %u,%u is %08x, not %08x\n", c->name, x, y,
                       got[y * SIZE + x], want);
            }
        }
    }
    if (c->first && got[0] != c->first) {
        printf("%s: first pixel %08x, not %08x\n", c->name, got[0], c->first);
        wrong++;
    }
    /* without blending the vertex colour must arrive as it is, byte by byte */
    if (!c->reads && !c->stuck && c->inputs && c->colour[1] && got[0] != c->colour[1]) {
        printf("%s: components reordered\n", c->name);
        wrong++;
    }
    printf("%-10s first pixel %08x, %u of %u pixels wrong, %u at "
           "edges of texels left out\n", c->name, got[0], wrong,
           SIZE * SIZE - edges, edges);
    usse_unload(&program);
    vkDestroyPipeline(gpu.device, pipeline, NULL);
    vkDestroyShaderModule(gpu.device, stages[0].module, NULL);
    vkDestroyShaderModule(gpu.device, stages[1].module, NULL);
    vkDestroyFramebuffer(gpu.device, framebuffer, NULL);
    vkDestroyRenderPass(gpu.device, pass, NULL);
    vkDestroyDescriptorPool(gpu.device, pool, NULL);
    vkDestroyPipelineLayout(gpu.device, layout, NULL);
    for (int n = 0; n < 3; n++) {
        vkDestroyDescriptorSetLayout(gpu.device, layouts[n], NULL);
    }
    return wrong;
}

int main(int argc, char **argv)
{
    /*
     * Fields: VBW o2 b1 is OR; k is the bank of the destination, 0 r, 1 o,
     * 2 pa; f that of source 1, 2 pa, 3 sa; g2 x1 is an immediate. SOP2: t is
     * the bank of the destination, k and j those of the sources, z and A their
     * numbers, 64 more for C10; g and h the colour factors, 1 and 2 source 1
     * and 2, 3 source 1's alpha; m and i take 1 - factor; a and l the alpha
     * factors, f 1 - factor. SOP2M: t, k and g are the banks; c and a the
     * operations, 3 maximum; w the mask, bit 0 is alpha.
     */
    uint64_t copy = assemble("VBW", "o2 b1 k1 f2 g2 x1 e1");
    uint64_t blend = assemble("SOP2", "t1 k2 j1 g3 h3 m1 a0 f1 l1 i1 e1");
    Case cases[] = {
        { "copy", { copy }, 1,
          { { .slot = USSE_SLOT_COLOUR, .reg = 0, .components = 4,
              .format = USSE_U8 } }, false, { 0x44332211, 0x88776655 } },
        { "constant", { assemble("VBW", "o2 b1 k1 f3 m1 g2 x1 e1") }, 0,
          { { 0 } }, false, { 0, 0 } },
        { "blend", { blend }, 1,
          { { .slot = USSE_SLOT_COLOUR, .reg = 0, .components = 4,
              .format = USSE_U8 } }, true, { 0xc0906030, 0x60e0a020 } },
        /* the texel in pa1 times the C10 colour in pa2, into pa0; blended */
        { "texture", { assemble("SOP2", "t2 k2 j2 z1 A66 g2 a2"), blend }, 2,
          { { .slot = 0, .reg = 1, .components = 4, .format = USSE_U8,
              .sampled = true, .unit = 0 },
            { .slot = USSE_SLOT_COLOUR, .reg = 2, .components = 4,
              .format = USSE_C10 } }, true, { 0xff80c040, 0xa0ff20e0 } },
        /* F16x4 to U8x4 */
        { "pack", { assemble("VPCK", "f5 t0 m15 h1 b2 k2 i1 j2 o3"), copy },
          1, { { .slot = USSE_SLOT_COLOUR, .reg = 0, .components = 4,
                 .format = USSE_F16 } }, false, { 0x44332211, 0x99bbddee } },
        /* the program samples: coordinates pa0, state sa0, F32 to r0; pack */
        { "sample", { assemble("SMP", "d1 f3 k1 i3"),
                      assemble("VPCK", "f6 t0 m15 h1 b1 w1 i1 j2 o3 e1") }, 1,
          { { .slot = 0, .reg = 0, .components = 2, .format = USSE_F32 } },
          false, { 0, 0 }, 0 },
        /* the same with the coordinates exchanged by the program, in r2 and r3,
         * the texel as F16, and a fence */
        { "dependent", { assemble("VBW", "o2 b1 j2 f2 m1 g2 x1"),
                         assemble("VBW", "o2 b1 j3 f2 m0 g2 x1"),
                         assemble("SMP", "d1 f2 q1 i3"), assemble("WDF", "n1"),
                         assemble("VPCK", "f5 t0 m15 h1 b1 i1 j2 o3 e1") }, 1,
          { { .slot = 0, .reg = 0, .components = 2, .format = USSE_F32 } },
          false, { 0, 0 }, 0 },
        /* the texel as in the texture, U8x4 */
        { "raw", { assemble("SMP", "d1 k1 i3 t1"), copy }, 1,
          { { .slot = 0, .reg = 0, .components = 2, .format = USSE_F32 } },
          false, { 0, 0 }, 0 },
        /* a colour mask: red, green and blue of the source, not its alpha */
        { "mask", { assemble("SOP2M", "t1 k2 g2 c3 a3 w14 e1") }, 1,
          { { .slot = USSE_SLOT_COLOUR, .reg = 0, .components = 4,
              .format = USSE_U8 } }, true, { 0x44332211, 0x88776655 },
          0x04776655 },
        /* the source times one, and an immediate times zero */
        { "unread", { assemble("SOP2M", "t1 k2 m1 g2 b1 w15 e1") }, 1,
          { { .slot = USSE_SLOT_COLOUR, .reg = 0, .components = 4,
              .format = USSE_U8 } }, false, { 0x44332211, 0x88776655 }, 0 },
        { "cube", { copy }, 1,
          { { .slot = 1, .reg = 0, .components = 4, .format = USSE_U8,
              .sampled = true, .unit = 0, .cube = true } }, false, { 0, 0 },
          0 },
        /* programs that do not end: the pixel stays, but not if it is the
         * vertex program, which has its outputs by then */
        { "stuck", { assemble("VBW", "o2 b1 k1 f2 g2 x1"),
                     assemble("BR", "r1 o0xfffff") }, 1,
          { { .slot = USSE_SLOT_COLOUR, .reg = 0, .components = 4,
              .format = USSE_U8 } }, true, { 0x44332211, 0x88776655 },
          CLEARED, .stuck = true },
        /* derivatives by the program: large in x direction, then in y */
        { "gradient-x", { assemble("SMP", "d1 f3 k1 i3 l3 j3 v0"),
                          assemble("VPCK", "f6 t0 m15 h1 b1 w1 i1 j2 o3 e1") }, 1,
          { { .slot = 0, .reg = 0, .components = 2, .format = USSE_F32 } },
          false, { 0, 0 }, .minified = true },
        { "gradient-y", { assemble("SMP", "d1 f3 k1 i3 l3 j3 v1"),
                          assemble("VPCK", "f6 t0 m15 h1 b1 w1 i1 j2 o3 e1") }, 1,
          { { .slot = 0, .reg = 0, .components = 2, .format = USSE_F32 } },
          false, { 0, 0 }, .minified = true },
        /*
         * "u >= 25/64 ? dFdx(u) : 1/64", which is 1/64 too: the edge is in the
         * middle of a square of pixels, and the other way loses u
         */
        { "ahead", { assemble("VTST", "u14 a1 d1 i2 z1 b1 k2 f3 q3"),
                     assemble("BR", "r1 p1 o4"),
                     assemble("VBW", "o2 b1 k2 g2 x1 f3 m2"),
                     assemble("VBW", "o2 b1 f3 m7 g2 x1"),
                     assemble("BR", "r1 o2"),
                     assemble("V32NMAD", "g3 k2 l2 e1"),
                     assemble("VPCK", "f6 t0 m15 h1 b1 w1 e1") }, 1,
          { { .slot = 0, .reg = 0, .components = 2, .format = USSE_F32 } },
          true, { 0, 0 }, 0x04040404, .uniform = true },
        { "stuck-vert", { copy }, 1,
          { { .slot = USSE_SLOT_COLOUR, .reg = 0, .components = 4,
              .format = USSE_U8 } }, false, { 0x44332211, 0x88776655 },
          .vertex_loops = true },
    };
    static const uint32_t constant[8] = {
        0x0c0b0a09, 0xd4c3b2a1, 0, 0,
        0x3f800000, 0, 0x3ec80000, 0x3c800000   /* 1, 0, 25/64, 1/64 */
    };
    /* between texels, but for what has large derivatives */
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR, .maxLod = VK_LOD_CLAMP_NONE,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    Memory vertices, constants, readback;
    Image target;
    unsigned wrong = 0;

    if (argc == 3 && !strcmp(argv[1], "-o")) {
        keep = argv[2];
    }
    vertex_code[0] = assemble("VBW", "o2 b1 k1 f2 g2 x1 a7");  /* pa0..7 */
    vertex_code[1] = assemble("EMIT", "t5 e1 k2 d2 c1 b1");
    vertex_code[2] = assemble("BR", "r1 o0xfffff");
    gpu_open(&gpu);
    printf("device: %s\n", gpu.name);
    if (!gpu.interlock) {
        printf("no fragment shader interlock: not tested\n");
        gpu_close(&gpu);
        return 0;
    }
    VK(vkCreateSampler(gpu.device, &sci, NULL, &minifier));
    memory_open(&gpu, &vertices, 12 * VERTEX_WORDS * 4,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    memory_open(&gpu, &constants, sizeof(constant),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    memcpy(constants.map, constant, sizeof(constant));
    memory_open(&gpu, &status, 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    memory_open(&gpu, &readback, SIZE * SIZE * 4,
                VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    image_open(&gpu, &target, SIZE, 1, VK_FORMAT_R32_UINT,
               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    for (unsigned n = 0; n < sizeof(cases) / sizeof(*cases); n++) {
        wrong += draw(&cases[n], &vertices, &constants, &readback, &target);
    }
    vkDestroySampler(gpu.device, minifier, NULL);
    image_close(&gpu, &target);
    memory_close(&gpu, &vertices);
    memory_close(&gpu, &constants);
    memory_close(&gpu, &readback);
    memory_close(&gpu, &status);
    gpu_close(&gpu);
    return wrong != 0;
}
