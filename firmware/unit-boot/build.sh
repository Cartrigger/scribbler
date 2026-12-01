#!/bin/sh
# builds the loader's variants (VARIANT.bin) from boot.c with clang, lld and llvm-objcopy (no ARM gcc needed).
# usage: build.sh [VARIANT ...]   (all without)
set -e
cd "$(dirname "$0")"
# variant   program  end of the program's room  class kind link     CAN id  board's name    "no program"    mark
VARIANTS='
nano        0x08004000 0x0803d800              0xfa  0x08 usart1   0       cfs4_300_G31    cfs4_000_000    0
nano-can    0x08004000 0x0803d800              0xfa  0x08 can0     0x435   cfs4_015_G31    cfs4_000_000    0
cfs         0x08003000 0x0807f800              0xfe  0x01 usart1   0       cfs0_050_G30    cfs0_000_000    0
lite        0x08003000 0x08040000              0xfa  0x05 can0     0x431   cfs2_030_G31    cfs2_000_000    0
mini        0x08003000 0x08040000              0xf9  0x06 can0     0x431   cfs3_013_G31    cfs3_000_000    1
rfd1        0x08003000 0x0800f000              0xfb  0x04 can0     0x431   rfd1_020_G30    rfd1_000_000    0
'
want="$*"
echo "$VARIANTS" | while read v app end class kind link canid name none mark; do
    [ -n "$v" ] || continue
    case " $want " in "  "|*" $v "*) ;; *) continue ;; esac
    can=0; [ "$link" = can0 ] && can=1
    clang --target=thumbv7em-none-eabi -mcpu=cortex-m4 -mfloat-abi=soft -Os -Wall -Wextra -ffreestanding -fno-builtin \
          -nostdlib -ffunction-sections -fdata-sections \
          -DAPP=${app}u -DAPP_END=${end}u -DCLASS=$class -DKIND=$kind -DLINK_CAN=$can -DCAN_TX=$canid \
          -DNAME="\"$name\"" -DNONE="\"$none\"" -DMARK=$mark -c boot.c -o boot-$v.o
    ld.lld -T boot.ld --gc-sections boot-$v.o -o boot-$v.elf
    llvm-objcopy -O binary boot-$v.elf $v.bin
    rm -f boot-$v.o boot-$v.elf
    ls -l $v.bin
done
