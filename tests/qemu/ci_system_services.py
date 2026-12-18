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
from artifacts import identity, image

ROOT = Path(__file__).resolve().parents[2]
PROMPT = r"root@turingos:[^\r\n\x1b]*# \x1b\[K"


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


def snapshot(child, cpu):
    pattern = re.compile(rf"RT_STATUS RUNNING cpu={cpu} samples=(\d+) last_ns=(\d+) max_ns=(\d+) "
                     r"sum_ns=(\d+) age_us=(\d+) ro=1 reads=(\d+) unavailable=(\d+) "
                     r"stale_handles=(\d+) instance=(\d+) priority=(\d+) device_max_us=(\d+) "
                     r"valid=([01]) output=([01]) recovery_us=(\d+) phase=RUNNING startup=(\d+) "
                     r"consecutive=0 peak_missing=(\d+) checks=(\d+) suppressed=(\d+)")
    deadline = time.monotonic() + 5
    while True:
        child.sendline("run rtstat")
        child.expect_exact("run: task exited with code: ")
        # The console can split a long printf across several coloured chunks.
        line = re.sub(r"\x1b\[[0-9;]*m", "", child.before)
        child.expect(r"(-?\d+)")
        if int(child.match[1]):
            raise RuntimeError(f"rtstat failed\n{line[-900:]}")
        child.expect(PROMPT)
        match = pattern.search(line)
        if match:
            break
        if (time.monotonic() >= deadline or not re.search(
                r"RT_STATUS (?:INITIALIZING|WAIT_DEVICE|READY|RECOVERING|DEGRADED) .*valid=0 output=0", line)):
            raise RuntimeError(f"no live read-only RT status\n{line[-900:]}")
        time.sleep(0.06)
    (count, last, maximum, total, age, reads, missing, stale, instance, priority,
     device_max, valid, output, recovery, startup, peak, checks, suppressed) = map(int, match.groups())
    if not startup or peak >= 20 or suppressed != missing + checks or not valid:
        raise RuntimeError("invalid readiness or missing safe output")
    if not (count and 0 < last <= maximum <= 40_000_000 and maximum <= total
            and age <= 150_000):
        raise RuntimeError("invalid RT measurement")
    if reads + missing != count or (reads and (priority != 80 or not instance or not device_max)):
        raise RuntimeError("invalid device accounting or inherited priority")
    if output != (count & valid) or (instance > 1 and not recovery):
        raise RuntimeError("invalid control output or missing recovery measurement")
    print(f"temp0 instance={instance} priority={priority} reads={reads} missing={missing} "
          f"stale={stale} device_max_us={device_max} recovery_us={recovery}", flush=True)
    return count, total, maximum, reads, missing, stale, instance


def interval(label, start, end, minimum):
    count, elapsed = end[0] - start[0], end[1] - start[1]
    if count < minimum or not 0 < elapsed <= count * end[2] or end[2] < start[2]:
        raise RuntimeError(f"invalid control progress during {label}: {start} -> {end}")
    if end[3] <= start[3]:
        raise RuntimeError(f"temperature service made no progress during {label}")
    print(f"PASS control {label} samples={count} mean_ns={elapsed // count} "
          f"boot_max_ns={end[2]}", flush=True)


def monitor(child, command, total_kib):
    child.sendline(command)
    child.expect_exact("TuringOS htop")
    child.expect_exact("Quit (q)")
    frame = re.sub(r"\x1b\[[0-9;]*[Hm]", "", child.before)
    mem = re.search(r"(\d+)/(\d+) KiB\]", frame)
    free = re.search(r"(\d+) KiB free", frame)
    boot = re.search(r"(\d+) KiB reserved", frame)
    if not (mem and free and boot and int(mem[2]) == total_kib
            and 0 < int(boot[1]) <= int(mem[1]) < total_kib
            and int(mem[1]) + int(free[1]) == total_kib
            and "2 CPUs:" in frame and "CPU0" in frame and "CPU1" in frame
            and "/4096 KiB" in frame and "native_shell" in frame):
        raise RuntimeError(f"invalid monitor summary: {frame[:900]}")
    if command == "htop":
        child.send("\x1b[17~")  # F6
        child.expect_exact("Sort: Time")
        child.send("/native")
        child.expect_exact("Filter: native_")
        child.send("\x1b")  # The kernel must pass Esc through to the TUI.
        child.expect_exact("Quit (q)")
        child.send("\x1b[21~")  # F10
    else:
        child.send("q")
    child.expect(PROMPT)
    print(f"PASS {command} RAM {mem[1]}/{mem[2]} KiB, {free[1]} free", flush=True)
    return int(mem[1])


