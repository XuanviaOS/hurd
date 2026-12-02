#!/bin/bash
set -euo pipefail

if [[ $# -lt 3 || $# -gt 4 || ( $# -eq 4 && $4 != --all-filesystems ) ]]; then
  echo "Usage: $0 IMAGE_DIR SECRET_DIR NEW_LOG_DIR [--all-filesystems]" >&2
  exit 2
fi

images=$1 secrets=$2 logs=$3
src=$(cd -- "$(dirname -- "$0")" && pwd)
umask 077
mkdir -- "$logs"
summary=$logs/summary.tsv
printf 'arch\tfilesystem\tstatus\n' > "$summary"
status=0

for arch in x86_64 i686 aarch64 riscv64 loongarch64 mips64el; do
  firmware=()
  case $arch in
    aarch64) firmware=("HURD_LOGIN_UBOOT=${HURD_LOGIN_AARCH64_UBOOT:-}") ;;
    riscv64) firmware=("HURD_LOGIN_UBOOT=${HURD_LOGIN_RISCV64_UBOOT:-}") ;;
    loongarch64) firmware=("HURD_LOGIN_EFI=${HURD_LOGIN_LOONGARCH64_EFI:-}") ;;
    mips64el) firmware=("HURD_LOGIN_EFI=${HURD_LOGIN_MIPS64EL_EFI:-}") ;;
  esac
  filesystems=(ext2)
  if [[ $# -eq 4 && $arch != x86_64 && $arch != i686 ]]; then
    filesystems+=(ext3 ext4)
  fi
  for filesystem in "${filesystems[@]}"; do
    profile=$arch-$filesystem
    image=$images/xuanvia-$profile.img
    credentials=$secrets
    if [[ -d $secrets/$profile ]]; then
      credentials=$secrets/$profile
    fi
    if [[ ! -f $image || ! -r $credentials/root.secret || ! -r $credentials/user.secret ]]; then
      printf '%s: image or password files are missing\n' "$profile" >&2
      result=NOTRUN
    elif env "${firmware[@]}" python3 "$src/check-console-login.py" \
        "$arch" "$image" "$credentials/root.secret" "$credentials/user.secret" \
        "$logs/$profile.serial.log" --filesystem "$filesystem" \
        --timeout "${HURD_LOGIN_TIMEOUT:-150}" > "$logs/$profile.result.log" 2>&1; then
      result=PASS
    else
      result=FAIL
    fi
    printf '%s\t%s\t%s\n' "$arch" "$filesystem" "$result" | tee -a "$summary"
    if [[ $result != PASS ]]; then
      status=1
    fi
  done
done
exit "$status"
