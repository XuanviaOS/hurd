#!/bin/bash
set -euo pipefail

arch=$1 kernel=$2 rootfs=$3 work=$4 disk=$5
src=$(cd -- "$(dirname -- "$0")" && pwd)
boot=$work/boot.fat
boot_start=$(( 2048 + $(stat -c %s "$rootfs") / 512 ))
boot_sectors=$((48 * 2048))
esp=C12A7328-F81F-11D2-BA4B-00A0C93EC93B
boot_partition="type=$esp"
if [[ $arch == aarch64 || $arch == riscv64 ]]; then
  boot_partition='type=L,attrs="LegacyBIOSBootable"'
fi

truncate -s "$(((boot_start + boot_sectors + 2048) * 512))" "$disk"
{
  printf 'label: gpt\n'
  printf 'start=2048,size=%d,type=L\n' "$((boot_start - 2048))"
  printf 'start=%d,size=%d,%s\n' "$boot_start" "$boot_sectors" "$boot_partition"
} | sfdisk "$disk"
dd if="$rootfs" of="$disk" bs=1M seek=1 conv=notrunc,sparse status=none
truncate -s "$((boot_sectors * 512))" "$boot"
mkfs.fat -F 32 "$boot"
mcopy -i "$boot" "$kernel" ::/gnumach
mcopy -i "$boot" "$work/boot.cpio" ::/boot.cpio

case $arch in
  aarch64|riscv64)
    if [[ $arch == aarch64 ]]; then
      machine=(-cpu cortex-a57 -bios "${HURD_LOGIN_UBOOT:?Set the AArch64 virt U-Boot path}")
      kernel_addr=0x40400000
      initrd_addr=0x44000000
      fdt_addr=0x48000000
      image_arch=arm64
    else
      machine=()
      kernel_addr=0x82200000
      initrd_addr=0x86000000
      fdt_addr=0x88000000
      image_arch=riscv
    fi
    "qemu-system-$arch" -machine "virt,dumpdtb=$work/virt.dtb" "${machine[@]}" \
      -m 1024 -smp 1 -display none -serial none -monitor none -nic none \
      -global virtio-mmio.force-legacy=false \
      -drive "if=none,format=raw,id=root,file=$disk" -device virtio-blk-device,drive=root
    cat > "$work/boot.cmd" <<EOF
if load virtio 0:2 $kernel_addr /gnumach && load virtio 0:2 $initrd_addr /boot.cpio; then
  setenv initrd_bytes \${filesize}
  if load virtio 0:2 $fdt_addr /virt.dtb; then
    setenv bootargs -v
    echo 'XuanviaOS: disk boot handoff'
    booti $kernel_addr $initrd_addr:\${initrd_bytes} $fdt_addr
  fi
fi
EOF
    "${MKIMAGE:-mkimage}" -A "$image_arch" -T script -C none -n 'XuanviaOS' \
      -d "$work/boot.cmd" "$work/boot.scr"
    mcopy -i "$boot" "$work/"{boot.scr,virt.dtb} ::/ ;;
  mips64el)
    grub=${HURD_LOGIN_MIPS_GRUB:?Set the patched Loongson Community GRUB build directory}
    cat > "$work/grub.cfg" <<'EOF'
terminal_input console
terminal_output console
set root=(hd0,gpt2)
linux /gnumach -v mach-platform=loongson3-virt mach-cpus=1
initrd /boot.cpio
echo 'XuanviaOS: Loongson3 UEFI handoff'
boot
EOF
    "$grub/grub-mkimage" -d "$grub/grub-core" -O mips64el-efi \
      -o "$work/BOOTMIPS.EFI" -c "$work/grub.cfg" -p / \
      normal linux boot echo terminal part_gpt fat
    mmd -i "$boot" ::/EFI ::/EFI/BOOT
    mcopy -i "$boot" "$work/BOOTMIPS.EFI" ::/EFI/BOOT/BOOTMIPS.EFI ;;
  loongarch64)
    qemu-system-loongarch64 -machine "virt,dumpdtb=$work/virt.dtb" \
      -m 1024 -smp 1 -display none -serial none -monitor none -nic none \
      -drive "if=none,format=raw,id=root,file=$disk" -device virtio-blk-pci,drive=root
    bash "$src/boot-login-loongarch.sh" "$work" "$kernel"
    mmd -i "$boot" ::/EFI ::/EFI/BOOT
    mcopy -i "$boot" "$work/BOOTLOONGARCH64.EFI" ::/EFI/BOOT/BOOTLOONGARCH64.EFI ;;
  *) exit 2 ;;
esac

dd if="$boot" of="$disk" bs=1M seek="$((boot_start / 2048))" conv=notrunc,sparse status=none
