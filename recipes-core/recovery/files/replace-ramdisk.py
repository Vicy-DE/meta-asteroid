#!/usr/bin/env python3
"""Put another ramdisk into an Android boot image (header version 0 to 2).

usage: replace-ramdisk.py IN.img RAMDISK.cpio.gz OUT.img [MAX_SIZE]

Everything else stays as it is: kernel, load addresses, command line and the
second stage, recovery DTBO and DTB behind the ramdisk.
"""
import hashlib
import struct
import sys


def main():
    src, ramdisk, dst = sys.argv[1:4]
    limit = int(sys.argv[4]) if len(sys.argv) > 4 else 0
    img = open(src, "rb").read()
    new = open(ramdisk, "rb").read()
    if img[:8] != b"ANDROID!":
        sys.exit(src + ": no Android boot image")
    kernel, _, old, _, second, _, _, page, version = struct.unpack("<9I", img[8:44])
    if version > 2:
        sys.exit("header version %d is not supported" % version)

    def pages(size):
        return (size + page - 1) // page * page

    start = page + pages(kernel)
    header = bytearray(img[:page])
    header[16:20] = struct.pack("<I", len(new))
    # The bootloaders do not check the id, but keep it different.
    header[576:608] = hashlib.sha256(img[page:page + kernel] + new).digest()
    if version > 0:
        # Offset of the recovery DTBO moves with the ramdisk.
        dtbo_size, dtbo_offset = struct.unpack("<IQ", header[1632:1644])
        if dtbo_size:
            header[1636:1644] = struct.pack("<Q", dtbo_offset + pages(len(new)) - pages(old))
    out = header + img[page:start] + new.ljust(pages(len(new)), b"\0") + img[start + pages(old):]
    if limit and len(out) > limit:
        sys.exit("%d bytes do not fit into %d" % (len(out), limit))
    open(dst, "wb").write(out)
    print("%s: %d bytes" % (dst, len(out)))


main()
