#!/usr/bin/env python3
"""The compatibility table: which instruction words the kernel changes as it pages iOS programs in.

It covers every arm64e.x1 program and library on the three volumes of the IPSW. text-fixups.xz holds the places and the pairs of
words, no Apple file; the kernel (patches/xnu/zeta-text-table.patch, which describes the format) changes a page only when every word
the table names in it is the expected one. /sbin/launchd, /usr/lib/dyld and libobjc-trampolines.dylib are not in it, because the
phone holds converted copies of those.
"""
import hashlib, lzma, sys


def build(packed, output, expected):
    data = lzma.decompress(packed.read_bytes())
    if hashlib.sha256(data).hexdigest() != expected: sys.exit('the compatibility table is not the expected one')
    output.write_bytes(data)
