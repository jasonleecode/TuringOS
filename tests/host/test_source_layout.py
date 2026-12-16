"""Keep source directories, logical package IDs and recursive Make paths aligned."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/build"))
from build_packages import install_packages, package_index, resolve
from products import module_paths, validate


class LayoutTest(unittest.TestCase):
    def test_every_control_is_reachable_once(self):
        _, targets = package_index(ROOT)
        found = {p.parent for p in (ROOT / "pkg").rglob("Control")
                 if not any((p.parent / flag).exists() for flag in ("broken", "obsolete"))}
        self.assertEqual(set(targets.values()), found)
        self.assertEqual(len(targets), len(found))
        # Test Make's reverse path mapping against Python's registration,
        # including each package's child directory.
        commands = []
        for name, path in targets.items():
            relative = path.relative_to(ROOT / "pkg")
            for child in ("", "/src"):
                commands += [f"_REL := {relative}{child}", "include conf/Makeconf.layout",
                             f"ifneq ($(_REL),{name}{child})", "$(error bad path $(_REL))", "endif"]
        commands.append("all: ; @:")
        subprocess.run([shutil.which("gmake") or "make", "-s", "-f", "-"],
                       cwd=ROOT, input="\n".join(commands) + "\n", text=True, check=True)

    def test_old_and_new_names(self):
        for name, path in (("rtmgr", "services/rtmgr"), ("klog", "runtime/klog"),
                           ("runtime/task-io", "runtime/clients/task-io"),
                           ("native_shell", "apps/native_shell"), ("io/io", "drivers/io/io"),
                           ("filesystem/ext4", "services/filesystem/ext4")):
            for alias in (name, path, "pkg/" + path):
                self.assertEqual(resolve(ROOT, alias), "pkg/" + name)

    def test_duplicate_and_shadowed_packages(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for layer in ("apps", "services"):
                package = root / "pkg" / layer / "same"
                package.mkdir(parents=True)
                (package / "Control").touch()
            with self.assertRaisesRegex(ValueError, "duplicate"):
                package_index(root)
            (root / "pkg/apps/Control").touch()
            with self.assertRaisesRegex(ValueError, "hide"):
                package_index(root)

    def test_safe_registry_upgrade(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            reg = root / "l4mk/pkg"
            reg.mkdir(parents=True)
            source = root / "pkg/services/example"
            source.mkdir(parents=True)
            link = reg / "example"
            link.symlink_to("../../pkg/example")
            foreign = reg / "private"
            foreign.symlink_to("/private/local-package")
            install_packages(reg, {"example": source})
            self.assertEqual(link.resolve(), source)
            before = link.lstat().st_ino
            install_packages(reg, {"example": source})
            self.assertEqual(link.lstat().st_ino, before)
            with self.assertRaises(ValueError):
                install_packages(reg, {"example": source, "private": source})
            self.assertTrue(foreign.is_symlink())
            install_packages(reg, {})
            self.assertFalse(link.is_symlink())

    def test_product_paths(self):
        products = validate()
        self.assertIn("rt-service", products)
        for board in ("virt", "imx6ul", "rpi4", "bbb"):
            for profile in ("minimal", "rt", "dev", "bench"):
                paths = module_paths(board, profile)
                self.assertTrue((paths[0] / "board.conf").is_file())
                self.assertTrue((paths[1] / "modules.list").is_file())
                for other in ("virt", "imx6ul", "rpi4", "bbb"):
                    if other != board:
                        self.assertNotIn(ROOT / "conf/boards" / other, paths)


if __name__ == "__main__":
    unittest.main()
