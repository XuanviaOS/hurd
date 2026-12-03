# QEMU device coverage for the four GNU/Hurd ports

These tests boot the staged Hurd core services. The optional device probe runs
as a child of the PID 1 core probe; it uses Hurd `term` and `libstore` rather
than testing the device RPCs directly. It is a QEMU board-level test, not a
hardware compatibility list.

## Reproduce

Use the cross compiler, GNU Mach headers, GNU/Hurd glibc sysroot and Hurd stage
described in `INSTALL-cross`. The stage needs the core servers and `libstore`.
GNU Mach must provide modern VirtIO block, 64-bit device geometry and cache
flush; `libstore` must be built against headers with those interfaces.
Build both probes for each target. For example, with a GNU/Hurd compiler:

```sh
out=$(mktemp -d "${TMPDIR:-/tmp}/hurd-qemu-devices.XXXXXX")
"$tool_prefix-gcc" --sysroot="$sysroot" -Wall -O2 -pthread \
    "$src/fstests/boot-core.c" -o "$out/boot-core"
"$tool_prefix-gcc" --sysroot="$sysroot" -Wall -O2 -pthread \
    -isystem "$stage/include" "$src/fstests/boot-devices.c" \
    -L"$stage/lib" -Wl,-rpath-link,"$stage/lib" -lstore -o "$out/boot-devices"

for cpus in 1 2 4; do
    HURD_BOOT_ROOT=initrd HURD_BOOT_DEVICE_PROBE="$out/boot-devices" \
        HURD_BOOT_CPUS="$cpus" HURD_BOOT_TIMEOUT=30s \
        bash "$src/fstests/boot-core.sh" "$arch" "$kernel" "$stage" \
        "$sysroot" "$out/boot-core" "$out/$arch-devices-$cpus" ext2
done

for profile in ext2 ext2-large-device ext3 ext4-default; do
    HURD_BOOT_ROOT=virtio HURD_BOOT_DEVICE_PROBE= HURD_BOOT_CPUS=1 \
        bash "$src/fstests/boot-core.sh" "$arch" "$kernel" "$stage" \
        "$sysroot" "$out/boot-core" "$out/$arch-root-$profile" "$profile"
done
```

Check each invocation's exit status and retained `serial.log`. Use a host
filesystem supporting sparse files of at least 3 TiB (logical size only).
The runner creates both scratch disks; it never uses a caller-supplied disk.
The initrd root keeps the scratch disks separate from filesystem tests and lets
the probe identify them by geometry and distinct seed data, not enumeration
order. No network backend is used by the device suite.

### Journal recovery

On AArch64, run the recovery profiles against a flush-capable VirtIO disk:

```sh
for profile in ext3-replay ext3-replay-invalid ext4-replay ext4-replay-invalid \
               ext4-replay-64bit ext4-replay-csum ext4-replay-csum-invalid \
               ext4-replay-csum-64bit ext4-replay-default \
               ext4-replay-default-invalid ext4-replay-default-journal-target \
               ext4-replay-default-bad-bitmap ext4-replay-default-orphan-empty \
               ext4-replay-default-orphan-active ext4-replay-default-orphan-empty-log \
               ext4-replay-default-orphan-tree \
               ext4-replay-default-orphan-invalid ext4-replay-default-orphan-duplicate \
               ext4-replay-default-orphan-checksum ext4-replay-default-orphan-cycle; do
    HURD_BOOT_ROOT=virtio HURD_BOOT_CHECKS=recovery \
        HURD_BOOT_STATIC_EXEC="$static_exec" \
        bash "$src/fstests/boot-core.sh" aarch64 "$kernel" "$stage" \
        "$sysroot" "$out/boot-storage" "$out/recovery" "$profile" || exit
done
```

