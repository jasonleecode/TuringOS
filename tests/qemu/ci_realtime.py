#!/usr/bin/env python3
"""QEMU functional gates. The timings here carry no board-level guarantee."""
from pathlib import Path
import re
import subprocess
import tempfile
from artifacts import image


def boot(entry, trace=None):
    command = ["qemu-system-arm", "-M", "virt", "-cpu", "cortex-a15",
               "-m", "48M", "-smp", "2", "-nic", "none", "-display", "none",
               "-monitor", "none", "-serial", "stdio", "-no-reboot", "-kernel", image(entry)]
    if trace is not None:
        command[2] = "virt,gic-version=2"
        command.extend(["-trace", f"enable=gic_acknowledge_irq,file={trace}"])
    try:
        result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=7)
    except subprocess.TimeoutExpired as stopped:
        # A completed guest idles. Require explicit results from every participant.
        output = (stopped.stdout or b"").decode(errors="replace")
    else:
        raise RuntimeError(f"unexpected QEMU exit {result.returncode}: {result.stdout[-800:]}")
    output = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", output).replace("\r", "")
    if re.search(r"\bFAIL\b|fatal|reply capability overwritten|unhandled .*page fault|\bpanic\b|\bERROR:", output, re.I):
        raise RuntimeError(output[-2400:])
    return output


def result(output, pattern):
    matches = list(re.finditer(pattern + r"$", output, re.M))
    if len(matches) != 1:
        raise RuntimeError(f"missing or duplicate result {pattern}\n{output[-2000:]}")
    print(matches[0][0])
    return tuple(map(int, matches[0].groups()))


def boot_with_irq(entry):
    with tempfile.TemporaryDirectory() as directory:
        trace = Path(directory) / "gic.log"
        policy = boot(entry, trace)
        targets = re.findall(r"gic_acknowledge_irq cpu (\d+) acknowledged irq 34\b",
                             trace.read_text())
        if targets != ["1"] * 3:
            raise RuntimeError(f"expected three IRQ 34 acknowledgements on CPU 1, got {targets}")
    result(policy, "RT_IRQ PASS cpu=1 alarms=3 outside_denied=1")
    return policy


def check_policy():
    policy = boot_with_irq("rt-policy")
    result(policy, "RT_MEDIUM DONE")
    result(policy, "RT_MUTEX PASS timeout=1 inherited=80 restored=10")
    elapsed, = result(policy, r"RT_IPC PASS cpu=0 chain=80-20-10 restored=20 rpc_us=(\d+)")
    if elapsed >= 200000:
        raise RuntimeError("IPC inheritance deadline missed")
    stopped, renewed, resumed, peak = result(
        policy, r"RT_BUDGET PASS throttles=(\d+) renewals=(\d+) resumed=(\d+) peak_us=(\d+)")
    if not (0 < resumed <= renewed <= stopped and peak >= 10000):
        raise RuntimeError("invalid CPU budget counters")


def check_service():
    output = boot_with_irq("rt-service")
    for cpu in (0, 1):
        result(output, rf"RT_TRACE PASS cpu={cpu} priority=80 records=8 overwritten=(\d+)")
    seconds, = result(output, r"RT_ALARM PASS seconds=(\d+)")
    for prio in (15, 80):
        value, = result(output, rf"RT_READER PASS priority={prio} seconds=(\d+)")
        if seconds >= 86400 or value != seconds:
            raise RuntimeError("reader did not receive the alarm sample")
    result(output, "RT_DEVICE PASS requests=6 peak=2 active=0 pi=15-80-10 timedout=1")
    result(output, "RT_ROBUST PASS owner_dead=2 repaired=1 poisoned=1")
    recovery, = result(output, r"RT_POOL PASS priority=65 depleted=1 reset=1 replay=0 poisoned=1 request_us=(\d+)")
    if not 0 < recovery < 200000:
        raise RuntimeError("lost service recovery exceeded 200 ms")
    result(output, r"RT_MEMORY PASS initial=(\d+) steady=0")
    result(output, r"RT_SERVICE_MEMORY PASS initial=(\d+) steady=0")
    rr, late = result(output, r"RT_SCHED PASS cpu=1 fifo=2 rr=(\d+) timer_late_ns=(\d+)")
    if rr < 4 or late > 40000000:
        raise RuntimeError("rotation or one-shot timer regression")
    grant, peak, stops, irqs, grants, low, background = result(
        output, r"RT_KERNEL_BUDGET PASS limit_us=5000 reserve_us=400 grant_us=(\d+) peak_us=(\d+) "
                r"stops=(\d+) irq=(\d+) grants=(\d+) low=(\d+) background_us=(\d+)")
    if not (grant == 4600 and grant <= peak <= 5000 and 3 <= irqs <= stops <= grants
            and grants <= 12 and low and background):
        raise RuntimeError("kernel CPU budget regression")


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
    check_policy()
    check_service()


if __name__ == "__main__":
    main()
