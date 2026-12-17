"""Use the published image for this board and output tree only."""
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/build"))
import manifest

OUT = Path(os.environ.get("BUILD_OUT", ROOT / "build")).resolve()


def identity(path):
    path = Path(path)
    data = path.read_bytes()
    return manifest.verify(data, path.with_name("manifest.json"), path.parent.parent.name,
                           path.parent.name, path.with_name("fiasco").read_bytes())


def image(entry="native-shell", board="virt"):
    path = OUT / "artifacts" / board / entry / "bootstrap.elf"
    if not path.is_file():
        raise FileNotFoundError(f"Build ENTRY={entry} ./build.sh --board {board} first ({path})")
    meta = identity(path)
    print(f"{board}/{entry} SHA256={meta['image_sha256']}", flush=True)
    return str(path)