The success profiles verify persisted data, a cleared recovery flag and a clean
`e2fsck -fn`. The invalid profiles require refusal without changing the image.
`HURD_BOOT_CHECKS=recovery` checks the translator's replay or refusal and
inspects the resulting disk. With a static exec server, the storage probe
also checks that a recovered filesystem refuses writes.
The `ext4-replay-default-inline` and `ext4-replay-default-bigalloc` profiles
and their `-1k` variants replay an e2fsprogs-generated CRC32C v3 transaction
that creates a file. Each profile checks the resulting file against a copy
replayed by `e2fsck`; the bigalloc case also exercises a changed cluster
bitmap and free-space counts on a multi-group image. The
`ext4-replay-default-inline-orphan` and
`ext4-replay-default-bigalloc-bad-bitmap` profiles require rejection before
any disk changes. On x86, use the setup below with `HURD_BOOT_CHECKS=recovery`.
The wide CRC32C v3 journal profile verifies that a wide revoke record suppresses
an older block write. The default-format profiles use a multi-group ext4 image
with `metadata_csum`, `64bit` and `flex_bg`. They exercise replay, CRC32C
rejection, refusal to overwrite the internal journal and refusal to replay a
valid JBD2 transaction containing a bitmap with a stale ext4 checksum. The
orphan file profiles verify that recovery clears `orphan_present`, frees a
deleted inode and frees extents past a linked inode's persisted end of file.
They also exercise recovery with an empty journal and a second read-only boot,
and check rejection of bad orphan block checksums, invalid inode numbers,
duplicate entries and a cyclic legacy orphan list.
Use `--replay-journal` on writable storage to replay before mounting, or
`--replay-journal=readonly` to replay before mounting read-only. Both need a
writable store that supports flushing. Filesystem block numbers are limited
to 32 bits. Orphan-file recovery checks its extent tree, including external
extent nodes. Linked orphan recovery handles regular files; on extent
filesystems the recovered inodes must use extents.

### Bootstrap storage

For AArch64, build `boot-storage.c` with the GNU/Hurd compiler and `-static`,
and supply a statically linked Hurd `exec` and the staged `ext2fs.static`.
The probe serves as `/hurd/startup` and reports through `mach_print`.

```sh
"$tool_prefix-gcc" --sysroot="$sysroot" -Wall -Wextra -O2 -static \
    "$src/fstests/boot-storage.c" -o "$out/boot-storage"
for profile in ext2 ext2-1k ext3 ext3-1k ext3-csum-crash \
    ext4-default ext4-default-1k ext4-default-1k-bad-directory \
    ext4-default-rw ext4-default-rw-1k ext4-default-rw-1k-indexed \
    ext4-default-rw-2k ext4-default-csum-crash ext4-unsupported-feature; do
    HURD_BOOT_STATIC_EXEC="$static_exec" HURD_BOOT_ROOT=virtio \
        HURD_BOOT_CHECKS=storage bash "$src/fstests/boot-core.sh" aarch64 \
        "$kernel" "$stage" "$sysroot" "$out/boot-storage" "$out/storage" "$profile" || exit
done
```

The clean writable profiles exercise sparse writes, truncation, rename, hard
links, I/O on an unlinked open file, and a read-only remount. They then remount
writable, mutate a directory, and return to read-only for the host check. Set
`HURD_BOOT_CPUS=4` to run with four vCPUs in Mach's default processor set.
The probe verifies the available CPU count before accessing the fixture.

On x86, use a Hurd sysroot with static `pci-arbiter`, `acpi` and `rumpdisk`
servers, a GRUB PC setup, and the same static `exec` and storage probe.
Use a GNU/Hurd compiler that selects the Hurd static startup files.
The i386 and x86-64 runs use QEMU's PIIX IDE controller and check all four
vCPUs, mounted filesystem I/O and the final image for each writable profile.
Set `arch` to match the kernel and sysroot (`i386` or `x86_64`).

```sh
for profile in ext2 ext3 ext4-default-rw ext4-default-csum-crash \
    ext4-default-csum-crash-osync \
    ext4-default-rw-external ext4-default-rw-external-1k \
    ext4-default-rw-external-invalid ext4-default-csum-crash-external \
    ext4-default-csum-crash-external-osync; do
    HURD_BOOT_ROOT=rumpdisk HURD_BOOT_X86_ACCEL=kvm HURD_BOOT_CPUS=4 \
        HURD_BOOT_STATIC_EXEC="$static_exec" HURD_BOOT_CHECKS=storage \
        bash "$src/fstests/boot-core.sh" "$arch" "$kernel" "$stage" \
        "$sysroot" "$out/boot-storage" "$out/storage-x86" "$profile" || exit
done
```

