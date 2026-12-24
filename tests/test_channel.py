"""scripts/check-channel.py against real OSTree repositories and clicks. Needs ostree and dpkg-deb:

    python3 -m unittest tests/test_channel.py

The programs in them are stand-ins that hold what a built one does; `identity` in tests/test_two_apps.cpp
holds the built one to the same."""

import gzip
import json
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IDS = json.loads((ROOT / "packaging/app-id.json").read_text())
KY, KROTRI = IDS["ky"], IDS["krotri"]


def program(app_id, click, name, folder, extra=b""):
    text = json.dumps({"id": app_id, "click": click, "program": name, "folder": folder,
                       "name": "KyAuth" if app_id == KY else "Krotri Auth"}, separators=(",", ":"))
    return b"\x7fELF\0" + app_id.encode("utf-16-le") + b"\0KY-APP-IDENTITY" + text.encode() + b"\0" + extra


KY_FLATPAK = program(KY, "kyauth.busnes", "kyauth", "kyauth")
KROTRI_FLATPAK = program(KROTRI, "auth.krotri", "krotri-auth", KROTRI)
KY_CLICK = program(KY, "kyauth.busnes", "kyauth", "kyauth.busnes")
KROTRI_CLICK = program(KROTRI, "auth.krotri", "krotri-auth", "auth.krotri")


def metadata(app_id, command):
    return f"""[Application]
name={app_id}
runtime=org.kde.Platform/x86_64/6.11
sdk=org.kde.Sdk/x86_64/6.11
command={command}

[Context]
shared=ipc;network;
sockets=wayland;fallback-x11;
devices=dri;
filesystems=xdg-config/kdeglobals:ro;

[Session Bus Policy]
com.canonical.AppMenu.Registrar=talk
org.freedesktop.Notifications=talk
org.kde.KGlobalSettings=talk
org.kde.kconfig.notify=talk
org.unifiedpush.Distributor.*=talk

[Extension {app_id}.Debug]
directory=lib/debug
autodelete=true
no-autodownload=true

[Build]
built-extensions={app_id}.Debug
"""


def launcher(name, command, icon, server="KyIdentity"):
    return (f"[Desktop Entry]\nName={name}\nComment=Authenticator codes and {server} sign-in approvals\n"
            f"Exec={command}\nIcon={icon}\n").encode()


def art(brand, file):
    return (ROOT / "packaging/brand" / brand / file).read_bytes()


def shop(app_id, name):
    return f"<component>\n  <id>{app_id}</id>\n  <name>{name}</name>\n</component>\n".encode()


