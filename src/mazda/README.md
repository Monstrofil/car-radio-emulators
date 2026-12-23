# Mazda Connect CMU v1 Emulator

QEMU-based emulator for the Mazda Connect CMU v1 (cmu150) head unit running
firmware **MAZ_CMU-150_74.00.324** (North America, v74).

## Hardware Profile

| Component        | Original Hardware                     | QEMU Emulation                     |
|------------------|---------------------------------------|------------------------------------|
| SoC              | Freescale i.MX6Q (Cortex-A9 × 4)     | ARM virt (Cortex-A15 × 4)         |
| RAM              | 512 MB DDR3                           | 512 MB                             |
| Kernel           | Linux 3.0.35 (Freescale BSP)          | Linux 4.19.325 (LTS)              |
| Display          | 7" 800×480 LVDS, Vivante GC2000 GPU   | Not emulated (no GPU passthrough)  |
| Touchscreen      | Microchip AR1xxx serial (ttymxc0)     | QEMU virtio-input                  |
| Audio            | i.MX6 SSI + external codec (ALSA)    | Not emulated                       |
| Storage (kernel) | NAND /dev/ffx00                       | N/A (kernel loaded directly)       |
| Storage (rootfs) | NAND /dev/ffx01p1 (relfs)             | virtio-blk /dev/vda (ext4)         |
| Storage (data)   | eMMC mmcblk0p2                        | On rootfs /data/                   |
| WiFi/BT          | TI WL12xx (wl12xx_sdio)              | Not emulated                       |
| CAN bus          | FlexCAN                               | Not emulated                       |
| GPS              | u-blox (serial)                       | Not emulated                       |
| Serial console   | ttymxc1 @ 115200                      | ttyAMA0 (PL011) @ 115200          |
| Network          | None (closed system)                  | virtio-net (user-mode NAT)         |

## What Works

- **Kernel boot**: Linux 4.19.325 boots to userspace in ~5 seconds
- **Rootfs**: Full original rootfs mounts and runs
- **Init**: Custom init_qemu script replaces hardware-specific init_cmu
- **D-Bus**: Both system bus and JCI HMI bus start correctly
- **JCI Service Manager** (`/jci/sm/sm`): Starts and begins service orchestration
- **JCI Logger**: Runs and produces structured log output
- **Shell access**: Interactive root shell on serial console
- **Network**: QEMU user-mode networking with host SSH forwarding (port 2222)

## What Doesn't Work (and Why)

- **GUI display**: The Mazda GUI uses a custom Wayland compositor (`winston` by
  XS Embedded) that requires the Vivante GC2000 GPU for EGL/OpenGLES rendering.
  QEMU cannot emulate this GPU. The Opera browser (Presto engine) that renders
  the HTML5/CSS3/JS interface also requires this Wayland+EGL stack.
- **Most JCI services**: The Service Manager expects `lvds_service` and
  `nativeguictrl` (display layer) to be running before starting application
  services. Without the compositor, the dependency chain stalls.
- **Bluetooth**: The TI WL12xx chip and its firmware blobs are not present.
- **CAN bus**: The FlexCAN controller is i.MX6-specific hardware.
- **Audio**: The ALSA configuration depends on i.MX6 SSI hardware.
- **Touchscreen**: The Microchip AR1xxx serial touchscreen driver (mchpar1xxx.ko)
  is compiled for kernel 3.0.35.

## Files

| File              | Description                                              |
|-------------------|----------------------------------------------------------|
| `run.sh`          | Main launch script with QEMU arguments                   |
| `rootfs.img`      | ext4 root filesystem image (~642 MB)                     |
| `zImage`          | Linux 4.19.325 ARM kernel (built for QEMU virt)          |
| `patch_rootfs.sh` | Script to patch rootfs for QEMU (idempotent)             |
| `README.md`       | This file                                                |

## Usage

