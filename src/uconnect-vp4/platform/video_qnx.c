/*
 * Video: H.264 to a window above the radio's interface, and the touches on it.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <arm_neon.h>
#include <errno.h>
#include <pthread.h>
#include <screen/screen.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <libavcodec/avcodec.h>
#include "platform.h"

/*
 * The interface has order 5, the reversing camera 7: it is above this window by itself. Other video of the radio has 3, and
 * the interface becomes transparent there: that would be covered, so this window is hidden while the radio needs the screen:
 * video_allow().
 */
enum { ORDER = 6, QUEUE = 16, QUEUE_BYTES = 4 << 20, BUFFERS = 3 };

/*
 * The whole picture is shown as 640x384: the compositor makes 4 dots of 5, both ways. The window is 12 rows higher, so its
 * buffer has 15 black rows more, above the picture. With --cropped the middle of the picture is shown dot by dot.
 * BAR: the radio's bar at the top, 42 rows, is left free while the radio shows something there. The picture keeps its place
 * then, so the number of rows has to be a whole one also in the buffer.
 */
enum { BLACK = 15, BAR_SCALED = 44, BAR_CROPPED = 42 };

typedef struct Part { uint8_t *data; int size; } Part;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t news;
    Part queue[QUEUE];
    int first, count, bytes;
    bool restart, wanted, allowed;
    screen_context_t context;
    screen_window_t window;
    AVCodecContext *decoder;
    int pictures, shown, bad;
    double busy;
} v = { .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER };

