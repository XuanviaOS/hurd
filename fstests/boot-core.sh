#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

if [[ $# != 6 && $# != 7 ]]; then
  printf 'Usage: bash %s ARCH KERNEL HURD-STAGE SYSROOT PROBE OUTPUT-DIR [PROFILE]\n' "$0" >&2
  printf '%s\n' 'Profiles: ext2 ext2-large-device ext3 ext3-dirty ext3-replay' \
    '          ext3-no-flush ext3-unsupported-journal' \
    '          ext3-replay-invalid' \
    '          ext4 ext4-default ext4-mixed ext4-replay ext4-replay-invalid' \
    '          ext4-replay-csum ext4-replay-csum-invalid ext4-replay-csum-64bit' \
    '          ext4-dirty ext4-unsupported-feature ext4-bad-super-checksum' \
    '          ext4-bad-group-checksum' >&2
  exit 2
fi
arch=$1
kernel=$(realpath -e -- "$2")
hurd_stage=$(realpath -e -- "$3")
sysroot=$(realpath -e -- "$4")
probe=$(realpath -e -- "$5")
output=$6
profile=${7:-ext2}
checks=${HURD_BOOT_CHECKS:-full}
root_device=${HURD_BOOT_ROOT:-initrd}
uefi_firmware=${HURD_BOOT_LOONGSON3_FIRMWARE:-}
uefi_grub=${HURD_BOOT_LOONGSON3_GRUB_BUILD:-}
uboot_firmware=${HURD_BOOT_AARCH64_UBOOT:-}
firmware_boot=
firmware_handoff='Hurd boot test: firmware loader is handing off to GNU Mach'
partition_table=
device_probe=${HURD_BOOT_DEVICE_PROBE:-}
cpus=${HURD_BOOT_CPUS:-1}
strict_smp=${HURD_BOOT_STRICT_SMP:-0}
all_slots=${HURD_BOOT_REQUIRE_ALL_SLOTS:-0}
case "$checks" in
  full|filesystem) ;;
  *) printf 'Unsupported boot test checks: %s\n' "$checks" >&2; exit 2 ;;
esac
case "$root_device" in
  initrd|virtio) ;;
  virtio-gpt) partition_table=gpt ;;
  virtio-mbr) partition_table=dos ;;
  *) printf 'Unsupported root device: %s\n' "$root_device" >&2; exit 2 ;;
esac
case "$cpus" in
  1|2|4) ;;
  *) printf 'HURD_BOOT_CPUS must be 1, 2 or 4\n' >&2; exit 2 ;;
esac
if [[ -n $uefi_firmware || -n $uefi_grub ]]; then
  if [[ -z $uefi_firmware || -z $uefi_grub ||
        $arch != mips64el || $root_device != virtio-gpt || $cpus != 1 ]]; then
    printf '%s\n' 'Loongson3 UEFI requires both firmware and GRUB paths, mips64el, virtio-gpt and one CPU' >&2
    exit 2
  fi
  uefi_firmware=$(realpath -e -- "$uefi_firmware")
  uefi_grub=$(realpath -e -- "$uefi_grub")
  if [[ ! -f $uefi_firmware || ! -x $uefi_grub/grub-mkimage ||
        ! -f $uefi_grub/grub-core/linux.mod ]]; then
    printf '%s\n' 'Loongson3 UEFI needs a firmware file and a built mips64el-efi GRUB tree' >&2
    exit 2
  fi
  firmware_boot=loongson3-virt
fi
if [[ -n $uboot_firmware ]]; then
  if [[ $arch != aarch64 || $root_device != virtio-gpt || $cpus != 1 ]]; then
    printf '%s\n' 'AArch64 U-Boot requires aarch64, virtio-gpt and one CPU' >&2
    exit 2
  fi
  uboot_firmware=$(realpath -e -- "$uboot_firmware")
  if [[ ! -f $uboot_firmware ]] || ! command -v mkimage >/dev/null; then
    printf '%s\n' 'AArch64 U-Boot needs a firmware file and mkimage' >&2
    exit 2
  fi
  firmware_boot=qemu-arm64
fi
if [[ $cpus != 1 && -z $device_probe ]]; then
  printf 'HURD_BOOT_CPUS > 1 requires HURD_BOOT_DEVICE_PROBE to check online CPUs\n' >&2
  exit 2
fi
case "$strict_smp" in
  0|1) ;;
  *) printf 'HURD_BOOT_STRICT_SMP must be 0 or 1\n' >&2; exit 2 ;;
esac
case "$all_slots" in
  0|1) ;;
  *) printf 'HURD_BOOT_REQUIRE_ALL_SLOTS must be 0 or 1\n' >&2; exit 2 ;;
esac
if [[ $all_slots == 1 && ( $strict_smp == 1 || -z $device_probe ) ]]; then
  printf 'HURD_BOOT_REQUIRE_ALL_SLOTS requires a device probe and cannot be combined with strict SMP\n' >&2
  exit 2
fi
if [[ $strict_smp == 1 ]]; then
  case "$arch:$cpus" in
    aarch64:[24]|riscv64:[24]|loongarch64:[24]|mips64el:[24]) ;;
    *) printf 'HURD_BOOT_STRICT_SMP requires a supported architecture with 2 or 4 vCPUs\n' >&2; exit 2 ;;
  esac
