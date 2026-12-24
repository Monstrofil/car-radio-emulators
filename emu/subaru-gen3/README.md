# Subaru Starlink Gen 3.0 "High" head unit in QEMU

Machine `subaru-gen3` of the QEMU build in `../vp4r`: TI DRA74x, 2 GiB RAM,
eMMC, RH850 companion controller. The unit runs QNX 6.6. No firmware is in this
repository; the update package `Rel_A2.20.07.20_NAFTA_HIGH` supplies it.

Nothing in the guest is changed or hooked. Two things stand in for parts that
the package does not have:

- **Boot ROM** (`../vp4r/machine/subaru_gen3.c`): finds a boot image in the
  enabled eMMC boot partition, on the SD card or on UART3, copies it to on-chip
  RAM and starts it with the ROM's parameter block.
- **Factory bench** (`host/factory-ifs.py`): a unit leaves the factory with a
  partitioned eMMC, a vehicle code and an installed version. Without these the
  stock updater does not start or refuses. The bench image is the stock boot
  image with one script replaced; it runs the firmware's own format script, sets
  the state, and is never installed.

## Files

| File | Purpose |
|---|---|
| `subaru-vm` | starts QEMU in a sandbox; eMMC and logs per `--name` |
| `host/bench.py` | sends a boot image through the boot loader's UART menu |
| `host/factory-ifs.py` | makes the factory bench image |
| `host/ioc.py` | the RH850: update protocol, identity, car state, CAN frames with the market; logs all messages |
| `host/tuner.py` | one Si479xx tuner chip: start-up, tuning, audio set-up; receives nothing |

`SUBARU_HOME` (default `/srv/subaru-build`) holds `cache` (build), `vm`,
`scratch` (logs) and `media` with, all from the package:
`mlo`, `ifs-dra74x-subaru.bin`, `factory.ifs` and `usb.img`, a FAT32 stick with
the package's files in `update/KaliSWDL/`.

## Run

    export VP4R_VM_HOME=$SUBARU_HOME/cache VP4R_VM_NAME=subaru
    ../vp4r/vp4r-vm build
    python3 host/factory-ifs.py ifs-dra74x-subaru.bin factory.ifs [VEHICLE]

    # 1. factory bench on a blank eMMC, 2. the stock update from USB
    ./subaru-vm run --uart-boot mlo &
    host/ioc.py $SUBARU_HOME/vm/main/ioc ioc.log ioc.json &
    host/bench.py $SUBARU_HOME/vm/main/console --send-ifs factory.ifs
    # ... "factory bench: done" on the console, stop, then again with
    ./subaru-vm run --uart-boot mlo --usb usb.img ...
    host/bench.py ... --send-ifs ifs-dra74x-subaru.bin

    # later: cold boot from the eMMC
    ./subaru-vm run --host-time --monitor &
    host/ioc.py $SUBARU_HOME/vm/main/ioc ioc.log ioc.json [MARKET] &
    for n in 0 1 2; do host/tuner.py $SUBARU_HOME/vm/main/tuner$n tuner$n.log & done

Before step 2 the IOC has to be in its boot loader, as the car's own
`startUpdate.sh` leaves it: `{"mode": 1, "bolo": "00113415"}` in `ioc.json`.
Install without `--host-time`: the updater's drivers have limits of 1 ms.

Then QEMU runs the two processors in turn, in turns of 20 us
(`../vp4r/patches/0008`): with longer ones the idle loop of QNX overflowed its
stack and the kernel crashed during the update, in two of three runs.

The picture and the touch panel are those of any QEMU display (`-display` after
`--`, or screendump and input-send-event on the QMP socket). Drawing is done by
the renderer of `../vp4r/docs/gpu-renderer.md`, on the CPU.

MARKET is what the instrument cluster says the car was built for: 2 United States
(default), 3 Canada, 4 Europe, 1 Japan ...; the list is in `ioc.py`.

## FM: what the market changes

The firmware is one for all markets. Until the cluster has named a market on the
CAN bus the tuner application does nothing. Measured on the tuners' SPI bus:

| | United States (2) | Europe (4) |
|---|---|---|
| FM scan | 87.7 to 107.9 MHz, 200 kHz steps | 87.5 to 108.0 MHz, 100 kHz steps |
| AM scan | from 530 kHz, 10 kHz steps | from 522 kHz, 9 kHz steps |
| Chip property 2400, `DemodDeemphasis` | 0 | 1 |
| Chip property 2600, probably `HdChannelFilter` | 1 | 0 |
| Radio page | HD Radio, Scan | AF, TA, Station List, Autostore |

A frequency typed on the unit's keypad (98.0, Europe) and the AM button reach the
main tuner.

Band and step are in `sys1/etc/tuner/tuner.json`, the chip's settings in
`dev-tuner-amfm_<vehicle>_settings.xml`. The names of the two properties come from
comparing the values: de-emphasis is the only FM setting that goes from 0 to 1, but
three go from 1 to 0. That 0 is 75 us and 1 is 50 us follows
from the regions that use them; no file says it. If the cluster sends market 0,
the unit takes the name in `/fs/data/dest` instead (read in the firmware, not
tried).

## Known from the firmware (F), measured in the VM (M), guessed (G)

| Fact | |
|---|---|
| MLO loads at 0x40300008, reads the boot device from byte 8 of the ROM's parameter block | F, M |
| Order in which the boot ROM tries devices | G |
| eMMC boot partitions of 4 MiB | G |
| PMIC TPS659038 at I2C1 0x58..0x5b; what its registers read after reset | F; G (zero, logged) |
| RH850 on McSPI2, J6 is master; IPC_REQ GPIO5_31, IPC_ACK GPIO5_0 | F, M |
| Link frames `A2 n`, `A1 00`, one ACK after every transfer | F, M |
| Polarity and length of the two pulses | G |
| KWP requests of installer and `changeIOC` | F, M |
| Block size of the RH850's download, and that a flashed application runs at once | G |
| PVR driver is DDK build 1.9@2291151, as in VP4R, plus active power management | F, M |
| Cluster's frame 282, byte 6 bits 7-4: market (BC7 cars); 390, byte 2 bits 6-3 (HR3) | F; first one M |
| How often the frame comes, and zero for its other signals | G |
| Same byte, bits 3-1: series of the car; audio waits for it | F |
| Vehicle BC7, series B; the values of the car state and when it is sent | G |
| Tuners on McSPI1: main CS0, phase diversity CS1, background CS3, with reset pins | F; main and background M |
| Tuner commands and lengths of the replies | F, M |
| Part number, power-up state; a tuner without reception answers zeros | G |
| EDMA interrupt 49 for McSPI1 | G, works |
| Touch panel: 1024 columns, 780 rows (640 with `/fs/data/flags/touch_h640`) | F |

Not modelled: the camera's video decoder (I2C 0x45), Wi-Fi (BCM4339 on SDIO, by its
firmware file) and Bluetooth, the satellite radio, the processors of the DSP and
IPU. The unit goes on without them. The phase diversity tuner stays off: `tuner.json` says so.
