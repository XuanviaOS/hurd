# Bootable console-login roots

The minimal roots for AArch64, RISC-V 64, LoongArch64 and MIPS64EL boot from
a GPT disk, not from a test probe acting as PID 1. The boot partition holds
GNU Mach and the bootstrap archive. The first partition holds a GNU/Hurd
root with the standard `runsystem`, `/hurd/init`, `runttys`, `getty` and
`login` programs. The login prompt uses the configured hostname `xuanviaos`.
Accounts `root` (UID 0) and `user` (UID 1000) each use Bash and have their
own home directory. There is no automatic login or default password.

The tested x86 path uses separate raw BIOS images based on Debian GNU/Hurd
2025 amd64/i386 with the project GNU Mach kernel, the `rumpdisk` disk driver,
and an ext2 root. `run-login-qemu.sh` also runs those x86 images (`x86_64`
and `i686`) using a QEMU `pc`, KVM and IDE. The non-x86 packer does not
produce the Debian-based x86 images.

## Build a minimal root

Follow `INSTALL-cross`, but configure with `--with-libcrypt` instead of
`--without-libcrypt`. Pass the target libcrypt include and library paths in
`CPPFLAGS` and `LDFLAGS`; verify that `HAVE_LIBCRYPT = 1` in `config.make`.
Then run `make -j4 install-console-root DESTDIR="$PWD/stage"`. Use a matching
GNU/Hurd sysroot with the target dynamic loader and libc. The `userland`
overlay must contain the GNU/Hurd builds of `bin/bash`, `bin/id`,
`bin/hostname` and the runtime `lib/libcrypt.so.2`. Do not copy host Linux
executables into the overlay. For the build host, install QEMU, Bash,
fakeroot, GNU cpio, e2fsprogs, sfdisk, dosfstools and mtools.

| Target | QEMU firmware and build inputs |
| --- | --- |
| `aarch64` | `HURD_LOGIN_UBOOT` points to U-Boot `qemu_arm64/u-boot.bin`; `MKIMAGE` may override `mkimage`. The runner uses single-threaded TCG instruction-counted timing. |
| `riscv64` | `HURD_LOGIN_UBOOT` points to U-Boot `qemu-riscv64_smode/u-boot.bin`; `MKIMAGE` may override `mkimage`. QEMU passes this U-Boot image, not GNU Mach, through `-kernel` to OpenSBI. U-Boot loads Mach and the bootstrap archive from disk. Use a GNU Mach kernel with the RISC-V boot image header. |
| `loongarch64` | `HURD_LOGIN_EFI` defaults to `/usr/share/qemu-efi-loongarch64/QEMU_EFI.fd`. The packer builds a QEMU `virt` EFI application using `loongarch64-linux-gnu-` GCC and binutils by default; `HURD_LOGIN_LOONGARCH_TOOLS` overrides the prefix. |
| `mips64el` | Use the specified firmware and patched GRUB in [README.loongson3-uefi.md](README.loongson3-uefi.md). Set `HURD_LOGIN_EFI` to `bios_loongson3.bin` and `HURD_LOGIN_MIPS_GRUB` to the GRUB build directory. The runner uses single-threaded TCG instruction-counted timing because the default timing did not consistently reach or complete login. This is not a physical `Loongson-3A4000` board test. |

Use separate passwords and keep their files, hashes, images and logs in a
private directory outside the source tree. The input files in this example
are created with test passwords; don't reuse them for other systems.

```sh
umask 077
for account in root user; do
    openssl rand -hex 24 > "$out/$account.secret"
    openssl passwd -6 -stdin < "$out/$account.secret" > "$out/$account.hash"
done
HURD_LOGIN_FILESYSTEM=ext2 bash "$src/fstests/boot-login.sh" \
    "$arch" "$kernel" "$stage" "$sysroot" "$userland" \
    "$out/root.hash" "$out/user.hash" "$out/xuanviaos.img"
```