fi
filesystem=${profile%%-*}
root_mode=writable
reject=
replay_success=no
case "$profile" in
  ext3-replay|ext4-replay|ext4-replay-csum|ext4-replay-csum-64bit) replay_success=yes ;;
esac
memory=1G
features=none,ext_attr,resize_inode,dir_index,sparse_super,large_file
case "$profile" in
  ext2) ;;
  ext2-large-device)
    if [[ $root_device != virtio ]]; then
      printf '%s requires HURD_BOOT_ROOT=virtio\n' "$profile" >&2
      exit 2
    fi ;;
  ext3|ext3-replay|ext3-replay-invalid)
    if [[ $root_device == initrd ]]; then
      printf '%s requires a flush-capable VirtIO root\n' "$profile" >&2
      exit 2
    fi
    features+=,has_journal ;;
  ext3-no-flush)
    if [[ $root_device != initrd ]]; then
      printf '%s requires the GNU Mach initrd (no cache flush RPC)\n' "$profile" >&2
      exit 2
    fi
    root_mode=readonly
    features+=,has_journal ;;
  ext3-dirty|ext3-unsupported-journal)
    root_mode=readonly
    features+=,has_journal ;;
  ext4)
    root_mode=readonly
    features+=,has_journal,extent ;;
  ext4-replay|ext4-replay-invalid|ext4-replay-csum|ext4-replay-csum-invalid|ext4-replay-csum-64bit)
    if [[ $root_device == initrd ]]; then
      printf '%s requires a flush-capable VirtIO root\n' "$profile" >&2
      exit 2
    fi
    root_mode=readonly
    features+=,has_journal,extent ;;
  ext4-unsupported-feature) features=extent,64bit,metadata_csum,inline_data ;;
  ext4-mixed)
    root_mode=readonly
    features=^extent,^64bit,metadata_csum ;;
  ext4-default|ext4-dirty|ext4-bad-super-checksum|ext4-bad-group-checksum)
    root_mode=readonly
    features= ;;
  *) printf 'Unsupported boot test profile: %s\n' "$profile" >&2; exit 2 ;;
esac
case "$profile" in
  ext3-replay-invalid|ext4-replay-invalid) reject='journal replay refused: Invalid argument' ;;
  ext4-replay-csum-invalid) reject='journal replay refused: Bad message' ;;
  ext4-unsupported-feature) reject='unsupported features (compat' ;;
  ext4-dirty) reject='extent filesystem needs recovery' ;;
  ext4-bad-super-checksum) reject='ext4 superblock checksum mismatch' ;;
  ext4-bad-group-checksum) reject='ext4 group descriptor 0 checksum mismatch' ;;
esac
if [[ -n $device_probe ]]; then
  if [[ $root_device != initrd || -n $reject ]]; then
    printf 'HURD_BOOT_DEVICE_PROBE requires an initrd and a bootable profile\n' >&2
    exit 2
  fi
  device_probe=$(realpath -e -- "$device_probe")
fi

kernel_args=-v
if [[ $all_slots == 1 ]]; then
  kernel_args+=' mach-smp=default'
fi
case "$arch" in
  aarch64)
    machine=(-machine virt,gic-version=2 -cpu cortex-a53 -nographic)
    if [[ -n $uboot_firmware ]]; then
      machine+=(-nic none -bios "$uboot_firmware")
    fi ;;
  riscv64) machine=(-machine virt -nographic) ;;
  loongarch64) machine=(-machine virt -cpu la464 -nographic) ;;
  mips64el)
    if [[ -n $uefi_firmware ]]; then
      machine=(-machine loongson3-virt -cpu Loongson-3A4000 -nographic
               -nic none -bios "$uefi_firmware")
      kernel_args+=' mach-platform=loongson3-virt mach-cpus=1'
    else
      machine=(-machine malta -cpu MIPS64R2-generic -display none
               -serial null -serial null -serial stdio)
      if [[ $cpus != 1 ]]; then
        kernel_args+=" mach-cpus=$cpus"
      fi
      memory=256M
    fi ;;
  *) printf 'Unsupported architecture: %s\n' "$arch" >&2; exit 2 ;;
esac

mkdir -p -- "$output"
workdir=$(mktemp -d "$(realpath -- "$output")/boot-$arch.XXXXXX")
root=$workdir/root
modules=$workdir/modules
loader=ld-$arch.so.1
printf 'Boot test files: %s\n' "$workdir"
mkdir -p "$root"/{dev,etc,hurd,lib,libexec,servers,tmp} "$modules"
chmod 1777 "$root/tmp"

for server in auth exec proc startup term; do
  install "$hurd_stage/hurd/$server" "$root/hurd/"
done
install "$hurd_stage/libexec/console-run" "$root/libexec/"
install "$probe" "$root/libexec/runsystem"
if [[ -n $device_probe ]]; then
  install "$device_probe" "$root/libexec/boot-devices"
fi
if [[ $strict_smp == 1 ]]; then
  touch "$root/etc/boot-devices-strict-smp"
elif [[ $all_slots == 1 ]]; then
  touch "$root/etc/boot-devices-require-all-slots"
fi
touch "$root/servers/"{startup,exec}

