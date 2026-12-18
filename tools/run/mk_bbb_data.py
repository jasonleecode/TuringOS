#!/usr/bin/env python3
"""Create a new TURINGDATA partition image. Never open an existing target for writing."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def create(image, mib):
    if not 16 <= mib < (1 << 21):
        raise ValueError("size must be at least 16 MiB and below 2 TiB")
    if image.exists() or image.is_symlink():
        raise FileExistsError(f"refusing to overwrite {image}")
    image.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=image.parent, prefix=".bbb-data-") as work:
        disk = Path(work) / "partition.ext4"
        with disk.open("xb") as f:
            f.truncate(mib << 20)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096", "-L", "TURINGDATA",
                        "-O", "none,extent,filetype,sparse_super,large_file",
                        "-E", "lazy_itable_init=0", disk], check=True)
        os.link(disk, image)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="new regular file, not a device")
    parser.add_argument("--size-mib", type=int, default=64)
    args = parser.parse_args()
    try:
        create(args.image, args.size_mib)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")
    print(f"Created {args.image} ({args.size_mib} MiB, TURINGDATA, partition image only)")


if __name__ == "__main__":
    main()
