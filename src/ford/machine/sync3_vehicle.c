/*
 * The per-car file of the VMCU model: configuration ("DE bits", what a
 * diagnostic tool calls the as-built data of the APIM) and CAN frames.
 *
 * The numbers and names of the configuration values come from the tables in
 * VS_DiagService, the frames and their bits from VS_CANShadow of the
 * unmodified firmware. The values are ours; no real car was read.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "sync3_vehicle.h"

#define OID_CONFIG      160             /* major OID of the configuration */

/* values of two bytes; the firmware calls the first the high byte */
static const uint16_t config_two_bytes[] = {
    46, 62, 105, 141, 142, 143, 147, 148,
};

/*
 * The VMCU does not name a frame by its CAN identifier alone but by the
 * number of its signal group: 0x0180 above the identifier for what comes in
 * over its interaction layer.
 */
#define GROUP_RECEIVED  0x01800000

void sync3_vehicle_init(Sync3Vehicle *v)
{
    v->config_other = -1;
    memset(v->config, 0xff, sizeof(v->config));
    v->frames = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    sync3_acm_init(&v->acm);
}

void sync3_vehicle_free(Sync3Vehicle *v)
{
    g_free(v->vmcu_version);
    g_hash_table_destroy(v->frames);
    sync3_acm_free(&v->acm);
}

int sync3_vehicle_config(Sync3Vehicle *v, uint16_t major, uint16_t minor,
                         uint8_t *value)
{
    int32_t n;

    if (major != OID_CONFIG || minor >= VEHICLE_CONFIG_MAX) {
        return 0;
    }
    n = v->config[minor] >= 0 ? v->config[minor] : v->config_other;
    if (n < 0) {
        return 0;
    }
    for (int i = 0; i < ARRAY_SIZE(config_two_bytes); i++) {
        if (config_two_bytes[i] == minor) {
            stw_be_p(value, n);
            return 2;
        }
    }
    *value = n;
    return 1;
}

uint8_t *sync3_vehicle_frame(Sync3Vehicle *v, uint32_t group)
{
    return g_hash_table_lookup(v->frames, GUINT_TO_POINTER(group));
}

/* Returns the frame's signal group. */
uint32_t sync3_vehicle_store(Sync3Vehicle *v, uint16_t id, const uint8_t *data)
{
    uint8_t *frame = sync3_vehicle_frame(v, GROUP_RECEIVED | id);

    if (!frame) {
        frame = g_malloc(8);
        g_hash_table_insert(v->frames, GUINT_TO_POINTER(GROUP_RECEIVED | id),
                            frame);
    }
    memcpy(frame, data, 8);
    return GROUP_RECEIVED | id;
}

/* "0x3b3 40 00 ...": returns the signal group, 0 on error. */
uint32_t sync3_vehicle_set_frame(Sync3Vehicle *v, const char *text,
                                 Error **errp)
{
    g_auto(GStrv) word = g_strsplit_set(text, " \t", -1);
    uint8_t data[8];
    unsigned id, byte;
    int n = 0;

    if (!word[0] || qemu_strtoui(word[0], NULL, 0, &id) || id > 0x7ff) {
        error_setg(errp, "not a CAN identifier: %s", text);
        return 0;
    }
    for (char **p = word + 1; *p; p++) {
        if (!**p) {
            continue;
        }
        if (n == 8 || qemu_strtoui(*p, NULL, 16, &byte) || byte > 0xff) {
            n = -1;
            break;
        }
        data[n++] = byte;
    }
    if (n != 8) {
        error_setg(errp, "a frame has 8 bytes in hexadecimal: %s", text);
        return 0;
    }
    return sync3_vehicle_store(v, id, data);
}

static bool vehicle_line(Sync3Vehicle *v, const char *key, const char *rest,
                         Error **errp)
{
    ERRP_GUARD();
    unsigned minor, value;
    const char *end;

    if (!strcmp(key, "vmcu-version")) {
        g_free(v->vmcu_version);
        v->vmcu_version = g_strdup(rest);
        return true;
    }
    if (!strcmp(key, "config-other")) {
        if (qemu_strtoui(rest, NULL, 0, &value) || value > 0xff) {
            error_setg(errp, "not a byte: %s", rest);
            return false;
        }
        v->config_other = value;
        return true;
    }
    if (!strcmp(key, "config")) {
        if (qemu_strtoui(rest, &end, 0, &minor) ||
            minor >= VEHICLE_CONFIG_MAX ||
            qemu_strtoui(end, NULL, 0, &value) || value > 0xffff) {
            error_setg(errp, "expected: config OID VALUE, not: %s", rest);
            return false;
        }
        v->config[minor] = value;
        return true;
    }
    if (!strcmp(key, "frame")) {
        return sync3_vehicle_set_frame(v, rest, errp);
    }
    if (!sync3_acm_config(&v->acm, key, rest, errp)) {
        error_setg(errp, "unknown key: %s", key);
        return false;
    }
    return !*errp;
}

bool sync3_vehicle_load(Sync3Vehicle *v, const char *path, Error **errp)
{
    g_autofree char *text = NULL;
    g_auto(GStrv) line = NULL;
    GError *gerr = NULL;

    if (!g_file_get_contents(path, &text, NULL, &gerr)) {
        error_setg(errp, "%s", gerr->message);
        g_error_free(gerr);
        return false;
    }
    line = g_strsplit(text, "\n", -1);
    for (int i = 0; line[i]; i++) {
        char *hash = strchr(line[i], '#'), *rest;

        if (hash) {
            *hash = 0;
        }
        g_strstrip(line[i]);
        if (!line[i][0]) {
            continue;
        }
        rest = line[i] + strcspn(line[i], " \t");
        if (*rest) {
            *rest++ = 0;
            rest += strspn(rest, " \t");
        }
        if (!vehicle_line(v, line[i], rest, errp)) {
            error_prepend(errp, "%s:%d: ", path, i + 1);
            return false;
        }
    }
    return true;
}
