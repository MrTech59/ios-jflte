#!/bin/bash
# Build the Galaxy S4 (GT-I9505 / APQ8064) bare-metal boot.img kernel loader.
set -euo pipefail
cd "$(dirname "$0")"
CC=${CC:-arm-none-eabi-gcc}
OBJCOPY=${OBJCOPY:-arm-none-eabi-objcopy}
SIZE=${SIZE:-arm-none-eabi-size}
CFLAGS="-O2 -marm -march=armv7-a -mfloat-abi=soft -ffreestanding -nostdlib -fno-pic -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns -Wall -Wextra -Werror"
mkdir -p out
$CC $CFLAGS -c start.S -o out/start.o
$CC $CFLAGS -c loader.c -o out/loader.o
$CC $CFLAGS -Wl,-T,loader.ld -Wl,--build-id=none -Wl,--no-warn-rwx-segments -Wl,-N \
	-Wl,-e,_start out/start.o out/loader.o -o out/loader.elf
$OBJCOPY -O binary out/loader.elf out/loader.bin
$SIZE out/loader.elf
echo "out/loader.bin: $(stat -c %s out/loader.bin) bytes"
