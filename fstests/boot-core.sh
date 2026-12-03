#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

if [[ $# != 6 && $# != 7 ]]; then
  printf 'Usage: bash %s ARCH KERNEL HURD-STAGE SYSROOT PROBE OUTPUT-DIR [PROFILE]\n' "$0" >&2
  printf '%s\n' 'Profiles: ext2 ext2-1k ext2-large-device ext3 ext3-1k ext3-dirty ext3-replay' \
    '          ext3-no-flush ext3-unsupported-journal ext3-csum-crash' \
    '          ext3-replay-invalid' \
    '          ext4 ext4-default ext4-mixed ext4-replay ext4-replay-invalid' \
    '          ext4-default-1k ext4-default-1k-bad-directory' \
    '          ext4-default-inline ext4-default-inline-1k ext4-default-inline-invalid' \
    '          ext4-default-bigalloc ext4-default-bigalloc-1k' \
    '          ext4-default-rw ext4-default-rw-1k ext4-default-rw-1k-indexed ext4-default-rw-2k' \
    '          ext4-default-csum-crash ext4-default-csum-crash-osync' \
    '          ext4-default-rw-external ext4-default-rw-external-1k' \
    '          ext4-default-rw-external-invalid ext4-default-csum-crash-external[-osync]' \
    '          ext4-replay-csum ext4-replay-csum-invalid ext4-replay-csum-64bit' \
    '          ext4-replay-64bit ext4-replay-default ext4-replay-default-invalid' \
    '          ext4-replay-default-journal-target ext4-replay-default-bad-bitmap' \
    '          ext4-replay-default-inline[-1k|-orphan]' \
    '          ext4-replay-default-bigalloc[-1k|-bad-bitmap]' \
    '          ext4-replay-default-orphan-empty ext4-replay-default-orphan-active' \
    '          ext4-replay-default-orphan-empty-log ext4-replay-default-orphan-tree' \
    '          ext4-replay-default-orphan-invalid ext4-replay-default-orphan-duplicate' \
    '          ext4-replay-default-orphan-checksum ext4-replay-default-orphan-cycle' \
    '          ext4-dirty ext4-unsupported-feature' \
    '          ext4-unsupported-encrypt ext4-unsupported-verity ext4-bad-super-checksum' \
    '          ext4-bad-group-checksum' >&2
  exit 2
fi
arch=$1
case "$arch" in
  i386|x86_64) x86=yes; emulator=x86_64 ;;
  *) x86=no; emulator=$arch ;;
esac
kernel=$(realpath -e -- "$2")
hurd_stage=$(realpath -e -- "$3")
sysroot=$(realpath -e -- "$4")
probe=$(realpath -e -- "$5")
output=$6
profile=${7:-ext2}
fs_block_size=4096
case "$profile" in
  ext2-1k|ext3-1k|ext4-default-1k|ext4-default-rw-1k*|ext4-default-1k-bad-directory|ext4-default-rw-external-1k|ext4-default-inline-1k|ext4-default-bigalloc-1k|ext4-replay-default-inline-1k|ext4-replay-default-bigalloc-1k) fs_block_size=1024 ;;
  ext4-default-rw-2k) fs_block_size=2048 ;;
esac
crash_test=no
case "$profile" in
  ext3-csum-crash|ext4-default-csum-crash*) crash_test=yes ;;
esac
checks=${HURD_BOOT_CHECKS:-full}
static_exec=${HURD_BOOT_STATIC_EXEC:-}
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
  full|filesystem|recovery|storage) ;;
  *) printf 'Unsupported boot test checks: %s\n' "$checks" >&2; exit 2 ;;
esac
case "$root_device" in
  initrd|virtio) ;;
  rumpdisk) [[ $x86 == yes ]] || { printf '%s\n' 'rumpdisk requires an x86 guest' >&2; exit 2; } ;;
  virtio-gpt) partition_table=gpt ;;
  virtio-mbr) partition_table=dos ;;
  *) printf 'Unsupported root device: %s\n' "$root_device" >&2; exit 2 ;;
esac
if [[ $x86 == yes && ( $root_device != rumpdisk || -z $static_exec ||
      ( $checks != recovery && $checks != storage ) ) ]]; then
  printf '%s\n' 'x86 requires rumpdisk, static exec, and storage or recovery checks' >&2
  exit 2
fi
if [[ $checks == storage ]]; then
  if [[ -z $static_exec || ( $root_device != virtio && $root_device != rumpdisk ) || -n $device_probe ||
        ( $profile != ext2 && $profile != ext2-1k && $profile != ext3 && $profile != ext3-1k &&
          $profile != ext3-csum-crash && $profile != ext4-unsupported-* &&
          $profile != ext4-default* ) ]]; then
    printf '%s\n' 'Storage checks require static exec, a disk root, and a supported ext2, ext3, or ext4 test profile' >&2
    exit 2
  fi
fi
static_boot=no
if [[ $checks == storage || ( $checks == recovery && -n $static_exec ) ]]; then
  static_boot=yes
  static_exec=$(realpath -e -- "$static_exec")
fi
if [[ $profile == ext4-default-1k-bad-directory && $checks != storage ]]; then
  printf '%s\n' 'ext4-default-1k-bad-directory requires HURD_BOOT_CHECKS=storage' >&2
  exit 2
fi
if [[ ( $crash_test == yes || $profile == ext4-default-rw* ||
        $profile == ext4-default-inline* || $profile == ext4-default-bigalloc* ) &&
      $checks != storage ]]; then
  printf '%s requires HURD_BOOT_CHECKS=storage\n' "$profile" >&2
  exit 2
fi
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
if [[ $cpus != 1 && -z $device_probe && $static_boot != yes ]]; then
  printf 'HURD_BOOT_CPUS > 1 requires a device or static storage probe to check online CPUs\n' >&2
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
feature_replay=
case "$profile" in
  ext3-replay|ext4-replay|ext4-replay-64bit|ext4-replay-csum|ext4-replay-csum-64bit|ext4-replay-default|ext4-replay-default-orphan-empty|ext4-replay-default-orphan-active|ext4-replay-default-orphan-empty-log|ext4-replay-default-orphan-tree) replay_success=yes ;;
  ext4-replay-default-inline|ext4-replay-default-inline-1k|ext4-replay-default-bigalloc|ext4-replay-default-bigalloc-1k) replay_success=yes ;;
