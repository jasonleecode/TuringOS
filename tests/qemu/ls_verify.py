#!/usr/bin/env python3
"""Verify the cleaned-up root listing (dev dedup + /svc + /dev nodes).

Boots, logs in, and checks:
  ls /     -> 15 top-level directories without trailing slashes and no loose
              service/device gate caps (authd spawnd syslogd fb input rtc)
  ls /svc  -> authd spawnd syslogd
  ls /dev  -> rtc0 input0 null zero
"""
import os, re, sys
import pexpect

from artifacts import OUT, image
IMAGE = image()
DISK = str(OUT / "virt_disk.img")

# GPU mode (LS_VERIFY_GPU=1): add the ramfb framebuffer + fw_cfg resolution so
# bootstrap registers the "vesa" cap, fb-drv starts, and /dev/fb0 appears.
GPU = os.environ.get("LS_VERIFY_GPU") == "1"
gpu_args = ("-device ramfb -fw_cfg name=opt/org.l4re/fb_res,string=800x600"
            if GPU else "")

disk = (f"-drive if=none,id=vdisk,file={DISK},format=raw "
        "-device virtio-blk-device,drive=vdisk,bus=virtio-mmio-bus.1")
cmd = (f"qemu-system-arm -M virt -cpu cortex-a15 -m 48M -smp 2 "
       f"-kernel {IMAGE} -display none -serial stdio -monitor none "
       f"-netdev user,id=net0 -device virtio-net-device,netdev=net0,bus=virtio-mmio-bus.0 "
       f"{gpu_args} {disk}")

ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
def clean(s):
    s = ANSI.sub("", s)
    s = s.replace("\r", "\n").replace("\b", "")
    return s

PROMPT = r"root@[\w.-]+:~# \x1b\[K"

def run_ls(child, path):
    # Match the empty edit line, not a prompt echoed by a partial redraw.
    cmdline = f"ls {path}"
    child.sendline(cmdline)
    child.expect(PROMPT, timeout=15)
    listing = clean(child.before).rsplit(cmdline, 1)[-1].strip()
    names = listing.split()
    if any(name.endswith("/") for name in names):
        fails.append(f"trailing slash in {path}: {names}")
    return set(names), listing


child = pexpect.spawn(cmd, encoding="utf-8", timeout=120)
child.logfile = sys.stdout
rc = 0
fails = []
try:
    child.expect(r"login:", timeout=90)
    child.sendline("root")
    child.expect(r"[Pp]assword:", timeout=10)
    child.sendline("12345678")
    child.expect(PROMPT, timeout=20)

    root, root_raw = run_ls(child, "/")
    svc, _ = run_ls(child, "/svc")
    dev, _ = run_ls(child, "/dev")
    for path, expected in [("/etc", {"hostname", "network", "passwd", "shadow"}),
                           ("/opt", {"apps"}), ("/var", {"lib", "log", "cache"}),
                           ("/var/log", {"syslog"}), ("/bin", {"cat", "echo", "ping"}),
                           ("/lib", {"libreadline.so"})]:
        names, _ = run_ls(child, path)
        if not expected.issubset(names):
            fails.append(f"{path} missing {expected - names}")

    print("\n\n--- parsed root tokens:", sorted(root))
    print("--- parsed /svc tokens:", sorted(svc))
    print("--- parsed /dev tokens:", sorted(dev))

    # Exact membership and count catch leaked service caps and duplicates.
    expected = set("bin dev etc home lib mnt opt proc rom root run svc sys tmp var".split())
    if root != expected or len(root_raw.split()) != len(expected):
        fails.append(f"unexpected root listing {root_raw!r}")
    for want in ("authd", "spawnd", "syslogd"):
        if want not in svc: fails.append(f"/svc missing '{want}'")
    dev_want = ("rtc0", "input0", "null", "zero")
    if GPU:
        dev_want += ("fb0",)   # framebuffer present in --gpu mode
    for want in dev_want:
        if want not in dev: fails.append(f"/dev missing '{want}'")
    if not GPU and "fb0" in dev:
        fails.append("/dev shows 'fb0' without a framebuffer")

    if fails:
        print("\n\n=== RESULT: FAIL ===")
        for f in fails: print("  -", f)
        rc = 1
    else:
        print("\n\n=== RESULT: PASS — root deduped & decluttered; /svc and /dev populated ===")
except pexpect.TIMEOUT:
    print("\n\n=== RESULT: FAIL — timeout ==="); rc = 3
except pexpect.EOF:
    print("\n\n=== RESULT: FAIL — QEMU exited early ==="); rc = 4
finally:
    try: child.sendcontrol('a'); child.send('x')
    except Exception: pass
    try: child.close(force=True)
    except Exception: pass
sys.exit(rc)
