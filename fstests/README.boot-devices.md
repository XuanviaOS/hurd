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
for profile in ext3-replay ext4-replay ext4-replay-invalid \
               ext4-replay-csum ext4-replay-csum-invalid ext4-replay-csum-64bit; do
    HURD_BOOT_ROOT=virtio HURD_BOOT_CHECKS=filesystem \
        bash "$src/fstests/boot-core.sh" aarch64 "$kernel" "$stage" \
        "$sysroot" "$out/boot-core" "$out/recovery" "$profile" || exit
done
```

The success profiles verify persisted data, a cleared recovery flag and a clean
`e2fsck -fn`. The invalid profiles require refusal without changing the image.
The 64-bit journal profile uses CRC32C v3 and proves that a wide revoke record
suppresses an older block write. The filesystem itself still uses 32-bit block
numbers. This is opt-in recovery of supported internal journals; it does not
enable ext4 writes after recovery or replay of default `metadata_csum` images.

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

## Limits

The current UART and block paths are polled. This matrix does not validate
UART or block interrupts, per-CPU timer delivery, interrupt routing, MSI/MSI-X,
or general PCI enumeration by `pci-arbiter`. It does not exercise networking
(`rumpnet`, `pfinet`, or `lwip`), other storage controllers (`rumpdisk`, AHCI,
NVMe or SCSI), USB, input, graphics, audio, or physical devices. Passing the
`ext4-default` profile means a supported clean filesystem can be read, not that
it can be written or recovered.
