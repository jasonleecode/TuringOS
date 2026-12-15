#!/usr/bin/env python3
"""Check TuringOS products against the literal subset of the L4 modules syntax."""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CONF = ROOT / "conf"


def unique(items):
    result = {}
    for key, value in items:
        if key in result:
            raise ValueError(f"duplicate JSON key {key}")
        result[key] = value
    return result


def validate():
    products = json.loads((CONF / "products.json").read_text(), object_pairs_hook=unique)
    entries = {}
    for line in (CONF / "modules.list").read_text().splitlines():
        fields = line.split("#", 1)[0].split()
        if not fields:
            continue
        op, *args = fields
        if op == "entry":
            name, = args
            if name in entries:
                raise ValueError(f"duplicate entry {name}")
            modules = set()
            refs = set()
            entries[name] = modules, refs
        elif op == "moe" or op == "module" or op.startswith("module["):
            alias = re.fullmatch(r"module\[fname=([^\]]+)\]", op)
            module = alias[1] if alias else args[0]
            if module in modules or module in {"sigma0", "moe", "fiasco"}:
                raise ValueError(f"{name} duplicates {module}")
            modules.add(module)
        elif op == "roottask":
            refs.update(a.split("rom/", 1)[1] for a in args if "rom/" in a)
        elif op not in {"modaddr", "default-kernel", "default-bootstrap",
                        "default-entry", "kernel"}:
            raise ValueError(f"unsupported product directive {op}")
    if products.keys() != entries.keys():
        raise ValueError(f"unmatched product entries {products.keys() ^ entries.keys()}")
    boards = {p.stem for p in (CONF / "boards").glob("*.conf")}
    for name, product in products.items():
        if product["board"] not in boards | {"*"} or product["profile"] not in {
                "dev", "bench", "minimal", "rt"}:
            raise ValueError(f"invalid board or profile for {name}")
        roots = product["packages"]
        if not roots or not isinstance(roots, list) or len(set(roots)) != len(roots):
            raise ValueError(f"invalid package list for {name}")
        for root in roots:
            if not re.fullmatch(r"[a-zA-Z0-9_+.-]+(/[a-zA-Z0-9_+.-]+)*", root) or ".." in root:
                raise ValueError(f"invalid package {root}")
            path = ROOT / ("l4re" if root.startswith("l4re-core/") else "pkg")
            path /= root.split("/", 1)[1] if root.startswith("l4re-core/") else root
            if not (path / "Control").is_file():
                raise ValueError(f"{name} missing Control for {root}")
        modules, refs = entries[name]
        for module in modules:
            if module.endswith((".io", ".cfg")):
                paths = [CONF / module, CONF / "profiles/rt" / module,
                         ROOT / "l4mk/conf/examples" / module]
                files = [p for p in paths if p.is_file()]
                if not files:
                    raise ValueError(f"{name} missing {module}")
                if module.endswith(".cfg"):
                    for line in files[0].read_text().splitlines():
                        if not line.lstrip().startswith("--"):
                            refs.update(re.findall(r"\brom/([\w.-]+)", line))
        if refs - modules:
            raise ValueError(f"{name} missing ROM modules {refs - modules}")
        if product["profile"] == "rt" and (modules - {
                "l4re", "ned", "rt-loop", f"{name}.cfg", "io", "bbb-rt-gpio.io"}):
            raise ValueError(f"{name} unexpected RT module")
    return products


if __name__ == "__main__":
    try:
        products = validate()
        if len(sys.argv) == 1:
            print(f"PASS {len(products)} products")
        else:
            board, name = sys.argv[1:]
            if name not in products or products[name]["board"] not in ("*", board):
                raise ValueError(f"entry {name} unavailable on {board}")
            print(products[name]["profile"], *products[name]["packages"])
    except (ValueError, KeyError) as error:
        sys.exit(str(error))