shopt -s nullglob
for library in "$sysroot"/lib/*.so.* "$sysroot"/usr/lib/*.so.* \
               "$hurd_stage"/lib/*.so.*; do
  install "$library" "$root/lib/"
done
install "$root/lib/$loader" "$modules/ld.so.1"
install "$hurd_stage/hurd/ext2fs.static" "$modules/ext2fs.static"

printf '%s %s %s' "$filesystem" "$root_mode" "$checks" > "$root/etc/boot-core-filesystem"
if [[ $profile == ext4-default ]]; then
  printf ' checksummed' >> "$root/etc/boot-core-filesystem"
  mkdir "$root/etc/boot-core-indexed"
  for ((entry=0; entry < 160; entry++)); do
    printf -v name 'entry-%03d-abcdefghijklmnopqrstuvwxyz0123456789' "$entry"
    touch "$root/etc/boot-core-indexed/$name"
  done
  touch "$root/etc/boot-core-inline-xattr" "$root/etc/boot-core-block-xattr"
  printf '/hurd/null\0' > "$workdir/inline-xattr"
  {
    cat "$workdir/inline-xattr"
    printf '%756s' '' | tr ' ' Z
    printf '\0'
  } > "$workdir/block-xattr"
fi
if [[ $replay_success == yes ]]; then
  printf ' journal-replay' >> "$root/etc/boot-core-filesystem"
fi
if [[ $profile == ext4-mixed ]]; then
  printf ' mixed-mapping' >> "$root/etc/boot-core-filesystem"
fi
printf '\n' >> "$root/etc/boot-core-filesystem"
if [[ $root_mode == readonly ]]; then
  touch "$root/dev/console"
  printf '/hurd/term\0/dev/console\0device\0console\0' > "$workdir/console.args"
fi
for block in 0 2 4 6 8 10; do
  printf 'extent fixture\n' | dd of="$root/etc/boot-core-sparse" bs=4096 \
    seek="$block" conv=notrunc status=none
done
if [[ $profile == ext4-mixed ]]; then
  for block in 12 1036; do
    printf 'extent fixture\n' | dd of="$root/etc/boot-core-sparse" bs=4096 \
      seek="$block" conv=notrunc status=none
  done
fi

root_mb=$(du -sm "$root" | cut -f1)
image=root.$filesystem
truncate -s "$((root_mb + 12))M" "$modules/$image"
creator=hurd
inode_size=128
case "$profile" in
  ext4-unsupported-feature|ext4-default|ext4-mixed|ext4-dirty|ext4-bad-super-checksum|ext4-bad-group-checksum)
    creator=linux
    inode_size=256 ;;
esac
feature_options=()
if [[ -n $features ]]; then feature_options=(-O "$features"); fi
mke2fs -q -F -t "$filesystem" -o "$creator" -I "$inode_size" -b 4096 "${feature_options[@]}" \
    -d "$root" "$modules/$image"
if [[ $profile == ext4-mixed ]]; then
  triple=$((12 + 1024 + 1024 * 1024))
  physical=$(debugfs -w -R "bmap -a /etc/boot-core-sparse $triple" \
    "$modules/$image" 2> "$workdir/triple-indirect.log")
  [[ $physical =~ ^[1-9][0-9]*$ ]]
  printf 'extent fixture\n' | dd of="$modules/$image" bs=4096 \
    seek="$physical" conv=notrunc status=none
  debugfs -w -R "set_inode_field /etc/boot-core-sparse size $((triple * 4096 + 15))" \
    "$modules/$image" >> "$workdir/triple-indirect.log" 2>&1
  tune2fs -O extent "$modules/$image" > "$workdir/tune2fs.log" 2>&1
  printf 'extent fixture\n' > "$workdir/extent-fixture"
  (
    cd "$workdir"
    debugfs -w -R 'write extent-fixture /etc/boot-core-extent' "modules/$image"
    debugfs -R 'stat /etc/boot-core-extent' "modules/$image"
    debugfs -R 'stat /etc/boot-core-sparse' "modules/$image"
  ) > "$workdir/mixed-mapping.log" 2>&1
  grep -Fq 'EXTENTS:' "$workdir/mixed-mapping.log"
  grep -Fq '(IND)' "$workdir/mixed-mapping.log"
  grep -Fq '(DIND)' "$workdir/mixed-mapping.log"
  grep -Fq '(TIND)' "$workdir/mixed-mapping.log"
fi
if [[ $root_mode == readonly ]]; then
  (
    cd "$workdir"
    debugfs -w -f - "modules/$image" <<'EOF'
set_inode_field /dev/console uid 0
set_inode_field /dev/console gid 0
ea_set -f console.args /dev/console gnu.translator
stat /dev/console
EOF
  ) > "$workdir/console-translator.log" 2>&1
  grep -Fq 'gnu.translator (39)' "$workdir/console-translator.log"
  if [[ $creator == hurd ]]; then
    grep -Eq 'File ACL: [1-9][0-9]*' "$workdir/console-translator.log"
  fi
fi
case "$profile" in
  ext4|ext4-default|ext4-bad-super-checksum|ext4-bad-group-checksum)
    debugfs -w -R 'fallocate /etc/boot-core-sparse 1 1' "$modules/$image" ;;
  ext3-dirty|ext3-replay*|ext4-dirty|ext4-replay*)
    target_block=$(debugfs -R 'bmap /etc/boot-core-sparse 0' "$modules/$image" 2>/dev/null)
    [[ $target_block =~ ^[1-9][0-9]*$ ]]
    truncate -s 4096 "$workdir/journal-payload"
    printf 'replayed block\n' |
      dd of="$workdir/journal-payload" conv=notrunc status=none
    if [[ $profile == ext4-replay-csum* ]]; then
      journal_block=$(debugfs -R 'bmap <8> 0' "$modules/$image" 2>/dev/null)
      [[ $journal_block =~ ^[1-9][0-9]*$ ]]
      python3 - "$modules/$image" "$journal_block" "$profile" <<'PY'
import struct
import sys

offset = int(sys.argv[2]) * 4096
with open(sys.argv[1], "r+b") as image:
    image.seek(offset)
    header = bytearray(image.read(1024))
    magic, kind = struct.unpack_from(">II", header)
    block_size, _, _, _, start, _, compat, incompat = struct.unpack_from(
        ">8I", header, 12
    )
    if (magic, kind, block_size, start, compat) != (0xC03B3998, 4, 4096, 0, 0) or (
        incompat & ~1
    ):
        raise SystemExit("Expected an empty, unchecksummed internal journal")
    features = 0x13 if sys.argv[3] == "ext4-replay-csum-64bit" else 0x10
    struct.pack_into(">I", header, 40, incompat | features)
    header[80] = 4
    struct.pack_into(">I", header, 0xFC, 0)
    crc = 0xFFFFFFFF
    for byte in header:
        crc ^= byte
        for bit in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    struct.pack_into(">I", header, 0xFC, crc)
    image.seek(offset)
    image.write(header)
PY
    fi
    if [[ $profile == ext4-replay-csum-64bit ]]; then
      revoked_block=$(debugfs -R 'bmap /etc/boot-core-sparse 2' "$modules/$image" 2>/dev/null)
      [[ $revoked_block =~ ^[1-9][0-9]*$ && $revoked_block != "$target_block" ]]
      dd if="$modules/$image" of="$workdir/revoked-original.bin" bs=4096 \
        skip="$revoked_block" count=1 status=none
      ! cmp -s "$workdir/revoked-original.bin" "$workdir/journal-payload" || exit 1
    fi
    (
      cd "$workdir"
      {
        printf 'journal_open\n'
        if [[ $profile == ext4-replay-csum-64bit ]]; then
          printf 'journal_write -b %s journal-payload\n' "$revoked_block"
          printf 'journal_write -b %s -r %s journal-payload\n' "$target_block" "$revoked_block"
        else
          printf 'journal_write -b %s journal-payload\n' "$target_block"
        fi
        if [[ $profile == ext3-replay-invalid || $profile == ext4-replay-csum-invalid ]]; then
          printf 'journal_write -b %s journal-payload\n' "$target_block"
        fi
        printf 'journal_close\n'
      } | debugfs -w -f - "modules/$image"
      debugfs -R logdump "modules/$image"
    ) > "$workdir/journal-fixture.log" 2>&1
    grep -Fq 'commit block' "$workdir/journal-fixture.log"
    if [[ $profile == ext4-replay* ]]; then
      debugfs -R 'stat <8>' "$modules/$image" > "$workdir/journal-inode.log" 2>&1
      grep -Fxq 'EXTENTS:' "$workdir/journal-inode.log"
    fi
    if [[ $profile == ext3-replay-invalid ]]; then
      [[ $(grep -Fc 'commit block' "$workdir/journal-fixture.log") == 2 ]]
      descriptor=$(awk '/\(descriptor block\)/ && ++count == 2 { print $NF }' \
        "$workdir/journal-fixture.log")
      [[ $descriptor =~ ^[1-9][0-9]*$ ]]
      journal_block=$(debugfs -R "bmap <8> $descriptor" "$modules/$image" 2>/dev/null)
      [[ $journal_block =~ ^[1-9][0-9]*$ ]]
      printf '\377\377\377\377' | dd of="$modules/$image" bs=1 \
        seek="$((journal_block * 4096 + 12))" conv=notrunc status=none
    fi ;;
  ext3-unsupported-journal)
    journal_block=$(debugfs -R 'bmap <8> 0' "$modules/$image" 2>/dev/null)
    [[ $journal_block =~ ^[1-9][0-9]*$ ]]
    printf '\000\000\000\002' | dd of="$modules/$image" bs=1 \
      seek="$((journal_block * 4096 + 40))" conv=notrunc status=none ;;
esac
if [[ $profile == ext4-default ]]; then
  (
    cd "$workdir"
    debugfs -w -f - "modules/$image" <<'EOF'
ea_set -f inline-xattr /etc/boot-core-inline-xattr gnu.translator
ea_set -f block-xattr /etc/boot-core-block-xattr gnu.translator
stat /etc/boot-core-inline-xattr
stat /etc/boot-core-block-xattr
EOF
  ) > "$workdir/xattr-fixtures.log" 2>&1
  mapfile -t xattr_blocks < <(sed -n 's/^File ACL: \([0-9]*\).*/\1/p' "$workdir/xattr-fixtures.log")
  [[ ${#xattr_blocks[@]} == 2 && ${xattr_blocks[0]} == 0 && ${xattr_blocks[1]} != 0 ]]
  rebuild_status=0
  e2fsck -fyD "$modules/$image" > "$workdir/index-rebuild.log" 2>&1 || rebuild_status=$?
  if ((rebuild_status > 1)); then
    cat "$workdir/index-rebuild.log" >&2
    exit "$rebuild_status"
  fi
  debugfs -R 'htree_dump /etc/boot-core-indexed' "$modules/$image" > "$workdir/htree.log" 2>&1
  grep -Fq 'Root node dump:' "$workdir/htree.log"
fi
{
  dumpe2fs -h "$modules/$image"
  debugfs -R 'stat /etc/boot-core-sparse' "$modules/$image"
  debugfs -R 'extents /etc/boot-core-sparse' "$modules/$image"
} > "$workdir/filesystem.log" 2>&1
case "$profile" in
  ext3-dirty|ext3-replay*|ext4-dirty|ext4-replay*)
    grep -Eq '^Filesystem features:.*[[:space:]]needs_recovery([[:space:]]|$)' \
      "$workdir/filesystem.log" ;;
  ext4-default|ext4-bad-super-checksum|ext4-bad-group-checksum)
    for feature in extent 64bit metadata_csum; do
      grep -Eq "^Filesystem features:.*[[:space:]]$feature([[:space:]]|$)" \
        "$workdir/filesystem.log"
    done ;;&
  ext4|ext4-default|ext4-bad-super-checksum|ext4-bad-group-checksum)
    grep -Fq '(ETB0)' "$workdir/filesystem.log"
    grep -Eq 'Uninit|uninit' "$workdir/filesystem.log" ;;
