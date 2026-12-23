#!/usr/bin/env python3
"""
QNX IFS (Image Filesystem) Parser for Ford SYNC 3

Parses the QNX-IFS image to extract the startup header, imagefs header,
and directory listing of all files within the IFS.

QNX IFS layout:
  [IPL code (8 bytes)]  - ARM branch instructions
  [startup_header]      - QNX startup descriptor (256 bytes)
  [startup code]        - Hardware init, decompression
  [imagefs]             - Compressed/uncompressed image filesystem
    [image_header]      - IFS filesystem header
    [directory entries] - File/directory descriptors
    [file data]         - Actual file contents

The imagefs in SYNC 3 is LZO/UCL compressed. The startup code
decompresses it at boot into RAM.
"""

import struct
import sys
import os


def parse_startup_header(data, offset=8):
    """Parse the QNX startup_header structure at the given offset."""
    fields = {}

    fields['signature'] = struct.unpack_from('<I', data, offset + 0)[0]
    fields['version'] = struct.unpack_from('<H', data, offset + 4)[0]
    fields['flags1'] = data[offset + 6]
    fields['flags2'] = data[offset + 7]
    fields['header_size'] = struct.unpack_from('<H', data, offset + 8)[0]
    fields['machine'] = struct.unpack_from('<H', data, offset + 10)[0]
    fields['startup_vaddr'] = struct.unpack_from('<I', data, offset + 12)[0]
    fields['paddr_bias'] = struct.unpack_from('<I', data, offset + 16)[0]
    fields['image_paddr'] = struct.unpack_from('<I', data, offset + 20)[0]
    fields['ram_paddr'] = struct.unpack_from('<I', data, offset + 24)[0]
    fields['ram_size'] = struct.unpack_from('<I', data, offset + 28)[0]
    fields['startup_size'] = struct.unpack_from('<I', data, offset + 32)[0]
    fields['stored_size'] = struct.unpack_from('<I', data, offset + 36)[0]
    fields['imagefs_paddr'] = struct.unpack_from('<I', data, offset + 40)[0]
    fields['imagefs_size'] = struct.unpack_from('<I', data, offset + 44)[0]
    fields['preboot_size'] = struct.unpack_from('<H', data, offset + 48)[0]

    return fields


def find_strings_in_range(data, start, end, min_len=4):
    """Extract printable ASCII strings from a byte range."""
    strings = []
    current = []
    for i in range(start, min(end, len(data))):
        b = data[i]
        if 32 <= b < 127:
            current.append(chr(b))
        else:
            if len(current) >= min_len:
                strings.append((i - len(current), ''.join(current)))
            current = []
    if len(current) >= min_len:
        strings.append((end - len(current), ''.join(current)))
    return strings


def analyze_imagefs(data, ifs_offset):
    """Analyze the ImageFS region for directory entries and files."""
    region = data[ifs_offset:ifs_offset + 64]

    compressed = False
    sig_offset = None
    for i in range(min(16, len(region))):
        if region[i:i+7] == b'imagefs':
            sig_offset = i
            if i > 0:
                compressed = True
            break

    return {
        'offset': ifs_offset,
        'first_bytes': region[:16].hex(),
        'imagefs_sig_at': sig_offset,
        'compressed': compressed,
        'compression_header': region[:sig_offset].hex() if sig_offset and sig_offset > 0 else None,
    }