The external-journal profiles attach a second disk, testing 4 KiB and 1 KiB
writes, refusal of a mismatched journal without changing either image, and
CRC32C crash replay. Pass `--journal-store=TYPE:NAME` to `ext2fs` for a
filesystem already configured with an external journal, e.g.
`--journal-store=device:wd1`. The filesystem and journal must be distinct,
non-overlapping stores held exclusively by this translator. The journal must
use the same block size and be assigned exclusively to the filesystem; the
translator checks both UUIDs and the JBD2 user list. Both stores must support
cache flush for writable mounts or replay that changes the disks. Do not
mount either store elsewhere while the translator is running.

The crash profiles kill QEMU after the guest reports completing `fsync` or,
in the `-osync` profiles, overwriting an allocated block via `O_SYNC` without
another `fsync` or closing the file. They check for CRC32C v3 journal
commits on disk and the final file absent before replay. They leave two open,
unlinked files on the legacy orphan list. The ext3 fixture also checks for a
wide revoke. Hurd and `e2fsck` each replay a copy of the crash image. The probe
checks the recovered data and read-only access after Hurd's replay. The host
compares the recovered file and checks both images with `e2fsck -fn`.
The `ext4-default` and `ext4-default-1k` profiles exercise extent data and
holes, indexed directory lookup and enumeration, and inline and external
translator attributes. They check that file creation returns `EROFS` and that
the image remains byte-for-byte unchanged. The writable ext4 profiles also
check writes into unwritten extents, updates to indexed directories, and
migration and removal of translator attributes. The translator converts a
supported HTree directory to a checksummed linear directory before mutation;
it does not maintain Linux's hash tree on write.
The 1 KiB indexed profile includes an HTree with an internal index level.
The bad-directory profile corrupts the checksum of the second block on a
shared directory page and checks that the translator rejects it.
The `ext4-default-inline` and `ext4-default-inline-1k` profiles test inline
regular files and directories, including the `system.data` continuation in
the inode's xattr area. `ext4-default-inline-invalid` checks that a
checksummed inode with an invalid inline size fails lookup. The
`ext4-default-bigalloc` and `ext4-default-bigalloc-1k` profiles test extent
reads, holes, and unwritten extents on multi-group volumes with 16 KiB clusters. These
feature-enabled mounts must reject writable remounts and leave the disk
unchanged. The `ext4-unsupported-feature` (casefold),
`ext4-unsupported-encrypt`, and `ext4-unsupported-verity` profiles check
rejection without changing the disk image.

### Strict SMP

On any of the four architectures, use an SMP kernel with Mach
host/processor-set support and the same initrd setup. On MIPS64EL Malta,
the runner passes both QEMU `-smp N` and GNU Mach `mach-cpus=N` for multicore
runs; single-core runs leave `mach-cpus` unset. From the matching target's
build above:

```sh
for cpus in 2 4; do
    HURD_BOOT_ROOT=initrd HURD_BOOT_CHECKS=full \
        HURD_BOOT_DEVICE_PROBE="$out/boot-devices" HURD_BOOT_STRICT_SMP=1 \
        HURD_BOOT_CPUS="$cpus" HURD_BOOT_TIMEOUT=30s \
        bash "$src/fstests/boot-core.sh" "$arch" "$kernel" "$stage" \
        "$sysroot" "$out/$arch-strict-$cpus" ext2
done
```

The BSP stays in the default set; each AP goes into its own set with
`processor_assign(..., TRUE)`. Each worker inherits its assigned set at
creation, verifies its membership, and checks Mach's scheduler-reported
`THREAD_SCHED_INFO.last_processor` after each round. The four workers cover
all requested slots. The samples are Mach metadata, not independent CPU or
hart register reads. The per-round barrier keeps the workloads in overlapping
rounds; it does not establish simultaneous execution or show which CPU
serviced a device request.

The probe reports `Hurd strict SMP VirtIO I/O and flush completed` while the
workers are still bound and before allowing them to exit. The runner checks the
read-only image hash and the writable low seed and final high-sector data even
if a later step fails. These two results alone are not a strict-suite pass:
the workers must also join, the AP sets must be destroyed with all CPUs back
in the default set, and the probe, console and other requested boot checks
must pass. Check the runner's exit status as well as the individual markers.

### Unbound SMP

