/*
 * The air that an emulated tuner receives: stations from a text file, read
 * again when it changes. Nothing here receives real radio.
 *
 * File format, channel filter and RDS groups are those of the VP4 emulator's
 * Si476x model, so that both radios can be given the same air.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "radio_air.h"
#include <math.h>

static void station_free(void *p)
{
    RadioStation *t = p;

    g_free(t->name);
    g_free(t);
}

static int key_int(GKeyFile *k, const char *group, const char *name, int def)
{
    g_autofree char *v = g_key_file_get_string(k, group, name, NULL);

    return v ? strtol(v, NULL, 0) : def;
}

static RadioStation *station_read(GKeyFile *k, const char *group)
{
    g_autofree char *band = g_key_file_get_string(k, group, "band", NULL);
    g_autofree char *ps = g_key_file_get_string(k, group, "ps", NULL);
    g_autofree char *rt = g_key_file_get_string(k, group, "rt", NULL);
    g_autofree char *pi = g_key_file_get_string(k, group, "pi", NULL);
    g_autofree double *af = NULL;
    RadioStation *t = g_new0(RadioStation, 1);
    gsize n = 0;

    t->name = g_strdup(group);
    t->am = band && !g_ascii_strcasecmp(band, "am");
    t->khz = g_key_file_get_double(k, group, "freq", NULL) * (t->am ? 1 : 1000);
    t->level = key_int(k, group, "level", 50);
    t->multipath = key_int(k, group, "multipath", 0);
    t->stereo = !t->am && key_int(k, group, "stereo", 1);
    t->pre_us = t->am ? 0 : key_int(k, group, "preemphasis", 75);
    t->pi = pi && !t->am ? strtol(pi, NULL, 16) : -1;
    t->pty = key_int(k, group, "pty", 0);
    t->tp = key_int(k, group, "tp", 0);
    snprintf(t->ps, sizeof(t->ps), "%-8.8s", ps ? ps : "");
    snprintf(t->rt, sizeof(t->rt), "%s", rt ? rt : "");
    af = g_key_file_get_double_list(k, group, "af", &n, NULL);
    for (gsize i = 0; i < MIN(n, ARRAY_SIZE(t->af)); i++) {
        t->af[t->n_af++] = lrint((af[i] - 87.5) * 10);
    }
    return t;
}

void radio_air_refresh(RadioAir *air)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    g_autoptr(GKeyFile) k = NULL;
    g_autoptr(GError) e = NULL;
    g_auto(GStrv) groups = NULL;
    struct stat st;

    if (!air->stations) {
        air->stations = g_ptr_array_new_with_free_func(station_free);
        air->noise = 3;
    } else if (now >= air->checked &&
               now - air->checked < NANOSECONDS_PER_SECOND) {
        return;
    }
    air->checked = now;
    if (!air->path || stat(air->path, &st) || st.st_mtime == air->mtime) {
        return;
    }
    air->mtime = st.st_mtime;
    k = g_key_file_new();
    if (!g_key_file_load_from_file(k, air->path, 0, &e)) {
        warn_report("air: %s", e->message);
        return;
    }
    g_ptr_array_set_size(air->stations, 0);
    air->noise = key_int(k, "air", "noise", 3);
    groups = g_key_file_get_groups(k, NULL);
    for (char **g = groups; *g; g++) {
        if (strcmp(*g, "air")) {
            g_ptr_array_add(air->stations, station_read(k, *g));
        }
    }
}

/* dB lost at a distance from the carrier, linear between the points [assumed] */
static double off_channel(bool am, double khz)
{
    static const double d[] = { 0, 50, 100, 200, 400 };
    static const double a[] = { 0, 3, 25, 60, 100 };

    khz *= am ? 10 : 1;
    for (int i = 1; i < ARRAY_SIZE(d); i++) {
        if (khz <= d[i]) {
            return a[i - 1] + (a[i] - a[i - 1]) * (khz - d[i - 1]) /
                              (d[i] - d[i - 1]);
        }
    }
    return 100;
}

const RadioStation *radio_air_heard(RadioAir *air, bool am, double khz,
                                    double *level)
{
    const RadioStation *best = NULL;

    radio_air_refresh(air);
    *level = air->noise;
    for (int i = 0; i < air->stations->len; i++) {
        const RadioStation *t = g_ptr_array_index(air->stations, i);
        double l = t->level - off_channel(am, fabs(t->khz - khz));

        if (t->am == am && l > *level) {
            *level = l;
            best = t;
        }
    }
    return best;
}

void radio_air_rds_group(const RadioStation *t, uint64_t n, uint16_t b[4])
{
    unsigned length = strlen(t->rt), segments = MIN(length / 4 + 1, 16);
    uint16_t common = t->tp << 10 | (t->pty & 31) << 5;

    b[0] = t->pi;
    if (length && (n & 1)) {                    /* 2A: radio text */
        unsigned segment = n / 2 % segments;
        char c[4];

        for (int i = 0; i < 4; i++) {
            unsigned at = segment * 4 + i;

            c[i] = at < length ? t->rt[at] : at == length ? '\r' : ' ';
        }
        b[1] = 0x2000 | common | segment;
        b[2] = lduw_be_p(c);
        b[3] = lduw_be_p(c + 2);
    } else {                                    /* 0A: name, frequencies */
        unsigned i = length ? n / 2 : n, segment = i % 4;
        bool di = segment == 3 && t->stereo;    /* flag bit 0: stereo */
        unsigned pair = t->n_af ? i % (t->n_af / 2 + 1) : 0;
        uint8_t first = 224 + t->n_af;          /* how many follow */
        uint8_t second = t->n_af ? t->af[0] : 205;      /* 205: filler */

        if (pair) {
            first = t->af[2 * pair - 1];
            second = 2 * pair < t->n_af ? t->af[2 * pair] : 205;
        }
        b[1] = common | 1 << 3 | di << 2 | segment;     /* 1 << 3: music */
        b[2] = first << 8 | second;
        b[3] = lduw_be_p(t->ps + 2 * segment);
    }
}