esac
memory=1G
features=none,ext_attr,resize_inode,dir_index,sparse_super,large_file
cluster_options=()
case "$profile" in
  ext2|ext2-1k) ;;
  ext2-large-device)
    if [[ $root_device != virtio ]]; then
      printf '%s requires HURD_BOOT_ROOT=virtio\n' "$profile" >&2
      exit 2
    fi ;;
  ext3|ext3-1k|ext3-replay|ext3-replay-invalid|ext3-csum-crash)
    if [[ $root_device == initrd ]]; then
      printf '%s requires a flush-capable disk root\n' "$profile" >&2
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
  ext4-replay-default-inline|ext4-replay-default-inline-1k|ext4-replay-default-inline-orphan|ext4-replay-default-bigalloc|ext4-replay-default-bigalloc-1k|ext4-replay-default-bigalloc-bad-bitmap)
    if [[ $root_device == initrd || $checks != recovery ]]; then
      printf '%s requires recovery checks and a flush-capable disk root\n' "$profile" >&2
      exit 2
    fi
    root_mode=readonly
    feature_replay=${profile#ext4-replay-default-}
    features=${feature_replay%%-*}
    if [[ $features == bigalloc ]]; then
      cluster_options=(-C 16384 -g 256)
    else
      features=inline_data
    fi ;;
  ext4-replay|ext4-replay-invalid|ext4-replay-64bit|ext4-replay-csum|ext4-replay-csum-invalid|ext4-replay-csum-64bit|ext4-replay-default|ext4-replay-default-invalid|ext4-replay-default-journal-target|ext4-replay-default-bad-bitmap|ext4-replay-default-orphan-*)
    if [[ $root_device == initrd ]]; then
      printf '%s requires a flush-capable disk root\n' "$profile" >&2
      exit 2
    fi
    root_mode=readonly
    if [[ $profile == ext4-replay-default-orphan-* ]]; then
      features=orphan_file
    elif [[ $profile == ext4-replay-default* ]]; then
      features=
    else
      features+=,has_journal,extent
    fi ;;
  ext4-unsupported-feature) features=extent,64bit,metadata_csum,casefold ;;
  ext4-unsupported-encrypt|ext4-unsupported-verity)
    features=extent,64bit,metadata_csum,${profile#ext4-unsupported-} ;;
  ext4-mixed)
    root_mode=readonly
    features=^extent,^64bit,metadata_csum ;;
  ext4-default|ext4-default-1k|ext4-default-1k-bad-directory|ext4-dirty|ext4-bad-super-checksum|ext4-bad-group-checksum)
    root_mode=readonly
    features= ;;
  ext4-default-inline|ext4-default-inline-1k|ext4-default-inline-invalid)
    root_mode=readonly
    features=inline_data ;;
  ext4-default-bigalloc|ext4-default-bigalloc-1k)
    root_mode=readonly
    features=bigalloc
    cluster_options=(-C 16384 -g 256) ;;
  ext4-default-rw|ext4-default-rw-1k|ext4-default-rw-1k-indexed|ext4-default-rw-2k|ext4-default-csum-crash|ext4-default-csum-crash-osync)
    features= ;;
  ext4-default-rw-external|ext4-default-rw-external-1k|ext4-default-rw-external-invalid|ext4-default-csum-crash-external|ext4-default-csum-crash-external-osync)
    if [[ $checks != storage || ( $root_device != rumpdisk && $root_device != virtio ) ]]; then
      printf '%s requires storage checks and a rumpdisk or VirtIO root\n' "$profile" >&2
      exit 2
    fi
    features=^has_journal,^orphan_file ;;
  *) printf 'Unsupported boot test profile: %s\n' "$profile" >&2; exit 2 ;;
esac
case "$profile" in
  ext3-replay-invalid|ext4-replay-invalid|ext4-replay-default-journal-target) reject='journal replay refused: Invalid argument' ;;
  ext4-replay-csum-invalid|ext4-replay-default-invalid|ext4-replay-default-bad-bitmap) reject='journal replay refused: Bad message' ;;
  ext4-replay-default-bigalloc-bad-bitmap) reject='journal replay refused: Bad message' ;;
  ext4-replay-default-inline-orphan) reject='ext4 feature volume requires unsupported orphan cleanup' ;;
  ext4-replay-default-orphan-invalid|ext4-replay-default-orphan-duplicate|ext4-replay-default-orphan-cycle) reject='journal replay refused: Invalid argument' ;;
  ext4-replay-default-orphan-checksum) reject='journal replay refused: Bad message' ;;
  ext4-replay-default-orphan-empty|ext4-replay-default-orphan-active|ext4-replay-default-orphan-empty-log|ext4-replay-default-orphan-tree) ;;
  ext4-replay-default-orphan-*) printf 'Unsupported boot test profile: %s\n' "$profile" >&2; exit 2 ;;
  ext4-unsupported-*) reject='unsupported features (compat' ;;
  ext4-dirty) reject='extent filesystem needs recovery' ;;
  ext4-bad-super-checksum) reject='ext4 superblock checksum mismatch' ;;
  ext4-bad-group-checksum) reject='ext4 group descriptor 0 checksum mismatch' ;;
  ext4-default-1k-bad-directory) reject='ext4 directory block checksum or structure invalid' ;;
  ext4-default-rw-external-invalid) reject='invalid external journal: Invalid argument' ;;
esac
if [[ $checks == recovery && $profile != ext3-replay* && $profile != ext4-replay* ]]; then
  printf 'HURD_BOOT_CHECKS=recovery requires an ext3 or ext4 journal replay profile\n' >&2
  exit 2
fi
if [[ $checks == recovery ]]; then
  root_mode=readonly
fi
if [[ -n $device_probe ]]; then
  if [[ $root_device != initrd || -n $reject ]]; then
    printf 'HURD_BOOT_DEVICE_PROBE requires an initrd and a bootable profile\n' >&2
    exit 2
  fi
  device_probe=$(realpath -e -- "$device_probe")
fi

kernel_args=-v
if [[ $all_slots == 1 || ( $static_boot == yes && $cpus != 1 ) ]]; then
  kernel_args+=' mach-smp=default'
fi
case "$arch" in
  i386|x86_64)
    machine=(-machine pc -accel "${HURD_BOOT_X86_ACCEL:-tcg}" -display none -serial stdio -nic none)
    kernel_args+=' console=com0'
    memory=512M ;;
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
mkdir -p "$root"/{dev,etc,hurd,lib,libexec,servers,tmp,usr} "$modules"
ln -s ../libexec "$root/usr/libexec"
chmod 1777 "$root/tmp"

if [[ $static_boot == yes ]]; then
  install "$probe" "$root/hurd/startup"
  install "$static_exec" "$modules/exec.static"
  if [[ $cpus != 1 ]]; then
    printf '%s\n' "$cpus" > "$root/etc/boot-storage-cpus"
  fi
  if [[ $checks == recovery ]]; then
    touch "$root/etc/boot-storage-recovery"
    if [[ -n $feature_replay ]]; then
      printf '%s\n' "$features" > "$root/etc/boot-storage-feature-recovery"
    fi
  fi
  if [[ $crash_test == yes ]]; then
    touch "$root/etc/boot-storage-crash"
  fi
  if [[ $profile == ext4-default-csum-crash*-osync ]]; then
    touch "$root/etc/boot-storage-osync"
  fi
  case "$profile" in
    ext4-default-rw*|ext4-default-csum-crash*) touch "$root/etc/boot-storage-ext4-writable" ;;
    ext4-default*) touch "$root/etc/boot-storage-ext4" ;;
  esac
else
  for server in auth exec proc startup term; do
    install "$hurd_stage/hurd/$server" "$root/hurd/"
  done
  install "$hurd_stage/libexec/console-run" "$root/libexec/"
  install "$probe" "$root/libexec/runsystem"
