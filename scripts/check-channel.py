#!/usr/bin/env python3
"""Fails unless every file holds the app that belongs in a channel, and nothing but that app.

    check-channel.py ky repo-x86_64 kyauth-x86_64.flatpak kyauth.busnes_0.6.1_arm64.click

Takes OSTree repositories from flatpak-builder, Flatpak bundles and clicks. An update replaces the app a
person already has, so KyAuth's channel may hold nothing but KyAuth. Everything is read out of the finished
file: the IDs, names and icons, what the program inside was built to be, and every permission. The IDs are in
packaging/app-id.json, names and icons in packaging/brand, the permissions in packaging/flatpak and
packaging/click. It proves which app a file is and what it may reach, not what the program does with that.
Krotri Auth has no channel yet, so nothing may be published as krotri.
Ends with 1 when a file is refused and 2 when one cannot be read. Nothing may be published after either.
Needs ostree for a repository, flatpak too for a bundle, and dpkg-deb for a click."""

import configparser
import gzip
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PROGRAMS = {"ky": "kyauth", "krotri": "krotri-auth"}
# What org.kde.Platform gives every app that runs on it.
RUNTIME = {
    ("Context", "filesystems"): {"xdg-config/kdeglobals:ro"},
    ("Session Bus Policy", "com.canonical.AppMenu.Registrar"): {"talk"},
    ("Session Bus Policy", "org.kde.kconfig.notify"): {"talk"},
    ("Session Bus Policy", "org.kde.KGlobalSettings"): {"talk"},
}
KEYS = {"socket": "sockets", "share": "shared", "device": "devices", "filesystem": "filesystems"}


class App:
    """What a brand's app is, on both platforms."""

    def __init__(self, brand):
        ids = json.loads((ROOT / "packaging/app-id.json").read_text())
        self.art = ROOT / "packaging/brand" / brand
        products = json.loads((self.art / "brand-build.json").read_text())["products"]
        native = products["kyauth"]["native"]
        self.comment = f"Authenticator codes and {products['kyidentity']['native']['name']} sign-in approvals"
        self.id, self.click, self.program = ids[brand], click_name(ids[brand]), PROGRAMS[brand]
        self.name, self.label = native["name"], native["launcherLabel"]
        self.folder = "kyauth" if brand == "ky" else self.id
        self.others = [n for b, i in ids.items() if b != brand for n in (i, click_name(i))]

    def identity(self, folder):
        return {"id": self.id, "click": self.click, "program": self.program, "folder": folder, "name": self.name}


def click_name(app_id):
    _, vendor, name = app_id.split(".")
    return f"{name}.{vendor}"


