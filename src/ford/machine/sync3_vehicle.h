/*
 * What one car's VMCU knows: its configuration and the last frame of every
 * ECU on its CAN buses. See vehicles/README.md for the file.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_SYNC3_VEHICLE_H
#define HW_ARM_SYNC3_VEHICLE_H

#include "qemu/osdep.h"
#include "sync3_acm.h"

#define VEHICLE_CONFIG_MAX 512

typedef struct Sync3Vehicle {
    char *vmcu_version;                 /* NULL: not known */
    int config_other;                   /* for the OIDs not listed; -1: none */
    int32_t config[VEHICLE_CONFIG_MAX]; /* by minor OID; -1: not listed */
    GHashTable *frames;                 /* signal group -> 8 bytes */
    Sync3Acm acm;
} Sync3Vehicle;

void sync3_vehicle_init(Sync3Vehicle *v);
void sync3_vehicle_free(Sync3Vehicle *v);
bool sync3_vehicle_load(Sync3Vehicle *v, const char *path, Error **errp);

/* Bytes of a configuration value, 0 if this car's file does not have it. */
int sync3_vehicle_config(Sync3Vehicle *v, uint16_t major, uint16_t minor,
                         uint8_t *value);

/* NULL if nobody sends this frame. */
uint8_t *sync3_vehicle_frame(Sync3Vehicle *v, uint32_t group);
uint32_t sync3_vehicle_store(Sync3Vehicle *v, uint16_t id, const uint8_t *data);
uint32_t sync3_vehicle_set_frame(Sync3Vehicle *v, const char *text,
                                 Error **errp);

#endif