fi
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
if [[ $static_boot == no ]]; then
  for library in "$sysroot"/lib/*.so.* "$sysroot"/usr/lib/*.so.* \
                 "$hurd_stage"/lib/*.so.*; do
    install "$library" "$root/lib/"
  done
  install "$root/lib/$loader" "$modules/ld.so.1"
fi
install "$hurd_stage/hurd/ext2fs.static" "$modules/ext2fs.static"
if [[ $root_device == rumpdisk ]]; then
  for server in pci-arbiter acpi rumpdisk; do
    install "$hurd_stage/hurd/$server.static" "$modules/$server.static"
  done
fi

printf '%s %s %s' "$filesystem" "$root_mode" "$checks" > "$root/etc/boot-core-filesystem"
if [[ $profile == ext4-default* ]]; then
  printf ' checksummed' >> "$root/etc/boot-core-filesystem"
  mkdir "$root/etc/boot-core-indexed"
  for ((entry=0; entry < 160; entry++)); do
    printf -v name 'entry-%03d-abcdefghijklmnopqrstuvwxyz0123456789' "$entry"
    touch "$root/etc/boot-core-indexed/$name"
  done
  if [[ $profile == ext4-default-rw-1k-indexed ]]; then
    long_entries=()
    printf -v suffix '%0230d' 0
    for ((entry=0; entry < 640; entry++)); do
      printf -v name 'long-%03d-%s' "$entry" "$suffix"
      long_entries+=("$root/etc/boot-core-indexed/$name")
    done
    touch "${long_entries[@]}"
  fi
  touch "$root/etc/boot-core-inline-xattr" "$root/etc/boot-core-block-xattr"
  printf '/hurd/null\0' > "$workdir/inline-xattr"
  {
    cat "$workdir/inline-xattr"
    printf '%756s' '' | tr ' ' Z
    printf '\0'
  } > "$workdir/block-xattr"
fi
if [[ $profile == ext4-default-inline* ]]; then
  printf 'small inline body\n' > "$root/etc/boot-core-inline-body"
  printf '%s' '0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789abcdefghijklmnopqrstuvwxyz' \
    > "$root/etc/boot-core-inline-tail"
  touch "$root/etc/boot-storage-inline"
  if [[ $profile == ext4-default-inline-invalid ]]; then
    touch "$root/etc/boot-storage-inline-invalid"
  fi
fi
if [[ $profile == ext4-default-bigalloc* ]]; then
  touch "$root/etc/boot-storage-bigalloc"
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
if [[ $profile == ext4-replay-default-orphan-* && $profile != ext4-replay-default-orphan-empty ]]; then
  cp --sparse=always "$root/etc/boot-core-sparse" "$root/etc/boot-orphan-linked"
  cp --sparse=always "$root/etc/boot-core-sparse" "$root/etc/boot-orphan-unlinked"
  head -c 4107 "$root/etc/boot-orphan-linked" > "$workdir/orphan-linked.expected"
fi
if [[ $profile == ext4-mixed ]]; then
  for block in 12 1036; do
    printf 'extent fixture\n' | dd of="$root/etc/boot-core-sparse" bs=4096 \
      seek="$block" conv=notrunc status=none
  done
fi

root_mb=$(du -sm "$root" | cut -f1)
image=root.$filesystem
size_mb=$((root_mb + 12))
if [[ $profile == ext4-replay-default* && $size_mb -lt 132 ]]; then
  size_mb=132
fi
truncate -s "${size_mb}M" "$modules/$image"
creator=hurd
inode_size=128
case "$profile" in
  ext4-unsupported-*|ext4-default*|ext4-replay-default*|ext4-mixed|ext4-dirty|ext4-bad-super-checksum|ext4-bad-group-checksum)
    creator=linux
    inode_size=256 ;;
esac
feature_options=()
if [[ -n $features ]]; then feature_options=(-O "$features"); fi
mke2fs -q -F -t "$filesystem" -o "$creator" -I "$inode_size" -b "$fs_block_size" \
    "${feature_options[@]}" "${cluster_options[@]}" \
    -d "$root" "$modules/$image"
journal_image=
fsck_journal=()
if [[ $profile == *-external* ]]; then
  journal_image="$workdir/journal.raw"
  truncate -s 16M "$journal_image"
  mke2fs -q -F -b "$fs_block_size" -O journal_dev "$journal_image"
  root_uuid=$(blkid -p -s UUID -o value "$modules/$image")
  journal_uuid=$(blkid -p -s UUID -o value "$journal_image")
  debugfs -w -f - "$modules/$image" > "$workdir/attach-journal.log" 2>&1 <<EOF
set_super_value journal_uuid $journal_uuid
feature has_journal
EOF
  python3 - "$journal_image" "$fs_block_size" "$root_uuid" <<'PY'
import struct
import sys
import uuid

block_size = int(sys.argv[2])
offset = (1024 // block_size + 1) * block_size
with open(sys.argv[1], "r+b") as image:
    image.seek(offset)
    header = bytearray(image.read(1024))
    if struct.unpack_from(">II", header) != (0xC03B3998, 4):
        raise SystemExit("Expected an external JBD2 v2 superblock")
    struct.pack_into(">I", header, 0x40, 1)
    header[0x100:0x110] = uuid.UUID(sys.argv[3]).bytes
    image.seek(offset)
    image.write(header)
PY
  fsck_journal=(-j "$journal_image")
fi
if [[ $profile == ext4-replay-default-orphan-tree ]]; then
  inode=$(dumpe2fs -h "$modules/$image" 2>/dev/null | awk '/^Orphan file inode:/ {print $NF}')
  [[ $inode =~ ^[1-9][0-9]*$ ]]
  read -r inode_block inode_offset < <(debugfs -R "imap <$inode>" "$modules/$image" 2>/dev/null |
    awk '/located at block/ {sub(/,$/, "", $4); print $4, $6}')
  leaf=$(debugfs -R find_free_block "$modules/$image" 2>/dev/null |
    awk '/^Free blocks found:/ {print $4}')
  [[ $inode_block =~ ^[1-9][0-9]*$ && $inode_offset =~ ^0x[0-9a-fA-F]+$ && $leaf =~ ^[1-9][0-9]*$ ]]
  debugfs -w -R "setb $leaf" "$modules/$image" > "$workdir/orphan-tree.log" 2>&1
  python3 - "$modules/$image" "$inode" "$inode_block" "$inode_offset" "$leaf" <<'PY'
import struct
import sys

def crc32c(seed, data):
    for byte in data:
        seed ^= byte
        for bit in range(8):
            seed = (seed >> 1) ^ (0x82F63B78 if seed & 1 else 0)
    return seed

inum, inode_block, inode_offset, leaf = (int(value, 0) for value in sys.argv[2:])
offset = inode_block * 4096 + inode_offset
with open(sys.argv[1], "r+b") as image:
    image.seek(1024)
    sb = image.read(1024)
    incompat, = struct.unpack_from("<I", sb, 0x60)
    seed = (struct.unpack_from("<I", sb, 0x270)[0] if incompat & 0x2000
            else crc32c(0xFFFFFFFF, sb[0x68:0x78]))
    image.seek(offset)
    inode = bytearray(image.read(256))
    seed = crc32c(seed, struct.pack("<I", inum) + inode[0x64:0x68])
    magic, count, capacity, depth, generation = struct.unpack_from("<4HI", inode, 40)
    if magic != 0xF30A or not 0 < count <= capacity == 4 or depth != 0:
        raise SystemExit("Expected an inline orphan file extent tree")
    node = bytearray(4096)
    leaf_capacity = (len(node) - 12) // 12
    struct.pack_into("<4HI", node, 0, magic, count, leaf_capacity, 0, generation)
    end = 12 + count * 12
    node[12:end] = inode[52:40 + end]
    tail = 12 + leaf_capacity * 12
    struct.pack_into("<I", node, tail, crc32c(seed, node[:tail]))
    image.seek(leaf * 4096)
    image.write(node)
    inode[40:100] = bytes(60)
    struct.pack_into("<4HI", inode, 40, magic, 1, capacity, 1, generation)
    struct.pack_into("<IIHH", inode, 52, 0, leaf, 0, 0)
    sectors, = struct.unpack_from("<I", inode, 28)
    struct.pack_into("<I", inode, 28, sectors + 8)
    struct.pack_into("<H", inode, 0x7C, 0)
    struct.pack_into("<H", inode, 0x82, 0)
    checksum = crc32c(seed, inode)
    struct.pack_into("<H", inode, 0x7C, checksum & 0xFFFF)
    struct.pack_into("<H", inode, 0x82, checksum >> 16)
    image.seek(offset)
    image.write(inode)
PY
  fsck_status=0
  e2fsck -fp -E no_optimize_extents "$modules/$image" >> "$workdir/orphan-tree.log" 2>&1 || fsck_status=$?
  [[ $fsck_status == 0 || $fsck_status == 1 ]]
  e2fsck -fn -E no_optimize_extents "$modules/$image" >> "$workdir/orphan-tree.log" 2>&1
  debugfs -R "stat <$inode>" "$modules/$image" 2>> "$workdir/orphan-tree.log" |
    grep -F "(ETB0):$leaf," >> "$workdir/orphan-tree.log"
fi
set_journal_features () {
  local journal_block journal_path=${journal_image:-$modules/$image}
  if [[ -n $journal_image ]]; then
    journal_block=$((1024 / fs_block_size + 1))
  else
    journal_block=$(debugfs -R 'bmap <8> 0' "$journal_path" 2>/dev/null)
  fi
  [[ $journal_block =~ ^[1-9][0-9]*$ ]]
  python3 - "$journal_path" "$journal_block" "$1" "$fs_block_size" <<'PY'
import struct
import sys

expected_size = int(sys.argv[4])
offset = int(sys.argv[2]) * expected_size
with open(sys.argv[1], "r+b") as image:
    image.seek(offset)
    header = bytearray(image.read(1024))
    magic, kind = struct.unpack_from(">II", header)
    block_size, _, _, _, start, _, compat, incompat = struct.unpack_from(
        ">8I", header, 12
    )
    if (magic, kind, block_size, start, compat) != (0xC03B3998, 4, expected_size, 0, 0) or (
        incompat & ~3
    ):
        raise SystemExit("Expected an empty, unchecksummed journal")
    features = int(sys.argv[3], 0)
    struct.pack_into(">I", header, 40, incompat | features)
    if features & 0x10:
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
}
if [[ $crash_test == yes ]]; then
  set_journal_features 0x13
fi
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
  ext4-replay-default-inline*|ext4-replay-default-bigalloc*)
    case "$features" in
      inline_data) printf '%s' '0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWX' > "$workdir/feature-payload" ;;
      bigalloc) head -c 4096 /dev/zero | tr '\0' R > "$workdir/feature-payload" ;;
    esac
    cp --reflink=auto --sparse=always "$modules/$image" "$workdir/checkpointed.ext4"
    (
      cd "$workdir"
      debugfs -w -R 'write feature-payload /etc/replayed-feature' checkpointed.ext4
      debugfs -R 'stat /etc/replayed-feature' checkpointed.ext4
    ) > "$workdir/checkpointed.log" 2>&1
    if [[ $features == inline_data ]]; then
      grep -Fq 'Size of inline data:' "$workdir/checkpointed.log"
    else
      grep -Fxq 'EXTENTS:' "$workdir/checkpointed.log"
    fi
    bitmap_targets=$(dumpe2fs -g "$modules/$image" 2>/dev/null |
      awk -F: '$1 ~ /^[0-9]+$/ { print $5 }' | paste -sd,)
    targets=$(python3 - "$modules/$image" "$workdir/checkpointed.ext4" \
      "$workdir/feature-transaction" "$fs_block_size" "$bitmap_targets" "$feature_replay" <<'PY'
import sys

source, checkpoint, payload, size_arg, bitmaps_arg, profile = sys.argv[1:]
size = int(size_arg)
bitmaps = set(map(int, bitmaps_arg.split(",")))
targets = []
bitmap_written = False
with open(source, "rb") as before, open(checkpoint, "rb") as after, open(payload, "wb") as log:
    for block, original in enumerate(iter(lambda: before.read(size), b"")):
        updated = after.read(size)
        if original == updated or block <= 1024 // size:
            continue
        if block in bitmaps:
            if profile == "bigalloc-bad-bitmap" and not bitmap_written:
                updated = bytes([updated[0] ^ 1]) + updated[1:]
            bitmap_written = True
        log.write(updated)
        targets.append(block)
if not targets or (profile.startswith("bigalloc") and not bitmap_written):
    raise SystemExit("Missing feature allocation in checkpointed image")
print(",".join(map(str, targets)))
PY
    )
    rm -- "$workdir/checkpointed.ext4"
    set_journal_features 0x13
    (
      cd "$workdir"
      printf 'journal_open\njournal_write -b %s feature-transaction\njournal_close\n' "$targets" |
        debugfs -w -f - "modules/$image"
      debugfs -R logdump "modules/$image"
    ) > "$workdir/journal-fixture.log" 2>&1
    grep -Fq 'commit block' "$workdir/journal-fixture.log"
    if [[ $feature_replay == inline-orphan ]]; then
      orphan_inode=$(debugfs -R 'stat /etc/boot-core-sparse' "$modules/$image" 2>/dev/null |
        awk '/^Inode:/ {print $2}')
      [[ $orphan_inode =~ ^[1-9][0-9]*$ ]]
      debugfs -w -R "set_super_value last_orphan $orphan_inode" "$modules/$image" \
        >> "$workdir/journal-fixture.log" 2>&1
    fi
    if [[ $replay_success == yes ]]; then
      cp --reflink=auto --sparse=always "$modules/$image" "$workdir/e2fsck-feature.ext4"
      recovery_status=0
      e2fsck -fy "$workdir/e2fsck-feature.ext4" > "$workdir/e2fsck-feature.log" 2>&1 || recovery_status=$?
      (( recovery_status <= 1 ))
      grep -Fq 'recovering journal' "$workdir/e2fsck-feature.log"
      debugfs -R 'cat /etc/replayed-feature' "$workdir/e2fsck-feature.ext4" \
        > "$workdir/e2fsck-feature.actual" 2>> "$workdir/e2fsck-feature.log"
      cmp "$workdir/feature-payload" "$workdir/e2fsck-feature.actual"
      rm -- "$workdir/e2fsck-feature.ext4"
    fi ;;
  ext4-default-bigalloc*)
    unwritten_block=$((49152 / fs_block_size))
    debugfs -w -f - "$modules/$image" <<EOF
fallocate /etc/boot-core-sparse $unwritten_block $unwritten_block
set_inode_field /etc/boot-core-sparse size $((49152 + fs_block_size))
EOF
    ;;
  ext4|ext4-default*|ext4-bad-super-checksum|ext4-bad-group-checksum)
    unwritten_block=$((4096 / fs_block_size))
    debugfs -w -R "fallocate /etc/boot-core-sparse $unwritten_block $unwritten_block" "$modules/$image" ;;
  ext3-dirty|ext3-replay*|ext4-dirty|ext4-replay*)
    target_block=$(debugfs -R 'bmap /etc/boot-core-sparse 0' "$modules/$image" 2>/dev/null)
    [[ $target_block =~ ^[1-9][0-9]*$ ]]
    truncate -s 4096 "$workdir/journal-payload"
    printf 'replayed block\n' |
      dd of="$workdir/journal-payload" conv=notrunc status=none
    if [[ $profile == ext4-replay-default-bad-bitmap ]]; then
      target_block=$(dumpe2fs -g "$modules/$image" 2>/dev/null | awk -F: '$1 == 0 { print $5 }')
      [[ $target_block =~ ^[1-9][0-9]*$ ]]
      dd if="$modules/$image" of="$workdir/journal-payload" bs=4096 \
        skip="$target_block" count=1 status=none
      checksum_byte=$(od -An -tu1 -N1 -j 1 "$workdir/journal-payload")
      printf '%b' "\\$(printf '%03o' "$((checksum_byte ^ 1))")" |
        dd of="$workdir/journal-payload" bs=1 seek=1 conv=notrunc status=none
    fi
    if [[ $profile == ext4-replay-csum* || $profile == ext4-replay-default* || $profile == ext4-replay-64bit ]]; then
      if [[ $profile == ext4-replay-default-journal-target ]]; then
        target_block=$(debugfs -R 'bmap <8> 0' "$modules/$image" 2>/dev/null)
        [[ $target_block =~ ^[1-9][0-9]*$ ]]
      fi
      case "$profile" in
        ext4-replay-64bit) set_journal_features 0x02 ;;
        ext4-replay-csum-64bit|ext4-replay-default*) set_journal_features 0x13 ;;
        *) set_journal_features 0x10 ;;
      esac
    fi
    if [[ $profile == ext4-replay-csum-64bit ]]; then
      revoked_block=$(debugfs -R 'bmap /etc/boot-core-sparse 2' "$modules/$image" 2>/dev/null)
      [[ $revoked_block =~ ^[1-9][0-9]*$ && $revoked_block != "$target_block" ]]
      dd if="$modules/$image" of="$workdir/revoked-original.bin" bs=4096 \
        skip="$revoked_block" count=1 status=none
      ! cmp -s "$workdir/revoked-original.bin" "$workdir/journal-payload" || exit 1
    fi
    if [[ $profile == ext4-replay-default-orphan-empty-log ]]; then
      dd if="$workdir/journal-payload" of="$modules/$image" bs=4096 \
        seek="$target_block" count=1 conv=notrunc status=none
    else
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
          if [[ $profile == ext3-replay-invalid || $profile == ext4-replay-csum-invalid ||
                $profile == ext4-replay-default-invalid ]]; then
            printf 'journal_write -b %s journal-payload\n' "$target_block"
          fi
          printf 'journal_close\n'
        } | debugfs -w -f - "modules/$image"
        debugfs -R logdump "modules/$image"
      ) > "$workdir/journal-fixture.log" 2>&1
      grep -Fq 'commit block' "$workdir/journal-fixture.log"
    fi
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
if [[ $profile == ext4-replay-default-orphan-* ]]; then
  debugfs -w -R 'feature orphan_present' "$modules/$image" > "$workdir/orphan.log" 2>&1
  if [[ $profile != ext4-replay-default-orphan-empty ]]; then
    orphan_inode=$(dumpe2fs -h "$modules/$image" 2>/dev/null |
      awk '/^Orphan file inode:/ { print $NF }')
    [[ $orphan_inode =~ ^[1-9][0-9]*$ ]]
    orphan_block=$(debugfs -R "bmap <$orphan_inode> 0" "$modules/$image" 2>/dev/null)
    orphan_generation=$(debugfs -R "stat <$orphan_inode>" "$modules/$image" 2>/dev/null |
      awk '/^Generation:/ { print $2 }')
    active_inode=$(debugfs -R 'stat /etc/boot-orphan-linked' "$modules/$image" 2>/dev/null |
      awk '/^Inode:/ { print $2 }')
    unlinked_inode=$(debugfs -R 'stat /etc/boot-orphan-unlinked' "$modules/$image" 2>/dev/null |
      awk '/^Inode:/ { print $2 }')
    [[ $orphan_block =~ ^[1-9][0-9]*$ && $orphan_generation =~ ^[0-9]+$ &&
       $active_inode =~ ^[1-9][0-9]*$ && $unlinked_inode =~ ^[1-9][0-9]*$ ]]
    {
      printf 'set_inode_field <%s> size 4107\n' "$active_inode"
      printf 'unlink /etc/boot-orphan-unlinked\n'
      printf 'set_inode_field <%s> links_count 0\n' "$unlinked_inode"
      if [[ $profile == ext4-replay-default-orphan-cycle ]]; then
        printf 'set_super_value last_orphan %s\n' "$active_inode"
        printf 'set_inode_field <%s> dtime %s\n' "$active_inode" "$active_inode"
      fi
    } | debugfs -w -f - "$modules/$image" >> "$workdir/orphan.log" 2>&1
    python3 - "$modules/$image" "${profile##*-}" "$orphan_inode" "$orphan_generation" \
      "$orphan_block" "$active_inode" "$unlinked_inode" <<'PY'
import struct
import sys

def crc32c(seed, data):
    for byte in data:
        seed ^= byte
        for bit in range(8):
            seed = (seed >> 1) ^ (0x82F63B78 if seed & 1 else 0)
    return seed

profile = sys.argv[2]
inum, generation, block, active_inode, unlinked_inode = map(int, sys.argv[3:])
with open(sys.argv[1], "r+b") as image:
    image.seek(1024)
    superblock = image.read(1024)
    incompat, = struct.unpack_from("<I", superblock, 0x60)
    seed = (struct.unpack_from("<I", superblock, 0x270)[0] if incompat & 0x2000
            else crc32c(0xFFFFFFFF, superblock[0x68:0x78]))
    seed = crc32c(seed, struct.pack("<IIQ", inum, generation, block))
    image.seek(block * 4096)
    data = bytearray(image.read(4096))
    magic, checksum = struct.unpack_from("<II", data, 4088)
    if any(data[:4088]) or magic != 0x0B10CA04 or checksum != crc32c(seed, data[:4088]):
        raise SystemExit("Expected a valid empty orphan block")
    first = {"invalid": 0xFFFFFFFF, "cycle": 0}.get(profile, active_inode)
    second = active_inode if profile == "duplicate" else unlinked_inode
    struct.pack_into("<II", data, 0, first, second)
    checksum = crc32c(seed, data[:4088]) ^ (profile == "checksum")
    struct.pack_into("<I", data, 4092, checksum)
    image.seek(block * 4096)
    image.write(data)
PY
  fi
fi
if [[ $profile == ext4-default* ]]; then
  (
    cd "$workdir"
    debugfs -w -f - "modules/$image" <<'EOF'
ea_set -f inline-xattr /etc/boot-core-inline-xattr gnu.translator
ea_set -f block-xattr /etc/boot-core-block-xattr gnu.translator
stat /etc/boot-core-inline-xattr
stat /etc/boot-core-block-xattr
EOF
  ) > "$workdir/xattr-fixtures.log" 2>&1
  case "$profile" in
    ext4-default-rw*|ext4-default-csum-crash*)
      debugfs -w -f - "$modules/$image" > "$workdir/indirect-fixture.log" 2>&1 <<'EOF'
cd /etc
mknod boot-core-indirect p
set_inode_field boot-core-indirect mode 0100644
stat boot-core-indirect
EOF
      grep -Eq 'Type: regular[[:space:]]+Mode:  0644[[:space:]]+Flags: 0x0$' \
        "$workdir/indirect-fixture.log" ;;
  esac
  mapfile -t xattr_blocks < <(sed -n 's/^File ACL: \([0-9]*\).*/\1/p' "$workdir/xattr-fixtures.log")
  [[ ${#xattr_blocks[@]} == 2 && ${xattr_blocks[0]} == 0 && ${xattr_blocks[1]} != 0 ]]
  rebuild_status=0
  e2fsck -fyD "${fsck_journal[@]}" "$modules/$image" > "$workdir/index-rebuild.log" 2>&1 || rebuild_status=$?
  if ((rebuild_status > 1)); then
    cat "$workdir/index-rebuild.log" >&2
    exit "$rebuild_status"
  fi
  debugfs -R 'htree_dump /etc/boot-core-indexed' "$modules/$image" > "$workdir/htree.log" 2>&1
  grep -Fq 'Root node dump:' "$workdir/htree.log"
  if [[ $profile == ext4-default-rw-1k-indexed ]]; then
    grep -Eq 'Indirect levels:[[:space:]]+1$' "$workdir/htree.log"
  fi
fi
if [[ $profile == ext4-default-inline* ]]; then
  inline_inode=$(debugfs -R 'stat /etc/boot-core-inline-tail' "$modules/$image" 2>/dev/null |
    sed -n 's/^Inode: \([0-9]*\).*/\1/p')
  [[ $inline_inode =~ ^[1-9][0-9]*$ ]]
  python3 - "$workdir/inline-dir-tail" "$inline_inode" <<'PY'
import struct
import sys

name = b'tail-entry'
record = struct.pack('<IHBB', int(sys.argv[2]), 24, len(name), 1)
with open(sys.argv[1], 'wb') as out:
    out.write(record + name.ljust(16, b'\0'))
PY
  (
    cd "$workdir"
    debugfs -w -f - "modules/$image" <<'EOF'
mkdir /etc/boot-core-inline-dir
write /dev/null /etc/boot-core-inline-dir/first
ea_set -f inline-dir-tail /etc/boot-core-inline-dir system.data
set_inode_field /etc/boot-core-inline-dir size 84
set_inode_field /etc/boot-core-inline-tail links_count 2
stat /etc/boot-core-inline-dir
stat /etc/boot-core-inline-tail
stat /etc/boot-core-inline-body
EOF
  ) > "$workdir/inline-fixture.log" 2>&1
  [[ $(grep -c 'Flags: 0x10000000$' "$workdir/inline-fixture.log") == 3 ]]
  grep -Fq 'system.data (24)' "$workdir/inline-fixture.log"
  grep -Fq 'system.data (38)' "$workdir/inline-fixture.log"
  grep -Fq 'system.data (0)' "$workdir/inline-fixture.log"
  if [[ $profile == ext4-default-inline-invalid ]]; then
    e2fsck -fn "$modules/$image" > "$workdir/inline-fixture-fsck.log" 2>&1
    debugfs -w -R 'set_inode_field /etc/boot-core-inline-body size 61' "$modules/$image" \
      > "$workdir/inline-corruption.log" 2>&1
  fi
fi
if [[ $profile == ext4-default-rw-external-invalid ]]; then
  dd if=/dev/zero of="$journal_image" bs=1 count=16 \
    seek="$(((1024 / fs_block_size + 1) * fs_block_size + 256))" conv=notrunc status=none
fi
if [[ $profile == ext4-default-1k-bad-directory ]]; then
  directory_block=$(debugfs -R 'bmap /etc/boot-core-indexed 1' "$modules/$image" 2>/dev/null)
  [[ $directory_block =~ ^[1-9][0-9]*$ ]]
  python3 - "$modules/$image" "$directory_block" "$fs_block_size" <<'PY'
import sys

with open(sys.argv[1], 'r+b') as image:
    checksum_end = (int(sys.argv[2]) + 1) * int(sys.argv[3]) - 1
    image.seek(checksum_end)
    byte = image.read(1)[0]
    image.seek(checksum_end)
    image.write(bytes([byte ^ 1]))
PY
fi
{
  dumpe2fs -h "$modules/$image"
  debugfs -R 'stat /etc/boot-core-sparse' "$modules/$image"
  debugfs -R 'extents /etc/boot-core-sparse' "$modules/$image"
} > "$workdir/filesystem.log" 2>&1
case "$profile" in
  ext4-replay-default-orphan-empty-log)
    grep -Eq '^Filesystem features:.*[[:space:]]orphan_present([[:space:]]|$)' \
      "$workdir/filesystem.log"
    ! grep -Eq '^Filesystem features:.*[[:space:]]needs_recovery([[:space:]]|$)' \
      "$workdir/filesystem.log" || exit 1 ;;
  ext3-dirty|ext3-replay*|ext4-dirty|ext4-replay*)
    grep -Eq '^Filesystem features:.*[[:space:]]needs_recovery([[:space:]]|$)' \
      "$workdir/filesystem.log" ;;
  ext4-default*|ext4-bad-super-checksum|ext4-bad-group-checksum)
    for feature in extent 64bit metadata_csum; do
      grep -Eq "^Filesystem features:.*[[:space:]]$feature([[:space:]]|$)" \
        "$workdir/filesystem.log"
    done ;;&
  ext4|ext4-default*|ext4-bad-super-checksum|ext4-bad-group-checksum)
    grep -Fq '(ETB0)' "$workdir/filesystem.log"
    grep -Eq 'Uninit|uninit' "$workdir/filesystem.log" ;;
