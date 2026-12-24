/*
 * TI TLV320AIC310x audio codec, playback path
 *
 * The register file behind I2C: page select, address auto-increment, software
 * reset and the power-on values. Then the clocks (PLL or divider from MCLK),
 * the serial port as clock master, and the DACs with their data path and
 * digital volume. Source: TI data sheet and Linux,
 * sound/soc/codecs/tlv320aic3x.c.
 *
 * What the DACs play goes to an audio device of QEMU ("audiodev") and,
 * sample by sample, to a WAV file ("capture"). Not modelled: ADCs, the analog
 * mixers and output levels, the digital filters and effects, soft stepping of
 * the volume, and the serial port as clock slave.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "audio/audio.h"
#include "hw/i2c/i2c.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "qom/object.h"
#include "tlv320aic310x.h"

#define TURN_NS       (1 * SCALE_MS)    /* frames are fetched in turns */
#define TURN_FRAMES   256               /* more than 1 ms at any rate */
#define MAX_RATE      96000
#define CAPTURE_BYTES (128 * 1024 * 1024)       /* 11 minutes at 48 kHz */
#define WAV_HEADER    44

OBJECT_DECLARE_SIMPLE_TYPE(Aic310xState, TLV320AIC310X)

struct Aic310xState {
    I2CSlave parent_obj;

    uint8_t reg[2][128];
    bool written[2][128];
    uint8_t page;
    uint8_t address;
    bool addressed;             /* the first byte of a write has arrived */

    Imx6AudioState *audio;
    unsigned port;
    uint32_t (*mclk)(void *opaque);
    void *mclk_opaque;
    QEMUTimer *timer;
    uint32_t rate;              /* of the running clock, 0: none */
    int64_t since;              /* its start, or a later whole frame count */
    uint64_t frames;            /* fetched since then */

    QEMUSoundCard card;
    SWVoiceOut *voice;
    char *capture;
    FILE *wav;
    uint32_t wav_rate, wav_bytes;
};

void aic310x_connect(I2CSlave *codec, Imx6AudioState *audio, unsigned port,
                     uint32_t (*mclk)(void *opaque), void *opaque)
{
    Aic310xState *s = TLV320AIC310X(codec);

    s->audio = audio;
    s->port = port;
    s->mclk = mclk;
    s->mclk_opaque = opaque;
}

/* The sample rate that the registers make of MCLK, 0: no clock */
static uint32_t aic310x_rate(Aic310xState *s)
{
    const uint8_t *r = s->reg[0];
    uint64_t in = s->mclk ? s->mclk(s->mclk_opaque) : 0, ref;
    unsigned q = r[3] >> 3 & 15, p = r[3] & 7, d;

    /* the serial port is master of both clocks, and a DAC runs */
    if ((r[8] & 0xc0) != 0xc0 || !(r[37] & 0xc0)) {
        return 0;
    }
    if (r[101] & 1) {                   /* CODEC_CLKIN = CLKDIV_OUT */
        if (r[102] & 0xc0) {
            return 0;                   /* from GPIO2 or BCLK */
        }
        ref = in / (128 * (q < 2 ? q + 16 : q));
    } else {
        if (!(r[3] & 0x80) || (r[102] & 0x30)) {
            return 0;
        }
        d = r[5] << 6 | r[6] >> 2;
        ref = in * ((r[4] >> 2) * 10000ull + d) * ((r[11] & 15) ?: 16) /
              (2048ull * 10000 * (p ?: 8));
    }
    if (r[7] & 0x20) {                  /* DAC dual rate */
        ref *= 2;
    }
    ref = ref * 2 / (2 + MIN(r[2] & 15, 10));
    return ref <= MAX_RATE ? ref : 0;
}

/* Digital volume in steps of 0.5 dB, as a factor of 65536 */
static int32_t aic310x_gain(uint8_t volume)
{
    static int32_t table[128];

    if (!table[0]) {
        for (int i = 0; i < 128; i++) {
            table[i] = lrint(65536 * pow(10, -i / 40.0));
        }
    }
    return volume & 0x80 ? 0 : table[volume];
}

