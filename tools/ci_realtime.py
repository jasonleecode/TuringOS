#!/usr/bin/env python3
"""QEMU functional gates. The timings here carry no board-level guarantee."""
import re
import subprocess
from artifacts import image


def boot(entry):
    command = ["qemu-system-arm", "-M", "virt", "-cpu", "cortex-a15",
               "-m", "48M", "-smp", "2", "-nic", "none", "-display", "none",
               "-monitor", "none", "-serial", "stdio", "-no-reboot", "-kernel", image(entry)]
    try:
        result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=7)
    except subprocess.TimeoutExpired as stopped:
        # A completed guest idles. Require explicit results from every participant.
        output = (stopped.stdout or b"").decode(errors="replace")
    else:
        raise RuntimeError(f"unexpected QEMU exit {result.returncode}: {result.stdout[-800:]}")
    output = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", output).replace("\r", "")
    if re.search(r"\bFAIL\b|fatal|unhandled .*page fault|\bpanic\b|\bERROR:", output, re.I):
        raise RuntimeError(output[-2400:])
    return output


def result(output, pattern):
    matches = list(re.finditer(pattern + r"$", output, re.M))
    if len(matches) != 1:
        raise RuntimeError(f"missing or duplicate result {pattern}\n{output[-2000:]}")
    print(matches[0][0])
    return tuple(map(int, matches[0].groups()))


def main():
    check = boot("rt-check")
    result(check, r"RT_LOCK PASS types=4 exhausted=2")
    maximum, = result(check, r"CYCLIC PASS samples=100 missed=0 overruns=0 max_ns=(\d+)")
    if maximum > 40_000_000:
        raise RuntimeError("cyclic overrun")
    loop = boot("rt-loop")
    result(loop, "RT_LOAD DONE")
    maximum, worst, rpc, cpu = result(
        loop, r"RT_LOOP PASS source=timer samples=50 max_ns=(\d+) worst=(\d+) rpc_ns=(\d+) cpu_us=(\d+)")
    if not (0 < maximum <= 40_000_000 and 1 <= worst <= 50 and rpc > 0):
        raise RuntimeError("control loop overrun or invalid measurements")


if __name__ == "__main__":
    main()