esac
if [[ $profile == ext4-replay-csum* || $profile == ext4-replay-default* ]]; then
  grep -Eq '^Journal features:.*[[:space:]]journal_checksum_v3([[:space:]]|$)' \
    "$workdir/filesystem.log"
fi
if [[ $profile == ext4-replay-default* ]]; then
  for feature in extent 64bit flex_bg metadata_csum; do
    grep -Eq "^Filesystem features:.*[[:space:]]$feature([[:space:]]|$)" \
      "$workdir/filesystem.log"
  done
fi
if [[ $profile == ext4-replay-csum-64bit || $profile == ext4-replay-64bit ]]; then
  grep -Eq '^Journal features:.*[[:space:]]journal_64bit([[:space:]]|$)' \
    "$workdir/filesystem.log"
fi
if [[ $profile == ext4-replay-csum-64bit ]]; then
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
if [[ $profile == ext4-replay-csum-invalid || $profile == ext4-replay-default-invalid ]]; then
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
  elif [[ $root_device == rumpdisk ]]; then
    root_name=wd0
  else
    root_name=vd0
    if [[ -n $partition_table ]]; then
      root_name=vd0s1
    fi
  fi
  if [[ $static_boot == yes && $x86 == no ]]; then
    printf '%s\n' '/hurd/exec.static $(exec-task=task-create)'
  elif [[ $static_boot == no ]]; then
    printf '/lib/%s %s\n' "$loader" '/hurd/exec $(exec-task=task-create)'
  fi
  mount_option=
  if [[ $profile == ext3-replay* || $profile == ext4-replay* ]]; then
    mount_option=' --replay-journal'
    if [[ $root_mode == readonly ]]; then
      mount_option+='=readonly'
    fi
  elif [[ $root_mode == readonly && $profile != ext4-default-inline* &&
          $profile != ext4-default-bigalloc* ]]; then
    mount_option=' --readonly'
  fi
  if [[ -n $journal_image ]]; then
    if [[ $root_device == rumpdisk ]]; then
      mount_option+=' --journal-store=device:wd1'
    else
      mount_option+=' --journal-store=device:vd1'
    fi
  fi
  if [[ $root_device == rumpdisk ]]; then
    printf '%s\n' \
      '/hurd/pci-arbiter.static --host-priv-port=${host-port} --device-master-port=${device-port} --next-task=${acpi-task} $(pci-task=task-create) $(task-resume)' \
      '/hurd/acpi.static --next-task=${disk-task} $(acpi-task=task-create)' \
      '/hurd/rumpdisk.static --next-task=${fs-task} $(disk-task=task-create)'
    printf '/hurd/ext2fs.static --multiboot-command-line=${kernel-command-line} --exec-server-task=${exec-task}%s -T typed device:%s $(fs-task=task-create)\n' "$mount_option" "$root_name"
    printf '%s\n' '/hurd/exec.static $(exec-task=task-create)'
  else
    printf '/hurd/ext2fs.static --multiboot-command-line=${kernel-command-line} --host-priv-port=${host-port} --device-master-port=${device-port} --exec-server-task=${exec-task} --kernel-task=${kernel-task}%s -T typed device:%s $(task-create) $(task-resume)\n' "$mount_option" "$root_name"
  fi
} > "$modules/boot.script"

