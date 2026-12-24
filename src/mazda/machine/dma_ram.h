/*
 * Memory access of the bus masters: RAM only. The addresses come from the
 * guest, and a model that reaches registers this way could call itself.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MAZDA_DMA_RAM_H
#define MAZDA_DMA_RAM_H

#include "exec/address-spaces.h"
#include "exec/memory.h"

/* False, and zeros: there is no memory */
static inline bool ram_read(hwaddr addr, void *buf, hwaddr len)
{
    if (address_space_read(&address_space_memory, addr,
                           (MemTxAttrs) { .memory = 1 }, buf, len) == MEMTX_OK) {
        return true;
    }
    memset(buf, 0, len);
    return false;
}

static inline bool ram_write(hwaddr addr, const void *buf, hwaddr len)
{
    return address_space_write(&address_space_memory, addr,
                               (MemTxAttrs) { .memory = 1 }, buf,
                               len) == MEMTX_OK;
}

#endif