esac
if [[ $profile == ext4-replay-csum* ]]; then
  grep -Eq '^Journal features:.*[[:space:]]journal_checksum_v3([[:space:]]|$)' \
    "$workdir/filesystem.log"
fi
if [[ $profile == ext4-replay-csum-64bit ]]; then
  grep -Eq '^Journal features:.*[[:space:]]journal_64bit([[:space:]]|$)' \
    "$workdir/filesystem.log"
  grep -Fq '(revoke table)' "$workdir/journal-fixture.log"
fi
checksum_offset=
case "$profile" in
  ext4-bad-super-checksum) checksum_offset=$((1024 + 0x3fc)) ;;
  ext4-bad-group-checksum) checksum_offset=$((4096 + 0x1e)) ;;
esac
if [[ -n $checksum_offset ]]; then
  checksum_byte=$(od -An -tu1 -N1 -j "$checksum_offset" "$modules/$image")
  printf '%b' "\\$(printf '%03o' "$((checksum_byte ^ 1))")" |
    dd of="$modules/$image" bs=1 seek="$checksum_offset" conv=notrunc status=none
fi
if [[ $profile == ext4-replay-invalid ]]; then
  journal_inode=$(debugfs -R 'imap <8>' "$modules/$image" 2>/dev/null)
  [[ $journal_inode =~ block[[:space:]]+([0-9]+),[[:space:]]+offset[[:space:]]+(0x[[:xdigit:]]+)$ ]]
  printf '\000\000' | dd of="$modules/$image" bs=1 \
    seek="$((BASH_REMATCH[1] * 4096 + BASH_REMATCH[2] + 40))" conv=notrunc status=none
