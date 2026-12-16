#!/usr/bin/env python3
"""Check TuringOS products against the literal subset of the L4 modules syntax."""
import json
import re
import sys
from build_packages import package_index
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CONF = ROOT / "conf"


def unique(items):
    result = {}
    for key, value in items:
        if key in result:
            raise ValueError(f"duplicate JSON key {key}")
        result[key] = value
    return result


def module_lines():
    included = set()
    for line in (CONF / "modules.list").read_text().splitlines():
        fields = line.split("#", 1)[0].split()
        if fields[:1] != ["include"]:
            yield None, line
            continue
        _, path = fields
        if not re.fullmatch(r"profiles/(dev|minimal|rt|bench)/modules.list", path) or path in included:
            raise ValueError(f"invalid module include {path}")
        included.add(path)
        for item in (CONF / path).read_text().splitlines():
            yield Path(path).parent.name, item


def module_paths(board, profile):
    return [CONF / "boards" / board, CONF / "profiles" / profile,
            CONF / "profiles", ROOT / "l4mk/conf/examples"]


def validate():
    products = json.loads((CONF / "products.json").read_text(), object_pairs_hook=unique)
    entries = {}
    groups = {}
    in_group = False
    _, packages = package_index(ROOT)
    for profile, line in module_lines():
        fields = line.split("#", 1)[0].split()
        if not fields:
            continue
        op, *args = fields
        if op in {"entry", "group"}:
            name, = args
            if name in entries or name in groups:
                raise ValueError(f"duplicate {op} {name}")
            modules = set()
            refs = set()
            in_group = op == "group"
            if in_group:
                groups[name] = modules
            else:
                if profile != products[name]["profile"]:
                    raise ValueError(f"{name} is in the wrong profile")
                entries[name] = modules, refs
        elif in_group and op != "module":
            raise ValueError(f"{name} only supports literal modules")
        elif op == "module-group":
            group, = args
            if not groups.get(group) or modules & groups[group]:
                raise ValueError(f"{name} invalid or overlapping group {group}")
            modules.update(groups[group])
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
    boards = {p.parent.name for p in (CONF / "boards").glob("*/board.conf")}
    for name, product in products.items():
        if product["board"] not in boards | {"*"} or product["profile"] not in {
                "dev", "bench", "minimal", "rt"}:
            raise ValueError(f"invalid board or profile for {name}")
        roots = product["packages"]
        if not roots or not isinstance(roots, list):
            raise ValueError(f"invalid package list for {name}")
        if "extends" in product:
            parent = product["extends"]
            base = products[parent]
            if ("extends" in base or base["board"] != product["board"]
                    or base["profile"] != product["profile"]):
                raise ValueError(f"{name} incompatible base product")
            missing = entries[parent][0] - entries[name][0]
            if missing:
                raise ValueError(f"{name} omits base modules {missing}")
            roots = product["packages"] = base["packages"] + roots
        if len(set(roots)) != len(roots):
            raise ValueError(f"duplicate package for {name}")
        for root in roots:
            if not re.fullmatch(r"[a-zA-Z0-9_+.-]+(/[a-zA-Z0-9_+.-]+)*", root) or ".." in root:
                raise ValueError(f"invalid package {root}")
            path = packages.get(root)
            if root.startswith("l4re-core/"):
                path = ROOT / "l4re" / root.split("/", 1)[1]
            if path is None or not (path / "Control").is_file():
                raise ValueError(f"{name} missing Control for {root}")
        modules, refs = entries[name]
        for module in modules:
            if module.endswith((".io", ".cfg", ".lua")):
                paths = [p / module for p in module_paths(product["board"], product["profile"])]
                files = [p for p in paths if p.is_file()]
                if not files:
                    raise ValueError(f"{name} missing {module}")
                if module.endswith((".cfg", ".lua")):
                    for line in files[0].read_text().splitlines():
                        if not line.lstrip().startswith("--"):
                            refs.update(re.findall(r"\brom/([\w.-]+)", line))
        if refs - modules:
            raise ValueError(f"{name} missing ROM modules {refs - modules}")
        extras = {"bbb-lab", "bbb-lab.io"} if name == "bbb-rt-stress" else set()
        if product["profile"] == "rt" and (modules - extras - {
                "l4re", "ned", "rt-loop", "domains.lua", f"{name}.cfg", "io", "bbb-rt-gpio.io"}):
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
            profile = products[name]["profile"]
            print(profile, *products[name]["packages"])
            print(":".join(map(str, module_paths(board, profile))))
    except (ValueError, KeyError) as error:
        sys.exit(str(error))
