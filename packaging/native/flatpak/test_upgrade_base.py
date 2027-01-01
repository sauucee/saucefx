"""Offline fixtures for the paginated releases API and upgrade preflight."""
import json
from pathlib import Path
import subprocess
import sys
import unittest

HERE = Path(__file__).resolve().parent


def bundle(version):
    return f"SauceFX-{version}-x86_64.flatpak"


def release(version, **overrides):
    return dict(tag_name="v" + version, draft=False, prerelease=False,
                assets=[{"name": bundle(version)}]) | overrides


class UpgradeBase(unittest.TestCase):
    def select(self, current, pages):
        return subprocess.run(
            [sys.executable, "-I", HERE / "upgrade_base.py", "select", current],
            input=json.dumps(pages), capture_output=True, text=True, check=False)

    def test_greatest_eligible_across_pages(self):
        pages = [[release("1.0.20"), release("1.0.9"), release("1.0.19", draft=True),
                  release("1.0.18", prerelease=True), release("1.0.17-rc.1")],
                 [release("1.0.16", assets=[{"name": "SauceFX-1.0.16-aarch64.flatpak"},
                                            {"name": bundle("1.0.16") + ".sig"},
                                            {"name": bundle("1.0.15")}]),
                  release("1.0.15", assets=[]), release("1.0.14", tag_name="nightly"),
                  release("1.0.10"), release("0.9.99")]]
        for current in ("1.0.20", "1.0.20-rc.1+ci.5", "1.0.20+build"):
            with self.subTest(current=current):
                result = self.select(current, pages)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(), "v1.0.10")

    def test_no_eligible_release_is_fatal(self):
        result = self.select("1.0.0-rc.1", [[release("1.0.0"), release("2.0.0")]])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no eligible", result.stderr)
        self.assertEqual(result.stdout, "")

    def test_entry_refuses_before_flatpak_lookup(self):
        # Stop at command -v even if preflight regresses. Never run Flatpak.
        for old, new in [("1.0.1", "1.0.0"), ("1.0.0", "1.0.0"),
                         ("1.0.0", "1.0.0-rc.2"), ("0.9.0-beta", "1.0.0"),
                         ("bad", "1.0.0"), ("0.9.0", "bad")]:
            with self.subTest(old=old, new=new):
                result = subprocess.run(
                    ["bash", "-c", 'command() { exit 99; }; source "$0"',
                     HERE / "test-upgrade.sh", bundle(old), bundle(new)],
                    capture_output=True, text=True, check=False)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("invalid upgrade", result.stderr)

    def test_forward_to_prerelease(self):
        subprocess.run([sys.executable, "-I", HERE / "upgrade_base.py", "check",
                        bundle("0.9.99"), bundle("1.0.0-rc.2")], check=True)


if __name__ == "__main__":
    unittest.main()
