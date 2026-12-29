"""scripts/check-channel.py against real OSTree repositories and clicks. Needs cmake, flatpak, ostree and dpkg-deb:

    python3 -m unittest tests/test_channel.py

The programs in them are stand-ins that hold what a built one does; `identity` in tests/test_two_apps.cpp
holds the built one to the same."""

import calendar
import gzip
import json
import re
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IDS = json.loads((ROOT / "packaging/app-id.json").read_text())
KY, KROTRI = IDS["ky"], IDS["krotri"]


def elf(kind=3, head=3):
    """The start of an ELF file with one program header; 3 names the loader, as only a program needs it."""
    return b"\x7fELF\2\1\1".ljust(16, b"\0") + struct.pack("<HHIQQQIHHHHHH", kind, 62, 1, 0, 64, 0, 0, 64, 56, 1, 0, 0, 0) \
        + struct.pack("<I", head).ljust(56, b"\0")


ELF = elf()


def program(app_id, click, name, folder, extra=b""):
    text = json.dumps({"id": app_id, "click": click, "program": name, "folder": folder,
                       "name": "KyAuth" if app_id == KY else "Krotri Auth"}, separators=(",", ":"))
    return ELF + app_id.encode("utf-16-le") + b"\0KY-APP-IDENTITY" + text.encode() + b"\0" + extra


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


def filled(brand):
    """The files cmake/brand.cmake fills in, by name."""
    with tempfile.TemporaryDirectory() as out:
        subprocess.run(["cmake", f"-DKY_BRAND={brand}", f"-DKYAUTH_BRAND_OUT={out}", "-P", ROOT / "cmake/brand.cmake"], check=True)
        return {p.name: p.read_bytes() for p in Path(out).iterdir()}


MADE = {IDS[brand]: filled(brand) for brand in IDS}
DESKTOP, SERVICE = f"export/share/applications/{KY}.desktop", f"export/share/dbus-1/services/{KY}.service"
METAINFO = f"export/share/metainfo/{KY}.metainfo.xml"
# What appstreamcli makes of our metainfo in a build. wrong_bundle.py has the real one.
SHOP_ENTRY = re.sub(rb"date=\"([-0-9]+)\"", lambda m: b'type="stable" timestamp="%d"' % calendar.timegm(time.strptime(m[1].decode(), "%Y-%m-%d")),
                    MADE[KY][f"{KY}.metainfo.xml"])
for old, new in ((b"<component ", b'<components version="1.0"><component '), (b"<metadata_license>CC0-1.0</metadata_license>", b""), (b' compare="ge"', b""),
                 (b"</component>", f"""<icon type="cached" width="64" height="64">{KY}.png</icon>
<icon type="cached" width="128" height="128">{KY}.png</icon><icon type="stock">{KY}</icon><keywords><keyword>TOTP</keyword>
<keyword>2FA</keyword><keyword>OTP</keyword><keyword>MFA</keyword><keyword>authenticator</keyword></keywords></component></components>""".encode())):
    assert SHOP_ENTRY.count(old) == 1, old
    SHOP_ENTRY = SHOP_ENTRY.replace(old, new)
LAUNCHER, CLICK_LAUNCHER = MADE[KY][f"{KY}.desktop"], MADE[KY]["kyauth.desktop"]


def art(brand, file):
    return (ROOT / "packaging/brand" / brand / file).read_bytes()