members=(boot.script)
if [[ $root_device == initrd ]]; then
  members+=("$image")
fi
if [[ $static_boot == yes ]]; then
  members+=(exec.static)
else
  members+=(ld.so.1)
fi
members+=(ext2fs.static)
build_boot_modules () (
  cd "$modules"
  if [[ $x86 == yes ]]; then
    local iso_dir="$workdir/iso" script_line module
    local -a words
    mkdir -p -- "$iso_dir/boot/grub"
    cp -- "$kernel" "$iso_dir/boot/gnumach"
    {
      printf 'set timeout=0\nmultiboot /boot/gnumach %s root=device:wd0\n' "$kernel_args"
      while IFS= read -r script_line; do
        read -ra words <<< "$script_line"
        module=${words[0]##*/}
        cp -- "$module" "$iso_dir/boot/$module"
        printf 'module /boot/%s %s' "$module" "${module%.static}"
        printf " '%s'" "${words[@]:1}"
        printf '\n'
      done < boot.script
      printf 'boot\n'
    } > "$iso_dir/boot/grub/grub.cfg"
    grub-mkrescue -d "${GRUB_PC_MODULES:-/usr/lib/grub/i386-pc}" \
      -o "$workdir/boot.iso" "$iso_dir" > "$workdir/grub.log" 2>&1
    return
  fi
  printf '%s\n' "${members[@]}" |
    cpio --quiet --create --format=newc > "$workdir/boot.cpio"
)
build_boot_modules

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
    i386|x86_64) disk+=(-device "ide-hd,drive=$id,bus=ide.0") ;;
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
  journal_digest=
  if [[ -n $journal_image ]]; then
    attach_disk journal "$journal_image"
    if [[ -n $reject ]]; then
      journal_digest=$(sha256sum < "$journal_image")
    fi
  fi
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
crash_stopped=no
qemu=(timeout "${HURD_BOOT_TIMEOUT:-25s}" "qemu-system-$emulator" "${machine[@]}"
      -m "$memory" -smp "$cpus" -monitor none -no-reboot)
