# MIPS64EL Loongson3 UEFI disk boot

This test targets QEMU `loongson3-virt` with the `Loongson-3A4000` CPU
model and one vCPU. It does not validate a physical 3A4000 board or Malta.

Use `bios_loongson3.bin` from the Loongson Community firmware repository's
[`uefi/loongson3-virt` directory](https://github.com/loongson-community/firmware-nonfree/tree/main/uefi/loongson3-virt).
The tested version is 0.3.0, with SHA-256
`cda2abb0ea3a2467e27a31c95bbfc2fcbd684a49d843e69769b131b4d1bc4500`.
This firmware automatically loads `EFI/BOOT/BOOTMIPS.EFI`; the community
GRUB installer's `BOOTMIPS64EL.EFI` name alone does not boot this firmware.
The QEMU device must provide both the legacy and modern VirtIO PCI
interfaces: the firmware uses the former, GNU Mach uses the latter.

## Build the test loader

Use the [Loongson Community GRUB](https://github.com/loongson-community/grub)
`mips64-efi` snapshot at `dbf6b8c3583c5cd5e2fa8664bebbd95e5a71e984`.
The patch below lets the loader use the EFI memory map when the firmware
does not supply the legacy Loongson CPU table. The original loader can
fault before handing off to GNU Mach. This old GRUB build is for this
test, not a production bootloader recommendation.

From a clean source checkout, with `hurd_src`, `grub_src`, and
`grub_build` set to absolute paths, use a native build toolchain,
Autoconf/Automake, Python 3, Bison, Flex, and the MIPS64EL n64 GCC and
binutils prefixed `mips64el-linux-gnuabi64-`:

```sh
patch -d "$grub_src" -p1 < "$hurd_src/fstests/loongson3-grub-efi.patch"
(cd "$grub_src" && PYTHON=python3 ./autogen.sh)
mkdir -p "$grub_build"
cd "$grub_build"
"$grub_src/configure" --target=mips64el-linux-gnuabi64 --with-platform=efi \
  --disable-werror --disable-nls --disable-grub-mkfont --disable-grub-mount \
  --disable-device-mapper --disable-libzfs
make -j4 CFLAGS='-g -O2 -std=gnu17 -Wno-error=incompatible-pointer-types' \
  CCASFLAGS='-fno-PIE -fno-pic'
```

## Build the image and test boot

Follow `INSTALL-cross` to build the staged Hurd core, target test probe,
and matching GNU/Hurd sysroot. Use the MIPS64EL GNU Mach kernel built with
Loongson3 and VirtIO partition support. In addition to the normal boot
test prerequisites, install `sfdisk`, `dosfstools` and `mtools`.

```sh
HURD_BOOT_LOONGSON3_FIRMWARE="$firmware" \
HURD_BOOT_LOONGSON3_GRUB_BUILD="$grub_build" \
HURD_BOOT_ROOT=virtio-gpt \
HURD_BOOT_TIMEOUT=45s \
  bash "$hurd_src/fstests/boot-core.sh" mips64el "$kernel" "$hurd_stage" \
    "$sysroot" "$probe" "$output" ext2
```

The command prints the path of the pristine `.img` and boots a writable
copy without QEMU's `-kernel` or `-initrd` options. The image contains a GPT
root partition, a protected neighboring fixture, and a FAT32 EFI system
partition with GRUB, GNU Mach and the Hurd bootstrap archive. The staged
root runs the test probe as PID 1; it is not a general-purpose installation
image. The test checks serial markers, filesystem integrity and persisted
writes on writable filesystems. Use `ext3`, `ext3-replay` or `ext4-default`
to test other profiles. Ext4 is read-only; dirty ext4 journals are not
recovered by the Hurd translator.

To replay a known-good image without modifying it:

```sh
qemu-system-mips64el -machine loongson3-virt -cpu Loongson-3A4000 \
  -m 1G -smp 1 -nographic -monitor none -nic none -bios "$firmware" \
  -drive "file=$image,if=none,format=raw,id=root,snapshot=on" \
  -device virtio-blk-pci,disable-legacy=off,drive=root
```