fi
if [[ $profile == ext4-replay-csum-invalid ]]; then
  [[ $(grep -Fc 'commit block' "$workdir/journal-fixture.log") == 2 ]]
  descriptor=$(awk '/\(descriptor block\)/ && ++count == 1 { print $NF }' \
    "$workdir/journal-fixture.log")
  [[ $descriptor == 1 ]]
  journal_block=$(debugfs -R "bmap <8> $((descriptor + 1))" "$modules/$image" 2>/dev/null)
  [[ $journal_block =~ ^[1-9][0-9]*$ ]]
  printf '\377' | dd of="$modules/$image" bs=1 seek="$((journal_block * 4096 + 128))" \
    conv=notrunc status=none
fi

{
  if [[ $root_device == initrd ]]; then
    printf '%s %s\n' "$image" '$(root-disk=ramdisk-create)'
    root_name='${root-disk}'
  else
    root_name=vd0
    if [[ -n $partition_table ]]; then
      root_name=vd0s1
    fi
  fi
  printf '/lib/%s %s\n' "$loader" '/hurd/exec $(exec-task=task-create)'
  replay_option=
  if [[ $profile == ext3-replay* || $profile == ext4-replay* ]]; then
    replay_option=' --replay-journal'
  fi
  printf '/hurd/ext2fs.static --multiboot-command-line=${kernel-command-line} --host-priv-port=${host-port} --device-master-port=${device-port} --exec-server-task=${exec-task} --kernel-task=${kernel-task}%s -T typed device:%s $(task-create) $(task-resume)\n' "$replay_option" "$root_name"
} > "$modules/boot.script"

members=(boot.script)
if [[ $root_device == initrd ]]; then
  members+=("$image")
fi
members+=(ld.so.1 ext2fs.static)
(
  cd "$modules"
  printf '%s\n' "${members[@]}" |
    cpio --quiet --create --format=newc > "$workdir/boot.cpio"
)

