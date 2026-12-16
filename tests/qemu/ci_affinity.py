#!/usr/bin/env python3
"""Match the physical GIC target to both allowed CPU masks under load."""
from ci_realtime import boot_with_irq, result

if __name__ == "__main__":
    result(boot_with_irq("rt-affinity", 0), "RT_ISOLATED PASS cpu=1 denied=1")
    boot_with_irq("rt-policy", 1)