if [[ $x86 == yes ]]; then
  qemu+=(-cdrom "$workdir/boot.iso" -boot d)
elif [[ -z $firmware_boot ]]; then
  qemu+=(-kernel "$kernel" -append "$kernel_args" -initrd "$workdir/boot.cpio")
fi
qemu+=("${disk[@]}")
if [[ $crash_test == yes ]]; then
  "${qemu[@]}" > "$workdir/serial.log" 2>&1 &
  qemu_pid=$!
  while kill -0 "$qemu_pid" 2>/dev/null; do
    if grep -Fq 'Hurd bootstrap storage journal committed' "$workdir/serial.log"; then
      if kill -KILL -- "-$qemu_pid" 2>/dev/null; then
        crash_stopped=yes
      fi
      break
    fi
    sleep 0.05
  done
  wait "$qemu_pid" 2>/dev/null || status=$?
elif [[ -n $device_probe ]]; then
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
if [[ $status != 0 && $status != 124 && ( $crash_stopped != yes || $status != 137 ) ]]; then
  exit "$status"
fi
if [[ $crash_test == yes && $crash_stopped != yes ]]; then
  printf 'QEMU did not reach the crash point before shutdown\n' >&2
  exit 1
fi
if [[ -n $firmware_boot ]] && ! grep -Fq "$firmware_handoff" "$workdir/serial.log"; then
  printf 'Missing firmware loader handoff for %s\n' "$firmware_boot" >&2
  exit 1
