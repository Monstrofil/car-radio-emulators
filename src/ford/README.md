# Ford SYNC 3 Head Unit Emulator

QEMU-based emulator for the Ford SYNC 3 infotainment system (firmware 3.4.26057).

## Firmware Details

| Field | Value |
|-------|-------|
| Part Number | NU5T-14G381-AE |
| Version | SYNCGen3.0_3.4.26057_PRODUCT |
| Build | jenkins-QNX_Full_System_Build-1359 |
| OS | QNX 6.5.0 Neutrino RTOS |
| SoC | TI OMAP5432 / DRA7xx (dual ARM Cortex-A15) |
| Board | TI-OMAP5432-Pasa-Ford-Sync3 (Panasonic) |
| RAM | 1-2 GB (MY16: 1GB non-nav, 2GB nav) |
| Display | 800×480 (nav) / 800×384 (base) |
| WiFi/BT | TI WL1837MOD (dual-band + BT 4.2) |
| GPU | PowerVR SGX544 |
| HMI | Qt5/QML via QNX Screen subsystem |

## Image Layout

### QNX-IFS (3.3 MB)
The QNX Image Filesystem containing the boot system:

```
Offset 0x00000000: IPL code (8 bytes)
  add ip, pc, #12          ; ip → startup_header.startup_vaddr
  ldr pc, [ip]             ; jump to startup entry point

Offset 0x00000008: Startup Header (256 bytes)
  signature:     0x00FF7EEB
  machine:       ARM (40)
  startup_vaddr: 0x8010097C    ; entry point for startup code
  image_paddr:   0x80100008    ; physical load address
  startup_size:  0x0001A108    ; 107 KB of startup code
  imagefs_size:  0x009180B0    ; 9.1 MB uncompressed IFS
  preboot_size:  8

Offset 0x00000008-0x0001A10F: Startup code (startup-pasa-ford-sync3)
  - ARM Cortex-A15 initialization
  - OMAP5432 clock/PLL configuration (DPLL_MPU, DPLL_CORE, etc.)
  - GIC interrupt controller setup
  - OMAP5 UART init (8250 at 0x48020000)
  - RAM detection and configuration
  - IFS decompression (UCL/LZO compressed)
  - procnto kernel load

Offset 0x0001A110-0x00348433: ImageFS (compressed, 2.86:1 ratio)
  Contains (when decompressed to 9.1 MB):
  - procnto-smp-instr       ; QNX microkernel (SMP, instrumented)
  - startup script           ; IFS boot script
  - slogger2                 ; system logger
  - pipe, mqueue             ; IPC
  - pps                      ; Persistent Publish/Subscribe
  - io-pkt-v6-hc            ; network stack
  - devc-ser8250             ; OMAP UART driver
  - devb-sdmmc-omap5        ; eMMC/SD storage driver
  - screen                   ; QNX Screen compositor
  - /usr/lib/ldqnx.so.2     ; QNX dynamic linker
  - /usr/lib/libc.so.3      ; QNX C library
  - Various shared libraries
```

### apps.img (1.5 GB, QNX6 Power-safe filesystem)
The main application filesystem, mounted at `/fs/mp`:

```
/fs/mp/
├── apps/                    # 80+ service binaries
│   ├── SS_LaunchProcesses   # Master process launcher
│   ├── SS_PowerManager      # Power management
│   ├── SS_SystemManager     # System manager
│   ├── HMI_AL               # HMI Abstraction Layer
│   ├── VS_CANShadow         # CAN bus shadow service
│   ├── BT_Service           # Bluetooth service
│   ├── BtStack              # BT protocol stack
│   ├── AppLinkService       # Ford AppLink/SDL
│   ├── SmartDeviceLink      # SDL core (20 MB)
│   ├── VCA_APP              # Voice Control (10 MB)
│   ├── VCA_Manager          # Voice manager
│   ├── NET_WifiConnectionMgr # WiFi manager
│   ├── MM_MediaService      # Media playback
│   ├── MM_ProjectionService # Android Auto / CarPlay
│   ├── Sirius_SDARS_Service # SiriusXM (14 MB)
│   ├── Receiver_FM_DAB_Client # FM/DAB tuner
│   └── ...
├── fordhmi/                 # HMI resources
│   ├── qml/                 # QML UI files
│   │   ├── Root.qml         # Main UI root
│   │   ├── hmihome/         # Home screen
│   │   ├── hmimedia/        # Media player
│   │   ├── hmiphone/        # Phone
│   │   ├── hminavigation/   # Navigation
│   │   ├── hmisettings/     # Settings
│   │   ├── hmibluetooth/    # Bluetooth
│   │   ├── hmiclimate/      # Climate controls
│   │   └── ...
│   ├── fonts/               # UI fonts
│   ├── translations/        # i18n strings
│   ├── marketProperties/    # Per-country config (200+ countries)
│   └── lib/libHWRecog.so    # Hardware recognition
├── qt5/                     # Qt 5 runtime
│   ├── lib/fonts/           # Qt fonts
│   ├── plugins/             # Qt platform plugins
│   └── qml/                 # Qt Quick Controls
├── NAV/                     # Navigation
│   ├── apps/                # Nav binaries (NAV_Manager, etc.)
│   ├── NNG/                 # Nav N Go engine
│   └── Job2/               # Telenav SDK
├── ifs/                     # Overlay IFS images
│   ├── second-ifs           # Screen/WFD graphics (2.7 MB)
│   ├── renderer-ifs         # GPU rendering (5.7 MB)
│   ├── quickapps-ifs        # Boot animations (1.1 MB)
│   ├── navicommon-ifs       # Nav common libs (6.4 MB)
│   ├── naviJob2sdk-ifs      # Telenav SDK (12.9 MB)
│   └── navi_nng-ifs         # NNG nav engine (14.2 MB)
├── etc/                     # System configuration
│   ├── system/config/
│   │   ├── ss_launch_config.cfg  # Process launch config
│   │   ├── syncgen3_sys.cfg      # System config
│   │   ├── sys_manager.conf      # System manager config
│   │   ├── touch.calib           # Touchscreen calibration
│   │   └── pasa_display_config/  # Display configuration
│   ├── mm/                  # Multimedia config
│   ├── firmware/            # Firmware configs
│   └── dvfs/config/omap5/  # CPU frequency scaling
├── scripts/
│   ├── startup_gf.sh       # Main startup script (runs after IFS boot)
│   ├── softLinks.sh        # Filesystem symlink setup
│   └── launch/
│       ├── launch_reconn.sh      # Reconnect services
│       └── launch_usblauncher.sh # USB device launcher
├── lib/dll/                 # Shared libraries
│   ├── screen-gles2.so     # OpenGL ES 2 for QNX Screen
│   ├── screen-gles1.so     # OpenGL ES 1
│   ├── fs-exfat.so         # exFAT filesystem
│   ├── deva-ctrl-usb.so    # USB audio
│   └── ...
├── resources/               # Media resources
│   ├── FM/station_logo/     # FM station logos
│   ├── DAB/station_logo/    # DAB station logos
│   └── SIRIUSDB/            # SiriusXM database
└── sql/                     # SQLite databases
    └── language/            # Language databases
```

## Boot Sequence

1. **MLO** (first-stage bootloader): TI OMAP5 specific, initializes DDR, loads QNX-IFS from eMMC
2. **QNX-IFS startup**: `startup-pasa-ford-sync3` configures OMAP5 clocks, GIC, UART, decompresses ImageFS
3. **procnto-smp-instr**: QNX microkernel starts, mounts IFS, runs boot script
4. **IFS boot script**: Starts core services (slogger, pipe, pps, screen, io-pkt, devb-sdmmc)
5. **devb-sdmmc mounts apps.img** at `/fs/mp` as QNX6 filesystem
6. **startup_gf.sh**: Main startup script from apps.img
   - Sets environment (PATH, LD_LIBRARY_PATH, Qt paths)
   - Mounts overlay IFS images (fordhmi.ifs, second-ifs, renderer-ifs, etc.)
   - Starts SS_PowerManager
   - Starts mcd (media content detection)
   - Starts mm-sync (media sync)
   - Creates filesystem layout (/fs/rwdata, /fs/tmpfs, etc.)