disk=()
disk_digest=
slice_guard_digest=
slice_guard () {
  {
    dd if="$disk_image" bs=1M count="$((slice_start * 512))" iflag=count_bytes status=none
    dd if="$disk_image" bs=1M skip="$((slice_end * 512))" iflag=skip_bytes status=none
  } | sha256sum
}
install_loongson3_loader () {
  cat > "$workdir/grub.cfg" <<EOF
terminal_input console
terminal_output console
set root=(hd0,gpt3)
linux /gnumach $kernel_args
initrd /boot.cpio
echo '$firmware_handoff'
boot
EOF
  "$uefi_grub/grub-mkimage" -d "$uefi_grub/grub-core" -O mips64el-efi \
    -o "$workdir/BOOTMIPS.EFI" -c "$workdir/grub.cfg" -p / \
    normal linux boot echo terminal part_gpt fat
  mmd -i "$workdir/boot.fat" ::/EFI ::/EFI/BOOT
  mcopy -i "$workdir/boot.fat" "$workdir/BOOTMIPS.EFI" ::/EFI/BOOT/BOOTMIPS.EFI
}
install_aarch64_loader () {
  cat > "$workdir/boot.cmd" <<EOF
if load virtio 0:3 0x40400000 /gnumach && load virtio 0:3 0x44000000 /boot.cpio; then
  setenv initrd_bytes \${filesize}
  if load virtio 0:3 0x48000000 /virt.dtb; then
    setenv bootargs $kernel_args
    echo '$firmware_handoff'
    booti 0x40400000 0x44000000:\${initrd_bytes} 0x48000000
  fi
fi
EOF
  mkimage -A arm64 -T script -C none -n 'Hurd boot test' \
    -d "$workdir/boot.cmd" "$workdir/boot.scr" > "$workdir/mkimage.log"
  timeout 10s qemu-system-aarch64 "${machine[@]}" -machine "dumpdtb=${workdir//,/,,}/virt.dtb" \
    -m "$memory" -smp "$cpus" -monitor none "${disk[@]}" > "$workdir/dumpdtb.log" 2>&1
  mcopy -i "$workdir/boot.fat" "$workdir/boot.scr" ::/boot.scr
  mcopy -i "$workdir/boot.fat" "$workdir/virt.dtb" ::/virt.dtb
}
build_boot_partition () {
  truncate -s "$((boot_sectors * 512))" "$workdir/boot.fat"
  mkfs.fat -F 32 "$workdir/boot.fat" > "$workdir/fat.log"
  case "$firmware_boot" in
    loongson3-virt) install_loongson3_loader ;;
    qemu-arm64) install_aarch64_loader ;;
  esac
  mcopy -i "$workdir/boot.fat" "$kernel" ::/gnumach
  mcopy -i "$workdir/boot.fat" "$workdir/boot.cpio" ::/boot.cpio
  dd if="$workdir/boot.fat" of="$disk_image" bs=1M seek="$((boot_start * 512))" \
    oflag=seek_bytes conv=notrunc,sparse status=none
}
attach_disk () {
  local id=$1 path=$2 options=${3:-}
  if [[ ${#disk[@]} == 0 && ( $arch == aarch64 || $arch == riscv64 ) ]]; then
    disk+=(-global virtio-mmio.force-legacy=false)
  fi
  disk+=(-drive "if=none,id=$id,format=raw,file=${path//,/,,}$options")
  case "$arch" in
    aarch64|riscv64) disk+=(-device "virtio-blk-device,drive=$id") ;;
    loongarch64|mips64el)
      if [[ -n $uefi_firmware ]]; then
        disk+=(-device "virtio-blk-pci,disable-legacy=off,drive=$id")
      else
        disk+=(-device "virtio-blk-pci,disable-legacy=on,drive=$id")
      fi ;;
  esac
}
if [[ $root_device == initrd ]]; then
  if [[ -n $device_probe ]]; then
    disk_image="$workdir/scratch.raw"
    readonly_image="$workdir/scratch-ro.raw"
    truncate -s 3T "$disk_image"
    truncate -s 16M "$readonly_image"
    printf 'Hurd boot device scratch\n' |
      dd of="$disk_image" bs=512 seek=2048 conv=notrunc status=none
    printf 'Hurd boot device read-only\n' |
      dd of="$readonly_image" bs=512 seek=2048 conv=notrunc status=none
    readonly_digest=$(sha256sum < "$readonly_image")
    attach_disk scratch "$disk_image"
    attach_disk scratch-ro "$readonly_image" ',readonly=on'
  fi
else
  disk_image="$modules/$image"
  if [[ $profile == ext2-large-device ]]; then
    truncate -s 2T "$disk_image"
  fi
  if [[ -n $partition_table ]]; then
    disk_image="$workdir/root-$partition_table.raw"
    slice_start=2048
    image_bytes=$(stat -c %s "$modules/$image")
    (( image_bytes > 0 && image_bytes % 512 == 0 ))
    slice_sectors=$((image_bytes / 512))
    slice_end=$((slice_start + slice_sectors))
    disk_sectors=$((slice_end + 4096))
    if [[ -n $firmware_boot ]]; then
      boot_start=$((((slice_end + 4095) / 2048) * 2048))
      boot_sectors=$((40 * 2048))
      disk_sectors=$((boot_start + boot_sectors + 2048))
    fi
    truncate -s "$((disk_sectors * 512))" "$disk_image"
    {
      printf 'label: %s\n' "$partition_table"
      printf 'start=%s,size=%s,type=L\n' "$slice_start" "$slice_sectors"
      printf 'start=%s,size=2048,type=L\n' "$slice_end"
      case "$firmware_boot" in
        loongson3-virt)
          printf 'start=%s,size=%s,type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B\n' \
            "$boot_start" "$boot_sectors" ;;
        qemu-arm64)
          printf 'start=%s,size=%s,type=L,attrs="LegacyBIOSBootable"\n' \
            "$boot_start" "$boot_sectors" ;;
      esac
    } | sfdisk "$disk_image" > "$workdir/partition.log"
    dd if="$modules/$image" of="$disk_image" bs=1M seek="$((slice_start * 512))" \
      oflag=seek_bytes conv=notrunc,sparse status=none
    printf 'Hurd neighboring partition must stay unchanged\n' |
      dd of="$disk_image" bs=512 seek="$slice_end" conv=notrunc status=none
  fi
  attach_disk root "$disk_image"
  if [[ -n $partition_table ]]; then
    if [[ -n $firmware_boot ]]; then
      build_boot_partition
      pristine_image="$workdir/xuanvia-$arch-$firmware_boot-$profile.img"
      cp --reflink=auto --sparse=always "$disk_image" "$pristine_image"
      printf 'Firmware boot image: %s\n' "$pristine_image"
    fi
    slice_guard_digest=$(slice_guard)
  fi
  if [[ $root_mode == readonly && $replay_success == no || -n $reject ]]; then
    disk_digest=$(sha256sum < "$disk_image")
  fi