def boot(work, disk, kernel, cpu, second=False):
    control = cpu is not None
    display = ["-device", "ramfb", "-fw_cfg", "name=opt/org.l4re/fb_res,string=800x600",
               "-device", "virtio-keyboard-device,bus=virtio-mmio-bus.3",
               "-device", "virtio-tablet-device,bus=virtio-mmio-bus.4"] if control else []
    slow = work / "slow"
    slow.write_text("#!/bin/sh\nsleep 3\nexec /bin/cat\n")
    slow.chmod(0o700)
    child = pexpect.spawn("qemu-system-arm", [
        "-M", "virt", "-cpu", "cortex-a15", "-smp", "2", "-m", "64M" if control else "48M",
        "-display", "none", "-monitor", "none", "-serial", "stdio", "-kernel", kernel,
        "-drive", f"if=none,id=d,file={disk},format=raw",
        "-device", "virtio-blk-device,drive=d,bus=virtio-mmio-bus.1",
        "-netdev", f"user,id=n,guestfwd=tcp:10.0.2.100:9000-cmd:/bin/cat,guestfwd=tcp:10.0.2.100:9001-cmd:{slow}",
        "-device", "virtio-net-device,netdev=n,bus=virtio-mmio-bus.0",
        *display,
        *(["-fw_cfg", "name=opt/org.turingos/verbose-boot,string=1"] if second else []),
    ], encoding="utf-8", codec_errors="replace", timeout=30)

    def command(line, *patterns):
        child.sendline(line)
        for pattern in patterns:
            child.expect(pattern)
        child.expect(PROMPT)
        print("PASS", line, flush=True)

    with (work / "serial.log").open("a") as log:
        child.logfile_read = log
        try:
            child.expect_exact("TURINGOS_BUILD " + identity(kernel)["build_id"])
            child.expect_exact("login: ")
            startup = child.before.replace("\r", "")
            if "startup not confirmed" in startup or not startup.endswith("(ttyS0)\n\n"):
                raise RuntimeError(f"login prompt preceded by unexpected output\n{startup[-600:]}")
            # Same image, detailed diagnostics on the second boot only.
            details = ("moving module ", "ROMFS: [", "Dump of all resource maps", "VQ[")
            for token in details:
                if (token in startup) != second:
                    raise RuntimeError(f"unexpected boot verbosity for {token!r}")
            for service in ("authd", "netd", "ext4", "drvd", "kern"):
                if not re.search(rf"^\[ *\d+\.\d{{6}}\] {service}: ", startup, re.M):
                    raise RuntimeError(f"missing timestamped startup log for {service}")
            if not second and ("programs library not available" in startup or
                               "op_release: freed handle" in startup or "DMA @" in startup):
                raise RuntimeError("debug diagnostics on the default console")
            # Sending a complete username immediately can hide late boot logs.
            # Check both the idle prompt and a partially typed username.
            if second:
                child.send("ro")
                child.expect_exact("ro")
                if child.before:
                    raise RuntimeError(f"output before username echo: {child.before!r}")
            if child.expect([r"(?s).+", pexpect.TIMEOUT], timeout=0.5) == 0:
                raise RuntimeError(f"output interrupted the login prompt: {child.after!r}")
            child.sendline("ot" if second else "root")
            child.expect_exact("Password:")
            child.sendline("12345678")
            child.expect_exact("root@turingos:~# \x1b[K")
            if "12345678" in child.before:
                raise RuntimeError("serial console echoed the password")
            print("PASS uninterrupted serial login", flush=True)
            for ending in ("\r", "\n", "\r\n"):
                child.send(ending)
                child.expect(PROMPT)
                if child.before.replace("\r", "") != "\n":
                    raise RuntimeError(f"unexpected Enter output: {child.before!r}")
                child.send("ls /" + ending)
                child.expect(PROMPT)
                lines = child.before.replace("\r", "").split("\n")
                if len(lines) != 4 or "bin" not in lines[1] or "home" not in lines[2] or lines[3]:
                    raise RuntimeError(f"unexpected ls spacing: {child.before!r}")
            print("PASS one newline per CR, LF and CRLF", flush=True)
            if control:
                start = snapshot(child, cpu)
            if second:
                command("cat /run/session", "No such file")
                command("cat ~/saved", r"\| persistent")
                command("cat /home/work/note", r"\| saved")
                command("rm /home/work/note")
                command("cat /ext4/work/note", "No such file")
                command("run app run calc", r"run: task exited with code: 7")
                command("app install calc v2 /ext4/nine.wasm", "installed calc v2")
                digest = hashlib.sha256((work / "nine.wasm").read_bytes()).hexdigest()
                command(f"echo damaged >/ext4/apps/calc.{digest}")
                command(f"cat /ext4/apps/calc.{digest}", r"\| damaged")
                command("run app run calc", r"run: task exited with code: 7")
                command("cat /tmp/first", r"No such file")
                if control:
                    interval("reboot", start, snapshot(child, cpu), 1)
                return
            total_kib = (64 if control else 48) * 1024
            used = monitor(child, "htop", total_kib)
            command("cat /proc/meminfo", rf"MemTotal:\s+{total_kib} kB", r"MemUsed:\s+\d+ kB")
            command("ls /", r"\bbin\s+etc\s+lib\s+opt\s+rom\s+run\s+sys\s+var\s+"
                            r"dev\s+home\s+mnt\s+proc\s+root\s+svc\s+tmp\b")
            command("pwd", r"/root\r")
            command("echo $USER $HOME $PATH", r"\| root /root /bin:/rom")
            child.sendline("ls /home")
            child.expect(PROMPT)
            if re.search(r"\b(lixiang|apps|data|etc|syslog\.txt|lost\+found)\b", child.before):
                raise RuntimeError(f"unexpected home contents: {child.before!r}")
            command("/bin/cat /etc/hostname", r"\| turingos")
            command("cd /etc")
            command("ls", r"hostname\s+network\s+passwd\s+shadow")
            command("cd ~")
            command("echo persistent >saved")
            command("cd /")
            command("cd")
            command("cat saved", r"\| persistent")
            command("echo volatile >/run/session")
            command("cat /run/session", r"\| volatile")
            command("cat /tmp/session", "No such file")
            command("cat /tmp/../run/session", "Invalid argument")
            command("ls /var", r"cache\s+lib\s+log")
            command("ls /opt", r"\bapps\b")
            command("mkdir /home/work")
            command("cd /home/work")
            command("echo saved >note")
            command("cat note", r"\| saved")
            command("cd ..")
            command("pwd", r"/home\r")
            command("cd /")
            command("cat /ext4/work/note", r"\| saved")
            if control:
                command("run rtstat --orphan", "RT_DEVFS exit without close", "run: task exited with code: 0")
                command("run rtstat --device", r"RT_DEVFS PASS c100=2[45]\d\d instance=\d+ skipped=[1-9]\d* "
                        r"timeout=1 readers=2", "run: task exited with code: 0")
                time.sleep(1.2)
                idle = snapshot(child, cpu)
                interval("idle", start, idle, 10)
                command("exectest --cpu-load", "LOAD PASS cpu=0 duration_ms=2000")
                loaded = snapshot(child, cpu)
                interval("CPU load", idle, loaded, 39)
                child.sendline("run lvgl-desktop &")
                child.expect_exact("lvgl-desktop: UI loop running")
                time.sleep(1.2)
                loaded_before_desktop = loaded
                loaded = snapshot(child, cpu)
                interval("desktop", loaded_before_desktop, loaded, 10)
                if monitor(child, "top", total_kib) <= used:
                    raise RuntimeError("desktop allocations missing from physical RAM")
            command("temp", r"[0-9]+\.[0-9]+ °C")
            if control:
                child.sendline("run rtstat --watch &")
                child.expect_exact("RT_DEVFS waiting for replacement")
            for _ in range(2 if control else 1):
                requested = time.monotonic_ns()
                child.sendline("svc restart temp0")
                child.expect(r"temp0 stopped")
                stopped = time.monotonic_ns()
                child.expect(r"registered as dev/temp0")
                registered = time.monotonic_ns()
                command("temp", r"[0-9]+\.[0-9]+ °C")
                if control:
                    time.sleep(0.35)
                    resumed = snapshot(child, cpu)
                    if not (resumed[6] == loaded[6] + 1 and resumed[5] == loaded[5] + 1
                            and resumed[4] > loaded[4] and resumed[3] > loaded[3]):
                        raise RuntimeError(f"stale session or missing recovery: {loaded} -> {resumed}")
                    print("PASS temp0 restart, stale handle rejected, output resumed "
                          f"host_stop_ms={(stopped-requested)//1000000} "
                          f"host_register_ms={(registered-stopped)//1000000}", flush=True)
                    loaded = resumed
            command("help", r"ROM programs:", r"wasm-run")
            command("dmesg", "DEBUG .*native_shell starting", "INFO .*shell ready")
            command("tmpfstest", r"tmpfstest: PASS")
            command("echo 'pipe one'|cat|cat >/tmp/first")
            command("echo '|' | cat", r"\| \|")
            command("echo two >>/tmp/first")
            command("cat </tmp/first|cat", r"\| pipe one", r"\| two")
            command("cat /home/large.txt | cat >/home/copy.txt")
            child.sendline("run netcat 10.0.2.100 9001 slow &")
            child.expect_exact("netcat: sent 4 bytes to 10.0.2.100:9001")
            t = time.monotonic()
            command("ifconfig | cat", r"\| vn0: flags=")
            command("netcat 10.0.2.100 9000 probe", r"netcat: recv 5 bytes: probe")
            elapsed = time.monotonic() - t
            if elapsed >= 2:
                raise RuntimeError(f"slow peer blocked fast path for {elapsed:.3f}s")
            child.expect_exact("netcat: recv 4 bytes: slow")
            print(f"PASS netd concurrent control + echo in {elapsed:.3f}s with 3s peer")
            child.sendline("exectest --pipe-bench")
            child.expect(r"PIPE PASS bytes=65536 Bps=(\d+) max_ns=(\d+) cpu_us=(-?\d+)")
            rate, worst, client_cpu_us = map(int, child.match.groups())
            print(f"pipe 65536 bytes Bps={rate} max_ns={worst} client_cpu_us={client_cpu_us}", flush=True)
            if (rate < int(os.getenv("PIPE_MIN_BPS", 131072)) or worst <= 0
                    or worst > int(os.getenv("PIPE_MAX_NS", 100_000_000))
                    or not 0 <= client_cpu_us <= int(os.getenv("PIPE_MAX_CPU_US", 500000))):
                raise RuntimeError("pipe performance gate failed")
            child.expect(PROMPT)
            command("exectest --limits", "LIMITS PASS cpu=0 memory=12MiB oversized=denied")
            command("exectest --caps", "netd=0 data=0 ext4=0 tmp=0 authd=0 rt_status=0 control=0 "
                    "rt_temp=0 rt_sensor=0 reset_temp=0")
            command("app install logger v1 /rom/exectest data", "installed logger v1")
            command("run app run logger --caps /data/log", "netd=0 data=1 ext4=0 tmp=0 authd=0",
                    r"run: task exited with code: 0")
            command("run app run logger --caps /ext4/private.txt", r"run: task exited with code: 1")
            command("run app run logger --caps /home/private.txt", r"run: task exited with code: 1")
            command("run app run logger --caps /var/lib/log", r"run: task exited with code: 1")
            command("cat /var/lib/log", r"\| application data")
            command("run wasm-run /home/seven.wasm", r"run: task exited with code: 7")
            command("app install calc v1 /home/seven.wasm", "installed calc v1")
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
                interval("services", loaded, snapshot(child, cpu), 10)
        except (pexpect.EOF, pexpect.TIMEOUT):
            log.flush()
            raise RuntimeError(f"guest did not produce expected output\n{child.before[-2500:]}") from None
        finally:
            child.close(force=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    cpus = {"native-shell": None, "control-demo": 1, "control-shared": 0}
    parser.add_argument("--entry", choices=cpus, default="native-shell")
    entry = parser.parse_args().entry
    kernel = image(entry)
    cpu = cpus[entry]
    with tempfile.TemporaryDirectory(prefix="turingos-services-") as directory:
        work = Path(directory)
        disk = prepare(work)
        boot(work, disk, kernel, cpu)
        boot(work, disk, kernel, cpu, second=True)
        result = subprocess.run(["debugfs", "-R", "cat /copy.txt", disk], check=True, capture_output=True)
        assert hashlib.sha256(result.stdout).digest() == hashlib.sha256((work / "large.txt").read_bytes()).digest()
        if cpu is not None and "RT_DEVFS PASS stale=1" not in (work / "serial.log").read_text():
            raise RuntimeError("open file description did not reject a new device instance")
        if re.search(r"unhandled .*page fault|FATAL: Fatal signal|\[benchmark\] FAIL|lua error:|"
                     r"Out of memory requesting|pipeline launch or redirection failed|RTMGR FAIL",
                     (work / "serial.log").read_text()):
            raise RuntimeError("guest fault during service regression")
        print("PASS reboot, persistent rollback, volatile tmp, exact 16 KiB pipe transfer")


if __name__ == "__main__":
    main()