7. **SS_LaunchProcesses**: Reads `ss_launch_config.cfg`, launches ~80 services in groups:
   - FrameworkCore: VS_CANShadow, NS_DiagSnapshot, VS_DiagService, VS_Clock
   - HMI: `fordhmi` (Qt5/QML main app), HMI_AL (abstraction layer)
   - SSCore: SS_SystemManager, SS_HeartBeat
   - Audio: AudioDriver, AudioModeResrcServer
   - Multimedia: MM_MediaService, mm-renderer
   - Navigation: NAV_Manager, NAV_LocationService
   - Networking: NET_BT_Service, NET_WifiConnectionMgr
   - VCA: VCA_Manager (voice control)
   - AppLink: AppLinkService, SmartDeviceLink
   - Sirius: Sirius_SDARS_Service (NA only)
   - FM/DAB: Receiver_FM_DAB_Client (non-NA)

## Emulated Hardware

| Component | Real Hardware | QEMU Emulation | Status |
|-----------|--------------|----------------|--------|
| CPU | TI OMAP5432 (2× Cortex-A15 @ 1.5GHz) | Cortex-A15 (vexpress-a15) | ✓ CPU match |
| RAM | 1-2 GB DDR3 at 0x80000000 | 1 GB at 0x80000000 | ✓ Address match |
| Interrupt | GIC-400 | GIC (vexpress) | ✓ Compatible |
| UART | OMAP 8250 at 0x48020000 | PL011 at 0x1C090000 | ✗ Address mismatch |
| eMMC | OMAP MMCHS | PL181 SD | ✗ Controller mismatch |
| Display | OMAP DSS + SGX544 GPU | PL111 LCD | ✗ GPU mismatch |
| Touch | Atmel mXT449T/641T capacitive | USB tablet | ○ Generic input |
| Network | TI WL1837MOD | virtio-net | ○ Different driver |
| USB | OMAP DWC OTG3 | EHCI | ○ Compatible class |
| CAN | OMAP DCAN | Not emulated | ✗ No CAN bus |
| Audio | TI TAS5760M + McBSP | Not emulated | ✗ No audio HW |
| FM Tuner | NXP TEF6686 / Si4769 | Not emulated | ✗ No tuner HW |
| GPS | u-blox / CSR | Not emulated | ✗ No GNSS |
| Bluetooth | TI WL1837 (shared w/ WiFi) | Not emulated | ✗ No BT HW |

## Usage

### Preparation (run once)

```bash
./prepare.sh
```

This extracts apps.img, creates QEMU disk images, and parses the IFS.

### Running the Emulator

```bash
# Default: headless with serial log
./run.sh

# With display (requires X11)
DISPLAY_MODE=gtk ./run.sh

# VNC display (remote access)
DISPLAY_MODE=vnc VNC_PORT=5900 ./run.sh

# GDB debugging mode
BOOT_MODE=gdb ./run.sh
# Then: arm-none-eabi-gdb -ex 'target remote :1234'

# Custom RAM/CPU
RAM_MB=2048 SMP_CPUS=2 ./run.sh
```

### Monitoring

```bash
# Watch serial output
tail -f logs/serial.log

# QEMU monitor
telnet 127.0.0.1 4444

# In QEMU monitor:
#   info registers    - CPU register state
#   info mtree        - Memory map
#   xp /10i $pc       - Disassemble at PC
#   stop / cont       - Pause/resume
```

## Current Boot Status

The emulator successfully:
1. ✓ Loads QNX-IFS at the correct physical address (0x80100000)
2. ✓ Executes the IPL code (address computation + jump)
3. ✓ Enters the QNX startup code at 0x8010097C
4. ✓ Executes ~300 unique code blocks in the startup path

