#!/usr/bin/env python3
"""
make_disk.py — build a FAT16 disk image for Quilon.

Usage:
    python3 tools/make_disk.py DISK_IMG [ELF_FILE ...]

Each ELF_FILE is added to the disk using its uppercased basename as the
FAT16 8.3 filename (e.g. shell/shell.elf → SHELL.ELF).  Missing files are
skipped with a warning.

Four fixed text files (README.TXT, GREET.TXT, NUMBERS.TXT, SCROLL.TXT) are
always written first.

This script is called by:
    user/Makefile  — disk target (first-class workflow)
    create_disk.sh — thin wrapper around `make -C user disk`
"""

import struct, sys, os

if len(sys.argv) < 2:
    print(f"usage: {sys.argv[0]} DISK_IMG [ELF_FILE ...]", file=sys.stderr)
    sys.exit(1)

OUT       = sys.argv[1]
ELF_PATHS = sys.argv[2:]

# ── Disk geometry ─────────────────────────────────────────────────────────────
SS    = 512   # bytes per sector
TOTAL = 8192  # total sectors → 4 MB image (Lua alone is ~280 KB)

# ── BPB parameters ────────────────────────────────────────────────────────────
BPS  = 512   # bytes per sector
SPC  = 1     # sectors per cluster
RSC  = 1     # reserved sector count (sector 0 = boot)
NF   = 2     # number of FAT copies
REC  = 128   # root entry count (128 × 32 B = 8 sectors)
SPF  = 32    # sectors per FAT (8192 FAT16 entries — enough for 4 MB)

# ── Derived layout ────────────────────────────────────────────────────────────
FAT_LBA   = RSC
ROOT_LBA  = FAT_LBA + NF * SPF
ROOT_SECS = (REC * 32 + SS - 1) // SS
DATA_LBA  = ROOT_LBA + ROOT_SECS   # cluster 2 starts here

disk = bytearray(TOTAL * SS)

# ── Sector 0: boot sector / BPB ───────────────────────────────────────────────
b = disk
b[0:3]   = b'\xEB\x58\x90'   # JMP short + NOP
b[3:11]  = b'QUILON  '        # OEM name
struct.pack_into('<H', b, 0x0B, BPS)
b[0x0D]  = SPC
struct.pack_into('<H', b, 0x0E, RSC)
b[0x10]  = NF
struct.pack_into('<H', b, 0x11, REC)
struct.pack_into('<H', b, 0x13, TOTAL)
b[0x15]  = 0xF8                # media descriptor: fixed disk
struct.pack_into('<H', b, 0x16, SPF)
struct.pack_into('<H', b, 0x18, 63)
struct.pack_into('<H', b, 0x1A, 255)
struct.pack_into('<I', b, 0x1C, 0)
struct.pack_into('<I', b, 0x20, 0)
b[0x1FE] = 0x55
b[0x1FF] = 0xAA

# ── FAT (two copies) ──────────────────────────────────────────────────────────
fat = bytearray(SPF * SS)
struct.pack_into('<H', fat, 0, 0xFFF8)   # entry 0: media descriptor
struct.pack_into('<H', fat, 2, 0xFFFF)   # entry 1: reserved

# ── Helper: convert basename to padded 8.3 fields ────────────────────────────
def name_to_83(filename):
    """'shell.elf' → ('SHELL   ', 'ELF')"""
    upper = filename.upper()
    if '.' in upper:
        base, ext = upper.rsplit('.', 1)
    else:
        base, ext = upper, ''
    return base[:8].ljust(8), ext[:3].ljust(3)

# A long file for the text viewer: scrolling with the wheel, arrows,
# Page Up/Down and Home/End (ROADMAP3 18.2).
SCROLL_TXT = b"".join(
    b"Line %03d -- scroll with the mouse wheel, arrows, PgUp/PgDn, Home/End\r\n" % i
    for i in range(1, 101))

# ── Fixed text files ──────────────────────────────────────────────────────────
files = [
    ("README  ", "TXT",
     b"Hello from Quilon OS!\r\n"
     b"This file lives on a FAT16 disk read via the ATA PIO driver.\r\n"
     b"Type 'ls' to list files, 'cat <file>' to read them.\r\n"
     b"Type 'exec SHELL.ELF' to start the ring-3 shell.\r\n"),

    ("GREET   ", "TXT",
     b"Greetings, kernel hacker!\r\n"
     b"You are running Quilon on a bare-metal i386 kernel.\r\n"),

    ("NUMBERS ", "TXT",
     b"one two three four five six seven eight nine ten\r\n"),

    ("SCROLL  ", "TXT", SCROLL_TXT),
]

# ── ELF binaries and data files ───────────────────────────────────────────────
# Each argument is either a plain path (stored in the root under its uppercased
# basename) or DEST=SRC, where DEST may contain directories: "tcc/include/stdio.h=
# libc/include/stdio.h" creates /TCC/INCLUDE/STDIO.H.  Directory and file names
# are 8.3 (uppercased); longer names are an error.
class Dir(dict):
    pass

root = Dir()
for name8, ext3, data in files:
    root[(name8.strip(), ext3.strip())] = data

