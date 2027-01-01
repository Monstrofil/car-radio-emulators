/*
 * TI OMAP3730 as used on the Harman CMC board (Uconnect VP4). Shared declarations.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OMAP3_CMC_H
#define OMAP3_CMC_H

#include "qemu/bitops.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "qom/object.h"

#define OMAP3_SYS_CLK   26000000
#define OMAP3_32K_CLK   32768
#define OMAP3_NUM_IRQ   96
#define OMAP3_NUM_DREQ  96      /* request number = value in the CCR sync field */

#define TYPE_OMAP3_INTC   "omap3-intc"
#define TYPE_OMAP3_TIMER  "omap3-gptimer"
#define TYPE_OMAP3_SYNC   "omap3-32ksync"
#define TYPE_OMAP3_UART   "omap3-uart"
#define TYPE_OMAP3_PRCM   "omap3-prcm"
#define TYPE_OMAP3_GPIO   "omap3-gpio"
#define TYPE_OMAP3_I2C    "omap3-i2c"
#define TYPE_OMAP3_SDMA   "omap3-sdma"
#define TYPE_OMAP3_GPMC   "omap3-gpmc"
#define TYPE_OMAP3_HSMMC  "omap3-hsmmc"
#define TYPE_OMAP3_MCSPI  "omap3-mcspi"
#define TYPE_OMAP3_DSS    "omap3-dss"
#define TYPE_OMAP3_STUB   "omap3-stub"
#define TYPE_OMAP3_USB    "omap3-usb"
#define TYPE_OMAP3_MUSB   "omap3-musb"
#define TYPE_OMAP3_SGX    "omap3-sgx"
#define TYPE_OMAP3_MCBSP  "omap3-mcbsp"
/* The next frames of the transmitter at 48 kHz, eight slots of 24 bits from channel "first" on */
void omap3_mcbsp_pull(void *mcbsp, int32_t (*in)[24], int first, int frames);
/* What arrives at its receiver at 48 kHz, eight slots of 24 bits */
void omap3_mcbsp_push(void *mcbsp, const int32_t (*slot)[8], int frames);

/* I2C chip that only stores registers (8-bit address) */
#define TYPE_CMC_I2C_REGS "cmc-i2c-regs"
/* HD Radio processor of a US unit (I2C1, 0x17): answers the version question of the update only */
#define TYPE_CMC_HD_CHIP "cmc-hd-chip"
#define TYPE_CMC_AUTH_CHIP "cmc-auth-chip"

/* Silicon Labs AM/FM tuner */
#define TYPE_SI476X "si476x"
/* Samples of the I2S output, asked for by whoever drives its clock (48 kHz): channels "first" and "first" + 1 */
void si476x_i2s(void *opaque, int32_t (*out)[24], int first, int frames);

/* Analog Devices audio DSP on SPI3 */
#define TYPE_ADAU144X "adau144x"
/* What is wired to a serial input. The DSP ticks for all of them, whoever drives the clock on the board */
typedef void Adau144xSource(void *opaque, int32_t (*in)[24], int first, int frames);
void adau144x_set_source(DeviceState *dsp, int port, Adau144xSource *fn, void *opaque, bool drives_clock);
/* What is wired to serial output 1, with eight slots */
typedef void Adau144xSink(void *opaque, const int32_t (*slot)[8], int frames);
void adau144x_set_sink(DeviceState *dsp, Adau144xSink *fn, void *opaque);

/* The microphones of the car, an Adau144xSource */
#define TYPE_CMC_MIC "cmc-mic"
void cmc_mic_slots(void *mic, int32_t (*in)[24], int first, int frames);

/* PCM WAV with 16 bits, mono or stereo: always two voices, or NULL */
int16_t *cmc_wav_read(const char *file, uint32_t *frames, uint32_t *rate, Error **errp);

/* V850 companion controller on SPI3 */
#define TYPE_CMC_IOC "cmc-ioc"

/*
 * For every device here. Their state is not described, and a snapshot without it would be restored as a machine
 * whose devices have forgotten everything: QEMU refuses savevm and migration instead.
 */
extern const VMStateDescription cmc_no_vmstate;

/*
 * Accesses of 8 and 16 bits. The register functions of the models take whole words; QEMU would hand them the
 * offset and the value of a narrow access as they are, and a byte would replace the word.
 */
typedef enum {
    OMAP3_REG_WORD,             /* a narrow write replaces its part of the word */
    OMAP3_REG_ONES,             /* ones act (write 1 to clear, set, start), the other bits are 0 */
    OMAP3_REG_DATA,             /* a FIFO: the function gets the access as it is */
} Omap3RegKind;

typedef uint64_t Omap3RegRead(void *opaque, hwaddr a, unsigned size);
typedef void Omap3RegWrite(void *opaque, hwaddr a, uint64_t v, unsigned size);

static inline uint64_t omap3_reg_read(Omap3RegRead *read, Omap3RegKind kind, void *opaque, hwaddr a, unsigned size)
{
    if (size == 4 || kind == OMAP3_REG_DATA) {
        return read(opaque, a, size);
    }
    return extract32(read(opaque, a & ~3, 4), (a & 3) * 8, size * 8);
}

static inline void omap3_reg_write(Omap3RegRead *read, Omap3RegWrite *write, Omap3RegKind kind, void *opaque,
                                   hwaddr a, uint64_t v, unsigned size)
{
    if (size < 4 && kind != OMAP3_REG_DATA) {
        uint32_t old = kind == OMAP3_REG_WORD ? read(opaque, a & ~3, 4) : 0;
        v = deposit32(old, (a & 3) * 8, size * 8, v);
        a &= ~3;
        size = 4;
    }
    write(opaque, a, v, size);
}

/* name_ops from name_read(), name_write() and name_kind() */
#define OMAP3_REG_OPS(name) \
    static uint64_t name##_read_any(void *opaque, hwaddr a, unsigned size) \
    { \
        return omap3_reg_read(name##_read, name##_kind(a & ~3), opaque, a, size); \
    } \
    static void name##_write_any(void *opaque, hwaddr a, uint64_t v, unsigned size) \
    { \
        omap3_reg_write(name##_read, name##_write, name##_kind(a & ~3), opaque, a, v, size); \
    } \
    static const MemoryRegionOps name##_ops = { \
        .read = name##_read_any, .write = name##_write_any, .endianness = DEVICE_LITTLE_ENDIAN, \
        .valid = { .min_access_size = 1, .max_access_size = 4 }, \
    }

/* The reset that comes is one that the software asked for (PRM_RSTCTRL). Until the reset of this device */
bool omap3_prcm_software_reset(DeviceState *prcm);
/* sys_nrespwron, the only reset of the 32 kHz counter (TRM 16.6.1) */
void omap3_sync_power_up(DeviceState *sync);
/* Clock of a general purpose timer, from the PRCM clock selectors. */
uint32_t omap3_prcm_timer_clk(DeviceState *prcm, int timer);
/* Hz of DSS1_ALWON_FCLK, 0 if it is not set up */
uint32_t omap3_prcm_dss_clk(DeviceState *prcm);

#endif
