#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 2 || $# -gt 3 ]]; then
  echo "Usage: $0 GNUMACH NEW-OUTPUT-DIRECTORY [x86_64|i686]" >&2
  exit 2
fi
case ${3:-x86_64} in
  x86_64) root_part=1; loader=ld-x86-64.so.1; mach_args= ;;
  i686) root_part=2; loader=ld.so.1; mach_args=' noide' ;;
  *) echo "Unsupported Hurd userland: $3" >&2; exit 2 ;;
esac
case ${HURD_LOGIN_X86_EFI_PLATFORM:-x86_64-efi} in
  x86_64-efi) efi_platform=x86_64-efi; efi_binary=BOOTX64.EFI ;;
  i386-efi) efi_platform=i386-efi; efi_binary=BOOTIA32.EFI ;;
  *) echo 'Expected x86_64-efi or i386-efi' >&2; exit 2 ;;
esac
grub_directory=()
if [[ -n ${HURD_LOGIN_X86_GRUB_MODULES:-} ]]; then
  grub_directory=(-d "$(realpath -e -- "$HURD_LOGIN_X86_GRUB_MODULES")")
fi
acpi=${HURD_LOGIN_X86_ACPI:-}
acpi_module=/hurd/acpi.static
if [[ -n $acpi && $acpi != guest ]]; then
  acpi=$(realpath -e -- "$acpi")
  acpi_module='($esp)/acpi.static'
fi
kernel=$(realpath -e -- "$1")
grub-file --is-x86-multiboot2 "$kernel" || {
  echo "Expected an uncompressed x86 Multiboot2 kernel" >&2
  exit 2
}
mkdir -- "$2"
cd -- "$2"
cat > grub.cfg <<'EOF'
serial --unit=0 --speed=115200
terminal_input serial
terminal_output serial
insmod all_video
set gfxpayload=1024x768x32
echo 'XuanviaOS: GRUB x86 EFI console test'
search --label --set=esp XUANVIAEFI
EOF
next_task=disk-task
if [[ -n $acpi ]]; then next_task=acpi-task; fi
cat >> grub.cfg <<EOF
set root=(hd0,msdos$root_part)
multiboot2 (\$esp)/gnumach root=part:$root_part:device:wd0 console=com0$mach_args
module2 /hurd/pci-arbiter.static pci-arbiter --host-priv-port='\${host-port}' --device-master-port='\${device-port}' --next-task='\${$next_task}' '\$(pci-task=task-create)' '\$(task-resume)'
EOF
if [[ -n $acpi ]]; then
  cat >> grub.cfg <<EOF
module2 $acpi_module acpi --next-task='\${disk-task}' '\$(acpi-task=task-create)'
EOF
fi
cat >> grub.cfg <<'EOF'
module2 /hurd/rumpdisk.static rumpdisk --next-task='${fs-task}' '$(disk-task=task-create)'
module2 /hurd/ext2fs.static ext2fs --readonly --multiboot-command-line='${kernel-command-line}' --exec-server-task='${exec-task}' -T typed '${root}' '$(fs-task=task-create)'
EOF
cat >> grub.cfg <<EOF
module2 /lib/$loader exec /hurd/exec '\$(exec-task=task-create)'
boot
EOF
modules='part_gpt part_msdos fat ext2 normal multiboot2 serial terminal all_video echo boot search search_label'
grub-mkstandalone -O "$efi_platform" "${grub_directory[@]}" --locales='' --fonts='' \
  --install-modules="$modules" --modules="$modules" -o "$efi_binary" \
  'boot/grub/grub.cfg=grub.cfg'

truncate -s 52M esp.img
sfdisk --quiet esp.img <<'EOF'
label: gpt
start=2048, size=98304, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B
EOF
truncate -s 48M esp.fat
mkfs.vfat -F 32 -n XUANVIAEFI esp.fat >/dev/null
mmd -i esp.fat ::/EFI ::/EFI/BOOT
mcopy -i esp.fat "$efi_binary" "::/EFI/BOOT/$efi_binary"
mcopy -i esp.fat "$kernel" ::/gnumach
if [[ -n $acpi && $acpi != guest ]]; then mcopy -i esp.fat "$acpi" ::/acpi.static; fi
dd if=esp.fat of=esp.img bs=1M seek=1 conv=notrunc,sparse status=none
rm -- esp.fat
printf '%s\n' "$PWD/esp.img"