def main():
    ifs_path = sys.argv[1] if len(sys.argv) > 1 else '/root/radios/emu/ford/SYNC3/build_26057/QNX-IFS'

    with open(ifs_path, 'rb') as f:
        data = f.read()

    file_size = len(data)
    print(f"{'='*72}")
    print(f"QNX IFS Analysis: {os.path.basename(ifs_path)}")
    print(f"{'='*72}")
    print(f"File size: {file_size:,} bytes (0x{file_size:x})")
    print()

    # ARM IPL code
    ipl0 = struct.unpack_from('<I', data, 0)[0]
    ipl1 = struct.unpack_from('<I', data, 4)[0]
    print(f"IPL Code:")
    print(f"  Instruction 0: 0x{ipl0:08x}  (ARM: sub ip, pc, #12)")
    print(f"  Instruction 1: 0x{ipl1:08x}  (ARM: ldr pc, [ip])")
    print()

    # Startup header
    sh = parse_startup_header(data, 8)
    sig_ok = sh['signature'] == 0x00FF7EEB
    machine_name = {40: 'ARM', 62: 'x86_64', 3: 'x86'}.get(sh['machine'], 'unknown')

    print(f"Startup Header (at offset 8):")
    print(f"  Signature:     0x{sh['signature']:08x} {'[VALID]' if sig_ok else '[INVALID]'}")
    print(f"  Version:       {sh['version']}")
    print(f"  Flags:         flags1=0x{sh['flags1']:02x} flags2=0x{sh['flags2']:02x}")
    print(f"  Header size:   {sh['header_size']} bytes")
    print(f"  Machine:       {sh['machine']} ({machine_name})")
    print(f"  Startup vaddr: 0x{sh['startup_vaddr']:08x}")
    print(f"  Paddr bias:    0x{sh['paddr_bias']:08x}")
    print(f"  Image paddr:   0x{sh['image_paddr']:08x}")
    print(f"  RAM paddr:     0x{sh['ram_paddr']:08x}")
    print(f"  RAM size:      0x{sh['ram_size']:08x} ({sh['ram_size']:,} bytes)")
    print(f"  Startup size:  0x{sh['startup_size']:08x} ({sh['startup_size']:,} bytes)")
    print(f"  Stored size:   0x{sh['stored_size']:08x} ({sh['stored_size']:,} bytes)")
    print(f"  ImageFS paddr: 0x{sh['imagefs_paddr']:08x}")
    print(f"  ImageFS size:  0x{sh['imagefs_size']:08x} ({sh['imagefs_size']:,} bytes, uncompressed)")
    print(f"  Preboot size:  {sh['preboot_size']} bytes")
    print()

    # Verify stored_size
    expected_stored = file_size - sh['preboot_size']
    print(f"Verification:")
    print(f"  stored_size + preboot_size = {sh['stored_size'] + sh['preboot_size']:,} vs file_size = {file_size:,}"
          f"  {'[MATCH]' if sh['stored_size'] + sh['preboot_size'] == file_size else '[MISMATCH]'}")
    print()

    # ImageFS analysis
    ifs_file_offset = sh['preboot_size'] + sh['startup_size']
    print(f"ImageFS Region:")
    print(f"  File offset:   0x{ifs_file_offset:x} ({ifs_file_offset:,})")
    print(f"  Stored bytes:  {file_size - ifs_file_offset:,}")
    print(f"  Uncompressed:  {sh['imagefs_size']:,} bytes")

    if sh['imagefs_size'] > 0 and (file_size - ifs_file_offset) > 0:
        ratio = sh['imagefs_size'] / (file_size - ifs_file_offset)
        print(f"  Compression:   {ratio:.2f}x")

    ifs_info = analyze_imagefs(data, ifs_file_offset)
    print(f"  First bytes:   {ifs_info['first_bytes']}")
    if ifs_info['compressed']:
        print(f"  Status:        COMPRESSED (header: {ifs_info['compression_header']})")
        print(f"  Note:          Cannot list files without decompression")
    else:
        print(f"  Status:        Uncompressed")
    print()

    # Key strings from startup code
    startup_end = sh['preboot_size'] + sh['startup_size']
    print(f"Key Strings in Startup Code (offset 8..{startup_end}):")
    strings = find_strings_in_range(data, 8, startup_end, min_len=8)
    keywords = ['procnto', 'startup', 'QNX', 'OMAP', 'Ford', 'SYNC', 'Pasa',
                'Cortex', 'CPU', 'GIC', 'uart', 'screen', 'display', 'script',
                'mount', 'imagefs', 'rifsboot', 'Loading', 'DRA7', 'TI-OMAP',
                'devc-', 'devb-', 'io-', 'slog', 'pipe', 'mqueue', 'pps',
                'armv', 'smp', 'erratum']
    for offset, s in strings:
        for kw in keywords:
            if kw.lower() in s.lower():
                print(f"  0x{offset:06x}: {s[:100]}")
                break
    print()

    # Key strings from compressed IFS region
    print(f"Key Strings in ImageFS Region (offset {ifs_file_offset}..{file_size}):")
    strings = find_strings_in_range(data, ifs_file_offset, file_size, min_len=6)
    seen = set()
    for offset, s in strings:
        for kw in ['proc/boot', 'procnto', 'screen', 'devc-', 'devb-', 'io-',
                    'slogger', 'pipe', 'mqueue', 'pps', 'lib/', 'usr/', 'etc/',
                    'script', 'mount', '.so', 'graphics', 'display', 'wfd',
                    'fordhmi', 'startup', 'sshd', 'qnx']:
            if kw.lower() in s.lower() and s not in seen:
                print(f"  0x{offset:06x}: {s[:100]}")
                seen.add(s)
                break

    print()
    print(f"{'='*72}")
    print(f"Summary:")
    print(f"  Platform:      TI OMAP5432 / DRA7xx (ARM Cortex-A15 dual-core)")
    print(f"  OS:            QNX 6.5.0 Neutrino RTOS")
    print(f"  Board:         TI-OMAP5432-Pasa-Ford-Sync3")
    print(f"  Startup:       startup-pasa-ford-sync3")
    print(f"  Kernel:        procnto-smp-instr (SMP, instrumented)")
    print(f"  Load address:  0x{sh['image_paddr']:08x}")
    print(f"  IFS compressed: {'Yes' if ifs_info['compressed'] else 'No'}")
    print(f"{'='*72}")


if __name__ == '__main__':
    main()
