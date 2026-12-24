# Continuing this work

Goal set by the owner: the **unmodified** firmware boots from its eMMC image and
works with virtual peripherals, at good speed. No adapters, no real radio, no
changes to the firmware. `--shell` is for diagnosis only.

Start with [README.md](README.md): "What works" and "What is missing" (state
and suggested order). Findings are in [docs/](docs/).

## Set up

Built and tested on Ubuntu 22.04 (WSL 2, Python 3.10, as a normal user) and Ubuntu
24.04 (Python 3.12, as root), x86-64, without Docker. Other systems are untested.
A C compiler, `pkg-config`, `libglib2.0-dev`, `rsync`, `curl` and `patch` must be
installed; the rest is fetched into `~/.cache/vp4r-vm` (`VP4R_VM_HOME`). KVM is not
used. A container or policy that forbids user namespaces stops `bwrap`.

```sh
git clone -b qemu-vm https://github.com/Monstrofil/car-radio-emulators.git
cd car-radio-emulators/emu/vp4r
export VP4R_DUMPS=<folder>     # holds USA-ASO-8.4-QR-40.1.0/raw/emmc_sd1.img
./vp4r-vm build                # downloads and compiles QEMU
./vp4r-vm test --net           # the stages should all say ok
```

- The eMMC image (30.9 GB) comes from a radio. It is **not in this repository and
  must not be**: the repository is public, and the image holds the vendor's
  firmware and the owner's private data.
- Allow a few GB of disk in `~/.cache/vp4r-vm` for QEMU, the VM's own disk and
  snapshots. The local copy of the blocks that were read grows with use, at most
  to the size of the image. The image itself is only read.
- `<dump>/die-id` (optional) has the chip identity of the unit, `DIE_ID=<5 hex
  words>` and `MAC=<16 hex digits>`. Without it those registers read as zero; the
  VM booted that way for most of its development.
- `machine/gen-bootrom.sh` was only used with QNX's binutils. Its present form
  for `arm-none-eabi-` is untested, and needed only when `bootrom.S` changes.

## Working on it

- `VP4R_VM_NAME=<name>` gives each parallel task its own build, disk and logs.
- Boot time depends on the load of the host. Compare builds back to back.
- New devices need a `VMStateDescription`, or `run --resume` breaks.
- `run --net` gives SSH into the guest, but only with a key that this image
  accepts. The key is private and not included.
- Write down what was measured and what is a guess. Do not paint or answer
  guesses: log what is not understood.
- Never commit firmware, logs with firmware content, screenshots, keys, serial
  numbers or die ids.
- The real key of the secure world is out of scope; the VM uses its own.