fi
if [[ $root_device != initrd ]]; then
  if [[ $root_device == rumpdisk ]]; then
    grep -Fq 'wd0: <QEMU HARDDISK>' "$workdir/serial.log"
  else
    grep -Fq 'vd0: VirtIO block' "$workdir/serial.log"
  fi
  if [[ -n $partition_table && $(slice_guard) != "$slice_guard_digest" ]]; then
    printf 'VirtIO root writes escaped the filesystem partition\n' >&2
    exit 1
  fi
  if [[ -n $disk_digest && $(sha256sum < "$disk_image") != "$disk_digest" ]]; then
    printf 'Read-only or rejected root image changed on disk\n' >&2
    exit 1
  fi
  if [[ -n $journal_digest && $(sha256sum < "$journal_image") != "$journal_digest" ]]; then
    printf 'Rejected external journal changed on disk\n' >&2
    exit 1
  fi
fi

if [[ -n $reject ]]; then
  if ! grep -Fq "$reject" "$workdir/serial.log" ||
     grep -Eq 'Hurd first user process:|Hurd bootstrap storage checks passed' "$workdir/serial.log"; then
    printf 'Missing expected filesystem rejection: %s\n' "$reject" >&2
    exit 1
  fi
  printf 'Boot test passed: %s (expected rejection)\n' "$profile"
  exit 0
fi
case "$profile" in
  ext3|ext3-1k|ext3-replay)
    if [[ $root_mode == writable ]]; then
      grep -Fq 'journaling enabled on' "$workdir/serial.log"
    fi ;;
  ext3-dirty)
    grep -Fq 'the journal needs recovery: read-only until e2fsck' "$workdir/serial.log"
    ! grep -Fq 'journaling enabled on' "$workdir/serial.log" || exit 1 ;;
  ext3-no-flush)
    grep -Fq 'mounted read-only because the store cannot flush the journal' "$workdir/serial.log"
    ! grep -Fq 'journaling enabled on' "$workdir/serial.log" || exit 1 ;;
  ext3-unsupported-journal)
    grep -Fq 'mounted read-only because the journal uses an unsupported format' "$workdir/serial.log"
    ! grep -Fq 'journaling enabled on' "$workdir/serial.log" || exit 1 ;;
  ext4-default-rw*|ext4-default-csum-crash*)
    grep -Fq 'journaling enabled on' "$workdir/serial.log" ;;
esac

required=()
if [[ $static_boot == yes && $cpus != 1 ]]; then
  required+=("Hurd bootstrap storage: $cpus CPUs online")
fi
if [[ $checks == recovery ]]; then
  if [[ $profile != ext4-replay-default-orphan-empty-log ]] &&
     ! grep -Eq 'journal replay complete \([1-9][0-9]* transactions, [1-9][0-9]* blocks\)' "$workdir/serial.log"; then
    printf 'Missing successful journal replay in the guest\n' >&2
    exit 1
  fi
  if [[ $static_boot == yes ]]; then
    required+=('Hurd journal recovery mounted read-only')
  fi
elif [[ $checks == storage ]]; then
  if [[ $crash_test == yes ]]; then
    required+=('Hurd bootstrap storage journal committed')
    if [[ $profile == ext4-default-csum-crash*-osync ]]; then
      required+=('Hurd O_SYNC overwrite completed')
    fi
  else
    required+=('Hurd bootstrap storage checks passed')
  fi
else
  required+=('Hurd auth and uname passed' 'Hurd pthread and TLS passed'
             "Hurd first user process: GNU $arch pid=1 uid=0"
             "Hurd root filesystem passed: $filesystem ($root_mode)")
fi
if [[ $profile == ext4-default* ]]; then
  required+=('Hurd ext4 metadata passed')
fi
case "$profile" in
  ext4-default-inline*) required+=('Hurd ext4 inline data passed') ;;
  ext4-default-bigalloc*) required+=('Hurd ext4 bigalloc passed') ;;
esac
if [[ $profile == ext4-mixed ]]; then
  required+=('Hurd ext4 mixed mapping passed')
