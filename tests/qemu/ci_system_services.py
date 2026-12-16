#!/usr/bin/env python3
"""Exercise the virt system image using a fresh disposable disk across two boots."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

import pexpect
from artifacts import image

ROOT = Path(__file__).resolve().parents[2]


def prepare(work):
    disk = work / "disk.img"
    with disk.open("wb") as f:
        f.truncate(32 << 20)
    subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096", "-O", "^has_journal", disk], check=True)
    subprocess.run([ROOT / "tools/run/seed_auth.sh", "--disk", disk], check=True, stdout=subprocess.DEVNULL)
    # Exported main() returns the supplied small integer.
    module = bytes.fromhex("0061736d01000000 0105016000017f 03020100 070801046d61696e0000 0a0601040041")
    fixtures = {"seven.wasm": module + bytes([7, 11]), "nine.wasm": module + bytes([9, 11]),
                "no-main.wasm": module[:8], "large.txt": b"1234567890abcdef" * 1024 + b"\n"}
    for name, payload in fixtures.items():
        (work / name).write_bytes(payload)
        subprocess.run(["debugfs", "-w", "-R", f"write {name} {name}", disk],
                       cwd=work, check=True, capture_output=True)
    return disk


def snapshot(child):
    child.sendline("run rtstat")
    if child.expect([r"RT_STATUS RUNNING cpu=1 samples=(\d+) last_ns=(\d+) max_ns=(\d+) "
                     r"sum_ns=(\d+) age_us=(\d+) ro=1", r"run: (?:task exited|failed to start)"]):
        raise RuntimeError(f"no live read-only RT status\n{child.before[-900:]}")
    count, last, maximum, total, age = map(int, child.match.groups())
    child.expect_exact("run: task exited with code: 0")
    child.expect_exact("turingos>")
    if not (count and 0 < last <= maximum <= 40_000_000 and maximum <= total
            and age <= 150_000):
        raise RuntimeError("invalid RT measurement")
    return count, total, maximum


def interval(label, start, end, minimum):
    count, elapsed = end[0] - start[0], end[1] - start[1]
    if count < minimum or not 0 < elapsed <= count * end[2] or end[2] < start[2]:
        raise RuntimeError(f"invalid control progress during {label}: {start} -> {end}")
    print(f"PASS control {label} samples={count} mean_ns={elapsed // count} "
          f"boot_max_ns={end[2]}", flush=True)


def boot(work, disk, kernel, control, second=False):
    child = pexpect.spawn("qemu-system-arm", [
        "-M", "virt", "-cpu", "cortex-a15", "-smp", "2", "-m", "48M",
        "-display", "none", "-monitor", "none", "-serial", "stdio", "-kernel", kernel,
        "-drive", f"if=none,id=d,file={disk},format=raw",
        "-device", "virtio-blk-device,drive=d,bus=virtio-mmio-bus.1",
        "-netdev", "user,id=n,guestfwd=tcp:10.0.2.100:9000-cmd:/bin/cat",
        "-device", "virtio-net-device,netdev=n,bus=virtio-mmio-bus.0",
    ], encoding="utf-8", codec_errors="replace", timeout=30)

    def command(line, *patterns):
        child.sendline(line)
        for pattern in patterns:
            child.expect(pattern)
        child.expect_exact("turingos>")
        print("PASS", line, flush=True)

    with (work / "serial.log").open("a") as log:
        child.logfile_read = log
        try:
            child.expect_exact("login:")
            child.sendline("root")
            child.expect_exact("Password:")
            child.sendline("12345678")
            child.expect_exact("turingos>")
            if control:
                start = snapshot(child)
            if second:
                command("run app run calc", r"run: task exited with code: 7")
                command("app install calc v2 /ext4/nine.wasm", "installed calc v2")
                digest = hashlib.sha256((work / "nine.wasm").read_bytes()).hexdigest()
                command(f"echo damaged >/ext4/apps/calc.{digest}", r"op_release: freed handle")
                command("run app run calc", r"run: task exited with code: 7")
                command("cat /tmp/first", r"No such file")
                if control:
                    interval("reboot", start, snapshot(child), 1)
                return
            if control:
                time.sleep(1.2)
                idle = snapshot(child)
                interval("idle", start, idle, 10)
                command("exectest --cpu-load", "LOAD PASS cpu=0 duration_ms=2000")
                loaded = snapshot(child)
                interval("CPU load", idle, loaded, 39)
            command("temp", r"[0-9]+\.[0-9]+ °C")
            child.sendline("svc restart temp0")
            child.expect(r"temp0 stopped")
            child.expect(r"registered as dev/temp0")
            command("temp", r"[0-9]+\.[0-9]+ °C")
            command("help", r"ROM programs:", r"wasm-run")
            command("tmpfstest", r"tmpfstest: PASS")
            command("echo 'pipe one'|cat|cat >/tmp/first", r"op_release: freed handle for '/first'")
            command("echo '|' | cat", r"\| \|")
            command("echo two >>/tmp/first", r"op_release: freed handle for '/first'")
            command("cat </tmp/first|cat", r"\| pipe one", r"\| two")
            command("cat /ext4/large.txt | cat >/ext4/copy.txt", r"op_release: freed handle for '/copy.txt'")
            command("ifconfig | cat", r"\| vn0: flags=")
            command("netcat 10.0.2.100 9000 probe", r"netcat: recv 5 bytes: probe")
            child.sendline("exectest --pipe-bench")
            child.expect(r"PIPE PASS bytes=65536 Bps=(\d+) max_ns=(\d+) cpu_us=(-?\d+)")
            rate, worst, cpu = map(int, child.match.groups())
            print(f"pipe 65536 bytes Bps={rate} max_ns={worst} client_cpu_us={cpu}", flush=True)
            if (rate < int(os.getenv("PIPE_MIN_BPS", 131072)) or worst <= 0
                    or worst > int(os.getenv("PIPE_MAX_NS", 100_000_000))
                    or not 0 <= cpu <= int(os.getenv("PIPE_MAX_CPU_US", 500000))):
                raise RuntimeError("pipe performance gate failed")
            child.expect_exact("turingos>")
            command("exectest --limits", "LIMITS PASS cpu=0 memory=12MiB oversized=denied")
            command("exectest --caps", "netd=0 data=0 ext4=0 tmp=0 authd=0 rt_status=0 control=0")
            command("app install logger v1 /rom/exectest data", "installed logger v1")
            command("run app run logger --caps /data/log", "netd=0 data=1 ext4=0 tmp=0 authd=0",
                    r"run: task exited with code: 0")
            command("run app run logger --caps /ext4/private.txt", r"run: task exited with code: 1")
            command("cat /ext4/data/log", r"\| application data")
            command("run wasm-run /ext4/seven.wasm", r"run: task exited with code: 7")
            command("app install calc v1 /ext4/seven.wasm", "installed calc v1")
            command("app install calc v2 /ext4/nine.wasm", "installed calc v2")
            command("run app run calc", r"run: task exited with code: 9")
            command("run app install calc bad /ext4/seven.wasm sha256=abc", "checksum mismatch",
                    r"run: task exited with code: 1")
            command("run app install calc broken /ext4/no-main.wasm", "invalid entry", r"run: task exited with code: 1")
            command("app install args v1 /rom/echo", "installed args v1")
            command("app run args nested-output | cat", r"\| nested-output")
            command("app rollback calc", "rolled back calc to v1")
            command("app status calc", r"calc v1 wasm permissions=none")
            if control:
                interval("services", loaded, snapshot(child), 10)
        except (pexpect.EOF, pexpect.TIMEOUT):
            log.flush()
            raise RuntimeError(f"guest did not produce expected output\n{child.before[-2500:]}") from None
        finally:
            child.close(force=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--entry", choices=["native-shell", "control-demo"], default="native-shell")
    entry = parser.parse_args().entry
    kernel = image(entry)
    control = entry == "control-demo"
    with tempfile.TemporaryDirectory(prefix="turingos-services-") as directory:
        work = Path(directory)
        disk = prepare(work)
        boot(work, disk, kernel, control)
        boot(work, disk, kernel, control, second=True)
        result = subprocess.run(["debugfs", "-R", "cat /copy.txt", disk], check=True, capture_output=True)
        assert hashlib.sha256(result.stdout).digest() == hashlib.sha256((work / "large.txt").read_bytes()).digest()
        if re.search(r"unhandled .*page fault|FATAL: Fatal signal|\[benchmark\] FAIL|lua error:",
                     (work / "serial.log").read_text()):
            raise RuntimeError("guest fault during service regression")
        print("PASS reboot, persistent rollback, volatile tmp, exact 16 KiB pipe transfer")


if __name__ == "__main__":
    main()
