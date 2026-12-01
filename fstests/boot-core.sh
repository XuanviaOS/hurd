#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

if [[ $# != 6 && $# != 7 ]]; then
  printf 'Usage: bash %s ARCH KERNEL HURD-STAGE SYSROOT PROBE OUTPUT-DIR [PROFILE]\n' "$0" >&2
  printf '%s\n' 'Profiles: ext2 ext3 ext3-dirty ext3-replay ext3-unsupported-journal' \
    '          ext3-replay-invalid' \
    '          ext4 ext4-default' \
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
case "$checks" in
  full|filesystem) ;;
  *) printf 'Unsupported boot test checks: %s\n' "$checks" >&2; exit 2 ;;
esac
case "$root_device" in
  initrd|virtio) ;;
  *) printf 'Unsupported root device: %s\n' "$root_device" >&2; exit 2 ;;
esac
filesystem=${profile%%-*}
root_mode=writable
reject=
memory=1G
features=none,ext_attr,resize_inode,dir_index,sparse_super,large_file
case "$profile" in
  ext2) ;;
  ext3|ext3-replay|ext3-replay-invalid) features+=,has_journal ;;
  ext3-dirty|ext3-unsupported-journal)
    root_mode=readonly
    features+=,has_journal ;;
  ext4)
    root_mode=readonly
    features+=,has_journal,extent ;;
  ext4-unsupported-feature) features=extent,64bit,metadata_csum,inline_data ;;
  ext4-default|ext4-dirty|ext4-bad-super-checksum|ext4-bad-group-checksum)
    root_mode=readonly
    features= ;;
  *) printf 'Unsupported boot test profile: %s\n' "$profile" >&2; exit 2 ;;
esac
case "$profile" in
  ext3-replay-invalid) reject='ext3 journal replay refused: Invalid argument' ;;
  ext4-unsupported-feature) reject='unsupported features (compat' ;;
  ext4-dirty) reject='extent filesystem needs recovery' ;;
  ext4-bad-super-checksum) reject='ext4 superblock checksum mismatch' ;;
  ext4-bad-group-checksum) reject='ext4 group descriptor 0 checksum mismatch' ;;
esac

case "$arch" in
  aarch64) machine=(-machine virt,gic-version=2 -cpu cortex-a53 -nographic) ;;
  riscv64) machine=(-machine virt -nographic) ;;
  loongarch64) machine=(-machine virt -cpu la464 -nographic) ;;
  mips64el)
    machine=(-machine malta -cpu MIPS64R2-generic -display none
             -serial null -serial null -serial stdio)
    memory=256M ;;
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
if [[ $profile == ext3-replay ]]; then
  printf ' journal-replay' >> "$root/etc/boot-core-filesystem"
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

root_mb=$(du -sm "$root" | cut -f1)
image=root.$filesystem
truncate -s "$((root_mb + 12))M" "$modules/$image"
creator=hurd
inode_size=128
case "$profile" in
  ext4-unsupported-feature|ext4-default|ext4-dirty|ext4-bad-super-checksum|ext4-bad-group-checksum)
    creator=linux
    inode_size=256 ;;
esac
feature_options=()
if [[ -n $features ]]; then feature_options=(-O "$features"); fi
mke2fs -q -F -t "$filesystem" -o "$creator" -I "$inode_size" -b 4096 "${feature_options[@]}" \
    -d "$root" "$modules/$image"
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
  ext3-dirty|ext3-replay|ext3-replay-invalid|ext4-dirty)
    target_block=$(debugfs -R 'bmap /etc/boot-core-sparse 0' "$modules/$image" 2>/dev/null)
    [[ $target_block =~ ^[1-9][0-9]*$ ]]
    truncate -s 4096 "$workdir/journal-payload"
    printf 'replayed block\n' |
      dd of="$workdir/journal-payload" conv=notrunc status=none
    (
      cd "$workdir"
      {
        printf 'journal_open\njournal_write -b %s journal-payload\n' "$target_block"
        if [[ $profile == ext3-replay-invalid ]]; then
          printf 'journal_write -b %s journal-payload\n' "$target_block"
        fi
        printf 'journal_close\n'
      } | debugfs -w -f - "modules/$image"
      debugfs -R logdump "modules/$image"
    ) > "$workdir/journal-fixture.log" 2>&1
    grep -Fq 'commit block' "$workdir/journal-fixture.log"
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
    printf '\000\000\000\020' | dd of="$modules/$image" bs=1 \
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
  ext3-dirty|ext3-replay|ext3-replay-invalid|ext4-dirty)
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