def run(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


class Twice(ValueError):
    """A file says one thing two times. Another reader could take the other one."""


def once(pairs):
    found = dict(pairs)
    if len(found) != len(pairs):
        raise Twice(f"{[k for k, _ in pairs]}")
    return found


def read_json(path):
    return json.loads(path.read_text(), object_pairs_hook=once) if path.is_file() else {}


def programs(tree, app, folder):
    """Faults of the files in an unpacked package: one program was built to be this app, and nothing is another's."""
    built, faults, uses_own_id = [], [], False
    for path in sorted(tree.rglob("*")):
        if path.is_symlink():  # where it leads, never what is there
            data = os.fsencode(os.readlink(path))
        elif path.is_file():
            data = path.read_bytes()
            data = gzip.decompress(data) if path.suffix == ".gz" else data
        else:
            data = b""
        where = str(path.relative_to(tree))
        # Debug information repeats it, so the same one twice is one.
        built += [(path.name, json.loads(m)) for m in sorted(set(re.findall(rb"KY-APP-IDENTITY(\{[^{}]*\})", data)))]
        uses_own_id = uses_own_id or path.name == app.program and app.id.encode("utf-16-le") in data
        faults += [f"{where} names {other}" for other in app.others
                   if other in where or any(other.encode(code) in data for code in ("utf-8", "utf-16-le"))]
    if built != [(app.program, app.identity(folder))]:
        faults.append(f"the program in it was built to be {built or 'nothing this check knows'}, "
                      f"not {app.identity(folder)}")
    if not uses_own_id:
        faults.append(f"the program does not use {app.id}")
    return faults


def entry(path):
    ini = configparser.RawConfigParser(strict=True)
    ini.optionxform = str
    try:
        ini.read_string(path.read_text() if path.is_file() else "")
    except (configparser.DuplicateSectionError, configparser.DuplicateOptionError) as e:
        raise Twice(e.message.splitlines()[0]) from e
    return {s: dict(ini[s]) for s in ini.sections()}


def says(launcher, *names):
    return {n: launcher.get(n) for n in names}


def differ(what, found, want):
    return [] if found == want else [f"{what}: {found}, not {want}"]


def allowed():
    """What finish-args in the manifest and the runtime allow, as flatpak writes it into the package."""
    text = next((ROOT / "packaging/flatpak").glob("*.yaml")).read_text()
    want = {k: set(v) for k, v in RUNTIME.items()}
    block = re.search(r"^finish-args:\n((?:[ \t].*\n|\n)+)", text, re.M).group(1)
    for line in block.splitlines():
        if not line.strip() or line.strip().startswith("#"):
            continue
        m = re.fullmatch(r" *- --([a-z-]+)=(\S+)", line)
        if m and m[1] == "talk-name":
            want["Session Bus Policy", m[2]] = {"talk"}
        elif m and m[1] in KEYS:
            want.setdefault(("Context", KEYS[m[1]]), set()).add(m[2])
        else:
            raise ValueError(f"the manifest has a permission this check does not know: {line.strip()}")
    return want, re.search(r'^runtime-version: "(.+)"$', text, re.M).group(1)


def flatpak(repo, app):
    """Faults of the apps in an OSTree repository."""
    faults, found = [], 0
    for ref in run("ostree", f"--repo={repo}", "refs").split():
        kind, _, rest = ref.partition("/")
        owner = rest.split("/")[0]
        if kind in ("appstream", "appstream2") or kind == "runtime" and owner == f"{app.id}.Debug":
            continue  # the shop's list, and the debug files a release leaves out
        if kind != "app" or owner != app.id:
            faults.append(f"{ref} is not {app.id}")
            continue
        found += 1
        with tempfile.TemporaryDirectory() as folder:
            tree = Path(folder, "tree")
            run("ostree", f"--repo={repo}", "checkout", "--user-mode", ref, str(tree))
            faults += app_faults(tree, app)
    return faults if found or faults else ["holds no app"]


def app_faults(tree, app):
    share = tree / "export/share"
    faults = programs(tree, app, app.folder)
    faults += differ("its programs", sorted(p.name for p in tree.glob("files/bin/*")), [app.program])
    faults += differ("files of another app", [p.name for p in tree.glob("export/**/*") if p.is_file()
                                              and not p.name.startswith(app.id + ".")], [])
    launcher = entry(share / f"applications/{app.id}.desktop").get("Desktop Entry", {})
    faults += differ("its name", launcher.get("Name"), app.name)
    faults += differ("it starts", launcher.get("Exec"), app.program)
    faults += differ("its launcher says", says(launcher, "Icon", "Comment"), {"Icon": app.id, "Comment": app.comment})
    art = {f"{p.stem[5:]}x{p.stem[5:]}/apps/{app.id}.png": p for p in app.art.glob("icon-*.png")}
    icons = {str(p.relative_to(share / "icons/hicolor")): p for p in share.glob("icons/hicolor/**/*") if p.is_file()}
    faults += differ("its icons", sorted(icons), sorted(art))
    faults += [f"its icon {n} is not the one in {app.art.relative_to(ROOT)}" for n in sorted(icons.keys() & art.keys())
               if icons[n].read_bytes() != art[n].read_bytes()]
    faults += differ("its bus service", entry(share / f"dbus-1/services/{app.id}.service").get("D-BUS Service", {}),
                     {"Name": app.id, "Exec": f"/app/bin/{app.program}"})
    info = share / f"metainfo/{app.id}.metainfo.xml"
    faults += differ("its shop entry", re.findall(r"^  <(?:id|name)>(.*)</", info.read_text() if info.is_file() else "", re.M),
                     [app.id, app.name])
    metadata = entry(tree / "metadata")
    want, version = allowed()
    application = {k: "/".join(v.split("/")[::2]) if k in ("runtime", "sdk") else v
                   for k, v in metadata.pop("Application", {}).items()}
    faults += differ("the package is for", application, {
        "name": app.id, "command": app.program,
        "runtime": f"org.kde.Platform/{version}", "sdk": f"org.kde.Sdk/{version}"})
    debug = {"directory": "lib/debug", "autodelete": "true", "no-autodownload": "true"}
    for section, plain in {f"Extension {app.id}.Debug": debug, "Build": {"built-extensions": f"{app.id}.Debug;"}}.items():
        found = metadata.pop(section, plain)
        faults += differ(f"[{section}]", {k: v.rstrip(";") for k, v in found.items()}, {k: v.rstrip(";") for k, v in plain.items()})
    reach = {(s, k): set(filter(None, v.split(";"))) for s, keys in metadata.items() for k, v in keys.items()}
    for key in sorted(reach.keys() | want.keys()):
        faults += differ(f"it may reach {' '.join(key)}", sorted(reach.get(key, ())), sorted(want.get(key, ())))
    return faults


def bundle(path, app):
    with tempfile.TemporaryDirectory() as folder:
        repo = f"{folder}/repo"
        run("ostree", f"--repo={repo}", "init", "--mode=archive")
        run("flatpak", "build-import-bundle", "--no-update-summary", repo, path)
        return flatpak(repo, app)


def click(path, app):
    """Faults of a click."""
    with tempfile.TemporaryDirectory() as folder:
        tree, control = Path(folder, "tree"), Path(folder, "control")
        run("dpkg-deb", "-x", path, str(tree))
        run("dpkg-deb", "-e", path, str(control))
        manifest = read_json(control / "manifest")
        faults = programs(tree, app, app.click)
        faults += differ("the click is", manifest.get("name"), app.click)
        faults += differ("its name", manifest.get("title"), app.name)
        # The hooks say what is started and under which profile, so nothing may be added to them.
        template = (ROOT / "packaging/click/manifest.json.in").read_text().replace("@KY_EXECUTABLE@", app.program)
        faults += differ("its hooks", manifest.get("hooks"), json.loads(template)["hooks"])
        for name in ("kyauth.apparmor", "push-helper.apparmor"):
            found, want = read_json(tree / name), read_json(ROOT / "packaging/click" / name)
            found["policy_version"] = want["policy_version"] = ""  # the build fills it in
            faults += differ(f"{name} allows", found, want)
        desktop = entry(tree / "kyauth.desktop").get("Desktop Entry", {})
        faults += differ("it starts", (desktop.get("Exec"), desktop.get("Name")), (app.program, app.label))
        faults += differ("its launcher says", says(desktop, "Icon", "Comment"), {"Icon": "kyauth.png", "Comment": app.comment})
        icon = tree / "kyauth.png"
        if not icon.is_file() or icon.read_bytes() != (app.art / "click.png").read_bytes():
            faults.append(f"its icon is not {(app.art / 'click.png').relative_to(ROOT)}")
        faults += differ("its push helper", read_json(tree / "push-helper.json"), {"exec": "push-helper", "app_id": f"{app.click}_{app.program}"})
        return faults


def unreadable(path, error):
    """One line on why nothing can be said about a file."""
    said = getattr(error, "stderr", None) or str(error) or type(error).__name__
    print(f"{path}: could not be checked: {said.strip().splitlines()[-1]}", file=sys.stderr)
    sys.exit(2)


def main(brand, files):
    app = App(brand)
    if brand == "krotri":  # delete this once docs/DISTRIBUTION.md's list is done
        sys.exit(f"Krotri Auth ({app.id}) cannot be published yet: it has no address and no signing key of its own. "
                 "See docs/DISTRIBUTION.md.")
    if not files:
        sys.exit("No files to check.")
    for path in files:
        check = click if path.endswith(".click") else bundle if path.endswith(".flatpak") else flatpak
        try:
            Path(path).stat()
            faults = check(path, app)
        except Twice as e:
            faults = [f"it says something twice: {e}"]
        except Exception as e:  # noqa: BLE001 - whatever stopped the check, the file has not passed
            unreadable(path, e)
        if faults:
            sys.exit("\n".join(f"{path}: {f}" for f in faults))
        print(f"{path}: {app.name}, {app.id}, its program and its permissions")


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in PROGRAMS:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2:])
