#!/usr/bin/env python3
"""Check a BBB lab run using captured physical edges and the guest serial log."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/build"))
import manifest

from rt_response import analyze

COUNT = 1000
PERIOD_NS = 10_000_000
DEADLINE_NS = 2_000_000
INPUT_NS = OUTPUT_NS = 100_000  # Board::Deadline lab allocations


def verify(rows, uncertainty):
    # Capture input rising edges and BOTH output edges from low, without filtering.
    if not 0 <= uncertainty < DEADLINE_NS:
        raise ValueError("invalid instrument uncertainty")
    last_input = None
    worst = 0
    worst_seq = 0
    for seq in range(1, COUNT + 1):
        try:
            t, channel, level = next(rows)
            t = int(t)
            if channel != "in" or level != "1" or t < 0:
                raise ValueError(f"unexpected input at event {seq}")
            if last_input is not None and not PERIOD_NS <= t - last_input <= PERIOD_NS * 2:
                raise ValueError(f"invalid spacing at event {seq}")
            last_input = t
            finish, channel, level = next(rows)
            if channel != "out" or int(level) != (seq & 1):
                raise ValueError(f"wrong output at event {seq}")
            delta = int(finish) - t
            if delta < 0 or delta + uncertainty > DEADLINE_NS:
                raise ValueError(f"deadline or ordering violation at event {seq} ({delta} ns)")
            if delta >= worst:
                worst, worst_seq = delta, seq
        except StopIteration:
            raise ValueError(f"incomplete capture at event {seq}") from None
    if next(rows, None) is not None:
        raise ValueError("extra edge after final output")
    return dict(samples=COUNT, worst_event=worst_seq, max_ns=worst,
                uncertainty_ns=uncertainty, deadline_ns=DEADLINE_NS)


def trace(log, worst_event, profile):
    """Correlate by sequence only. Instrument and guest clocks need not agree."""
    def one(pattern):
        matches = re.findall(pattern, log)
        if len(matches) != 1:
            raise ValueError(f"missing or duplicate record {pattern}")
        return matches[0]

    pll, div = one(r"BBB_RT timer=2 hz=24000000 irq=68 gpio=98 pll=([0-9a-fA-F]+) m2=([0-9a-fA-F]+)\b")
    used, irqs = map(int, one(r"BBB_BUDGET grant_us=500 used_us=(\d+) irq=(\d+)\b"))
    masked, late, stress = map(int, one(
        r"BBB_TIMING masked_ticks=(\d+) late_ticks=(\d+) faults=0 stress=([01])\b"))
    lock, count = map(int, one(r"BBB_LOCK max_ticks=(\d+) samples=(\d+)\b"))
    if not count or not 0 < lock <= masked:
        raise ValueError("missing or inconsistent CPU lock measurements")
    one(r"BBB_CONTROLLER faults=0\b")
    if not masked or not 500 <= used <= 1000 or not irqs:
        raise ValueError("missing mask sample or invalid budget expiry")
    mode = "stress" if stress else "baseline"
    if profile and mode != profile:
        raise ValueError("unexpected experiment")
    data = dict(profile=mode, pll=pll, divider=div, budget_us=used,
                max_masked_ticks=masked, max_compare_late_ticks=late, timer_hz=24_000_000,
                max_cpu_lock_ticks=lock, cpu_lock_samples=count)
    if stress:
        copies = int(one(r"BBB_LAB PASS copies=(\d+) bytes=16384 reports=34 pru=1002 watchdog=stopped\b"))
        if copies < 33:
            raise ValueError("incomplete stress load")
        data["dma_bytes"] = 16384 * copies
    elif "BBB_LAB " in log:
        raise ValueError("unexpected lab driver")
    samples = re.findall(r"BBB_EDGE (\d+) (\d+) (\d+) (\d+)\b", log)
    if len(samples) != COUNT or log.count("BBB_EDGE ") != COUNT:
        raise ValueError("incomplete dispatch trace")
    names = ["dispatch_to_user_ns", "control_ns", "output_ns"]
    maxima = [0, 0, 0]
    for expected, values in enumerate(samples, 1):
        seq, *parts = map(int, values)
        if (seq != expected or not 0 < sum(parts) <= DEADLINE_NS - INPUT_NS
                or sum(parts[:2]) >= DEADLINE_NS - INPUT_NS - OUTPUT_NS):
            raise ValueError(f"invalid dispatch trace at {expected}")
        maxima = list(map(max, maxima, parts))
        if seq == worst_event:
            data["at_worst_external_event"] = dict(zip(names, parts))
    data["individual_maxima"] = dict(zip(names, maxima))
    return data


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("capture", type=Path)
    p.add_argument("--serial", type=Path, required=True)
    p.add_argument("--image", type=Path, required=True)
    p.add_argument("--board-id", required=True)
    p.add_argument("--profile", required=True, choices=("baseline", "stress"),
                   help="require complete kernel, budget, driver and per-edge evidence")
    p.add_argument("--model", type=Path, help="also check a board-specific response-time model")
    p.add_argument("--uncertainty-ns", type=int, required=True)
    args = p.parse_args()
    if not args.board_id.strip():
        p.error("missing board ID")
    serial = args.serial.read_bytes()
    log = serial.decode(errors="replace")
    image = args.image.read_bytes()
    capture = args.capture.read_bytes()
    try:
        entry = "bbb-rt-stress" if args.profile == "stress" else "bbb-rt-gpio"
        meta = manifest.verify(image, args.image.with_name("manifest.json"), "bbb", entry)
        modules = {m["name"] for m in meta["modules"]}
        if (not {"rt-loop", entry + ".cfg", "bbb-rt-gpio.io"} <= modules
                or ("bbb-lab" in modules) != (args.profile == "stress")
                or b"BBB_EDGE " not in image or b"BBB_BUDGET " not in image
                or (b"BBB_LAB PASS" in image) != (args.profile == "stress")):
            raise ValueError("image and required profile disagree")
        if (log.count("TURINGOS_BUILD ") != 1 or
                re.findall(r"TURINGOS_BUILD (\w+)", log) != [meta["build_id"]]):
            raise ValueError("missing or mismatched serial build ID")
        # The acquisition program copies the boot nonce into the first CSV
        # record at GPIO READY. Reject a cross-run mix even on an identical ELF.
        nonce = re.findall(r"BBB_RUN ([1-9][0-9]*)\b", log)
        if len(nonce) != 1 or log.count("BBB_RUN ") != 1:
            raise ValueError("missing or duplicate run ID")
        if (len(re.findall(r"RT_LOOP PASS source=irq samples=1000\b", log)) != 1
                or log.count("GPIO READY input=12 output=13") != 1
                or re.search(r"\bFAIL\b|fatal|unhandled .*page fault|\bpanic\b|\bERROR:", log, re.I)):
            raise ValueError("missing or failed GPIO run")
        if not (log.index("TURINGOS_BUILD ") < log.index("BBB_RUN ") < log.index("GPIO READY")
                < log.index("RT_LOOP PASS source=irq")):
            raise ValueError("invalid boot and acquisition order")
        rows = csv.reader(capture.decode().splitlines())
        if next(rows, None) != ["BBB_RUN", nonce[0], args.board_id, meta["build_id"]]:
            raise ValueError("wrong run, board or build in capture header")
        if next(rows, None) != ["timestamp_ns", "channel", "level"]:
            raise ValueError("expected timestamp_ns,channel,level")
        result = verify(rows, args.uncertainty_ns)
        result["trace"] = trace(log, result["worst_event"], args.profile)
    except (ValueError, TypeError, IndexError, OSError, KeyError, csv.Error) as error:
        p.error(str(error))
    result.update(board=args.board_id, run_id=nonce[0], build_id=meta["build_id"],
                  image_sha256=meta["image_sha256"], capture_sha256=manifest.digest(capture),
                  serial_sha256=manifest.digest(serial))
    result["observed_upper_ns"] = result["max_ns"] + result["uncertainty_ns"]
    result["observed_margin_ns"] = DEADLINE_NS - result["observed_upper_ns"]
    if args.model:
        data = args.model.read_bytes()
        try:
            analysis = analyze(data, args.board_id, result["image_sha256"], PERIOD_NS, DEADLINE_NS)
        except ValueError as error:
            p.error(str(error))
        if result["observed_upper_ns"] > analysis["conditional_bound_ns"]:
            p.error("measured maximum including uncertainty exceeds the model bound")
        result["model_sha256"] = hashlib.sha256(data).hexdigest()
        result["analysis"] = analysis
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    main()
