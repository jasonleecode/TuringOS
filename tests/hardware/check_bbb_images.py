#!/usr/bin/env python3
"""Inspect published, uncompressed BBB artifacts without touching a board."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/build"))
from manifest import verify as check_manifest

DRIVER = ROOT / "pkg/drivers/bbb-lab"


def firmware(pasm):
    source = (DRIVER / "src/devices.h").read_text().split("Firmware[] = {", 1)[1].split("};", 1)[0]
    words = [int(w, 16) for w in re.findall(r"0x[0-9a-f]{8}", source)]
    if not 0 < len(words) <= 2048:
        raise ValueError("invalid PRU0 image length")
    data = struct.pack(f"<{len(words)}I", *words)
    if pasm:
        with tempfile.TemporaryDirectory() as tmp:
            shutil.copy(DRIVER / "firmware/mailbox.p", tmp)
            subprocess.run([pasm.resolve(), "-V3", "-b", "mailbox.p"], cwd=tmp, check=True)
            if data != (Path(tmp) / "mailbox.bin").read_bytes():
                raise ValueError("PRU source and embedded image differ")
    return data


def verify(out, pru):
    board = out / "artifacts/bbb"
    regular = (board / "fiasco").read_bytes()
    experiment = (board / "bbb-rt-gpio/fiasco").read_bytes()
    if regular == experiment or experiment != (board / "bbb-rt-stress/fiasco").read_bytes():
        raise ValueError("incorrect kernel selection")
    for name in ("bbb-native-shell", "bbb-rt-gpio", "bbb-rt-stress"):
        elf = (board / name / "bootstrap.elf").read_bytes()
        check_manifest(elf, board/name/"manifest.json", "bbb", name, (board/name/"fiasco").read_bytes())
        rt, lab = name != "bbb-native-shell", name == "bbb-rt-stress"
        if elf[:6] != b"\x7fELF\1\1" or struct.unpack_from("<H", elf, 18)[0] != 40:
            raise ValueError(f"{name} is not ELF32 ARM")
        if struct.unpack_from("<I", elf, 24)[0] != 0x81000000:
            raise ValueError(f"{name} entry changed, recheck load addresses")
        if b"irq(98," not in elf or b"irq(96," in elf:
            raise ValueError(f"{name} wrong GPIO1 IRQ assignment")
        for expected, markers in [
            (not rt, [regular]),
            (rt, [experiment, b"BBB_RT timer=2", b"BBB_BUDGET ", b"BBB_LOCK ", b"BBB_EDGE ", b"BBB_CONTROLLER"]),
            (lab, [pru, b"BBB_LAB PASS", b"vbus_lab", b"turingos,bbb-lab"]),
        ]:
            if any((m in elf) != expected for m in markers):
                raise ValueError(f"{name} kernel, firmware or driver mismatch")
        print(f"PASS {name} SHA256={hashlib.sha256(elf).hexdigest()}")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--pasm", type=Path, help="optionally check PRU code using TI pasm")
    cli.add_argument("--out", type=Path, default=Path(os.getenv("BUILD_OUT", ROOT / "build")))
    args = cli.parse_args()
    verify(args.out, firmware(args.pasm))
