#!/usr/bin/env python3
"""QEMU functional gates. The timings here carry no board-level guarantee."""
from pathlib import Path
import re
import subprocess
import tempfile
from artifacts import identity, image


def boot(entry, trace=None, *, memory="48M", timeout=7):
    kernel = image(entry)
    build_id = identity(kernel)["build_id"]
    command = ["qemu-system-arm", "-M", "virt", "-cpu", "cortex-a15",
               "-m", memory, "-smp", "2", "-nic", "none", "-display", "none",
               "-monitor", "none", "-serial", "stdio", "-no-reboot", "-kernel", kernel]
    if trace is not None:
        command[2] = "virt,gic-version=2"
        command.extend(["-trace", f"enable=gic_acknowledge_irq,file={trace}"])
    try:
        result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=timeout)
    except subprocess.TimeoutExpired as stopped:
        # A completed guest idles. Require explicit results from every participant.
        output = (stopped.stdout or b"").decode(errors="replace")
    else:
        raise RuntimeError(f"unexpected QEMU exit {result.returncode}: {result.stdout[-800:]}")
    output = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", output).replace("\r", "")
    if re.findall(r"TURINGOS_BUILD (\w+)", output) != [build_id]:
        raise RuntimeError("boot identity does not match the selected image")
    if re.search(r"\bFAIL\b|fatal|reply capability overwritten|unhandled .*page fault|\bpanic\b|\bERROR:", output, re.I):
        raise RuntimeError(output[-2400:])
    return output


def result(output, pattern):
    matches = list(re.finditer(pattern + r"$", output, re.M))
    if len(matches) != 1:
        raise RuntimeError(f"missing or duplicate result {pattern}\n{output[-2000:]}")
    print(matches[0][0])
    return tuple(map(int, matches[0].groups()))


def boot_with_irq(entry, cpu=1):
    with tempfile.TemporaryDirectory() as directory:
        trace = Path(directory) / "gic.log"
        policy = boot(entry, trace)
        targets = re.findall(r"gic_acknowledge_irq cpu (\d+) acknowledged irq 34\b",
                             trace.read_text())
        if targets != [str(cpu)] * 3:
            raise RuntimeError(f"expected three IRQ 34 acknowledgements on CPU {cpu}, got {targets}")
    result(policy, f"RT_IRQ PASS cpu={cpu} alarms=3 outside_denied=1")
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
    seconds, alarm = result(output, r"RT_ALARM PASS seconds=(\d+) id=(\d+)")
    request, queue, lock, irq, reply, service = result(
        output, r"RT_IO_CHAIN PASS id=(\d+) queue_us=(\d+) lock_us=(\d+) irq_us=(\d+) "
                r"reply_us=(\d+) service_us=(\d+)")
    if not (request == alarm and request and irq and lock and
            lock + irq + reply <= service and queue + service <= 2000000):
        raise RuntimeError("RTC request timeline does not match the delivered IRQ")
    charged, = result(output, r"RT_PAYER PASS priority=15 service_cpu_us=(\d+)")
    same, wait, grants = result(output, r"RT_IO_BUDGET PASS id=(\d+) owner_wait_us=(\d+) renewals=(\d+)")
    if same != request or not 0 < wait < lock or not grants or not charged:
        raise RuntimeError("missing budget or attribution on the IRQ request")
    for prio in (15, 80):
        value, = result(output, rf"RT_READER PASS priority={prio} seconds=(\d+)")
        if seconds >= 86400 or value != seconds:
            raise RuntimeError("reader did not receive the alarm sample")
    result(output, "RT_DEVICE PASS requests=6 peak=2 active=0 pi=15-80-10 timedout=1")
    result(output, "RT_ROBUST PASS owner_dead=2 repaired=1 poisoned=1")
    stalled, = result(output, r"RT_STALL PASS send=1 reply=1 try=1 elapsed_us=(\d+)")
    if not 20000 <= stalled < 80000:
        raise RuntimeError("stalled manager ignored the lock deadline")
    rounds, worst = result(output, r"RT_HANDOFF PASS rounds=(\d+) stalled_owner=1 restored=10 max_us=(\d+)")
    if rounds != 6 or output.count("RT_INJECT handoff") != rounds or not 48000 <= worst < 90000:
        raise RuntimeError("manager did not pause at each handoff or waiting thread missed timeout")
    outer, inner, fresh = result(
        output, r"RT_NESTED PASS outer=(\d+) inner=(\d+) fresh=(\d+) revoked=10 late=1")
    if not 0 < outer < inner < fresh:
        raise RuntimeError("nested timeout lost request identity")
    reject, = result(output, r"RT_ADMISSION PASS depleted=1 rejected=1 served=1 reject_us=(\d+)")
    if reject >= 25000:
        raise RuntimeError("admission waited for the short request to time out")
    request, queue, lock, to_low, refill, held, total, charged, lost, trace_read = result(
        output, r"RT_CHAIN PASS id=(\d+) cpus=1-0-1 queue_us=(\d+) lock_us=(\d+) to_low_us=(\d+) "
                r"refill_us=(\d+) held_us=(\d+) total_us=(\d+) charged_us=(\d+) overwritten=(\d+) "
                r"trace_read_ns=(\d+)")
    if not (request and 9000 <= charged <= 10000 and to_low and refill and to_low + refill <= held
            and lost and trace_read <= total * 1000 and queue + lock + held <= total < 450000):
        raise RuntimeError("lost request timing or execution credit during migration")
    recovery, = result(output, r"RT_POOL PASS priority=65 depleted=1 reset=1 replay=0 poisoned=1 request_us=(\d+)")
    if not 0 < recovery < 200000:
        raise RuntimeError("lost service recovery exceeded 200 ms")
    result(output, r"RT_MEMORY PASS initial=(\d+) steady=0")
    result(output, r"RT_SERVICE_MEMORY PASS initial=(\d+) steady=0")
    result(output, "RT_NATIVE_NESTED PASS inherited=70 restored=15")
    result(output, "RT_NATIVE PASS base=25 caller=85 ceiling=70 reply=25 expiry=25")
    rr, late = result(output, r"RT_SCHED PASS cpu=1 fifo=2 rr=(\d+) timer_late_ns=(\d+)")
    if rr < 4 or late > 40000000:
        raise RuntimeError("rotation or one-shot timer regression")
    grant, peak, stops, irqs, grants, low, background = result(
        output, r"RT_KERNEL_BUDGET PASS limit_us=5000 reserve_us=2000 grant_us=(\d+) peak_us=(\d+) "
                r"stops=(\d+) irq=(\d+) grants=(\d+) low=(\d+) background_us=(\d+)")
    if not (grant == 3000 and grant <= peak <= 5000 and 3 <= irqs <= stops <= grants
            and grants <= 12 and low and background):
        raise RuntimeError("kernel CPU budget regression")


def main():
    check = boot("rt-check")
    result(check, "RT_ABI PASS ordinary=unsupported")
    result(check, "RT_MLOCK PASS current=1 future=1 unmapped=denied")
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
