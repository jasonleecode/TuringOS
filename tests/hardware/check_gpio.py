#!/usr/bin/env python3
"""Check a BBB lab run using captured physical edges and the guest serial log."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import re

from rt_response import analyze

COUNT = 1000
PERIOD_NS = 10_000_000
DEADLINE_NS = 2_000_000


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
        if seq != expected or not 0 < sum(parts) <= DEADLINE_NS:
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
    p.add_argument("--profile", choices=("baseline", "stress"),
                   help="require complete kernel, budget, driver and per-edge evidence")
    p.add_argument("--model", type=Path, help="also check a board-specific response-time model")
    p.add_argument("--uncertainty-ns", type=int, required=True)
    args = p.parse_args()
    if not args.board_id.strip():
        p.error("missing board ID")
    log = args.serial.read_text(errors="replace")
    if (len(re.findall(r"RT_LOOP PASS source=irq samples=1000\b", log)) != 1
            or "GPIO READY input=12 output=13" not in log
            or re.search(r"\bFAIL\b|fatal|unhandled .*page fault|\bpanic\b|\bERROR:", log, re.I)):
        p.error("missing or failed GPIO run")
    with args.capture.open(newline="") as source:
        rows = csv.reader(source)
        if next(rows, None) != ["timestamp_ns", "channel", "level"]:
            p.error("expected timestamp_ns,channel,level")
        try:
            result = verify(rows, args.uncertainty_ns)
        except ValueError as error:
            p.error(str(error))
    # Preserve pre-instrumentation captures, but never downgrade an instrumented run.
    image = args.image.read_bytes()
    if args.profile or "BBB_" in log or b"BBB_EDGE " in image:
        try:
            expected = "stress" if b"BBB_LAB PASS" in image else "baseline"
            if args.profile and expected != args.profile:
                p.error("image and required profile disagree")
            result["trace"] = trace(log, result["worst_event"], expected)
        except ValueError as error:
            p.error(str(error))
    result["board"] = args.board_id
    for path in ("image", "capture", "serial"):
        result[path + "_sha256"] = hashlib.sha256(getattr(args, path).read_bytes()).hexdigest()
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