fi
status=0
qemu=(timeout "${HURD_BOOT_TIMEOUT:-25s}" "qemu-system-$arch" "${machine[@]}"
      -m "$memory" -smp "$cpus" -monitor none -no-reboot)
if [[ -z $firmware_boot ]]; then
  qemu+=(-kernel "$kernel" -append "$kernel_args" -initrd "$workdir/boot.cpio")
fi
qemu+=("${disk[@]}")
if [[ -n $device_probe ]]; then
  mkfifo "$workdir/serial.in"
  exec {serial_input}<>"$workdir/serial.in"
  "${qemu[@]}" -nic none <&"$serial_input" > "$workdir/serial.log" 2>&1 &
  qemu_pid=$!
  while kill -0 "$qemu_pid" 2>/dev/null; do
    if grep -Fq 'Hurd serial input ready' "$workdir/serial.log"; then
      printf 'hurd-serial-42' >&"$serial_input"
      break
    fi
    sleep 0.1
  done
  wait "$qemu_pid" || status=$?
  exec {serial_input}>&-
else
  "${qemu[@]}" > "$workdir/serial.log" 2>&1 || status=$?
fi
tail -35 "$workdir/serial.log"
if [[ $status != 0 && $status != 124 ]]; then
  exit "$status"
fi
if [[ -n $firmware_boot ]] && ! grep -Fq "$firmware_handoff" "$workdir/serial.log"; then
  printf 'Missing firmware loader handoff for %s\n' "$firmware_boot" >&2
  exit 1
fi
if [[ $root_device != initrd ]]; then
  grep -Fq 'vd0: VirtIO block' "$workdir/serial.log"
  if [[ -n $partition_table && $(slice_guard) != "$slice_guard_digest" ]]; then
    printf 'VirtIO root writes escaped the filesystem partition\n' >&2
    exit 1
  fi
  if [[ -n $disk_digest && $(sha256sum < "$disk_image") != "$disk_digest" ]]; then
    printf 'Read-only or rejected root image changed on disk\n' >&2
    exit 1
  fi
fi

if [[ -n $reject ]]; then
  if ! grep -Fq "$reject" "$workdir/serial.log" ||
     grep -Fq 'Hurd first user process:' "$workdir/serial.log"; then
    printf 'Missing expected filesystem rejection: %s\n' "$reject" >&2
    exit 1
  fi
  printf 'Boot test passed: %s (expected rejection)\n' "$profile"
  exit 0
fi
case "$profile" in
  ext3|ext3-replay) grep -Fq 'journaling enabled on' "$workdir/serial.log" ;;
  ext3-dirty)
    grep -Fq 'the journal needs recovery: read-only until e2fsck' "$workdir/serial.log"
    ! grep -Fq 'journaling enabled on' "$workdir/serial.log" || exit 1 ;;
  ext3-no-flush)
    grep -Fq 'mounted read-only because the store cannot flush the journal' "$workdir/serial.log"
    ! grep -Fq 'journaling enabled on' "$workdir/serial.log" || exit 1 ;;
  ext3-unsupported-journal)
    grep -Fq 'mounted read-only because the journal uses an unsupported format' "$workdir/serial.log"
    ! grep -Fq 'journaling enabled on' "$workdir/serial.log" || exit 1 ;;
esac

required=('Hurd auth and uname passed' 'Hurd pthread and TLS passed'
          "Hurd first user process: GNU $arch pid=1 uid=0"
          "Hurd root filesystem passed: $filesystem ($root_mode)")
if [[ $profile == ext4-default ]]; then
  required+=('Hurd ext4 metadata passed')
fi
if [[ $profile == ext4-mixed ]]; then
  required+=('Hurd ext4 mixed mapping passed')
fi
if [[ $replay_success == yes ]]; then
  required+=("Hurd $filesystem journal replay passed")
fi
if [[ $checks == full ]]; then
  required+=('Hurd fork and waitpid passed' 'Hurd exec passed' 'Hurd signal handling passed')