fi
if [[ $replay_success == yes && $checks != recovery ]]; then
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
  if [[ $crash_test == yes ]]; then
    dumpe2fs -h "$modules/$image" > "$workdir/dirty-superblock.log" 2>&1
    grep -Eq '^Filesystem features:.*[[:space:]]needs_recovery([[:space:]]|$)' \
      "$workdir/dirty-superblock.log"
    logdump=logdump
    journal_header="$workdir/dirty-superblock.log"
    recovery_journal=()
    if [[ -n $journal_image ]]; then
      journal_header="$workdir/dirty-journal.log"
      dumpe2fs -h "$journal_image" > "$journal_header" 2>&1
      logdump="logdump -f journal.raw"
      recovery_journal=(-j "$workdir/e2fsck-journal.raw")
      cp --reflink=auto --sparse=always "$journal_image" "${recovery_journal[1]}"
    fi
    grep -Eq '^Journal features:.*[[:space:]]journal_checksum_v3([[:space:]]|$)' \
      "$journal_header"
    (cd "$workdir"; debugfs -R "$logdump" "modules/$image") > "$workdir/journal-committed.log" 2>&1
    grep -Fq 'commit block' "$workdir/journal-committed.log"
    if [[ $filesystem == ext3 ]]; then
      grep -Fq 'revoke table' "$workdir/journal-committed.log"
    fi
    debugfs -R 'stat /tmp/boot-core-write' "$modules/$image" \
      > "$workdir/unreplayed-inode.log" 2>&1
    grep -Fq 'File not found by ext2_lookup' "$workdir/unreplayed-inode.log"
    replay_image="$workdir/e2fsck-replay.$filesystem"
    cp --reflink=auto --sparse=always "$modules/$image" "$replay_image"
    (
      cd "$modules"
      sed 's/ -T typed device:/ --replay-journal=readonly -T typed device:/' boot.script > boot.script.replay
      mv -- boot.script.replay boot.script
    )
    build_boot_modules
    status=0
    "${qemu[@]}" > "$workdir/hurd-replay.log" 2>&1 || status=$?
    if [[ $status != 0 && $status != 124 ]] ||
       ! grep -Fq 'journal replay complete' "$workdir/hurd-replay.log" ||
       ! grep -Fq 'recovered 2 orphan inode(s)' "$workdir/hurd-replay.log" ||
       ! grep -Fq 'Hurd journal recovery mounted read-only' "$workdir/hurd-replay.log"; then
      cat "$workdir/hurd-replay.log" >&2
      exit 1
    fi
    recovery_status=0
    e2fsck -y "${recovery_journal[@]}" "$replay_image" > "$workdir/e2fsck-replay.log" 2>&1 || recovery_status=$?
    if (( recovery_status > 1 )) || ! grep -Fq 'recovering journal' "$workdir/e2fsck-replay.log"; then
      cat "$workdir/e2fsck-replay.log" >&2
      exit 1
    fi
    if ! e2fsck -fn "${recovery_journal[@]}" "$replay_image" > "$workdir/e2fsck-after-replay.log" 2>&1; then
      cat "$workdir/e2fsck-after-replay.log" >&2
      exit 1
    fi
    debugfs -R 'cat /tmp/boot-core-write' "$replay_image" \
      > "$workdir/e2fsck-replay-data" 2> "$workdir/e2fsck-replay-data.log"
    printf 'synced fixture\n\0' | cmp - "$workdir/e2fsck-replay-data"
  fi
  if [[ $root_mode == writable ]]; then
    debugfs -R 'cat /tmp/boot-core-write' "$modules/$image" \
      > "$workdir/persisted.bin" 2> "$workdir/persisted.log"
    payload='extent fixture'
    if [[ $crash_test == yes ]]; then
      payload='synced fixture'
    fi
    if ! printf '%s\n\0' "$payload" | cmp - "$workdir/persisted.bin"; then
      printf 'Root filesystem write did not persist\n' >&2
      exit 1
    fi
  fi
  case "$profile" in
    ext4-default-rw*|ext4-default-csum-crash*)
      (cd "$workdir"; debugfs -R 'ea_get -f persisted-xattr /etc/boot-core-inline-xattr gnu.translator' \
        "modules/$image") > "$workdir/persisted-xattr.log" 2>&1
      cp "$workdir/block-xattr" "$workdir/expected-xattr"
      printf X | dd of="$workdir/expected-xattr" bs=1 seek="$(stat -c %s "$workdir/inline-xattr")" \
        conv=notrunc status=none
      cmp "$workdir/expected-xattr" "$workdir/persisted-xattr"
      debugfs -R 'ea_list /etc/boot-core-block-xattr' "$modules/$image" \
        > "$workdir/removed-xattr.log" 2>&1
      ! grep -Fq 'gnu.translator' "$workdir/removed-xattr.log" || exit 1
      debugfs -R 'cat /etc/boot-core-sparse' "$modules/$image" \
        > "$workdir/persisted-extents.bin" 2> "$workdir/persisted-extents.log"
      dd if="$workdir/persisted-extents.bin" bs=1 skip=4096 count=15 status=none |
        cmp <(printf 'extent fixture\n') -
      debugfs -R 'stat /etc/boot-core-indexed/renamed-entry' "$modules/$image" \
        > "$workdir/persisted-directory.log" 2>&1
      grep -Eq '^Inode: [1-9][0-9]*' "$workdir/persisted-directory.log"
      debugfs -R 'stat /etc/boot-core-indirect' "$modules/$image" \
        > "$workdir/persisted-indirect.log" 2>&1
      grep -Fq '(IND):' "$workdir/persisted-indirect.log"
      ! grep -Fq '(DIND):' "$workdir/persisted-indirect.log" || exit 1
      debugfs -R 'cat /etc/boot-core-indirect' "$modules/$image" \
        > "$workdir/persisted-indirect.bin" 2>> "$workdir/persisted-indirect.log"
      cmp <(printf 'indirect block\n\0') \
        <(dd if="$workdir/persisted-indirect.bin" bs="$fs_block_size" skip=12 status=none) ;;
  esac
  if [[ $replay_success == yes && -n $feature_replay ]]; then
    debugfs -R 'cat /etc/replayed-feature' "$modules/$image" \
      > "$workdir/replayed.bin" 2> "$workdir/replayed.log"
    cmp "$workdir/feature-payload" "$workdir/replayed.bin"
  elif [[ $replay_success == yes ]]; then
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
  if [[ $profile == ext4-replay-default-orphan-active ||
        $profile == ext4-replay-default-orphan-tree ||
        $profile == ext4-replay-default-orphan-empty-log ]]; then
    grep -Fq 'recovered 2 orphan file inode(s)' "$workdir/serial.log"
    debugfs -R 'cat /etc/boot-orphan-linked' "$modules/$image" \
      > "$workdir/orphan-linked.actual" 2>> "$workdir/orphan.log"
    cmp "$workdir/orphan-linked.expected" "$workdir/orphan-linked.actual"
    debugfs -R 'stat /etc/boot-orphan-linked' "$modules/$image" \
      > "$workdir/orphan-linked.stat" 2>> "$workdir/orphan.log"
    grep -Eq 'Blockcount: 16[[:space:]]*$' "$workdir/orphan-linked.stat"
    grep -Eq '^\(ETB0\):[0-9]+, \(0\):[0-9]+$' "$workdir/orphan-linked.stat"
    debugfs -R "testi <$unlinked_inode>" "$modules/$image" 2>> "$workdir/orphan.log" |
      grep -Fq 'is not in use'
    dd if="$modules/$image" bs=4096 skip="$orphan_block" count=1 status=none |
      cmp -n 4088 - /dev/zero
  fi
  if [[ $profile == ext4-replay-default-orphan-empty-log ]]; then
    recovered_digest=$(sha256sum < "$disk_image")
    status=0
    "${qemu[@]}" > "$workdir/orphan-reboot.log" 2>&1 || status=$?
    [[ $status == 0 || $status == 124 ]]
    grep -Fq 'Hurd journal recovery mounted read-only' "$workdir/orphan-reboot.log"
    [[ $(sha256sum < "$disk_image") == "$recovered_digest" ]]
  fi
  if [[ ( $root_mode == writable && $filesystem != ext2 ) || $replay_success == yes ]]; then
    dumpe2fs -h "$modules/$image" > "$workdir/superblock.log" 2>&1
    if grep -Eq '^Filesystem features:.*[[:space:]](needs_recovery|orphan_present)([[:space:]]|$)' \
      "$workdir/superblock.log"; then
      printf 'Filesystem still needs recovery after clean read-only remount\n' >&2
      exit 1
    fi
  fi
  case "$profile" in
    ext3-dirty|ext3-unsupported-journal|ext4-default-inline-invalid) ;;
    *) if ! e2fsck -fn "${fsck_journal[@]}" "$modules/$image" > "$workdir/fsck.log" 2>&1; then
         cat "$workdir/fsck.log" >&2
         exit 1
       fi ;;
  esac
fi
if [[ $result == 0 ]]; then
  printf 'Boot test passed: %s (%s checks)\n' "$profile" "$checks"
fi
exit "$result"
