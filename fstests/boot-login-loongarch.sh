#!/bin/bash
set -euo pipefail

work=$1 kernel=$2
src=$(cd -- "$(dirname -- "$0")" && pwd)
tool=${HURD_LOGIN_LOONGARCH_TOOLS:-loongarch64-linux-gnu-}
cp "$kernel" "$work/mach.elf"
cd "$work"
cat > payload.S <<'EOF'
  .section .rodata,"a",@progbits
  .balign 8
  .global kernel_start, kernel_end, initrd_start, initrd_end, dtb_start, dtb_end
kernel_start:
  .incbin "mach.elf"
kernel_end:
  .balign 8
initrd_start:
  .incbin "boot.cpio"
initrd_end:
  .balign 8
dtb_start:
  .incbin "virt.dtb"
dtb_end:

  .section .reloc,"a",@progbits
  .long 0, 12, 0
EOF
cat > efi.ld <<'EOF'
ENTRY(efi_main)
SECTIONS
{
  . = 0x1000;
  .text : { *(.text .text.*) }
  .rodata ALIGN(4096) : { *(.rodata .rodata.*) }
  .data ALIGN(4096) : { *(.data .data.*) *(.got .got.*) }
  .bss ALIGN(4096) : { *(.bss .bss.*) *(.sbss .sbss.*) }
  .reloc ALIGN(4096) : { *(.reloc) }
  /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
EOF
"${tool}gcc" -Wall -Wextra -Werror -ffreestanding -fno-stack-protector -fshort-wchar \
  -mno-lsx -mno-lasx \
  -fpie -fvisibility=hidden -fno-tree-loop-distribute-patterns -O2 \
  -c "$src/boot-login-loongarch.c" -o efi.o
"${tool}gcc" -c payload.S -o payload.o
"${tool}ld" -T efi.ld -o efi.elf efi.o payload.o
"${tool}objcopy" -O pei-loongarch64 --image-base 0 --subsystem efi-app \
  -j .text -j .rodata -j .data -j .bss -j .reloc efi.elf BOOTLOONGARCH64.EFI