static double seconds(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

void video_data(const uint8_t *data, int size)
{
    uint8_t *copy = malloc(size + AV_INPUT_BUFFER_PADDING_SIZE);

    pthread_mutex_lock(&v.lock);
    if (!copy || v.count == QUEUE || (v.count && size > QUEUE_BYTES - v.bytes)) {   /* the phone sends more than it may */
        pthread_mutex_unlock(&v.lock);
        free(copy);
        say("a part of the video is lost");
        session_ack(CH_VIDEO);
        return;
    }
    memcpy(copy, data, size);
    memset(copy + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    v.queue[(v.first + v.count++) % QUEUE] = (Part) { copy, size };
    v.bytes += size;
    pthread_cond_signal(&v.news);
    pthread_mutex_unlock(&v.lock);
}

void video_end(void)
{
    pthread_mutex_lock(&v.lock);
    while (v.count) {
        free(v.queue[v.first].data);
        v.first = (v.first + 1) % QUEUE;
        v.count--;
    }
    v.bytes = 0;
    v.restart = true;
    v.shown = 0;                                    /* the next session, perhaps of another phone, does not begin with this picture */
    pthread_mutex_unlock(&v.lock);
    video_show(false);
}

static void set(int property, int a, int b)
{
    int value[2] = { a, b };
    if (screen_set_window_property_iv(v.window, property, value)) {
        say("window property %d: %s", property, strerror(errno));
    }
}

static int black_rows(void) { return platform.cropped ? 0 : BLACK; }

/* The picture keeps its place, only its upper edge moves */
static void place(bool bar)
{
    int top = !bar ? 0 : platform.cropped ? BAR_CROPPED : BAR_SCALED;

    if (platform.cropped) {
        set(SCREEN_PROPERTY_SOURCE_POSITION, (PICTURE_W - WINDOW_W) / 2, (PICTURE_H - WINDOW_H) / 2 + top);
        set(SCREEN_PROPERTY_SOURCE_SIZE, WINDOW_W, WINDOW_H - top);
    } else {
        set(SCREEN_PROPERTY_SOURCE_POSITION, 0, top * PICTURE_W / WINDOW_W);
        set(SCREEN_PROPERTY_SOURCE_SIZE, PICTURE_W, (WINDOW_H - top) * PICTURE_W / WINDOW_W);
    }
    set(SCREEN_PROPERTY_POSITION, 0, top);
    set(SCREEN_PROPERTY_SIZE, WINDOW_W, WINDOW_H - top);
}

void video_bar(bool on)
{
    pthread_mutex_lock(&v.lock);
    place(on);
    screen_flush_context(v.context, 0);
    pthread_mutex_unlock(&v.lock);
}

static bool visible(void) { return v.wanted && v.allowed && v.shown; }     /* the first picture shows it */

static void change(bool *what, bool on)
{
    pthread_mutex_lock(&v.lock);
    if (on != *what) {
        *what = on;
        set(SCREEN_PROPERTY_VISIBLE, visible(), 0);
        screen_flush_context(v.context, 0);
    }
    pthread_mutex_unlock(&v.lock);
}

void video_show(bool on) { change(&v.wanted, on); }
void video_allow(bool on) { change(&v.allowed, on); }

/* Something in the radio, probably its layer manager, hides a window that was made while the reversing camera was there, when the camera
   goes: that of a receiver that was started again. It does so once, before or after "screen free" */
static void hidden_by_others(void)
{
    int is = 1;

    pthread_mutex_lock(&v.lock);
    if (visible() && !screen_get_window_property_iv(v.window, SCREEN_PROPERTY_VISIBLE, &is) && !is) {
        say("the radio hid the picture: shown again");
        set(SCREEN_PROPERTY_VISIBLE, 1, 0);
        screen_flush_context(v.context, 0);
    }
    pthread_mutex_unlock(&v.lock);
}

/* 0..255 to 16..235, or with 225 around 128 to 16..240: the compositor takes the smaller range only */
static inline uint8x8_t shrink(uint8x8_t v, uint8x8_t by, uint16x8_t plus)
{
    return vshrn_n_u16(vmlal_u8(plus, v, by), 8);
}

/* Planar YUV 4:2:0 to UYVY, 16 pixels at a time; the width is a multiple of 16. Phones send the full range of values, or the one of
   television, and the stream says which */
static void convert(uint8_t *to, int stride, const AVFrame *f, bool full)
{
    const uint8x8_t luma_by = vdup_n_u8(220), chroma_by = vdup_n_u8(225);
    const uint16x8_t luma_plus = vdupq_n_u16(16 * 256 + 110), chroma_plus = vdupq_n_u16(128 * 256 + 128 - 128 * 225);

    for (int y = 0; y < f->height; y++, to += stride) {
        const uint8_t *Y = f->data[0] + y * f->linesize[0];
        const uint8_t *U = f->data[1] + y / 2 * f->linesize[1], *V = f->data[2] + y / 2 * f->linesize[2];
        for (int x = 0; x < f->width; x += 16) {
            uint8x8x2_t luma = vld2_u8(Y + x);
            uint8x8x4_t out = { { vld1_u8(U + x / 2), luma.val[0], vld1_u8(V + x / 2), luma.val[1] } };
            if (full) {
                out.val[0] = shrink(out.val[0], chroma_by, chroma_plus);
                out.val[1] = shrink(out.val[1], luma_by, luma_plus);
                out.val[2] = shrink(out.val[2], chroma_by, chroma_plus);
                out.val[3] = shrink(out.val[3], luma_by, luma_plus);
            }
            vst4_u8(to + 2 * x, out);
        }
    }
}

static void black_row(uint8_t *to)
{
    for (int x = 0; x < 2 * PICTURE_W; x += 2) {
        to[x] = 0x80;
        to[x + 1] = 0x10;
    }
}

static void show(const AVFrame *f)
{
    screen_buffer_t buffer[BUFFERS];
    int stride, all[4] = { 0, 0, PICTURE_W, PICTURE_H + black_rows() };
    void *to;

    static int last[3];
    bool full = f->format == AV_PIX_FMT_YUVJ420P;

    if (f->width != PICTURE_W || f->height != PICTURE_H || (f->format != AV_PIX_FMT_YUV420P && !full)) {
        if (f->width != last[0] || f->height != last[1] || f->format != last[2]) {
            last[0] = f->width;
            last[1] = f->height;
            last[2] = f->format;
            say("pictures of %dx%d, format %d: not shown", f->width, f->height, f->format);
        }
        return;
    }
    if (screen_get_window_property_pv(v.window, SCREEN_PROPERTY_RENDER_BUFFERS, (void **)buffer) ||
        screen_get_buffer_property_pv(buffer[0], SCREEN_PROPERTY_POINTER, &to) ||
        screen_get_buffer_property_iv(buffer[0], SCREEN_PROPERTY_STRIDE, &stride)) {
        say("no buffer for a picture: %s", strerror(errno));
        return;
    }
    for (int y = 0; y < black_rows(); y++) {
        black_row((uint8_t *)to + y * stride);
    }
    convert((uint8_t *)to + black_rows() * stride, stride, f, full);
    pthread_mutex_lock(&v.lock);
    if (v.wanted) {                                 /* also when hidden, so that it is new when it comes back */
        if (!v.shown++) {
            set(SCREEN_PROPERTY_VISIBLE, v.allowed, 0);
            say("the first picture");
        }
        screen_post_window(v.window, buffer[0], 1, all, 0);
    }
    pthread_mutex_unlock(&v.lock);
}

static bool open_decoder(void)
{
    avcodec_free_context(&v.decoder);
    v.decoder = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
    if (!v.decoder) {
        return false;
    }
    v.decoder->thread_count = 1;
    v.decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
    v.decoder->max_pixels = PICTURE_W * PICTURE_H;  /* larger ones would not be shown, and need much memory */
    return avcodec_open2(v.decoder, NULL, NULL) == 0;
}

static void *decode(void *unused)
{
    AVPacket *packet = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    double since = seconds(CLOCK_MONOTONIC), used = seconds(CLOCK_THREAD_CPUTIME_ID), last = 0;
    double all = seconds(CLOCK_PROCESS_CPUTIME_ID);
    int before = 0;

    for (;;) {
        Part part;
        bool newest, restart;

        pthread_mutex_lock(&v.lock);
        while (!v.count) {
            pthread_cond_wait(&v.news, &v.lock);
        }
        part = v.queue[v.first];
        v.first = (v.first + 1) % QUEUE;
        newest = --v.count == 0;
        v.bytes -= part.size;
        restart = v.restart;
        v.restart = false;
        if (restart) {
            v.shown = v.pictures = v.bad = before = 0;
        }
        pthread_mutex_unlock(&v.lock);
        if (restart && !open_decoder()) {
            say("the H.264 decoder does not start");
        }
        packet->data = part.data;
        packet->size = part.size;
        /* The settings may come alone. The decoder keeps them, but calls a part without a picture an error */
        if (avcodec_send_packet(v.decoder, packet) && (part.size < 5 || (part.data[4] & 31) != 7)) {
            if (!v.bad++) {
                say("a part of the video that is no H.264, or pictures larger than ours");
            }
            session_picture_lost();
        }
        while (!avcodec_receive_frame(v.decoder, frame)) {
            v.pictures++;
            /* Late: decode, but do not show. Now and then all the same, or a picture that stays late would stand still */
            if (newest || seconds(CLOCK_MONOTONIC) - last >= 0.1) {
                show(frame);
                last = seconds(CLOCK_MONOTONIC);
            }
        }
        free(part.data);
        session_ack(CH_VIDEO);
        if (seconds(CLOCK_MONOTONIC) - since >= 10) {
            double now = seconds(CLOCK_MONOTONIC), cpu = seconds(CLOCK_THREAD_CPUTIME_ID);
            double sum = seconds(CLOCK_PROCESS_CPUTIME_ID);
            say("video: %d pictures, %d of them shown, %d parts not decoded, %.1f a second; processor time %.0f %%, all the rest of "
                "this program %.0f %%", v.pictures, v.shown, v.bad, (v.pictures - before) / (now - since),
                100 * (cpu - used) / (now - since), 100 * (sum - all - cpu + used) / (now - since));
            since = now;
            used = cpu;
            all = sum;
            before = v.pictures;
        }
    }
    return NULL;
}

static void *touch(void *unused)
{
    screen_event_t event;
    bool held = false;                              /* a finger that came down on the picture, not on the black rows */

    screen_create_event(&event);
    while (!screen_get_event(v.context, event, ~0ull)) {
        static const int action[3] = { 0, 2, 1 };   /* touched, moved, released */
        int type, at[2], id = 0;
        screen_get_event_property_iv(event, SCREEN_PROPERTY_TYPE, &type);
        if (type == SCREEN_EVENT_PROPERTY) {
            hidden_by_others();
        } else if (type >= SCREEN_EVENT_MTOUCH_TOUCH && type <= SCREEN_EVENT_MTOUCH_RELEASE) {
            screen_get_event_property_iv(event, SCREEN_PROPERTY_SOURCE_POSITION, at);
            screen_get_event_property_iv(event, SCREEN_PROPERTY_TOUCH_ID, &id);
            if (id == 0) {                          /* the panel knows one finger */
                int what = action[type - SCREEN_EVENT_MTOUCH_TOUCH], y = at[1] - black_rows();

                held = what ? held : y >= 0;
                if (held) {
                    session_touch(what, at[0] < PICTURE_W ? at[0] : PICTURE_W - 1, y < 0 ? 0 : y < PICTURE_H ? y : PICTURE_H - 1);
                }
            }
        }
    }
    say("no more touches: %s", strerror(errno));
    return NULL;
}

bool video_init(void)
{
    pthread_t thread;

    if (screen_create_context(&v.context, 0) || screen_create_window(&v.window, v.context)) {
        say("no window: %s", strerror(errno));
        return false;
    }
    screen_set_window_property_cv(v.window, SCREEN_PROPERTY_ID_STRING, strlen(platform.name), platform.name);
    set(SCREEN_PROPERTY_VISIBLE, 0, 0);
    set(SCREEN_PROPERTY_FORMAT, SCREEN_FORMAT_UYVY, 0);
    set(SCREEN_PROPERTY_USAGE, SCREEN_USAGE_WRITE, 0);
    set(SCREEN_PROPERTY_TRANSPARENCY, SCREEN_TRANSPARENCY_NONE, 0);
    set(SCREEN_PROPERTY_BUFFER_SIZE, PICTURE_W, PICTURE_H + black_rows());
    place(false);
    set(SCREEN_PROPERTY_ZORDER, ORDER, 0);
    if (screen_create_window_buffers(v.window, BUFFERS)) {
        say("no memory for the window: %s", strerror(errno));
        return false;
    }
    v.restart = true;
    return !pthread_create(&thread, NULL, decode, NULL) && !pthread_create(&thread, NULL, touch, NULL);
}