static void aic310x_wav_header(Aic310xState *s)
{
    uint8_t h[WAV_HEADER] = "RIFF....WAVEfmt ";
    uint32_t end = WAV_HEADER + s->wav_bytes;

    stl_le_p(h + 4, end - 8);
    stl_le_p(h + 16, 16);
    stw_le_p(h + 20, 1);                /* PCM */
    stw_le_p(h + 22, 2);
    stl_le_p(h + 24, s->wav_rate);
    stl_le_p(h + 28, s->wav_rate * 4);
    stw_le_p(h + 32, 4);
    stw_le_p(h + 34, 16);
    memcpy(h + 36, "data", 4);
    stl_le_p(h + 40, s->wav_bytes);
    if (fseek(s->wav, 0, SEEK_SET) || fwrite(h, sizeof(h), 1, s->wav) != 1 ||
        fseek(s->wav, end, SEEK_SET) || fflush(s->wav)) {
        warn_report("capture %s: %s", s->capture, strerror(errno));
        fclose(s->wav);
        s->wav = NULL;
    }
}

static void aic310x_wav(Aic310xState *s, const int16_t *data, unsigned frames)
{
    uint32_t bytes = frames * 4;

    if (!s->wav || !bytes) {
        return;
    }
    if (!s->wav_rate) {
        s->wav_rate = s->rate;
        aic310x_wav_header(s);
    }
    if (!s->wav) {
        return;
    }
    if (s->wav_rate != s->rate || s->wav_bytes + bytes > CAPTURE_BYTES) {
        warn_report("capture %s ends: %s", s->capture, s->wav_rate != s->rate ?
                    "the sample rate changes" : "it is full");
        aic310x_wav_header(s);
        if (s->wav) {
            fclose(s->wav);
            s->wav = NULL;
        }
        return;
    }
    fwrite(data, bytes, 1, s->wav);
    /* a valid header every second, the emulator may be stopped any time */
    s->wav_bytes += bytes;
    if (s->wav_bytes / (s->rate * 4) != (s->wav_bytes - bytes) / (s->rate * 4)) {
        aic310x_wav_header(s);
    }
}

static void aic310x_voice_ready(void *opaque, int free)
{
}

/* The registers may have changed the clock */
static void aic310x_clock(Aic310xState *s)
{
    uint32_t rate = aic310x_rate(s);

    if (rate == s->rate) {
        return;
    }
    s->rate = rate;
    s->frames = 0;
    if (!rate) {
        timer_del(s->timer);
        if (s->voice) {
            AUD_set_active_out(s->voice, 0);
        }
        return;
    }
    qemu_log_mask(LOG_UNIMP, "aic310x: serial port runs at %u Hz\n", rate);
    s->since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_mod(s->timer, s->since + TURN_NS);
    if (s->card.state) {
        struct audsettings as = { rate, 2, AUDIO_FORMAT_S16, HOST_BIG_ENDIAN };

        s->voice = AUD_open_out(&s->card, s->voice, "aic310x", s,
                                aic310x_voice_ready, &as);
        AUD_set_active_out(s->voice, 1);
    }
}

static void aic310x_turn(void *opaque)
{
    Aic310xState *s = opaque;
    const uint8_t *r = s->reg[0];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int16_t out[TURN_FRAMES][2];
    int32_t gain[2];
    uint64_t due;
    unsigned n = 0;

    aic310x_clock(s);                   /* MCLK is not ours */
    if (!s->rate) {
        return;
    }
    gain[0] = r[37] & 0x80 ? aic310x_gain(r[43]) : 0;
    gain[1] = r[37] & 0x40 ? aic310x_gain(r[44]) : 0;
    due = muldiv64(now - s->since, s->rate, NANOSECONDS_PER_SECOND);
    while (s->frames < due && n < TURN_FRAMES) {
        int32_t in[2], pick[2] = { r[7] >> 3 & 3, r[7] >> 1 & 3 };

        s->frames++;
        if (!imx6_audio_frame(s->audio, s->port, in)) {
            continue;                   /* nobody drives the data line */
        }
        for (int c = 0; c < 2; c++) {
            int32_t v = pick[c] == 0 ? 0 : pick[c] == 1 ? in[c] :
                        pick[c] == 2 ? in[!c] : in[0] / 2 + in[1] / 2;

            out[n][c] = (int64_t)v * gain[c] >> 32;
        }
        n++;
    }
    if (due - s->frames > s->rate) {    /* a jump of the clock, not work */
        s->frames = due;
    }
    if (s->frames >= s->rate) {
        s->frames -= s->rate;
        s->since += NANOSECONDS_PER_SECOND;
    }
    aic310x_wav(s, out[0], n);
    if (s->voice && n) {
        AUD_write(s->voice, out, n * 4);
    }
    timer_mod(s->timer, now + TURN_NS);
}

