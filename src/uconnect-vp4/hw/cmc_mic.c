/*
 * The microphones of the car, as serial input 0 of the audio DSP carries them.
 *
 * The radio's own configuration of its speech software (etc/speech/natp.cfg) says of the sound device that is McBSP2:
 * "device channel 1 is connector MIC1, device channel 2 is connector MIC2". These are slots 0 and 1 of the DSP's serial
 * output 1, and the program that the radio loads into the DSP fills them from slots 6 and 7 of input 0, unchanged.
 * Which converter is between the plugs and that input is not known, and so neither is the level: here full scale
 * of the sound is full scale of the DSP. A car with one microphone has it at MIC1.
 *
 *   file=FILE.wav   said once into MIC1 (16 bits, 48 kHz; a stereo file has MIC2 on the right), also while the radio
 *                   runs, with "qom-set /machine/mic file FILE.wav"
 *   audiodev=ID     and live=on: the microphone of the PC. Without live=on it stays closed
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "audio/audio.h"
#include "hw/qdev-core.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "omap3.h"

#define RATE    48000
#define QUEUE   16384                           /* frames, a power of two */
#define AHEAD   (RATE * 40 / 1000)              /* absorbs the jitter of a busy host */
#define FIRST   6                               /* slot of MIC1 */

OBJECT_DECLARE_SIMPLE_TYPE(CmcMic, CMC_MIC)
struct CmcMic {
    DeviceState parent_obj;
    bool live;
    QEMUSoundCard card;
    SWVoiceIn *voice;
    int16_t queue[QUEUE];
    uint32_t head, tail;
    bool primed;

    char *file;
    int16_t *said;                              /* stereo */
    uint32_t frames, at;
};

void cmc_mic_slots(void *opaque, int32_t (*in)[24], int first, int frames)
{
    CmcMic *s = opaque;

    s->primed = s->head - s->tail >= (s->primed ? frames : AHEAD);
    for (int f = 0; f < frames; f++) {
        int32_t one = s->primed ? s->queue[s->tail++ % QUEUE] : 0, two = 0;
        if (s->at < s->frames) {
            one += s->said[2 * s->at];
            two = s->said[2 * s->at++ + 1];
        }
        in[f][first + FIRST] = CLAMP(one, INT16_MIN, INT16_MAX) * 256;
        in[f][first + FIRST + 1] = two * 256;
    }
}

static void mic_audio(void *opaque, int avail)
{
    CmcMic *s = opaque;
    int16_t b[512];

    while (avail > 1) {
        size_t n = AUD_read(s->voice, b, MIN(avail & ~1, sizeof(b))) / 2;
        if (!n) {
            break;
        }
        for (size_t i = 0; i < n; i++) {
            s->queue[s->head++ % QUEUE] = b[i];
        }
        avail -= n * 2;
    }
    if (s->head - s->tail > 3 * AHEAD) {
        s->tail = s->head - AHEAD;              /* the PC's clock is faster, or the radio stood still */
    }
}

static char *mic_get_file(Object *obj, Error **errp)
{
    return g_strdup(CMC_MIC(obj)->file ?: "");
}

/* Without a second voice in the file MIC2 is not connected */
static void mic_set_file(Object *obj, const char *file, Error **errp)
{
    CmcMic *s = CMC_MIC(obj);
    uint32_t frames = 0, rate = RATE;
    int16_t *said = NULL;
    bool mono = true;

    if (*file) {
        said = cmc_wav_read(file, &frames, &rate, errp);
        if (!said) {
            return;
        }
        if (rate != RATE) {
            error_setg(errp, "%s has %u Hz, not %u", file, rate, RATE);
            g_free(said);
            return;
        }
        for (uint32_t i = 0; i < frames && mono; i++) {
            mono = said[2 * i] == said[2 * i + 1];
        }
        for (uint32_t i = 0; i < frames && mono; i++) {
            said[2 * i + 1] = 0;
        }
    }
    g_free(s->said);
    g_free(s->file);
    s->said = said;
    s->file = g_strdup(file);
    s->frames = frames;
    s->at = 0;
}

static void mic_realize(DeviceState *dev, Error **errp)
{
    CmcMic *s = CMC_MIC(dev);
    struct audsettings as = { .freq = RATE, .nchannels = 1, .fmt = AUDIO_FORMAT_S16 };

    if (!s->live) {
        return;
    }
    if (!s->card.state) {
        error_setg(errp, "the PC's microphone needs an audiodev");
        return;
    }
    if (!AUD_register_card("cmc.mic", &s->card, errp)) {
        return;
    }
    s->voice = AUD_open_in(&s->card, NULL, "cmc.mic", s, mic_audio, &as);
    if (!s->voice) {
        error_setg(errp, "the PC's microphone cannot be opened");
        return;
    }
    AUD_set_active_in(s->voice, 1);
}

static const Property mic_props[] = {
    DEFINE_AUDIO_PROPERTIES(CmcMic, card),
    DEFINE_PROP_BOOL("live", CmcMic, live, false),
};

static void mic_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = mic_realize;
    dc->vmsd = &cmc_no_vmstate;
    dc->user_creatable = false;
    device_class_set_props(dc, mic_props);
    object_class_property_add_str(oc, "file", mic_get_file, mic_set_file);
}

static const TypeInfo mic_types[] = {
    { .name = TYPE_CMC_MIC, .parent = TYPE_DEVICE, .instance_size = sizeof(CmcMic), .class_init = mic_class_init },
};
DEFINE_TYPES(mic_types)
