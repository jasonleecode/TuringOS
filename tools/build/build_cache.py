#!/usr/bin/env python3
"""Conservative local shortcut for repeating a successful build under the board lock.

This is not a portable artifact cache. Any input or output tree change returns
control to the normal make dependency graph, even a change to an unrelated file.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def snapshot(paths, exclude=None):
    digest = hashlib.sha256()

    def record(path, st):
        key = (path, st.st_mode, st.st_dev, st.st_ino, st.st_size,
               st.st_mtime_ns, st.st_ctime_ns)
        digest.update(repr(key).encode("utf-8", "surrogateescape"))
        if stat.S_ISLNK(st.st_mode):
            target = os.readlink(path)
            digest.update(os.fsencode(target))
            try:
                ref = os.stat(path)
            except FileNotFoundError:
                digest.update(b"broken")
            else:
                if stat.S_ISREG(ref.st_mode):
                    record(path + "->", ref)
        elif stat.S_ISDIR(st.st_mode):
            with os.scandir(path) as entries:
                for entry in sorted(entries, key=lambda item: item.name):
                    if entry.name in (".git", "__pycache__") or entry.path == exclude:
                        continue
                    record(entry.path, entry.stat(follow_symlinks=False))

    for path in paths:
        try:
            st = os.lstat(path)
        except FileNotFoundError:
            digest.update(os.fsencode(path) + b" missing")
        else:
            record(str(path), st)
    return digest.hexdigest()


def inputs(out, board, args):
    sources = [ROOT / path for path in ("build.sh", "Makefile", "Kconfig",
                                        "tools/build", "patches", "kernel", "l4mk", "l4re", "pkg", "conf")]
    sources.append(out / "credentials" / board)
    cross = os.environ["CROSS_COMPILE"]
    for tool in ["make", "gmake", "perl", "bash", "python3", "gcc", "g++", "ld", "gzip"] + [
            cross + name for name in ("gcc", "g++", "ld", "ar", "objcopy", "strip", "as")]:
        binary = shutil.which(tool)
        if binary:
            sources.append(Path(binary).resolve())
    for name in ("cc1", "cc1plus", "libgcc.a", "include"):
        path = subprocess.check_output([cross + "gcc", "-print-file-name=" + name], text=True).strip()
        if os.path.isabs(path):
            sources.append(Path(path).resolve())
    # Include environment overrides and revision-dependent generated version data.
    env = {k: v for k, v in os.environ.items() if k not in {"_", "SHLVL", "OLDPWD"}
           and not k.endswith("_TOOL_CALL_ID")}
    revs = [subprocess.run(["git", "-C", path, "rev-parse", "HEAD"],
                           capture_output=True, text=True).stdout
            for path in (ROOT, ROOT / "kernel", ROOT / "l4mk", ROOT / "l4re")]
    data = [args, env, revs, snapshot(sources, str(out))]
    return hashlib.sha256(json.dumps(data, sort_keys=True).encode()).hexdigest()


def main(mode, directory, board, key, *args):
    out = Path(directory)
    stamp = out / f".last-build-{board}.json"
    trees = [out / f"kernel_{key}", out / f"l4re_{key}", out / "artifacts" / board]
    entry = args[2 if mode == "save" else 1]
    if ((board == "virt" and entry in {"rt-service", "control-recovery", "control-demo", "control-shared"})
            or (board == "bbb" and entry in {"bbb-rt-gpio", "bbb-rt-stress"})):
        trees[0] = out / f"kernel_{key}_service"
    if mode == "check":
        current = inputs(out, board, args)
        try:
            previous = json.loads(stamp.read_text())
        except (FileNotFoundError, ValueError):
            previous = None
        if (isinstance(previous, dict) and previous.get("inputs") == current
                and previous.get("outputs") == snapshot(trees)):
            print("hit")
        else:
            stamp.unlink(missing_ok=True)
            print(current)
    elif mode == "save":
        expected, *args = args
        outputs = snapshot(trees)
        if expected and inputs(out, board, args) == expected:
            with tempfile.NamedTemporaryFile("w", dir=out, delete=False) as tmp:
                json.dump(dict(inputs=expected, outputs=outputs), tmp)
            os.replace(tmp.name, stamp)


if __name__ == "__main__":
    try:
        main(*sys.argv[1:])
    except (OSError, subprocess.SubprocessError) as error:
        print(f"Build shortcut unavailable ({error})", file=sys.stderr)
        sys.exit(1)