static const struct { uint8_t reg, value; } power_on[] = {
    { 3, 0x10 }, { 4, 0x04 }, { 11, 0x01 }, { 15, 0x80 }, { 16, 0x80 },
    { 17, 0xff }, { 18, 0xff }, { 19, 0x78 }, { 20, 0x78 }, { 21, 0x78 },
    { 22, 0x78 }, { 23, 0x78 }, { 24, 0x78 }, { 27, 0xfe }, { 30, 0xfe },
    { 32, 0x18 }, { 33, 0x18 }, { 43, 0x80 }, { 44, 0x80 }, { 51, 0x04 },
    { 58, 0x04 }, { 65, 0x04 }, { 72, 0x04 }, { 102, 0x02 },
};

static void aic310x_reset_registers(Aic310xState *s)
{
    memset(s->reg, 0, sizeof(s->reg));
    memset(s->written, 0, sizeof(s->written));
    for (int i = 0; i < ARRAY_SIZE(power_on); i++) {
        s->reg[0][power_on[i].reg] = power_on[i].value;
    }
    s->page = 0;
}

static int aic310x_event(I2CSlave *i2c, enum i2c_event event)
{
    Aic310xState *s = TLV320AIC310X(i2c);

    if (event == I2C_START_SEND) {
        s->addressed = false;
    }
    return 0;
}

static int aic310x_send(I2CSlave *i2c, uint8_t data)
{
    Aic310xState *s = TLV320AIC310X(i2c);
    uint8_t r;

    if (!s->addressed) {
        s->address = data & 0x7f;
        s->addressed = true;
        return 0;
    }
    r = s->address;
    s->address = (r + 1) & 0x7f;
    if (r == 0) {
        s->page = data & 1;
    } else if (s->page == 0 && r == 1 && (data & 0x80)) {
        aic310x_reset_registers(s);
    } else {
        s->reg[s->page][r] = data;
        s->written[s->page][r] = true;
    }
    aic310x_clock(s);
    return 0;
}

static uint8_t aic310x_recv(I2CSlave *i2c)
{
    Aic310xState *s = TLV320AIC310X(i2c);
    uint8_t r = s->address;

    s->address = (r + 1) & 0x7f;
    if (r == 0) {
        return s->page;
    }
    /* flags and power states, and the filter coefficients of page 1 */
    if (s->page ? !s->written[1][r] : r == 13 || r == 36 ||
                                      (r >= 94 && r <= 97)) {
        qemu_log_mask(LOG_UNIMP, "aic310x: page %d register %d is not "
                      "modelled, reads 0x%02x\n", s->page, r,
                      s->reg[s->page][r]);
    }
    return s->reg[s->page][r];
}

static void aic310x_reset(DeviceState *dev)
{
    Aic310xState *s = TLV320AIC310X(dev);

    aic310x_reset_registers(s);
    s->address = 0;
    s->addressed = false;
    aic310x_clock(s);
}

static void aic310x_realize(DeviceState *dev, Error **errp)
{
    Aic310xState *s = TLV320AIC310X(dev);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, aic310x_turn, s);
    if (s->card.state && !AUD_register_card("aic310x", &s->card, errp)) {
        return;
    }
    if (s->capture) {
        s->wav = fopen(s->capture, "wb");
        if (!s->wav) {
            error_setg_file_open(errp, errno, s->capture);
        }
    }
}

static const Property aic310x_properties[] = {
    DEFINE_AUDIO_PROPERTIES(Aic310xState, card),
    DEFINE_PROP_STRING("capture", Aic310xState, capture),
};

static void aic310x_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    dc->desc = "TLV320AIC310x audio codec, playback path";
    dc->realize = aic310x_realize;
    device_class_set_props(dc, aic310x_properties);
    device_class_set_legacy_reset(dc, aic310x_reset);
    k->event = aic310x_event;
    k->send = aic310x_send;
    k->recv = aic310x_recv;
}

static const TypeInfo aic310x_info = {
    .name = TYPE_TLV320AIC310X,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Aic310xState),
    .class_init = aic310x_class_init,
};

static void aic310x_register(void)
{
    type_register_static(&aic310x_info);
}
type_init(aic310x_register)
