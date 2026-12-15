"""Use the published image for this board and output tree only."""
import hashlib
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = Path(os.environ.get("BUILD_OUT", ROOT / "build")).resolve()


def image(entry="native-shell", board="virt"):
    path = OUT / "artifacts" / board / entry / "bootstrap.elf"
    if not path.is_file():
        raise FileNotFoundError(f"Build ENTRY={entry} ./build.sh --board {board} first ({path})")
    print(f"{board}/{entry} SHA256={hashlib.sha256(path.read_bytes()).hexdigest()}", flush=True)
    return str(path)
