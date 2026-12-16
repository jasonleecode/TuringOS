#!/usr/bin/env python3
"""Full driver supervision and steady-state checks on the instrumented virt image."""
import re

from ci_realtime import boot, result


def verify(output):
    result(output, "RT_PROBE exiting without Close")
    orphan, = result(output, r"RT_CANCEL PASS peer=2 revoked=25 late=1 request=(\d+)")
    blocked, = result(output, r"RT_LEASE PASS blocked=(\d+) reclaimed=1")
    timed, = result(output, r"RT_CANCEL PASS peer=1 revoked=25 late=1 request=(\d+)")
    if not blocked or not orphan:
        raise RuntimeError("abandoned session did not compete with the real reader")

    memory = []
    for gen in range(1, 4):
        memory.append(result(output, rf"RT_DRIVER_MEMORY instance={gen} used=(\d+) quota_used=(\d+)"))
    if len(set(memory)) != 1 or not 0 < memory[0][0] <= memory[0][1] <= 4 * 1024 * 1024:
        raise RuntimeError(f"driver group did not return to its memory baseline: {memory}")

    previous = 0
    requests = []
    for gen, reads in ((1, 14), (2, 20)):
        request, crash = result(output, rf"RT_DRIVER_EXIT instance={gen} request=(\d+) "
                                        rf"read={reads} phase=before_reply at_us=(\d+)")
        requests.append(request)
        result(output, rf"temp0 stopped \({80 + gen}\)")
        revoke, = result(output, rf"RT_REVOKE PASS instance={gen} cap=0 pending=0 at_us=(\d+)")
        gap, resume = result(output, rf"RT_RESUME instance={gen+1} stale={gen} gap_us=(\d+) at_us=(\d+)")
        # Use guest timestamps. Output from different cores may interleave.
        failures = [int(t) for t in re.findall(
            rf"RT_READ_LOST instance={gen} rc=(?:104|110) at_us=(\d+)", output)
                    if crash <= int(t) < resume]
        if not (previous < crash <= revoke < resume and failures and
                min(failures) - crash < 40000 and 0 < gap <= 1000000):
            raise RuntimeError(f"lost or late notification for driver {gen}")
        previous = resume
        print(f"PASS instance {gen} first_failure_us={min(failures)-crash} "
              f"revoke_us={revoke-crash} resume_us={resume-crash}")
    if not orphan < requests[0] < timed < requests[1]:
        raise RuntimeError("replayed or out-of-order device requests")
    for thread in ("rtmgr", "input", "control", "temp0"):
        n = 90 if thread == "rtmgr" else 30
        depth, entries = result(output, rf"RT_STEADY thread={thread} samples={n} faults=0 "
                                       r"heap_calls=0 stack_depth=(\d+) entries=(\d+)")
        if entries < n or depth <= 0:
            raise RuntimeError(f"missing stack observations for {thread}")
    reads, fallback, maximum = result(
        output, r"RT_RECOVERY samples=125 reads=(\d+) fallback=(\d+) stale=2 instance=3 max_ns=(\d+)")
    if not (reads > 0 and fallback >= 3 and reads + fallback == 125 and 0 < maximum <= 40000000):
        raise RuntimeError("control path did not account for all samples")


if __name__ == "__main__":
    verify(boot("control-recovery", memory="64M", timeout=10))
