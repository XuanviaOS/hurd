#!/bin/bash
set -euo pipefail

if [[ $# -ne 2 ]]; then
  echo "Usage: $0 ARCH IMAGE.img" >&2
  exit 2
fi
arch=$1
image=$(realpath -e -- "$2")
drive="if=none,format=raw,id=root,file=${image//,/,,},snapshot=${HURD_LOGIN_SNAPSHOT:-on}"
memory=1024
case $arch in
  aarch64)
    machine=(-M virt -cpu cortex-a57 -accel tcg,thread=single -icount shift=0,sleep=off
             -bios "${HURD_LOGIN_UBOOT:?Set the AArch64 virt U-Boot path}")
    disk=(-global virtio-mmio.force-legacy=false -drive "$drive" -device virtio-blk-device,drive=root)
    console=(-nographic) ;;
  riscv64)
    machine=(-M virt -bios default -kernel "${HURD_LOGIN_UBOOT:?Set the RISC-V S-mode virt U-Boot path}")
    disk=(-global virtio-mmio.force-legacy=false -drive "$drive" -device virtio-blk-device,drive=root)
    console=(-nographic) ;;
  loongarch64)
    machine=(-M virt -bios "${HURD_LOGIN_EFI:-/usr/share/qemu-efi-loongarch64/QEMU_EFI.fd}")
    disk=(-drive "$drive" -device virtio-blk-pci,drive=root)
    console=(-nographic) ;;
  mips64el)
    machine=(-M loongson3-virt -cpu Loongson-3A4000 -accel tcg,thread=single
             -icount shift=0,sleep=off
             -bios "${HURD_LOGIN_EFI:?Set the Loongson3 virt UEFI path}")
    disk=(-drive "$drive" -device virtio-blk-pci,disable-legacy=off,drive=root)
    console=(-nographic) ;;
  x86_64|i686)
    memory=2047
    machine=(-M pc -accel kvm -cpu host)
    if [[ -n ${HURD_LOGIN_X86_EFI_ESP:-} ]]; then
      arch=x86_64
      esp=$(realpath -e -- "$HURD_LOGIN_X86_EFI_ESP")
      code=$(realpath -e -- "${HURD_LOGIN_X86_EFI_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}")
      vars=$(realpath -e -- "${HURD_LOGIN_X86_EFI_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}")
      vars_copy=$(mktemp)
      trap 'rm -f -- "$vars_copy"' EXIT
      cat -- "$vars" > "$vars_copy"
      exec {vars_fd}<>"$vars_copy"
      rm -- "$vars_copy"
      trap - EXIT
      machine+=(-drive "if=pflash,format=raw,readonly=on,file=${code//,/,,}"
                -drive "if=pflash,format=raw,file=/proc/self/fd/$vars_fd")
      disk=(-drive "${drive/if=none/if=ide,index=0}"
            -drive "if=ide,index=1,format=raw,snapshot=on,file=${esp//,/,,}")
    else
      if [[ $arch == i686 ]]; then arch=i386; fi
      machine+=(-nodefaults)
      disk=(-drive "${drive/if=none/if=ide}")
    fi
    console=(-display none -serial stdio) ;;
  *) echo "Unknown architecture: $arch" >&2; exit 2 ;;
esac
exec "qemu-system-$arch" "${machine[@]}" "${console[@]}" "${disk[@]}" \
  -m "$memory" -smp 1 -monitor none -nic none -no-reboot
