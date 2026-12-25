/*
 * A QEMU plugin that counts where the radio's processor executes its instructions: by address for one program, whose file it is
 * given, and in one sum for the kernel and for all other programs. cp_profile.py makes a table of it. It counts instructions, not time:
 * QEMU does not model how long one takes.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *   gcc -shared -fPIC -O2 -I QEMU/include $(pkg-config --cflags glib-2.0) -o cp_profile.so cp_profile.c
 *   qemu-system-arm -plugin cp_profile.so,program=FILE,mark=ADDRESS,out=FILE ...
 *
 * mark is the address of a function of the program: each time it is called, the counts up to then are appended to out.
 *
 * Whose instructions they are is told by TTBR0, the tables of the running process, read whenever the kernel has been left. Which
 * TTBR0 is the program's shows as soon as code is executed that stands in its file at the same address.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

enum { KERNEL = 0xf0000000u, MOST_SEGMENTS = 8, TABLE = 1 << 20 };
typedef struct Block { uint64_t address, count; uint32_t size; bool kernel, own; struct Block *next; } Block;

static struct { uint32_t address, size; uint8_t *data; } segments[MOST_SEGMENTS];
static int segment_count;
static Block *table[TABLE];
static uint64_t others, kernel_own, kernel_other, mark;
static const char *out;
static struct qemu_plugin_register *ttbr;
static uint64_t current, ours = UINT64_MAX;
static bool from_kernel = true;
static int marks;

static bool load(const char *name)
{
    FILE *f = fopen(name, "rb");
    uint8_t head[52], p[32];
    uint32_t at, w[8];

    if (!f || fread(head, 52, 1, f) != 1 || memcmp(head, "\177ELF\1\1", 6)) {
        return false;
    }
    memcpy(&at, head + 28, 4);
    for (int i = 0, n = head[44] | head[45] << 8; i < n && segment_count < MOST_SEGMENTS; i++) {
        if (fseek(f, at + 32 * i, SEEK_SET) || fread(p, 32, 1, f) != 1) {
            return false;
        }
        memcpy(w, p, 32);                           /* type, offset, address, -, size in the file, -, flags, - */
        if (w[0] == 1 && w[6] & 1) {
            uint8_t *data = malloc(w[4]);
            if (!data || fseek(f, w[1], SEEK_SET) || fread(data, w[4], 1, f) != 1) {
                return false;
            }
            segments[segment_count].address = w[2];
            segments[segment_count].size = w[4];
            segments[segment_count++].data = data;
        }
    }
    fclose(f);
    return segment_count > 0;
}

static bool in_file(uint64_t address, const void *code, uint32_t size)
{
    for (int i = 0; i < segment_count; i++) {
        uint64_t at = address - segments[i].address;
        if (address >= segments[i].address && at + size <= segments[i].size) {
            return !memcmp(segments[i].data + at, code, size);
        }
    }
    return false;
}

static void write_counts(const char *what)
{
    FILE *f = fopen(out, "a");

    if (!f) {
        return;
    }
    fprintf(f, "mark %d %s\nother %" PRIu64 "\nkernel %" PRIu64 " %" PRIu64 "\n", marks++, what, others, kernel_own, kernel_other);
    for (int i = 0; i < TABLE; i++) {
        for (Block *b = table[i]; b; b = b->next) {
            if (b->count) {
                fprintf(f, "%" PRIx64 " %u %" PRIu64 "\n", b->address, b->size, b->count);
            }
        }
    }
    fprintf(f, "end\n");                            /* a reader may come while this is written */
    fclose(f);
}

static void called(unsigned cpu, void *unused)
{
    if (current == ours) {
        write_counts("called");
    }
}

static void executed(unsigned cpu, void *opaque)
{
    Block *b = opaque;

    if (b->kernel) {                                /* on behalf of whom it came, as far as TTBR0 says */
        from_kernel = true;
        *(current == ours ? &kernel_own : &kernel_other) += b->size;
        return;
    }
    if (from_kernel) {
        GByteArray *v = g_byte_array_new();
        from_kernel = false;
        current = 0;
        if (ttbr && qemu_plugin_read_register(ttbr, v) >= 4) {
            memcpy(&current, v->data, v->len < 8 ? v->len : 8);
        }
        g_byte_array_free(v, TRUE);
    }
    if (b->own) {
        ours = current;                             /* another one when the program is started again */
    }
    if (current == ours) {
        b->count++;
    } else {
        others += b->size;
    }
}

static void translated(qemu_plugin_id_t id, struct qemu_plugin_tb *t)
{
    uint64_t address = qemu_plugin_tb_vaddr(t);
    size_t n = qemu_plugin_tb_n_insns(t), size = 0;
    uint8_t code[4096];
    bool own;
    unsigned slot = (address >> 1 ^ n << 14) % TABLE;
    Block *b;

    for (size_t i = 0; i < n && size + 4 <= sizeof(code); i++) {
        struct qemu_plugin_insn *in = qemu_plugin_tb_get_insn(t, i);
        size += qemu_plugin_insn_data(in, code + size, 4);
        if (mark && qemu_plugin_insn_vaddr(in) == mark && in_file(mark, code + size - 4, 4)) {
            qemu_plugin_register_vcpu_insn_exec_cb(in, called, QEMU_PLUGIN_CB_NO_REGS, NULL);
        }
    }
    own = n >= 4 && in_file(address, code, size);   /* a shorter piece may be the same in another program */
    for (b = table[slot]; b && (b->address != address || b->size != n || b->own != own); b = b->next) {
    }
    if (!b) {
        b = calloc(1, sizeof(*b));
        b->address = address;
        b->size = n;
        b->kernel = address >= KERNEL;
        b->own = own;
        b->next = table[slot];
        table[slot] = b;
    }
    qemu_plugin_register_vcpu_tb_exec_cb(t, executed, QEMU_PLUGIN_CB_R_REGS, b);
}

static void begun(qemu_plugin_id_t id, unsigned cpu)
{
    GArray *all = qemu_plugin_get_registers();

    for (unsigned i = 0; i < all->len; i++) {
        qemu_plugin_reg_descriptor *d = &g_array_index(all, qemu_plugin_reg_descriptor, i);
        if (g_str_has_prefix(d->name, "TTBR0") && !g_str_has_suffix(d->name, "_S")) {   /* not the secure world's */
            ttbr = d->handle;
        }
    }
    if (!ttbr) {
        fprintf(stderr, "cp_profile: no TTBR0\n");
    }
    g_array_free(all, TRUE);
}

static void ended(qemu_plugin_id_t id, void *unused) { write_counts("end"); }

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv)
{
    const char *program = NULL;

    for (int i = 0; i < argc; i++) {
        if (g_str_has_prefix(argv[i], "program=")) {
            program = argv[i] + 8;
        } else if (g_str_has_prefix(argv[i], "mark=")) {
            mark = strtoull(argv[i] + 5, NULL, 0);
        } else if (g_str_has_prefix(argv[i], "out=")) {
            out = strdup(argv[i] + 4);
        }
    }
    if (!program || !out || !load(program)) {
        fprintf(stderr, "cp_profile: program=FILE,out=FILE[,mark=ADDRESS]\n");
        return -1;
    }
    fclose(fopen(out, "w"));
    qemu_plugin_register_vcpu_init_cb(id, begun);
    qemu_plugin_register_vcpu_tb_trans_cb(id, translated);
    qemu_plugin_register_atexit_cb(id, ended, NULL);
    return 0;
}