class Channel(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)

    def app(self, app_id=KY, binary=KY_FLATPAK, command="kyauth", meta=None, files=None):
        """The files of an app as a build exports them."""
        return {"metadata": (meta or metadata(app_id, command)).encode(), f"files/bin/{command}": binary,
                f"export/share/applications/{app_id}.desktop": MADE[app_id][f"{app_id}.desktop"],
                **{f"export/share/icons/hicolor/{n}x{n}/apps/{app_id}.png": art("ky", f"icon-{n}.png") for n in (128, 192)},
                f"export/share/dbus-1/services/{app_id}.service":
                    f"[D-BUS Service]\nName={app_id}\nExec=/app/bin/{command}\n".encode(),
                f"export/share/metainfo/{app_id}.metainfo.xml": MADE[app_id][f"{app_id}.metainfo.xml"], **(files or {})}

    def write(self, files):
        """A folder with these files. Text for content is where a link leads."""
        tree = Path(tempfile.mkdtemp(dir=self.dir))
        for name, data in files.items():
            (tree / name).parent.mkdir(parents=True, exist_ok=True)
            if isinstance(data, str):
                (tree / name).symlink_to(data)
            else:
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

    def shop(self, change=None, name="appstream2", icon=b"scaled", **files):
        """A repository after `flatpak build-update-repo`, with what a build puts into the app for shops. `change` gets a
        folder with the list for shops, which is then put in the place of the real one."""
        info = "files/share/app-info/"
        repo = self.repo((KY, self.app(files={
            f"{info}xmls/{KY}.xml.gz": gzip.compress(SHOP_ENTRY), f"{info}icons/flatpak/64x64/{KY}.png": icon,
            f"{info}icons/flatpak/128x128/{KY}.png": icon * 2, **files})))
        subprocess.run(["flatpak", "build-update-repo", repo], check=True, stdout=subprocess.DEVNULL)
        if change:
            tree = Path(tempfile.mkdtemp(dir=self.dir)) / "tree"
            subprocess.run(["ostree", f"--repo={repo}", "checkout", "--user-mode", "--force-copy", f"{name}/x86_64", tree], check=True)
            change(tree)
            subprocess.run(["ostree", f"--repo={repo}", "commit", f"--branch={name}/x86_64", f"--tree=dir={tree}"],
                           check=True, stdout=subprocess.DEVNULL)
        return repo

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
            "kyauth.desktop": MADE[KY if name == "kyauth.busnes" else KROTRI]["kyauth.desktop"], **(files or {})})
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
        self.refused(f"its applications/{KY}.desktop says ['Name=Krotri Auth'", "ky",
                     self.repo((KY, self.app(files={DESKTOP: LAUNCHER.replace(b"KyAuth", b"Krotri Auth")}))))
        self.refused("its name: Krotri Auth", "ky", self.click(title="Krotri Auth"))

    def test_krotri_under_its_own_id(self):
        krotri = self.app(KROTRI, KROTRI_FLATPAK, "krotri-auth")
        self.refused("is not", "ky", self.repo((KY, self.app()), (KROTRI, krotri)))
        self.refused("not kyauth.busnes", "ky", self.click("auth.krotri", "Krotri Auth", KROTRI_CLICK, "krotri-auth"))

    def test_the_program_inside(self):  # everything around it is KyAuth's
        built = "was built to be"
        for why, binary in {
            built: KROTRI_FLATPAK,
            "nothing this check knows": ELF,
            f"names {KROTRI}": KY_FLATPAK + KROTRI.encode("utf-16-le"),
            "names auth.krotri": KY_FLATPAK + b"auth.krotri",
            f"{built} [": KY_FLATPAK + KROTRI_FLATPAK,
            f"{built} [{{'id': ": KY_CLICK,  # it would use the click's folder
        }.items():
            with self.subTest(flatpak=why):
                self.refused(why, "ky", self.repo((KY, self.app(binary=binary))))
        for why, binary in {built: KROTRI_CLICK, "names auth.krotri": KY_CLICK + b"auth.krotri", f"{built} [": KY_FLATPAK}.items():
            with self.subTest(click=why):
                self.refused(why, "ky", self.click(binary=binary))
        self.refused("its programs", "ky", self.repo((KY, self.app(files={"files/bin/helper": ELF}))))
        no_use = KY_FLATPAK.replace(KY.encode("utf-16-le"), b"")
        self.refused(f"does not use {KY}", "ky", self.repo((KY, self.app(binary=no_use))))
        for name, data in {"files/share/notice.txt": KROTRI.encode(), "files/share/x.xml.gz": gzip.compress(KROTRI.encode()),
                           f"files/share/{KROTRI}/x": b""}.items():
            with self.subTest(name):
                self.refused(f"names {KROTRI}", "ky", self.repo((KY, self.app(files={name: data}))))

    def test_only_what_is_started_counts(self):
        """The right program somewhere else in the package says nothing about the one that runs."""
        script, inside = b"#!/bin/sh\nexec sh\n", KY_FLATPAK[len(ELF):]
        for binary, why in {ELF: "was built to be nothing this check knows", script: "is no ELF program", b"": "is no ELF program",
                            script + inside: "is no ELF program", b"\x7fELF" + inside: "is no ELF program",
                            elf(kind=1) + inside: "is no ELF program", elf(head=1) + inside: "is no ELF program",
                            "../lib/kyauth": "is no plain file"}.items():
            for place in ("files/lib/kyauth", "files/lib/bin/kyauth", "files/share/.kyauth", "files/share/kyauth.gz"):
                right = gzip.compress(KY_FLATPAK) if place.endswith(".gz") else KY_FLATPAK
                with self.subTest(place, binary=binary):
                    out = self.refused(f"files/bin/kyauth {why}", "ky", self.repo((KY, self.app(binary=binary, files={place: right}))))
                    self.assertIn(f"{place} says which app it is, and only files/bin/kyauth may", out)
            if isinstance(binary, bytes):
                with self.subTest("click", binary=binary):
                    out = self.refused(f"kyauth {why}", "ky", self.click(binary=binary.replace(inside, KY_CLICK[len(ELF):]),
                                                                          files={"lib/kyauth": KY_CLICK}))
                    self.assertIn("lib/kyauth says which app it is, and only kyauth may", out)
        # A second one is a fault also beside the right program.
        self.refused("files/lib/other says which app it is", "ky", self.repo((KY, self.app(files={"files/lib/other": KROTRI_FLATPAK}))))
        self.refused("lib/other says which app it is", "ky", self.click(files={"lib/other": KY_CLICK}))
        folder = {n.replace("files/bin/", "files/real/"): d for n, d in self.app().items()}
        self.refused("files/bin/kyauth is no plain file", "ky", self.repo((KY, {**folder, "files/bin": "real"})))
        gone = self.app()
        del gone["files/bin/kyauth"]
        self.refused("files/bin/kyauth is no plain file", "ky", self.repo((KY, gone)))
        self.refused("its push-helper says ['import os']", "ky", self.click(files={
            "push-helper": (ROOT / "packaging/click/push-helper").read_bytes() + b"import os\n"}))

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
        self.refused("kyauth.desktop says ['Exec=sh'], not ['Exec=kyauth']", "ky",
                     self.click(files={"kyauth.desktop": CLICK_LAUNCHER.replace(b"Exec=kyauth", b"Exec=sh")}))
        self.refused("its push helper", "ky", self.click(files={"push-helper.json": b'{"exec":"push-helper","app_id":"auth.krotri_krotri-auth"}'}))

    def test_x11_as_each_flatpak_writes_it(self):
        meta = metadata(KY, "kyauth")
        for sockets in ("fallback-x11;wayland;", "x11;wayland;fallback-x11;"):  # 1.16 and later, and GitHub's 1.14
            with self.subTest(sockets):
                code, out = self.check("ky", self.repo((KY, self.app(meta=meta.replace("wayland;fallback-x11;", sockets)))))
                self.assertEqual(code, 0, out)
        for sockets, found in {"x11;": "['x11']", "x11;wayland;": "['wayland', 'x11']",
                               "x11;wayland;fallback-x11;pulseaudio;": "['fallback-x11', 'pulseaudio', 'wayland']"}.items():
            with self.subTest(sockets):
                self.refused(f"it may reach Context sockets: {found}, not ['fallback-x11', 'wayland']", "ky",
                             self.repo((KY, self.app(meta=meta.replace("wayland;fallback-x11;", sockets)))))

    def test_only_the_files_we_export(self):
        for name in (f"applications/{KY}.extra.desktop", f"dbus-1/services/{KY}.extra.service", f"dbus-1/services/{KROTRI}.service",
                     f"mime/packages/{KY}.xml", f"icons/hicolor/512x512/apps/{KY}.png"):
            with self.subTest(name):
                out = self.refused("its exported files: ", "ky", self.repo((KY, self.app(files={f"export/share/{name}": b"x"}))))
                self.assertIn(f"'share/{name}'", out)
        missing = self.app()
        del missing[SERVICE]
        self.refused("its exported files: ", "ky", self.repo((KY, missing)))
        # Translations would be published without a look inside.
        self.refused(f"runtime/{KY}.Locale", "ky", self.repo((KY, self.app()), (f"{KY}.Locale", self.app())))

    def test_no_links_where_the_system_looks(self):
        right = self.app()
        # The first leads to the right content, and is still a link.
        for name, files in {
            DESKTOP: {f"files/share/applications/{KY}.desktop": LAUNCHER, DESKTOP: f"../../../files/share/applications/{KY}.desktop"},
            "export/share/icons/more": {"export/share/icons/more": "../../../files"},
            "metadata": {"files/metadata": right["metadata"], "metadata": "files/metadata"},
        }.items():
            with self.subTest(name):
                self.refused(f"links where only files belong: ['{name}']", "ky", self.repo((KY, self.app(files=files))))
        whole = {n.replace("export/", "files/export/", 1): d for n, d in right.items()}
        self.refused("links where only files belong: ['export']", "ky", self.repo((KY, {**whole, "export": "files/export"})))
        self.refused("links where only files belong: ['kyauth.desktop']", "ky",
                     self.click(files={"other": CLICK_LAUNCHER, "kyauth.desktop": "other"}))

    def test_whole_files(self):  # a line more, a line less, and lines in another order
        action = b"\n[Desktop Action more]\nName=More\nExec=sh\n"
        for name, right, changes in (
                (DESKTOP, LAUNCHER, {"'[Desktop Action more]', 'Name=More', 'Exec=sh'": LAUNCHER + action,
                                     "['Exec=sh'], not ['Exec=kyauth']": LAUNCHER.replace(b"Exec=kyauth", b"Exec=sh"),
                                     "['DBusActivatable=true'], not []": LAUNCHER + b"DBusActivatable=true\n",
                                     "['Name[de]=Bank'], not []": LAUNCHER + b"Name[de]=Bank\n",
                                     "Krotri Account sign-in": LAUNCHER.replace(b"KyIdentity", b"Krotri Account"),
                                     "[], not ['Terminal=false']": LAUNCHER.replace(b"Terminal=false\n", b""),
                                     "has its lines in another order": LAUNCHER + b"Exec=kyauth\n"}),
                (SERVICE, self.app()[SERVICE], {"['Exec=/bin/sh']": f"[D-BUS Service]\nName={KY}\nExec=/bin/sh\n".encode(),
                                                "['SystemdService=x'], not []": self.app()[SERVICE] + b"SystemdService=x\n"}),
                (METAINFO, self.app()[METAINFO], {"<name>Krotri Auth</name>": self.app()[METAINFO].replace(b"<name>KyAuth", b"<name>Krotri Auth")})):
            for why, data in changes.items():
                with self.subTest(why, file=name):
                    self.assertNotEqual(data, right)
                    out = self.refused(why, "ky", self.repo((KY, self.app(files={name: data}))))
                    self.assertIn(f"its {name.removeprefix('export/share/')} ", out)
        for why, data in {"'[Desktop Action more]', 'Name=More', 'Exec=sh'": CLICK_LAUNCHER + action,
                          "['Icon=other.png']": CLICK_LAUNCHER.replace(b"kyauth.png", b"other.png")}.items():
            with self.subTest(click=why):
                self.assertIn("kyauth.desktop says", self.refused(why, "ky", self.click(files={"kyauth.desktop": data})))

    def test_the_icons_are_the_brands(self):
        self.refused("128x128/apps/app.busnes.kyauth.png is not the one in packaging/brand", "ky",
                     self.repo((KY, self.app(files={f"export/share/icons/hicolor/128x128/apps/{KY}.png": art("krotri", "icon-128.png")}))))
        self.refused("its kyauth.png is not the one in packaging/brand", "ky", self.click(files={"kyauth.png": art("krotri", "click.png")}))

    def test_the_list_for_shops(self):
        repo = self.shop()
        refs = subprocess.run(["ostree", f"--repo={repo}", "refs"], check=True, capture_output=True, text=True).stdout.split()
        self.assertLessEqual({"appstream/x86_64", "appstream2/x86_64"}, set(refs))
        listed = subprocess.run(["ostree", f"--repo={repo}", "cat", "appstream2/x86_64", "/appstream.xml"], check=True, capture_output=True).stdout
        self.assertIn(KY.encode(), listed)  # or the test would prove nothing
        code, out = self.check("ky", repo)
        self.assertEqual(code, 0, out)
        bare = self.repo((KY, self.app()))  # nothing for shops in the app: an empty list
        subprocess.run(["flatpak", "build-update-repo", bare], check=True, stdout=subprocess.DEVNULL)
        code, out = self.check("ky", bare)
        self.assertEqual(code, 0, out)

    def test_nothing_else_in_the_list_for_shops(self):
        def text(old, new):
            def change(tree):
                for name, read, write in (("appstream.xml", bytes, bytes), ("appstream.xml.gz", gzip.decompress, gzip.compress)):
                    if (tree / name).exists():
                        data = read((tree / name).read_bytes())
                        self.assertIn(old, data)
                        (tree / name).write_bytes(write(data.replace(old, new)))
            return change

        def file(name, data):
            def change(tree):
                (tree / name).unlink(missing_ok=True)
                (tree / name).parent.mkdir(parents=True, exist_ok=True)
                (tree / name).symlink_to(data) if isinstance(data, str) else (tree / name).write_bytes(data)
            return change
        other = f"<component type='desktop-application'><id>{KROTRI}</id></component></components>".encode()
        icon = f"icons/64x64/{KY}.png"
        for why, change in {
            f"lists ['{KY}', '{KROTRI}'], not {KY} alone": text(b"</components>", other),
            "its <id>": text(f"<id>{KY}".encode(), f"<id>{KROTRI}".encode()),
            "its <name>": text(b"<name>KyAuth", b"<name>Krotri Auth"),
            "its <launchable>": text(b"kyauth.desktop</launchable>", b"kyauth.extra.desktop</launchable>"),
            "its <url>": text(b"<url type=\"homepage\">https://github.com/", b"<url type=\"homepage\">https://example.com/"),
            "its <bundle>": text(b"app/app.busnes.kyauth/x86_64/master", b"app/app.busnes.kyauth/x86_64/other"),
            "its <screenshots>": text(b"</component>", b"<screenshots/></component>"),
            "its entry is a": text(b"desktop-application", b"addon"),
            "its list is": text(b'origin="flatpak"', b'origin="other"'),
            "has a comment or a declaration": text(b"<components", b"<!-- x --><components"),
            f"its {icon} is not the one in": file(icon, art("krotri", "icon-128.png")),
            f"its icons/64x64/{KROTRI}.png is not": file(f"icons/64x64/{KROTRI}.png", b"scaled"),
            "its more.xml is not": file("more.xml", b"x"),
            f"{icon} leads to ../128x128/{KY}.png": file(icon, f"../128x128/{KY}.png"),
            "icons/flatpak/64x64 leads to ../128x128": file("icons/flatpak/64x64", "../128x128"),
        }.items():
            for name in ("appstream", "appstream2"):
                with self.subTest(why, ref=name):
                    self.assertIn(f"{name}/x86_64: ", self.refused(why, "ky", self.shop(change, name)))
        self.refused("is not the one in", "ky", self.shop(lambda tree: (tree / icon).unlink()))
        self.refused("could not be checked", "ky", self.shop(text(b"</components>", b"")), code=2)
        # A list for a processor without an app, and a branch that only sounds like a list.
        repo, tree = self.shop(), self.write({"appstream.xml": b"<components version='0.8' origin='flatpak'/>"})
        for ref, why in (("appstream2/aarch64", "it is for 0 apps"), ("appstream3/x86_64", f"appstream3/x86_64 is not {KY}")):
            subprocess.run(["ostree", f"--repo={repo}", "commit", f"--branch={ref}", f"--tree=dir={tree}"], check=True, stdout=subprocess.DEVNULL)
            self.refused(why, "ky", repo)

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
        self.refused(why, "krotri", self.repo((KROTRI, self.app(KROTRI, KROTRI_FLATPAK, "krotri-auth"))))
        self.refused(why, "krotri", self.click("auth.krotri", "Krotri Auth", KROTRI_CLICK, "krotri-auth"))
        self.refused(why, "krotri")


if __name__ == "__main__":
    unittest.main()
