/*
 * The bus of the Apple chip in the radio: /dev/i2c2 at 40 kHz, 7-bit address 0x10, as the stock rule for iPods names it.
 * The driver's lock is held from the challenge to the signature, as the stock iPod driver does: so the two can share it.
 * Run against the emulator's stand-in for the chip only (hw/cmc_auth_chip.c), never against a real one.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <devctl.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <hw/i2c.h>
#include "cp.h"

enum { ADDRESS = 0x10, SPEED = 40000 };
static int bus = -1;

static bool bus_write(Bus *b, const uint8_t *data, int size)
{
    struct { i2c_masterhdr_t head; uint8_t data[256]; } m = { { size, 1 } };

    if (size > (int)sizeof(m.data)) {
        return false;
    }
    memcpy(m.data, data, size);
    return devctl(bus, DCMD_I2C_MASTER_SEND, &m, sizeof(m.head) + size, NULL) == EOK;
}

/* Not DCMD_I2C_MASTER_RECV: the radio's driver puts its data over the header, not behind it (measured) */
static bool bus_read(Bus *b, uint8_t *data, int size)
{
    struct { i2c_recv_t head; uint8_t data[256]; } m = { { { ADDRESS, I2C_ADDRFMT_7BIT }, size, 1 } };

    if (size > (int)sizeof(m.data) || devctl(bus, DCMD_I2C_RECV, &m, sizeof(m.head) + size, NULL) != EOK) {
        return false;
    }
    memcpy(data, m.data, size);
    return true;
}

static void bus_wait(Bus *b, int milliseconds) { usleep(milliseconds * 1000); }

/* Without the lock the stock driver may be between its challenge and its signature: then the bus is not touched at all */
static bool bus_lock(Bus *b, bool on)
{
    int e = devctl(bus, on ? DCMD_I2C_LOCK : DCMD_I2C_UNLOCK, NULL, 0, NULL);

    if (e != EOK) {
        say("%s: %s: %s", config.i2c, on ? "lock" : "unlock", strerror(e));
    }
    return e == EOK;
}

Bus *bus_open(void)
{
    static Bus b = { bus_write, bus_read, bus_lock, bus_wait };
    i2c_addr_t address = { ADDRESS, I2C_ADDRFMT_7BIT };
    _Uint32t speed = SPEED;

    if (config.mfi_dir) {
        return mfi_bus_open(config.mfi_dir);
    }
    if ((bus = open(config.i2c, O_RDWR)) < 0) {
        say("%s: %s", config.i2c, strerror(errno));
        return NULL;
    }
    if (devctl(bus, DCMD_I2C_SET_SLAVE_ADDR, &address, sizeof(address), NULL) != EOK ||
        devctl(bus, DCMD_I2C_SET_BUS_SPEED, &speed, sizeof(speed), NULL) != EOK) {
        say("%s: address or speed refused", config.i2c);
        return NULL;
    }
    return &b;
}
