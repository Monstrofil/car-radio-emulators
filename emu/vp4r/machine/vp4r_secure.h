/*
 * Stand-in for the secure world services that libsy_secure_storage.so calls.
 * The interface is described in docs/secure-storage-interface.md.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_VP4R_SECURE_H
#define HW_ARM_VP4R_SECURE_H

/* bootrom.S uses the same address */
#define VP4R_SECURE_BASE    0x40001000

/* key_file: 64 bytes, the VM's KEK and CEK; NULL: every cipher call fails */
void vp4r_secure_create(const char *key_file, MemoryRegion *mpu_memory);

#endif
