#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
temp=$(mktemp -d)
trap 'rm -rf "$temp"' EXIT
# Exercise the exact arithmetic from the vendor patch even in a fresh checkout.
patch="$PWD/patches/kernel-am33xx.patch"
(cd "$temp" && git apply --include=src/lib/libk/arm/am33xx_rt.h "$patch")
"${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -O2 -I"$temp/src/lib/libk/arm" \
  tests/host/bbb_devices_test.cc -o "$temp/bbb"
"$temp/bbb"
for test in pkg/services/netd/tests/rpc_queue_test.cc pkg/services/netd/tests/tx_ring_test.cc pkg/benchmark/tests/latency_stats_test.cc \
            pkg/benchmark/tests/rt_status_test.cc pkg/services/rtmgr/tests/policy_test.cc; do
    "${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -pthread -O2 "$test" -o "$temp/test"
    "$temp/test"
done
python3 tools/build/products.py
PYTHONDONTWRITEBYTECODE=1 python3 tests/host/test_source_layout.py
PYTHONDONTWRITEBYTECODE=1 python3 tests/host/test_rt_response.py
PYTHONDONTWRITEBYTECODE=1 PYTHONPATH=tests/hardware python3 - <<'PY'
from check_gpio import COUNT, DEADLINE_NS, PERIOD_NS, verify

edges = []
for i in range(COUNT):
    t = i * PERIOD_NS
    edges.extend([(str(t), "in", "1"), (str(t + DEADLINE_NS - 1), "out", str(1 - i % 2))])
assert verify(iter(edges), 1)["samples"] == COUNT
for data, margin in [(edges, 2), (edges[:-1], 0), (edges[1:], 0),
                     (edges + edges[:1], 0), ([edges[0]] + edges, 0)]:
    try:
        verify(iter(data), margin)
    except ValueError:
        continue
    raise AssertionError("accepted an invalid trace")
print("PASS priority inheritance, CPU budget, TX ring, latency histogram, status page and synthetic GPIO trace checks")
PY
