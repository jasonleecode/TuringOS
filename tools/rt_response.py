"""Conditional fixed-priority response bound for one non-overlapping GPIO chain.

All bounds are supplied by the board integrator. Each interference envelope
must account for all work that can execute in the window, including carry-in.
"""
import json


def _fields(obj, expected):
    if not isinstance(obj, dict) or set(obj) != set(expected.split()):
        raise ValueError(f"expected exactly these model fields: {expected}")


def _unique(items):
    result = {}
    for key, value in items:
        if key in result:
            raise ValueError(f"duplicate model field {key}")
        result[key] = value
    return result


def _ns(value, minimum=0):
    if type(value) is not int or not minimum <= value < 2**63:
        raise ValueError(f"invalid integer time in ns: {value!r}")
    return value


def analyze(data, board, image_sha256, period_ns, deadline_ns):
    model = json.loads(data, object_pairs_hook=_unique)
    _fields(model, "board image_sha256 bounds_source period_ns deadline_ns "
                   "path_wcet_ns release_jitter_ns blocking_ns interference")
    if (model["board"] != board or model["image_sha256"] != image_sha256
            or _ns(model["period_ns"], 1) != period_ns
            or _ns(model["deadline_ns"], 1) != deadline_ns or deadline_ns > period_ns):
        raise ValueError("model does not match board, image or timing contract")
    source = model["bounds_source"]
    if not isinstance(source, str) or not source.strip():
        raise ValueError("missing provenance for the analytical bounds")
    base = (_ns(model["path_wcet_ns"], 1) + _ns(model["release_jitter_ns"])
            + _ns(model["blocking_ns"]))
    interference = model["interference"]
    if not isinstance(interference, list):
        raise ValueError("interference must be a list")
    tasks = {}
    for task in interference:
        _fields(task, "name min_interval_ns wcet_ns jitter_ns")
        name = task["name"]
        if not isinstance(name, str) or not name.strip() or name in tasks:
            raise ValueError("expected a unique interference source name")
        tasks[name] = (_ns(task["min_interval_ns"], 1), _ns(task["wcet_ns"], 1),
                       _ns(task["jitter_ns"]))

    # Integer ceiling, including at exact period boundaries. Never return an
    # intermediate iterate as a bound if the fixed point wasn't reached.
    response = base
    for iteration in range(1, 10001):
        if response > deadline_ns:
            raise ValueError("model cannot establish the GPIO deadline")
        demand = {name: ((response + jitter + period - 1) // period) * cost
                  for name, (period, cost, jitter) in tasks.items()}
        updated = base + sum(demand.values())
        if updated == response:
            return dict(conditional_bound_ns=response, margin_ns=deadline_ns - response,
                        iterations=iteration, interference_ns=demand, bounds_source=source)
        response = updated
    raise ValueError("model did not converge within the iteration limit")
