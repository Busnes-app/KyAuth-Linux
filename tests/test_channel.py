"""scripts/check-channel.py against real OSTree repositories and clicks. Needs ostree and dpkg-deb:

    python3 -m unittest tests/test_channel.py"""

import json
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IDS = json.loads((ROOT / "packaging/app-id.json").read_text())
KY = IDS["ky"]


class Channel(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)

    def repo(self, *apps):
        """An OSTree repository with these (app ID, name) builds, and the debug ref a build also exports."""
        path = self.dir / "repo"
        subprocess.run(["ostree", f"--repo={path}", "init", "--mode=archive"], check=True)
        for i, (app_id, name) in enumerate(apps):
            tree = self.dir / f"tree{i}"
            entry = tree / f"export/share/applications/{app_id}.desktop"
            entry.parent.mkdir(parents=True)
            entry.write_text(f"[Desktop Entry]\nName={name}\n")
            for ref in (f"app/{app_id}/x86_64/master", f"runtime/{app_id}.Debug/x86_64/master"):
                subprocess.run(["ostree", f"--repo={path}", "commit", f"--branch={ref}", f"--tree=dir={tree}"],
                               check=True, stdout=subprocess.DEVNULL)
        return str(path)

    def click(self, name, title):
        tree = self.dir / "click"
        (tree / "DEBIAN").mkdir(parents=True)
        (tree / "DEBIAN/control").write_text(
            f"Package: {name}\nVersion: 1\nArchitecture: arm64\nMaintainer: a <a@example.com>\nDescription: a\n")
        (tree / "DEBIAN/manifest").write_text(json.dumps({"name": name, "title": title}))
        path = self.dir / f"{name}.click"
        subprocess.run(["dpkg-deb", "--build", str(tree), str(path)], check=True, stdout=subprocess.DEVNULL)
        return str(path)

    def check(self, app, *files):
        r = subprocess.run([ROOT / "scripts/check-channel.py", app, *files], capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr

    def refused(self, why, app, *files):
        code, out = self.check(app, *files)
        self.assertEqual(code, 1, out)
        self.assertIn(why, out)

    def test_kyauth_passes(self):
        code, out = self.check("ky", self.repo((KY, "KyAuth")), self.click("kyauth.busnes", "KyAuth"))
        self.assertEqual(code, 0, out)

    def test_krotri_under_kyauths_id(self):  # what an update of an old install would have been
        self.refused("Krotri Auth", "ky", self.repo((KY, "Krotri Auth")))
        self.refused("Krotri Auth", "ky", self.click("kyauth.busnes", "Krotri Auth"))

    def test_krotri_under_its_own_id(self):
        self.refused("is not", "ky", self.repo((KY, "KyAuth"), (IDS["krotri"], "Krotri Auth")))
        self.refused("not kyauth.busnes", "ky", self.click("auth.krotri", "Krotri Auth"))

    def test_nothing_to_publish(self):
        self.refused("no app", "ky", self.repo())
        self.refused("No files", "ky")

    def test_krotri_has_no_channel(self):  # even a right build, until it has an address and a key
        why = "no address and no signing key"
        self.refused(why, "krotri", self.repo((IDS["krotri"], "Krotri Auth")))
        self.refused(why, "krotri", self.click("auth.krotri", "Krotri Auth"))
        self.refused(why, "krotri")


if __name__ == "__main__":
    unittest.main()
