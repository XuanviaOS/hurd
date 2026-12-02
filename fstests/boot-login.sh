#!/bin/bash
set -euo pipefail
umask 077

if [[ $# != 8 ]]; then
  echo "Usage: $0 ARCH KERNEL HURD_STAGE SYSROOT USERLAND ROOT_HASH USER_HASH OUTPUT.img" >&2
  exit 2
fi

arch=$1
kernel=$(realpath -e -- "$2")
hurd=$(realpath -e -- "$3")
sysroot=$(realpath -e -- "$4")
userland=$(realpath -e -- "$5")
output=$(realpath -m -- "$8")
src=$(cd -- "$(dirname -- "$0")" && pwd)
filesystem=${HURD_LOGIN_FILESYSTEM:-ext2}
root_hash=$(<"$6")
user_hash=$(<"$7")
hash_format='^\$6\$(rounds=[0-9]+\$)?[./a-zA-Z0-9]{1,16}\$[./a-zA-Z0-9]{86}$'
if [[ ! $root_hash =~ $hash_format || ! $user_hash =~ $hash_format || $root_hash == "$user_hash" ]]; then
  echo 'Supply separate SHA-512 crypt hashes for root and user.' >&2
  exit 2
fi
if [[ -e $output ]]; then
  echo "Refusing to replace $output" >&2
  exit 2
fi

case $arch in
  aarch64|riscv64|loongarch64|mips64el) loader=ld-$arch.so.1 ;;
  *) echo "Unsupported architecture for the minimal root builder: $arch" >&2; exit 2 ;;
esac
case $filesystem in
  ext2|ext3) mkfs_options=(-o hurd -I 128); mount_option= ;;
  ext4) mkfs_options=(-o linux -I 256); mount_option=--readonly ;;
  *) echo "Unknown filesystem: $filesystem" >&2; exit 2 ;;
esac

