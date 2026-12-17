"""Bind a published bootstrap to the exact module bytes and build configuration."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
PREFIX = b"TURINGOS_BUILD "
EMPTY = PREFIX + b"0" * 64


def digest(data):
    return hashlib.sha256(data).hexdigest()


def identity(meta, image):
    header = json.dumps(meta, sort_keys=True, separators=(",", ":")).encode()
    return digest(header + b"\0" + image)


def modules(image):
    # Hash the *embedded*, stripped modules. Input executables may include DWARF.
    command = 'printf "%s " "$L4IMAGE_MODULE_NAME"; sha256sum < "$L4IMAGE_MODULE_FILE"'
    lines = subprocess.check_output([ROOT / "l4mk/tool/bin/l4image", "-i", image,
                                     "foreachmod", "--cmd", command], text=True)
    result = []
    for line in lines.splitlines():
        name, sha, dash = line.split()
        if dash != "-" or not re.fullmatch("[a-f0-9]{64}", sha):
            raise ValueError("invalid module hash")
        result.append({"name": name, "sha256": sha})
    if not result or result[0]["name"] != "fiasco":
        raise ValueError("missing kernel module")
    return result


def seal(image, board, entry, config, l4config):
    data = image.read_bytes()
    if data.count(EMPTY) != 1:
        raise ValueError("missing or ambiguous bootstrap build field")
    cc = os.environ["CROSS_COMPILE"] + "gcc"
    meta = dict(schema=1, board=board, entry=entry, modules=modules(image),
                revisions={k: subprocess.check_output(["git", "-C", ROOT/k, "rev-parse", "HEAD"],
                                                     text=True).strip()
                           for k in (".", "kernel", "l4mk", "l4re")},
                compiler=subprocess.check_output([cc, "--version"], text=True).splitlines()[0],
                kernel_config=digest(config.read_bytes()), l4_config=digest(l4config.read_bytes()))
    build_id = identity(meta, data)
    data = data.replace(EMPTY, PREFIX + build_id.encode())
    image.write_bytes(data)
    return dict(meta, build_id=build_id, image_sha256=digest(data))


def unique(fields):
    result = {}
    for key, value in fields:
        if key in result:
            raise ValueError("duplicate manifest field " + key)
        result[key] = value
    return result


def verify(data, path, board, entry, kernel=None):
    m = json.loads(path.read_bytes(), object_pairs_hook=unique)
    if (m["schema"], m["board"], m["entry"]) != (1, board, entry):
        raise ValueError("wrong manifest board or entry")
    build_id = m.pop("build_id")
    sha = m.pop("image_sha256")
    if not re.fullmatch("[a-f0-9]{64}", build_id) or digest(data) != sha:
        raise ValueError("invalid build ID or bootstrap digest")
    marker = PREFIX + build_id.encode()
    if data.count(marker) != 1 or identity(m, data.replace(marker, EMPTY)) != build_id:
        raise ValueError("image does not match build metadata")
    if kernel is not None and m["modules"][0] != dict(name="fiasco", sha256=digest(kernel)):
        raise ValueError("published kernel differs from embedded kernel")
    return dict(m, build_id=build_id, image_sha256=sha)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("action", choices=("seal", "check"))
    p.add_argument("image", type=Path)
    p.add_argument("manifest", type=Path)
    p.add_argument("board")
    p.add_argument("entry")
    p.add_argument("kernel", type=Path)
    p.add_argument("config", type=Path)
    p.add_argument("l4config", type=Path)
    a = p.parse_args()
    if a.action == "seal":
        m = seal(a.image, a.board, a.entry, a.config, a.l4config)
        a.manifest.write_text(json.dumps(m, sort_keys=True, indent=2) + "\n")
    m = verify(a.image.read_bytes(), a.manifest, a.board, a.entry, a.kernel.read_bytes())
    if m["kernel_config"] != digest(a.config.read_bytes()) or m["l4_config"] != digest(a.l4config.read_bytes()):
        raise ValueError("configuration changed since packaging")
    print("TURINGOS_BUILD", m["build_id"])


if __name__ == "__main__":
    try:
        main()
    except (OSError, KeyError, IndexError, TypeError, ValueError, subprocess.CalledProcessError) as e:
        sys.exit(f"Cannot publish image: {e}")