{
  if [[ $root_device == initrd ]]; then
    printf '%s %s\n' "$image" '$(root-disk=ramdisk-create)'
    root_name='${root-disk}'
  else
    root_name=vd0
  fi
  printf '/lib/%s %s\n' "$loader" '/hurd/exec $(exec-task=task-create)'
  replay_option=
  if [[ $profile == ext3-replay || $profile == ext3-replay-invalid ]]; then
    replay_option=' --replay-journal'
  fi
  printf '/hurd/ext2fs.static --multiboot-command-line=${kernel-command-line} --host-priv-port=${host-port} --device-master-port=${device-port} --exec-server-task=${exec-task} --kernel-task=${kernel-task}%s -T typed device:%s $(task-create) $(task-resume)\n' "$replay_option" "$root_name"
} > "$modules/boot.script"

members=(boot.script)
disk=()
disk_digest=
if [[ $root_device == initrd ]]; then
  members+=("$image")
else
  disk_image="$modules/$image"
  if [[ $root_mode == readonly || -n $reject ]]; then
    disk_digest=$(sha256sum < "$disk_image")
  fi
  disk=(-drive "if=none,id=root,format=raw,file=${disk_image//,/,,}")
  case "$arch" in
    aarch64|riscv64)
      disk+=(-global virtio-mmio.force-legacy=false
             -device virtio-blk-device,drive=root) ;;
    loongarch64|mips64el)
      disk+=(-device virtio-blk-pci,disable-legacy=on,drive=root) ;;
  esac
fi
members+=(ld.so.1 ext2fs.static)
(
  cd "$modules"
  printf '%s\n' "${members[@]}" |
    cpio --quiet --create --format=newc > "$workdir/boot.cpio"
)

status=0
timeout "${HURD_BOOT_TIMEOUT:-25s}" "qemu-system-$arch" "${machine[@]}" \
    -m "$memory" -monitor none -no-reboot -kernel "$kernel" -append '-v' \
    -initrd "$workdir/boot.cpio" "${disk[@]}" > "$workdir/serial.log" 2>&1 || status=$?
tail -35 "$workdir/serial.log"
if [[ $status != 0 && $status != 124 ]]; then
  exit "$status"
fi
if [[ $root_device == virtio ]]; then
  grep -Fq 'vd0: VirtIO block' "$workdir/serial.log"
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
if [[ $profile == ext3-replay ]]; then
  required+=('Hurd ext3 journal replay passed')
fi
if [[ $checks == full ]]; then
  required+=('Hurd fork and waitpid passed' 'Hurd signal handling passed')
fi
result=0
for check in "${required[@]}"; do
  if ! grep -Fqx "$check" < <(tr -d '\r' < "$workdir/serial.log"); then
    printf 'Missing boot test result: %s\n' "$check" >&2
    result=1
  fi
done
if [[ $result == 0 && $root_device == virtio ]]; then
  if [[ $root_mode == writable ]]; then
    debugfs -R 'cat /tmp/boot-core-write' "$modules/$image" \
      > "$workdir/persisted.bin" 2> "$workdir/persisted.log"
    if ! printf 'extent fixture\n\0' | cmp - "$workdir/persisted.bin"; then
      printf 'Root filesystem write did not persist\n' >&2
      exit 1
    fi
  fi
  if [[ $profile == ext3-replay ]]; then
    debugfs -R 'cat /etc/boot-core-sparse' "$modules/$image" \
      > "$workdir/replayed.bin" 2> "$workdir/replayed.log"
    if ! cmp -n 4096 "$workdir/journal-payload" "$workdir/replayed.bin"; then
      printf 'Replayed journal data did not persist\n' >&2
      exit 1
    fi
    dumpe2fs -h "$modules/$image" > "$workdir/replayed-superblock.log" 2>&1
    if grep -Eq '^Filesystem features:.*[[:space:]]needs_recovery([[:space:]]|$)' \
      "$workdir/replayed-superblock.log"; then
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