Use `HURD_BOOT_REQUIRE_ALL_SLOTS=1` with a device probe and an SMP kernel
that supports `mach-smp=default`. The runner appends that kernel argument;
the probe leaves the four I/O workers unbound and otherwise runs the same
ordinary workload. Use this option **instead of** `HURD_BOOT_STRICT_SMP=1`:

```sh
for cpus in 1 2 4; do
    HURD_BOOT_ROOT=initrd HURD_BOOT_CHECKS=full \
        HURD_BOOT_DEVICE_PROBE="$out/boot-devices" HURD_BOOT_REQUIRE_ALL_SLOTS=1 \
        HURD_BOOT_CPUS="$cpus" HURD_BOOT_TIMEOUT=30s \
        bash "$src/fstests/boot-core.sh" "$arch" "$kernel" "$stage" \
        "$sysroot" "$out/$arch-unbound-$cpus" ext2
done
```

The requested number of CPUs being online is not enough: the union of
`THREAD_SCHED_INFO.last_processor` samples after the I/O rounds must contain
every online slot. This does not require or prove that an individual worker
migrates. If scheduling does not give the workload full coverage in this run,
the probe fails even if all write/read comparisons succeeded.

## What constitutes a pass

| Path | Required guest and host evidence |
| --- | --- |
| Console | `term` accepts `tcgetattr`/raw mode; QEMU sends bytes only after the guest announces readiness; guest verifies every byte, restores settings, and reports success on serial output. |
| Timer | A 50 ms `nanosleep` returns, and the guest clock reports at least the requested elapsed time. |
| VirtIO read-only disk | The two disks are probed, `libstore` detects and opens the hardware read-only disk for reading, verifies its seed, and a write is rejected. The host checks the complete image hash. |
| VirtIO writable disk | `libstore` sees 3 TiB with 512-byte sectors. Four pthreads released by a shared barrier perform 32 write/read/compare rounds each through the same store, at distinct sectors starting above 2 TiB. Every worker verifies its TLS. The guest flushes and the host compares the complete sectors and the low-sector seed after QEMU exits. |
| CPU availability | Mach `HOST_BASIC_INFO` and `HOST_PROCESSOR_SLOTS` must agree. The running slot count must match QEMU's requested vCPUs; booting with only one running slot does not pass a multi-vCPU case. |
| Worker scheduling | After each I/O round the thread samples Mach's `THREAD_SCHED_INFO.last_processor`. All samples must belong to the running slot list. With neither opt-in the probe just reports the count. Both SMP opt-ins require coverage of every slot; strict SMP also checks assignment and each worker's expected slot (the BSP uses the default set). |
| VirtIO root | A separate test boots a generated image directly from the block device, exercises root filesystem access and mount-mode checks, and checks the image from the host after QEMU exits. `ext2-large-device` places the small root filesystem on a sparse 2 TiB disk; it is a large device geometry test, not a 2 TiB filesystem test. |

## Exercised matrix

Baseline observation with QEMU 10.2.1 and the single-core GNU Mach port builds:

| Target / machine | UART | Block transport | Device suite, 1 vCPU | VirtIO root, 1 vCPU | Device suite, 2 / 4 vCPUs |
| --- | --- | --- | --- | --- | --- |
| AArch64 `virt`, GICv2, Cortex-A53 | PL011 | modern VirtIO MMIO | Pass | ext2 RW, ext3 RW, ext4-default RO | Fail: one Mach slot |
| RISC-V 64 `virt` | NS16550 | modern VirtIO MMIO | Pass | ext2 RW, ext3 RW, ext4-default RO | Fail: one Mach slot |
| LoongArch64 `virt`, LA464 | NS16550 | modern VirtIO PCI | Pass | ext2 RW, ext3 RW, ext4-default RO | Fail: one Mach slot |
| MIPS64EL `malta`, MIPS64R2-generic | Malta CBUS NS16550 | modern VirtIO PCI | Pass | ext2 RW, ext3 RW, ext4-default RO | Fail: no guest serial output before timeout |

All four baseline kernels also pass `ext2-large-device` at 1 vCPU.

### AArch64 SMP candidate