fi
result=0
strict_io_marker="Hurd strict SMP VirtIO I/O and flush completed: $cpus slots"
if [[ -n $device_probe ]]; then
  for device in vd0 vd1; do
    if ! grep -Fq "$device: VirtIO block" "$workdir/serial.log"; then
      printf 'Missing VirtIO disk probe: %s\n' "$device" >&2
      result=1
    fi
  done
  if grep -Eq '(^|[[:space:].])panic[ :]' < <(tr -d '\r' < "$workdir/serial.log"); then
    printf 'Kernel panic in device test\n' >&2
    result=1
  fi
  required+=("Hurd Mach running CPU slots: $cpus" 'Hurd timer wakeup passed'
            'Hurd VirtIO read-only disk passed'
            'Hurd VirtIO concurrent read/write and flush past 2 TiB passed'
            'Hurd serial console round trip passed' 'Hurd device probe exited successfully')
  if [[ $strict_smp == 1 ]]; then
    required+=("$strict_io_marker" "Hurd strict SMP VirtIO passed: $cpus slots")
  elif [[ $all_slots == 1 ]]; then
    required+=("Hurd all-slot SMP VirtIO passed: $cpus slots")
  fi
fi
for check in "${required[@]}"; do
  if ! grep -Fqx "$check" < <(tr -d '\r' < "$workdir/serial.log"); then
    printf 'Missing boot test result: %s\n' "$check" >&2
    result=1
  fi
done
if [[ -n $device_probe ]] &&
   { [[ $result == 0 ]] ||
     { [[ $strict_smp == 1 ]] &&
       grep -Fqx "$strict_io_marker" < <(tr -d '\r' < "$workdir/serial.log"); }; }; then
  if [[ $(sha256sum < "$readonly_image") != "$readonly_digest" ]]; then
    printf 'Read-only scratch disk changed\n' >&2
    exit 1
  fi
  printf 'Hurd boot device scratch\n' |
    dd bs=512 count=1 conv=sync iflag=fullblock status=none > "$workdir/scratch-seed.expected"
  dd if="$disk_image" bs=512 skip=2048 count=1 status=none > "$workdir/scratch-seed.actual"
  if ! cmp "$workdir/scratch-seed.expected" "$workdir/scratch-seed.actual"; then
    printf 'Low-sector scratch seed changed\n' >&2
    exit 1
  fi
  for worker in 0 1 2 3; do
    printf 'Hurd worker %u round 32\n' "$worker" |
      dd bs=512 count=1 conv=sync iflag=fullblock status=none
  done > "$workdir/scratch-workers.expected"
  dd if="$disk_image" bs=512 skip="$(( (1 << 32) + 2048 ))" count=4 status=none \
    > "$workdir/scratch-workers.actual"
  if ! cmp "$workdir/scratch-workers.expected" "$workdir/scratch-workers.actual"; then
    printf 'Final high-sector worker writes did not persist\n' >&2
    exit 1
  fi
  if [[ $strict_smp == 1 ]]; then
    printf 'Host disk checks passed after strict SMP VirtIO I/O (%s CPU slots)\n' "$cpus"
  fi
  if [[ $result == 0 ]]; then
    printf 'Device test passed: serial, timer and read-only/writable VirtIO (%s CPU slots)\n' "$cpus"
  fi
fi
if [[ $result == 0 && $root_device != initrd ]]; then
  if [[ -n $partition_table ]]; then
    dd if="$disk_image" of="$workdir/booted.$image" bs=1M skip="$((slice_start * 512))" \
      count="$image_bytes" iflag=skip_bytes,count_bytes conv=sparse status=none
    mv -- "$workdir/booted.$image" "$modules/$image"
  fi
  if [[ $root_mode == writable ]]; then
    debugfs -R 'cat /tmp/boot-core-write' "$modules/$image" \
      > "$workdir/persisted.bin" 2> "$workdir/persisted.log"
    if ! printf 'extent fixture\n\0' | cmp - "$workdir/persisted.bin"; then
      printf 'Root filesystem write did not persist\n' >&2
      exit 1
    fi
  fi
  if [[ $replay_success == yes ]]; then
    debugfs -R 'cat /etc/boot-core-sparse' "$modules/$image" \
      > "$workdir/replayed.bin" 2> "$workdir/replayed.log"
    if ! cmp -n 4096 "$workdir/journal-payload" "$workdir/replayed.bin"; then
      printf 'Replayed journal data did not persist\n' >&2
      exit 1
    fi
    if [[ $profile == ext4-replay-csum-64bit ]]; then
      dd if="$workdir/replayed.bin" bs=4096 skip=2 count=1 status=none |
        cmp "$workdir/revoked-original.bin" -
    fi
  fi
  if [[ $profile == ext3 || $replay_success == yes ]]; then
    dumpe2fs -h "$modules/$image" > "$workdir/superblock.log" 2>&1
    if grep -Eq '^Filesystem features:.*[[:space:]]needs_recovery([[:space:]]|$)' \
      "$workdir/superblock.log"; then
      printf 'Filesystem still needs recovery after clean read-only remount\n' >&2
      exit 1
    fi
  fi
  case "$profile" in
    ext3-dirty|ext3-unsupported-journal) ;;
    *) if ! e2fsck -fn "$modules/$image" > "$workdir/fsck.log" 2>&1; then
         cat "$workdir/fsck.log" >&2
         exit 1
       fi ;;
  esac
fi
if [[ $result == 0 ]]; then
  printf 'Boot test passed: %s (%s checks)\n' "$profile" "$checks"
fi
exit "$result"
