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
| `host/ioc.py` | the RH850: KWP on channel 4, logs all other messages |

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
    ./subaru-vm run

Before step 2 the IOC has to be in its boot loader, as the car's own
`startUpdate.sh` leaves it: `{"mode": 1, "bolo": "00113415"}` in `ioc.json`.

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