mkdir -p -- "$(dirname -- "$output")"
work=$(mktemp -d -- "$(dirname -- "$output")/.login-$arch.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
root=$work/root
modules=$work/modules
install -d -m 755 "$root"/{bin,dev,etc,home,hurd,lib,libexec,root,servers,servers/socket,tmp,usr,var,var/log,var/run} "$modules"
chmod 700 "$root/root"
chmod 1777 "$root/tmp"
install -d -m 700 "$root/home/user"
ln -s ../bin "$root/usr/bin"
ln -s ../lib "$root/usr/lib"
ln -s /var/run "$root/run"
ln -s /libexec "$root/usr/libexec"
ln -s bash "$root/bin/sh"
ln -s fd/0 "$root/dev/stdin"
ln -s fd/1 "$root/dev/stdout"
ln -s fd/2 "$root/dev/stderr"

for server in auth exec proc startup term init pflocal magic null; do
  install -m 755 "$hurd/hurd/$server" "$root/hurd/"
done
for program in console-run getty runsystem runsystem.hurd runttys; do
  install -m 755 "$hurd/libexec/$program" "$root/libexec/"
done
install -m 755 "$hurd/bin/"{login,fsysopts} "$root/bin/"
install -m 755 "$userland/bin/"{bash,id,hostname} "$root/bin/"
test -e "$hurd/lib/libpipe.so.0.3"
test -e "$userland/lib/libcrypt.so.2"
shopt -s nullglob
for library in "$sysroot"/lib/*.so.* "$sysroot"/usr/lib/*.so.* \
               "$hurd"/lib/*.so.* "$userland"/lib/*.so.*; do
  install -m 755 "$library" "$root/lib/"
done
install -m 755 "$root/lib/$loader" "$modules/ld.so.1"
install -m 755 "$hurd/hurd/ext2fs.static" "$modules/ext2fs.static"

cat > "$root/etc/passwd" <<'EOF'
root:x:0:0:System administrator:/root:/bin/bash
user:x:1000:1000:Local user:/home/user:/bin/bash
login:!:65534:65534:Console login prompt:/etc/login:/bin/login-prompt
EOF
printf 'root:%s:20000:0:99999:7:::\nuser:%s:20000:0:99999:7:::\nlogin:!:20000:0:99999:7:::\n' \
  "$root_hash" "$user_hash" > "$root/etc/shadow"
cat > "$root/etc/group" <<'EOF'
root::0:
user::1000:
login::65534:
EOF
printf 'passwd: files\ngroup: files\nshadow: files\nhosts: files\n' > "$root/etc/nsswitch.conf"
printf 'xuanviaos\n' > "$root/etc/hostname"
printf '127.0.0.1 localhost xuanviaos\n' > "$root/etc/hosts"
printf '/bin/bash\n/bin/sh\n' > "$root/etc/shells"
printf 'console\t"/libexec/getty 115200"\tvt100\ton\tsecure trusted console\n' > "$root/etc/ttys"
printf 'XuanviaOS (GNU/Hurd)\n' > "$root/etc/issue"
printf 'Welcome to XuanviaOS.\n' > "$root/etc/motd"
cat > "$root/etc/profile" <<'EOF'
PATH=/bin:/sbin:/usr/bin
export PATH
PS1='\u@\h:\w\$ '
EOF
install -d -m 755 "$root/etc/login"
cat > "$root/bin/login-prompt" <<'EOF'
#!/bin/bash --noprofile
IFS= read -r hostname < /etc/hostname || exit 1
while :; do
  printf '%s login: ' "$hostname"
  IFS= read -r account || exit 1
  case $account in
    root|user) exec /bin/login -e "TERM=${TERM:-vt100}" --paranoid -- "$account" ;;
    *) printf 'Login incorrect\n' ;;
  esac
done
EOF
cat > "$root/libexec/rc" <<'EOF'
#!/bin/sh
set -e
echo 'Starting XuanviaOS console services'
if [ ! -e /etc/root-readonly ]; then
  /bin/fsysopts / --update --writable
  : > /var/run/utmp
fi
EOF
chmod 755 "$root/bin/login-prompt" "$root/libexec/rc"
chmod 4755 "$root/bin/login"
touch "$root/servers/"{startup,exec} "$root/dev/"{console,tty,null,fd} \
      "$root/servers/socket/1" "$root/var/run/utmp" "$root/var/log/wtmp"
if [[ $filesystem == ext4 ]]; then
  touch "$root/etc/root-readonly"
fi

find "$root/etc" -type f ! -name shadow -exec chmod 644 {} +
chmod 600 "$root/etc/shadow" "$root/dev/console"
chmod 666 "$root/dev/"{tty,null,fd} "$root/servers/socket/1"
chmod 644 "$root/servers/"{startup,exec} "$root/var/run/utmp" "$root/var/log/wtmp"

root_mb=$(( $(du -sm "$root" | cut -f1) + 24 ))
rootfs=$work/root.$filesystem
truncate -s "${root_mb}M" "$rootfs"
fakeroot bash -ec '
  root=$1
  shift
  chown -hR 0:0 "$root"
  chmod 4755 "$root/bin/login"
  exec mke2fs -q -F -b 4096 "$@" -d "$root"
' _ "$root" -t "$filesystem" "${mkfs_options[@]}" "$rootfs"
printf '/hurd/term\0/dev/console\0device\0console\0' > "$work/console.args"
printf '/hurd/magic\0tty\0' > "$work/tty.args"
printf '/hurd/magic\0--directory\0fd\0' > "$work/fd.args"
printf '/hurd/null\0' > "$work/null.args"
printf '/hurd/pflocal\0' > "$work/pflocal.args"
(
  cd "$work"
  debugfs -w -f - "$rootfs" <<'EOF'
set_inode_field /home/user uid 1000
set_inode_field /home/user gid 1000
ea_set -f console.args /dev/console gnu.translator
ea_set -f tty.args /dev/tty gnu.translator
ea_set -f fd.args /dev/fd gnu.translator
ea_set -f null.args /dev/null gnu.translator
ea_set -f pflocal.args /servers/socket/1 gnu.translator
stat /home/user
ea_list /dev/console
ea_list /dev/tty
ea_list /dev/fd
ea_list /dev/null
ea_list /servers/socket/1
EOF
) > "$work/debugfs.log" 2>&1
if [[ $(grep -c 'gnu.translator (' "$work/debugfs.log") != 5 ]] ||
   ! grep -Eq 'User:[[:space:]]+1000[[:space:]]+Group:[[:space:]]+1000' "$work/debugfs.log"; then
  cat "$work/debugfs.log" >&2
  exit 1
fi
e2fsck -fn "$rootfs"

exec_line="/lib/$loader /hurd/exec "'$(exec-task=task-create)'
fs_line='/hurd/ext2fs.static --multiboot-command-line=${kernel-command-line} --host-priv-port=${host-port} --device-master-port=${device-port} --exec-server-task=${exec-task} --kernel-task=${kernel-task}'
fs_line+=" ${mount_option:+$mount_option }-T typed device:vd0s1 "'$(task-create) $(task-resume)'
printf '%s\n%s\n' "$exec_line" "$fs_line" > "$modules/boot.script"
(
  cd "$modules"
  printf '%s\n' boot.script ld.so.1 ext2fs.static | cpio --quiet -o -H newc > "$work/boot.cpio"
)

bash "$src/boot-login-disk.sh" "$arch" "$kernel" "$rootfs" "$work" "$work/image.img"
mv -T -- "$work/image.img" "$output"
printf '%s\n' "$output"
