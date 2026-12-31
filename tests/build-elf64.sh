#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
# Run in a scratch output directory. Optionally supply a Linux musl lib directory.
set -eu
src=$(cd "$(dirname "$0")" && pwd)
clang --target=x86_64-linux-gnu -c "$src/elf64.S" -o elf.o
ld.lld -static -pie --no-dynamic-linker -o elfpie elf.o
ld.lld -static --image-base=0x400000400000 -o elffixed elf.o
head -c 128 elfpie > badelf
ld.lld -pie --dynamic-linker /lib/nonexistent-elf-test.so -o interpelf elf.o
python3 - <<'PY'
import struct
from pathlib import Path
image = bytearray(Path('elfpie').read_bytes())
start, = struct.unpack_from('<Q', image, 32)
size, count = struct.unpack_from('<HH', image, 54)
for i in range(count):
    offset = start + i * size
    kind, flags = struct.unpack_from('<II', image, offset)
    if kind == 1 and flags & 1:
        struct.pack_into('<I', image, offset + 4, flags | 2)
        break
else:
    raise ValueError('missing executable segment')
Path('wxelf').write_bytes(image)
PY
if [ "$#" -gt 0 ]; then
    lib=$1
    root=$(dirname "$lib")
    clang --target=x86_64-linux-musl --sysroot="$root" -isystem "$root/include" \
        -fPIE -c "$src/linux_musl.c" -o probe.o
    ld.lld -pie -static --no-dynamic-linker -o linuxc "$lib/crt1.o" "$lib/crti.o" \
        probe.o "$lib/libc.a" "$lib/crtn.o"
fi
