#!/bin/sh
# builds nano-boot.bin from boot.c with clang, lld and llvm-objcopy (no ARM gcc needed)
set -e
cd "$(dirname "$0")"
clang --target=thumbv7em-none-eabi -mcpu=cortex-m4 -mfloat-abi=soft -Os -Wall -Wextra -ffreestanding -fno-builtin \
      -nostdlib -ffunction-sections -fdata-sections -c boot.c -o boot.o
ld.lld -T boot.ld --gc-sections boot.o -o boot.elf
llvm-objcopy -O binary boot.elf nano-boot.bin
ls -l nano-boot.bin