```bash
# Boot with serial console (default)
./run.sh

# Boot with VNC display (port 5900)
./run.sh --vnc

# Boot with SDL window
./run.sh --graphic

# Boot with GDB debug server
./run.sh --debug

# Exit QEMU: Ctrl-A X
```

### SSH Access

The emulator forwards port 2222 on the host to port 22 inside. If you start
an SSH server inside the emulator:

```bash
# Inside the emulator
dropbear -R -p 22 &

# From the host
ssh -p 2222 root@localhost
```

## Boot Sequence

### Original Hardware
1. U-Boot → Linux 3.0.35 (zImage at NAND /dev/ffx00)
2. `init_cmu` binary (custom parallel init):
   - Mounts proc/sys/dev/tmp
   - Loads Vivante GPU driver (`galcore.ko`)
   - Starts Wayland compositor (`winston`/`wayland-viv-compositor`)
   - Starts `nativeguictrl` (display surface manager)
   - Loads touchscreen driver (`mchpar1xxx.ko`)
   - Starts D-Bus (system + HMI buses)
   - Starts udev
   - Runs `/usr/bin/autostart` → Service Manager (`/jci/sm/sm`)
   - SM launches ~90 JCI services (settings, radio, BT, navigation, etc.)
   - Opera browser renders `/jci/gui/index.html` as the GUI

### QEMU Emulator
1. QEMU → Linux 4.19.325 (zImage, direct kernel boot)
2. `init_qemu` shell script:
   - Mounts proc/sys/dev/tmp (same)
   - Skips GPU, touchscreen, LVDS (not available)
   - Starts D-Bus (system + HMI buses)
   - Starts udev
   - Starts JCI Logger and Service Manager
   - Drops to interactive shell

## Architecture Notes

### JCI Application Framework
The CMU runs Johnson Controls' IHU (Infotainment Head Unit) software:
- **Service Manager** (`/jci/sm/sm`): Orchestrates ~90 services with dependency tracking
- **Services**: Shared libraries (`.so`) loaded by `sm_svclauncher`, or standalone processes
- **D-Bus**: Two buses — system bus and HMI bus (`unix:path=/tmp/dbus_hmi_socket`)
- **GUI**: HTML5/CSS3/JavaScript rendered by Opera Presto, communicating via WebSockets
- **NativeGUI**: C++ service managing Wayland IVI surfaces

### Display Stack
```
Opera (HTML5 GUI) → Wayland EGL → winston compositor → Vivante GPU → /dev/fb0 → LVDS
```

### Filesystem Layout
```
/           rootfs (originally relfs on NAND)
/jci/       JCI application framework (~90 apps)
/jci/gui/   HTML5 GUI (Opera loads /jci/gui/index.html)
/jci/sm/    Service Manager configs
/jci/opera/ Opera browser + config
/data/      Persistent data (originally eMMC mmcblk0p2)
/data_persist/  Persistent data across updates
/config-mfg/    Manufacturing config (originally squashfs on mtdblock5)
/var → /tmp/var  Volatile data (tmpfs)
/mnt → /tmp/mnt  Mount points (tmpfs)
```

## Rebuilding

### Kernel
Built from Linux 4.19.325 source with `multi_v7_defconfig` + custom options:
```bash
cd /tmp/linux-4.19.325
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- multi_v7_defconfig
# Enable: DEVTMPFS, EXT4, VIRTIO_BLK, VIRTIO_NET, FB, FRAMEBUFFER_CONSOLE, etc.
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- -j$(nproc) zImage
cp arch/arm/boot/zImage /root/radios/src/mazda/
```

### Rootfs Image
```bash
# From extracted firmware at /root/radios/emu/mazda/CMUv1/
# 1. Extract rootfs tarball from rootfs1upd/e0000000001.dat.gz
# 2. Create ext4 image, copy files
# 3. Run patch_rootfs.sh to make it QEMU-compatible
```