Set `HURD_LOGIN_FILESYSTEM=ext3` for a journaled writable root. Set it to
`ext4` for a **read-only** root; the mounted ext4 translator does not write,
and this image cannot persist file changes or login accounting on that root.
The `--filesystem` check below verifies root write acceptance or refusal in
the live guest, not only the disk format. For interactive testing, the
runner starts with networking disabled and a temporary disk overlay; set
`HURD_LOGIN_SNAPSHOT=off` only when guest writes should affect a private copy.

```sh
bash "$src/fstests/run-login-qemu.sh" "$arch" "$out/xuanviaos.img"
python3 "$src/fstests/check-console-login.py" "$arch" "$out/xuanviaos.img" \
    "$out/root.secret" "$out/user.secret" "$out/console.log" \
    --filesystem ext2 --timeout 150
```

The checker rejects a wrong password, validates the two real Bash sessions,
checks UID, hostname, home directory and ordinary-user shadow protection,
and verifies the login prompt returns on logout. All of these profiles are
single-vCPU QEMU tests, not production installers or firmware compatibility
claims for physical boards.

## x86 UEFI console test

Use the private Debian GNU/Hurd ext2 root image and credentials for the
target (`x86_64` or `i686`). The GNU Mach kernel and userland must match
the selected target. With OVMF and KVM available, build a separate EFI
system disk. The default is 64-bit OVMF with `x86_64-efi` GRUB modules.

```sh
bash "$src/fstests/boot-login-x86-efi.sh" "$kernel" "$out/efi" "$arch"
HURD_LOGIN_X86_EFI_ESP="$out/efi/esp.img" \
    python3 "$src/fstests/check-console-login.py" "$arch" "$image" \
    "$out/root.secret" "$out/user.secret" "$out/efi-console.log" \
    --filesystem ext2 --timeout 150
```

The kernel must be an uncompressed x86 Multiboot2 image. To use a different
OVMF installation, set `HURD_LOGIN_X86_EFI_CODE` and
`HURD_LOGIN_X86_EFI_VARS` to a matching firmware and variables template.
The runner uses a private copy of the variables template. For i686 on IA32
UEFI, set `HURD_LOGIN_X86_EFI_PLATFORM=i386-efi` when building the disk and
select the IA32 OVMF code and variables when running the test. Set
`HURD_LOGIN_X86_GRUB_MODULES` if the GRUB modules are outside the system
module directory.

The fixture covers QEMU `pc` with an IDE root disk. To exercise the ACPI
bootstrap server, set `HURD_LOGIN_X86_ACPI` when building the EFI disk to
a matching Hurd `acpi.static` built with the project Mach headers. Use a
Hurd-targeted compiler whose static startup object is `crt0.o`.
Pass `--efi-acpi 32` or `--efi-acpi 64` to the login checker to require
the corresponding EFI RSDP source, APIC table and SCI IRQ registration.
Set `HURD_LOGIN_X86_ACPI=guest` to test the static server on the root disk.

## Run all console profiles

Name the prepared images `xuanvia-ARCH-ext2.img` (and optionally
`xuanvia-ARCH-ext3.img` and `xuanvia-ARCH-ext4.img`). Store `root.secret`
and `user.secret` in the private password directory, or in a per-image
subdirectory named `ARCH-FILESYSTEM` if credentials differ.

```sh
HURD_LOGIN_AARCH64_UBOOT=/path/to/qemu_arm64/u-boot.bin \
HURD_LOGIN_RISCV64_UBOOT=/path/to/qemu-riscv64_smode/u-boot.bin \
HURD_LOGIN_MIPS64EL_EFI=/path/to/bios_loongson3.bin \
bash "$src/fstests/check-console-login-matrix.sh" \
    "$images" "$passwords" "$out/new-logs" --all-filesystems
```

Omit `--all-filesystems` to run only ext2 on the six architectures.  The
optional `HURD_LOGIN_LOONGARCH64_EFI` overrides the system firmware path.
The runner uses disk snapshots, keeps permission-restricted serial logs,
and writes `summary.tsv` with `PASS`, `FAIL` or `NOTRUN` for each profile.
It exits nonzero if any selected profile fails or has missing inputs.