On December 1, 2026, the AArch64 candidate (kernel SHA-256
`6590dcf09d278f0e62e63e6d95f570bd2b43c4651bb036871d3f96ec922aba0b`)
passed the device suite with 1, 2 and 4 vCPUs on the same QEMU board.
Mach reported 1, 2 and 4 running slots respectively. The I/O workers sampled
one distinct slot in each run, including a repeat at 2 and 4 vCPUs, so this
does not establish cross-CPU I/O worker execution. All four VirtIO root
profiles in the reproduction steps also passed at 1 vCPU on this candidate.
This candidate does not change the other targets' baseline results.

### Strict SMP candidates

On December 1, 2026, with QEMU 10.2.1 and the ext2 initrd:

| Kernel (SHA-256 prefix) | 2 vCPUs | 4 vCPUs |
| --- | --- | --- |
| AArch64 `9a9ea71a9a32` | Pass, 2/2 sampled | Pass, 4/4 sampled |
| RISC-V 64 `89917167ec09` | Pass, 2/2 sampled | Pass, 4/4 sampled |
| LoongArch64 `329f94c7b0c9` | Pass, 2/2 sampled | Pass, 4/4 sampled |
| MIPS64EL `e4e29c9e0b6c` | Pass, 2/2 sampled | Pass, 4/4 sampled |

The previous AArch64 build (`dac088b4a5b6`) completed per-slot I/O, flush and
host disk checks, but the probe died with SIGSEGV while the AP workers were
exiting. The failure also reproduced without `libstore` or disk I/O. GNU
Mach fixed the exception return path, which had checked the BSP's AST entry
instead of the current CPU's. Both retests with the relinked kernel passed
worker exit/join and processor-set cleanup as well as the device checks.

### Current EXT Read/Write Coverage

The Hurd `ext2fs` translator runs in user space above GNU Mach. The following
writable profiles are separate from the earlier read-only ext4 baseline:

| Format | AArch64 / 4 vCPU / VirtIO coverage |
| --- | --- |
| ext2 | 1 and 4 KiB read/write, sparse writes, remount and host filesystem check |
| ext3 | 1 and 4 KiB read/write with an internal journal; CRC32C crash/replay test |
| ext4 | 1, 2 and 4 KiB read/write with an internal journal; extent and indirect files, unwritten extents, indexed directories and translator attributes |

The runner verifies persisted data and checks the resulting images with
`e2fsck -fn`. Crash tests verify that both the translator and `e2fsck` recover
the committed fixture, including an existing data page overwritten through
a shared mapping and synced before the power cut. The tested ext4 format includes `metadata_csum`,
`flex_bg` and `64bit` group descriptors with 32-bit block numbers.

## Limits

The VirtIO boot matrix uses polled UART and block paths. It does not validate
UART or VirtIO interrupts, per-CPU timer delivery, interrupt routing, MSI/MSI-X,
or general PCI enumeration by `pci-arbiter`. It does not exercise networking
(`rumpnet`, `pfinet`, or `lwip`), USB, input, graphics, audio, or physical
devices. The separate i386 and x86-64 Hurd storage profiles cover QEMU PIIX
IDE via `rumpdisk`, not AHCI, NVMe, SCSI, or boot on physical hardware.

The `ext4-default` profile intentionally mounts read-only; use
`ext4-default-rw*` and the recovery profiles to test writes and replay.
The translator supports 1, 2 and 4 KiB filesystem blocks and single-user
external JBD2 journals in the supported format. It does not support block
numbers above 32 bits, `encrypt`, or `verity`. Clean, checksummed volumes
with `inline_data` or `bigalloc` are hard read-only. The translator can replay
supported transactions before mounting these volumes read-only, but refuses
recovery that requires orphan inode cleanup. Extent filesystems without a
journal are read-only. Stores exposing logical sectors larger than 1 KiB are not
supported. The journal protects metadata in writeback mode: ordinary file
data is not journaled, and asynchronous page writeback is not ordered against
metadata commits. Newly mapped data blocks are initialized before their
metadata can commit; with an external journal the translator flushes the
filesystem store before writing the commit record to the journal store.
Synchronous file sync and `O_SYNC` writes wait for file page writeback,
report failed page writes, and flush a capable backing store before
waiting for the metadata journal. A file with a failed page write keeps
reporting that error while its in-memory inode remains cached. Stopping QEMU
after a commit tests the recorded recovery scenario, not durability on
physical power loss or equivalence to Linux's other ext4 data modes.