def short(name):
    n8, e3 = name_to_83(name)
    base, ext = n8.rstrip(), e3.rstrip()
    stem = name.upper().rsplit('.', 1)[0] if '.' in name else name.upper()
    ext_full = name.upper().rsplit('.', 1)[1] if '.' in name else ''
    if len(stem) > 8 or len(ext_full) > 3:
        print(f"  error: '{name}' is not a valid 8.3 name", file=sys.stderr)
        sys.exit(1)
    return (base, ext)

def add_file(dest, data):
    parts = [p for p in dest.split('/') if p]
    d = root
    for p in parts[:-1]:
        k = short(p)
        d = d.setdefault(k, Dir())
    d[short(parts[-1])] = data

for arg in ELF_PATHS:
    dest, _, src = arg.partition('=') if '=' in arg else (os.path.basename(arg), '', arg)
    if not os.path.isfile(src):
        print(f"  warning: {src} not found, skipping", file=sys.stderr)
        continue
    with open(src, 'rb') as f:
        add_file(dest, f.read())

# ── Allocate clusters, building the FAT chain ─────────────────────────────────
next_cl = 2
nfiles = 0
listing = []

def alloc_chain(content):
    """Write content into fresh clusters; returns first cluster (0 if empty)."""
    global next_cl
    if not content:
        return 0
    start = next_cl
    n_clusters = (len(content) + SS * SPC - 1) // (SS * SPC)
    for i in range(n_clusters):
        lba = DATA_LBA + (next_cl - 2) * SPC
        chunk = content[i * SS * SPC : (i + 1) * SS * SPC]
        disk[lba * SS : lba * SS + len(chunk)] = chunk
        nxt = next_cl + 1 if i < n_clusters - 1 else 0xFFFF
        struct.pack_into('<H', fat, next_cl * 2, nxt)
        next_cl += 1
    return start

def dirent(name, ext, attr, cl, size):
    e = bytearray(32)
    e[0:8] = name.ljust(8).encode('ascii')
    e[8:11] = ext.ljust(3).encode('ascii')
    e[11] = attr
    struct.pack_into('<H', e, 26, cl)
    struct.pack_into('<I', e, 28, size)
    return bytes(e)

def build(d, parent_cl, path):
    """Return the 32-byte entries of directory d (children written first)."""
    global nfiles
    out = []
    for (name, ext), val in d.items():
        if isinstance(val, Dir):
            # A directory needs its own cluster number before its entries
            # (for '..' in children), so reserve a cluster, then fill it.
            my_cl = next_cl_reserve()
            body = build(val, my_cl, path + name + '/')
            entries = [dirent('.', '', 0x10, my_cl, 0), dirent('..', '', 0x10, parent_cl, 0)] + body
            data = b''.join(entries)
            fill_reserved(my_cl, data)
            out.append(dirent(name, ext, 0x10, my_cl, 0))
        else:
            cl = alloc_chain(val)
            out.append(dirent(name, ext, 0x20, cl, len(val)))
            nfiles += 1
            listing.append((path + name + ('.' + ext if ext else ''), len(val), cl))
    return out

reserved = {}
def next_cl_reserve():
    global next_cl
    cl = next_cl
    next_cl += 1
    reserved[cl] = True
    return cl

def fill_reserved(cl, data):
    """Write a directory's entries into its reserved cluster (+ extra clusters)."""
    global next_cl
    chunks = [data[i:i + SS * SPC] for i in range(0, max(len(data), 1), SS * SPC)]
    cls = [cl]
    for _ in chunks[1:]:
        cls.append(next_cl); next_cl += 1
    for i, c in enumerate(cls):
        lba = DATA_LBA + (c - 2) * SPC
        disk[lba * SS : lba * SS + len(chunks[i])] = chunks[i]
        struct.pack_into('<H', fat, c * 2, cls[i + 1] if i + 1 < len(cls) else 0xFFFF)

root_entries = build(root, 0, '/')
if len(root_entries) > REC:
    print(f"  error: {len(root_entries)} root entries exceed {REC}", file=sys.stderr)
    sys.exit(1)
if next_cl - 2 > (TOTAL - DATA_LBA) // SPC or next_cl > SPF * SS // 2:
    print("  error: disk image is full", file=sys.stderr)
    sys.exit(1)

# Write both FAT copies
for fi in range(NF):
    off = (FAT_LBA + fi * SPF) * SS
    disk[off : off + SPF * SS] = fat

# ── Root directory ────────────────────────────────────────────────────────────
for idx, e in enumerate(root_entries):
    disk[ROOT_LBA * SS + idx * 32 : ROOT_LBA * SS + idx * 32 + 32] = e

with open(OUT, 'wb') as f:
    f.write(disk)

print(f"disk: {OUT}  ({TOTAL * SS // 1024} KB FAT16, {nfiles} files)")
for path, size, cl in listing:
    n_cl = max(1, (size + SS * SPC - 1) // (SS * SPC))
    print(f"  {path:<24} {size:>7} bytes  clusters {cl}-{cl + n_cl - 1}")
