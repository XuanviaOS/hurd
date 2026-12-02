import argparse
import os
import pathlib
import re
import selectors
import subprocess
import time


def read_secret(path):
    value = pathlib.Path(path).read_bytes().removesuffix(b"\n")
    if not value or b"\n" in value or b"\r" in value:
        raise ValueError("Each password file must contain one nonempty line")
    return value


class Console:
    def __init__(self, process, log, timeout):
        self.process = process
        self.log = log
        self.timeout = timeout
        self.pending = b""
        self.selector = selectors.DefaultSelector()
        self.selector.register(process.stdout, selectors.EVENT_READ)

    def send(self, value):
        self.process.stdin.write(value + b"\r")
        self.process.stdin.flush()

    def expect(self, pattern):
        deadline = time.monotonic() + self.timeout
        while True:
            match = re.search(pattern, self.pending)
            if match:
                self.pending = self.pending[match.end():]
                return
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not self.selector.select(remaining):
                raise RuntimeError(f"Serial timeout waiting for {pattern!r}")
            chunk = self.process.stdout.read1(65536)
            if not chunk:
                raise RuntimeError(f"QEMU exited waiting for {pattern!r}")
            self.log.write(chunk)
            self.log.flush()
            self.pending = (self.pending + chunk)[-131072:]


def check(console, arch, root_password, user_password, filesystem, efi_acpi):
    prompt = rb"(?:xuanviaos )?login: "
    if arch in ("x86_64", "i686"):
        if os.environ.get("HURD_LOGIN_X86_EFI_ESP"):
            console.expect(rb"XuanviaOS: GRUB x86 EFI console test")
        if efi_acpi:
            console.expect(rb"ACPI: RSDP from EFI" + efi_acpi.encode() + rb"\b")
            console.expect(rb"ACPI: APIC \b")
            console.expect(rb"irq handler \[\d+\]:[^\r\n]+ for acpi\b")
        console.expect(rb"concurrent boot in runlevel 2")
    else:
        console.expect(rb"Starting /hurd/init\b")
        console.expect(rb"Starting XuanviaOS console services")
    console.expect(prompt)
    console.send(b"root")
    console.expect(rb"(?i)password[^\r\n]*: ?")
    console.send(b"incorrect-" + root_password)
    console.expect(rb"(?i)invalid password|authentication fail|login incorrect")
    console.expect(prompt)

    for user, password, uid, suffix in (
        (b"root", root_password, b"0", rb"#"),
        (b"user", user_password, b"1000", rb"\$"),
    ):
        shell = user + rb"@xuanviaos:~" + suffix + rb" "
        console.send(user)
        console.expect(rb"(?i)password[^\r\n]*: ?")
        console.send(password)
        console.expect(shell)
        home = b"/root" if uid == b"0" else b"/home/user"
        checks = [
            (b"id -u", uid),
            (b"hostname", b"xuanviaos"),
            (b'printf "%s\\n" "$HOME"', home),
        ]
        if uid == b"0" and filesystem:
            checks.append((
                b'if { printf test > /root/.console-login-test; } 2>/dev/null; then '
                b'echo ROOT-WRITABLE; else echo ROOT-READONLY; fi',
                b"ROOT-READONLY" if filesystem == "ext4" else b"ROOT-WRITABLE",
            ))
        if uid != b"0":
            checks.append((b'test ! -r /etc/shadow && echo SHADOW-PROTECTED', b"SHADOW-PROTECTED"))
        for command, output in checks:
            console.send(command)
            console.expect(rb"[\r\n]" + re.escape(output) + rb"\r*\n")
            console.expect(shell)
        console.send(b"exit")
        console.expect(prompt)


def main():
    parser = argparse.ArgumentParser(description="Exercise authenticated Hurd console sessions")
    parser.add_argument("arch")
    parser.add_argument("image")
    parser.add_argument("root_password_file")
    parser.add_argument("user_password_file")
    parser.add_argument("serial_log")
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--filesystem", choices=["ext2", "ext3", "ext4"])
    parser.add_argument("--efi-acpi", choices=["32", "64"])
    args = parser.parse_args()
    if args.efi_acpi and (args.arch not in ("x86_64", "i686")
                         or not os.environ.get("HURD_LOGIN_X86_EFI_ESP")):
        parser.error("--efi-acpi requires an x86 EFI disk")
    root_password = read_secret(args.root_password_file)
    user_password = read_secret(args.user_password_file)
    run_qemu = pathlib.Path(__file__).with_name("run-login-qemu.sh")
    os.umask(0o077)
    log_path = pathlib.Path(args.serial_log)
    with log_path.open("xb") as log:
        try:
            with subprocess.Popen(
                ["bash", str(run_qemu), args.arch, args.image],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                env=dict(os.environ, HURD_LOGIN_SNAPSHOT="on"),
            ) as process:
                try:
                    check(Console(process, log, args.timeout), args.arch, root_password, user_password,
                          args.filesystem, args.efi_acpi)
                finally:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
        finally:
            serial = log_path.read_bytes()
            redacted = serial.replace(root_password, b"[redacted]").replace(user_password, b"[redacted]")
            if serial != redacted:
                log_path.write_bytes(redacted)
                raise RuntimeError("A console password was echoed and has been redacted")
    acpi_result = f"EFI{args.efi_acpi} RSDP, APIC and ACPI IRQ passed; " if args.efi_acpi else ""
    print(f"{args.arch}: {acpi_result}wrong password rejected; root and user sessions passed")


if __name__ == "__main__":
    main()