The emulator halts at:
- OMAP5 DPLL lock polling — the startup code writes to OMAP5 Clock Manager
  registers (CM_CLKMODE_DPLL_MPU at 0x4A004160, etc.) and polls for the lock
  bit. These registers don't exist on vexpress-a15, so reads return bus errors
  or zeros, and the lock bit never sets.

## Path Forward

To achieve a fully booting SYNC 3 emulator, one of these approaches is needed:

### 1. Custom QEMU Machine Type (recommended)
Write a QEMU machine type `omap5432-sync3` that emulates:
- OMAP5 Clock Manager (PRCM/CM) — fake DPLL lock responses
- OMAP5 UART (8250 at 0x48020000) — redirect to host serial
- OMAP5 MMCHS — SD/MMC controller for apps.img
- OMAP5 DSS — Display subsystem (framebuffer output)
- OMAP5 GPIO/I2C — basic peripheral stubs
- TI SGX544 GPU — stub returning success for screen init

### 2. Binary Patching
Patch the QNX-IFS startup binary to:
- NOP out DPLL lock polling loops
- Replace OMAP UART init with PL011 init
- Skip OMAP-specific peripheral initialization
- Redirect storage to vexpress SD controller

### 3. QNX BSP Recompilation
If QNX SDP 6.5 development tools are available:
- Build a new startup binary targeting vexpress-a15
- Create a new IFS with vexpress-compatible drivers
- Replace devb-sdmmc-omap5 with devb-mmcsd-vexpress
- Replace devc-ser8250 with devc-serpl011
- Keep the original ImageFS contents (kernel, services)

## Files

| File | Description |
|------|-------------|
| `run.sh` | Main QEMU launch script |
| `prepare.sh` | Image preparation and extraction |
| `parse_ifs.py` | QNX IFS binary parser |
| `images/qnx-ifs.bin` | QNX Image Filesystem (kernel + early OS) |
| `images/mlo.bin` | TI first-stage bootloader |
| `images/sync3_flash.img` | Combined flash (MLO + IFS) |
| `images/sync3_disk.img` | Disk image with apps.img partition |
| `images/sync3_rwdata.img` | Writable persistent storage |
| `work/ifs_analysis.txt` | IFS structure analysis |
| `logs/serial.log` | Serial console output |

## Technical Notes

### QNX IFS Compression
The ImageFS portion (offset 0x1A110) is compressed using QNX's standard
compression (UCL variant). The 3-byte header `7B C5 FF` precedes the
"imagefs" signature. The startup code decompresses it in-place during boot.
Compression ratio: 2.86:1 (3.3 MB stored → 9.1 MB uncompressed).

### OMAP5 Memory Map (key registers that startup accesses)
```
0x4A002000  CM_CLKSTCTRL (Clock state transition control)
0x4A004100  CM_CLKSEL_DPLL_MPU
0x4A004160  CM_CLKMODE_DPLL_MPU (startup polls bit 0 for lock)
0x4A008100  CM_CLKSEL_DPLL_CORE
0x4A008160  CM_CLKMODE_DPLL_CORE
0x48020000  UART3 (console, 8250-compatible)
0x48070000  MMC1 controller (eMMC)
0x480AD000  MMC2 controller (SD card)
0x48210000  GPIO1
0x48055000  I2C1
0x48060000  McBSP1 (audio)
0x48820000  DSS (display subsystem)
```

### Process Communication
SYNC 3 uses QNX PPS (Persistent Publish/Subscribe) as the primary IPC
mechanism between services. PPS objects live under `/pps/` and provide
a filesystem-based pub/sub model. The ss_launch_config.cfg orchestrates
startup order with group dependencies.

### HMI Architecture
The SYNC 3 GUI (`fordhmi`) is a Qt 5 / QML application running on the
QNX Screen compositor. It uses:
- `QT_QPA_PLATFORM=qnx` (native QNX Screen integration)
- OpenGL ES 2.0 via PowerVR SGX544 GPU
- `screen-gles2.so` for QNX Screen ↔ GPU binding
- QML files in `/fs/mp/fordhmi/qml/` for all UI screens
- `HMI_AL` (HMI Abstraction Layer) for vehicle data binding