class Channel(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)

    def app(self, app_id=KY, name="KyAuth", binary=KY_FLATPAK, command="kyauth", meta=None, files=None):
        """The files of an app as a build exports them."""
        return {"metadata": (meta or metadata(app_id, command)).encode(), f"files/bin/{command}": binary,
                f"export/share/applications/{app_id}.desktop": launcher(name, command, app_id),
                **{f"export/share/icons/hicolor/{n}x{n}/apps/{app_id}.png": art("ky", f"icon-{n}.png") for n in (128, 192)},
                f"export/share/dbus-1/services/{app_id}.service":
                    f"[D-BUS Service]\nName={app_id}\nExec=/app/bin/{command}\n".encode(),
                f"export/share/metainfo/{app_id}.metainfo.xml": shop(app_id, name), **(files or {})}

    def write(self, files):
        tree = Path(tempfile.mkdtemp(dir=self.dir))
        for name, data in files.items():
            (tree / name).parent.mkdir(parents=True, exist_ok=True)
            (tree / name).write_bytes(data)
        return tree

    def repo(self, *apps):
        """An OSTree repository with these (app ID, files) builds, and the debug ref a build also exports."""
        path = Path(tempfile.mkdtemp(dir=self.dir)) / "repo"
        subprocess.run(["ostree", f"--repo={path}", "init", "--mode=archive"], check=True)
        for app_id, files in apps:
            for ref in (f"app/{app_id}/x86_64/master", f"runtime/{app_id}.Debug/x86_64/master"):
                subprocess.run(["ostree", f"--repo={path}", "commit", f"--branch={ref}", f"--tree=dir={self.write(files)}"],
                               check=True, stdout=subprocess.DEVNULL)
        return str(path)

    def click(self, name="kyauth.busnes", title="KyAuth", binary=KY_CLICK, command="kyauth", manifest=None, files=None):
        def source(part):
            return (ROOT / "packaging/click" / part).read_text().replace("@APPARMOR_POLICY@", "2404.1").encode()
        hooks = json.loads(source("manifest.json.in").decode().replace("@KY_EXECUTABLE@", command))["hooks"]
        tree = self.write({
            "DEBIAN/control": f"Package: {name}\nVersion: 1\nArchitecture: arm64\nMaintainer: a <a@example.com>\n"
                              "Description: a\n".encode(),
            "DEBIAN/manifest": json.dumps({"name": name, "title": title, "hooks": hooks, **(manifest or {})}).encode(),
            command: binary, "kyauth.apparmor": source("kyauth.apparmor"),
            "push-helper.apparmor": source("push-helper.apparmor"), "push-helper": source("push-helper"),
            "push-helper.json": json.dumps({"exec": "push-helper", "app_id": f"{name}_{command}"}).encode(),
            "kyauth.png": art("ky", "click.png"),
            "kyauth.desktop": launcher(title.replace("Krotri ", ""), command, "kyauth.png"), **(files or {})})
        path = tree.with_suffix(".click")
        subprocess.run(["dpkg-deb", "--root-owner-group", "--build", str(tree), str(path)], check=True, stdout=subprocess.DEVNULL)
        return str(path)

    def check(self, app, *files):
        r = subprocess.run([ROOT / "scripts/check-channel.py", app, *files], capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr

    def refused(self, why, app, *files, code=1):
        """Refused for this reason. A refusal for another one proves nothing."""
        found, out = self.check(app, *files)
        self.assertEqual(found, code, out)
        self.assertIn(why, out)
        self.assertNotIn("Traceback", out)
        return out

    def test_kyauth_passes(self):
        # The second one is unstripped: debug information repeats the constant.
        code, out = self.check("ky", self.repo((KY, self.app())), self.repo((KY, self.app(binary=KY_FLATPAK * 2))), self.click())
        self.assertEqual(code, 0, out)

    def test_krotri_under_kyauths_id(self):  # what an update of an old install would have been
        self.refused("its name: Krotri Auth", "ky", self.repo((KY, self.app(name="Krotri Auth"))))
        self.refused("its name: Krotri Auth", "ky", self.click(title="Krotri Auth"))

    def test_krotri_under_its_own_id(self):
        krotri = self.app(KROTRI, "Krotri Auth", KROTRI_FLATPAK, "krotri-auth")
        self.refused("is not", "ky", self.repo((KY, self.app()), (KROTRI, krotri)))
        self.refused("not kyauth.busnes", "ky", self.click("auth.krotri", "Krotri Auth", KROTRI_CLICK, "krotri-auth"))

    def test_the_program_inside(self):  # everything around it is KyAuth's
        built = "was built to be"
        for why, binary in {
            built: KROTRI_FLATPAK,
            "nothing this check knows": b"\x7fELF",
            f"names {KROTRI}": KY_FLATPAK + KROTRI.encode("utf-16-le"),
            "names auth.krotri": KY_FLATPAK + b"auth.krotri",
            f"{built} [": KY_FLATPAK + KROTRI_FLATPAK,
            f"{built} [('kyauth', ": KY_CLICK,  # it would use the click's folder
        }.items():
            with self.subTest(flatpak=why):
                self.refused(why, "ky", self.repo((KY, self.app(binary=binary))))
        for why, binary in {built: KROTRI_CLICK, "names auth.krotri": KY_CLICK + b"auth.krotri", f"{built} [": KY_FLATPAK}.items():
            with self.subTest(click=why):
                self.refused(why, "ky", self.click(binary=binary))
        # Not only the program that is started.
        self.refused(built, "ky", self.repo((KY, self.app(files={"files/lib/other": KROTRI_FLATPAK}))))
        self.refused(built, "ky", self.click(files={"lib/other": KROTRI_CLICK}))
        self.refused("its programs", "ky", self.repo((KY, self.app(files={"files/bin/helper": b"\x7fELF"}))))
        no_use = KY_FLATPAK.replace(KY.encode("utf-16-le"), b"")
        self.refused(f"does not use {KY}", "ky", self.repo((KY, self.app(binary=no_use))))
        for name, data in {"files/share/notice.txt": KROTRI.encode(), "files/share/x.xml.gz": gzip.compress(KROTRI.encode()),
                           f"files/share/{KROTRI}/x": b""}.items():
            with self.subTest(name):
                self.refused(f"names {KROTRI}", "ky", self.repo((KY, self.app(files={name: data}))))

    def test_every_permission(self):
        meta = metadata(KY, "kyauth")
        for why, changed in {
            "Context filesystems: ['host', ": meta.replace("filesystems=", "filesystems=host;"),
            "Context devices: ['all']": meta.replace("devices=dri;", "devices=all;"),
            "Context features: ['devel']": meta.replace("devices=dri;", "devices=dri;\nfeatures=devel;"),
            "org.freedesktop.Flatpak: ['talk']": meta.replace("[Session Bus Policy]\n", "[Session Bus Policy]\norg.freedesktop.Flatpak=talk\n"),
            "org.freedesktop.Notifications: ['own']": meta.replace("Notifications=talk", "Notifications=own"),
            "org.freedesktop.Notifications: []": meta.replace("org.freedesktop.Notifications=talk\n", ""),
            "System Bus Policy org.freedesktop.login1: ['talk']": meta + "\n[System Bus Policy]\norg.freedesktop.login1=talk\n",
            "Environment LD_PRELOAD: ['/x']": meta + "\n[Environment]\nLD_PRELOAD=/x\n",
            "Extension org.other directory: ['lib']": meta + "\n[Extension org.other]\ndirectory=lib\n",
        }.items():
            with self.subTest(why):
                self.assertNotEqual(changed, meta)
                self.refused(f"it may reach {why}" if why[0] in "CSE" else why, "ky", self.repo((KY, self.app(meta=changed))))
        self.refused(f"[Extension {KY}.Debug]", "ky", self.repo((KY, self.app(meta=meta.replace("lib/debug", "bin")))))
        self.refused("says something twice", "ky", self.repo((KY, self.app(meta=meta + "\n[Context]\nfilesystems=host;\n"))))
        self.refused("says something twice", "ky", self.click(files={
            "kyauth.apparmor": b'{"policy_groups": ["history"], "policy_groups": ["camera"], "policy_version": 1}'}))
        self.refused("the package is for", "ky", self.repo((KY, self.app(meta=metadata(KY, "sh")))))
        for name in ("kyauth.apparmor", "push-helper.apparmor"):
            profile = json.loads((ROOT / "packaging/click" / name).read_text())
            more = {**profile, "policy_groups": profile["policy_groups"] + ["history"]}
            for wider in (more, {**profile, "template": "unconfined"}):
                with self.subTest(name):
                    self.refused(f"{name} allows", "ky", self.click(files={name: json.dumps(wider).encode()}))
        self.refused("its hooks", "ky", self.click(manifest={"hooks": {"other": {"apparmor": "x"}}}))
        self.refused("it starts", "ky", self.click(files={"kyauth.desktop": b"[Desktop Entry]\nName=KyAuth\nExec=sh\n"}))
        self.refused("its push helper", "ky", self.click(files={"push-helper.json": b'{"exec":"push-helper","app_id":"auth.krotri_krotri-auth"}'}))

    def test_another_apps_files(self):
        self.refused("files of another app", "ky",
                     self.repo((KY, self.app(files={f"export/share/dbus-1/services/{KROTRI}.service": b"x"}))))
        for why, name, data in (
                ("it starts: sh", f"applications/{KY}.desktop", b"[Desktop Entry]\nName=KyAuth\nExec=sh\n"),
                ("its bus service", f"dbus-1/services/{KY}.service", f"[D-BUS Service]\nName={KY}\nExec=/bin/sh\n".encode()),
                ("its shop entry", f"metainfo/{KY}.metainfo.xml", shop(KY, "Krotri Auth"))):
            with self.subTest(why):
                self.refused(why, "ky", self.repo((KY, self.app(files={f"export/share/{name}": data}))))
        # Translations would be published without a look inside.
        self.refused(f"runtime/{KY}.Locale", "ky", self.repo((KY, self.app()), (f"{KY}.Locale", self.app())))

    def test_names_and_icons_are_the_brands(self):
        icon = f"export/share/icons/hicolor/128x128/apps/{KY}.png"
        for why, files in {
            "its icon 128x128": {icon: art("krotri", "icon-128.png")},
            "its icons: ['128x128": {f"export/share/icons/hicolor/512x512/apps/{KY}.png": art("krotri", "icon-512.png")},
            "its launcher says": {f"export/share/applications/{KY}.desktop": launcher("KyAuth", "kyauth", KY, "Krotri Account")},
        }.items():
            with self.subTest(why):
                self.refused(why, "ky", self.repo((KY, self.app(files=files))))
        for why, files in {
            "its icon is not": {"kyauth.png": art("krotri", "click.png")},
            "its launcher says": {"kyauth.desktop": launcher("KyAuth", "kyauth", "other.png")},
        }.items():
            with self.subTest(click=why):
                self.refused(why, "ky", self.click(files=files))

    def test_a_file_that_cannot_be_read(self):  # one plain line, and not the code of a refusal
        broken = {name: self.dir / name for name in ("a.click", "b.flatpak", "c")}
        for path in broken.values():
            path.write_bytes(b"not a package")
        missing = [str(self.dir / f"missing{end}") for end in (".click", ".flatpak", "")]
        for path in [*map(str, broken.values()), *missing]:
            with self.subTest(path):
                out = self.refused(f"{path}: could not be checked: ", "ky", path, code=2)
                self.assertEqual(len(out.splitlines()), 1, out)
        self.refused("missing: could not be checked", "ky", self.repo((KY, self.app())), missing[2], code=2)

    @unittest.skipUnless(shutil.which("flatpak"), "needs flatpak")
    def test_bundles(self):
        for binary, code, why in ((KY_FLATPAK, 0, "its program and its permissions"), (KROTRI_FLATPAK, 1, "was built to be")):
            path = str(self.dir / f"{code}.flatpak")
            subprocess.run(["flatpak", "build-bundle", "--arch=x86_64", self.repo((KY, self.app(binary=binary))), path, KY, "master"], check=True)
            found, out = self.check("ky", path)
            self.assertEqual(found, code, out)
            self.assertIn(why, out)

    def test_nothing_to_publish(self):
        self.refused("no app", "ky", self.repo())
        self.refused("No files", "ky")

    def test_krotri_has_no_channel(self):  # even a right build, until it has an address and a key
        why = "no address and no signing key"
        self.refused(why, "krotri", self.repo((KROTRI, self.app(KROTRI, "Krotri Auth", KROTRI_FLATPAK, "krotri-auth"))))
        self.refused(why, "krotri", self.click("auth.krotri", "Krotri Auth", KROTRI_CLICK, "krotri-auth"))
        self.refused(why, "krotri")


if __name__ == "__main__":
    unittest.main()
