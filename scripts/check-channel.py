#!/usr/bin/env python3
"""Fails unless every file holds the app that belongs in a channel, and nothing but that app.

    check-channel.py ky repo-x86_64 kyauth-x86_64.flatpak kyauth.busnes_0.6.1_arm64.click

Takes OSTree repositories from flatpak-builder, Flatpak bundles and clicks. An update replaces the app a
person already has, so KyAuth's channel may hold nothing but KyAuth. Everything is read out of the finished
file: every file the system gets to see (launcher, bus service, shop entry, icons) must be the one this source makes
and there may be no other, what the one program they start says it was built to be, and every permission. The IDs are
in packaging/app-id.json, names and icons in packaging/brand, the permissions in packaging/flatpak and packaging/click.

It finds a mix-up of our own builds. It does not prove what the program does, or that this source made it: whoever
builds a program can write any identity into it. Other files, such as libraries, are only searched for the names of
other apps and for a second identity.
Krotri Auth has no channel yet, so nothing may be published as krotri.
Ends with 1 when a file is refused and 2 when one cannot be read. Nothing may be published after either.
Needs cmake, ostree for a repository, flatpak too for a bundle, and dpkg-deb for a click."""

import configparser
import gzip
import json
import os
import re
import struct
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
        self.id, self.click, self.program = ids[brand], click_name(ids[brand]), PROGRAMS[brand]
        self.name = json.loads((self.art / "brand-build.json").read_text())["products"]["kyauth"]["native"]["name"]
        self.folder = "kyauth" if brand == "ky" else self.id
        self.others = [n for b, i in ids.items() if b != brand for n in (i, click_name(i))]

        with tempfile.TemporaryDirectory() as out:  # filled in as every build does it
            run("cmake", f"-DKY_BRAND={brand}", f"-DKYAUTH_BRAND_OUT={out}", "-P", str(ROOT / "cmake/brand.cmake"))
            made = {p.name: p.read_bytes() for p in Path(out).iterdir()}
        service = (ROOT / "packaging/nura/app.service.in").read_text().replace("@KY_APP_ID@", self.id)
        service = service.replace("@CMAKE_INSTALL_FULL_BINDIR@", "/app/bin").replace("@KY_EXECUTABLE@", self.program)
        self.exports = {
            f"share/applications/{self.id}.desktop": made[f"{self.id}.desktop"],
            f"share/dbus-1/services/{self.id}.service": service.encode(),
            f"share/metainfo/{self.id}.metainfo.xml": made[f"{self.id}.metainfo.xml"],
            **{f"share/icons/hicolor/{n}x{n}/apps/{self.id}.png": p.read_bytes()
               for p in self.art.glob("icon-*.png") for n in [p.stem[5:]]}}
        self.launcher = made["kyauth.desktop"]  # the click's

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


def is_program(data):
    """An ELF program: 64 bit, little endian, and with the loader it is started by, which a library has no need of."""
    if len(data) < 64 or data[:6] != b"\x7fELF\2\1":
        return False
    kind, first, (size, count) = int.from_bytes(data[16:18], "little"), int.from_bytes(data[32:40], "little"), struct.unpack_from("<HH", data, 54)
    return kind in (2, 3) and size == 56 and any(data[first + size * n:first + size * n + 4] == b"\3\0\0\0" for n in range(min(count, 100)))


def programs(tree, app, started, folder):
    """Faults of the files in an unpacked package. `started` is what the launcher, the bus service and the metadata
    start. Only that file says which app this is, and nothing else may say it: a program that is somewhere else in the
    package is not the one that runs."""
    faults, start = [], tree / started
    for path in sorted(tree.rglob("*")):
        if path.is_symlink():  # where it leads, never what is there
            data = os.fsencode(os.readlink(path))
        elif path.is_file():
            data = path.read_bytes()
            data = gzip.decompress(data) if path.suffix == ".gz" and path != start else data
        else:
            data = b""
        where = str(path.relative_to(tree))
        faults += [f"{where} names {other}" for other in app.others
                   if other in where or any(other.encode(code) in data for code in ("utf-8", "utf-16-le"))]
        if path != start and b"KY-APP-IDENTITY" in data:
            faults.append(f"{where} says which app it is, and only {started} may")
    if any(p.is_symlink() for p in (start, *start.parents) if p != tree and tree in p.parents) or not start.is_file():
        return faults + [f"{started} is no plain file, and it is what gets started"]
    data = start.read_bytes()
    if not is_program(data):
        faults.append(f"{started} is no ELF program, and it is what gets started")
    # Debug information repeats it, so the same one twice is one.
    built = [json.loads(m) for m in sorted(set(re.findall(rb"KY-APP-IDENTITY(\{[^{}]*\})", data)))]
    if built != [app.identity(folder)]:
        faults.append(f"{started} was built to be {built or 'nothing this check knows'}, not {app.identity(folder)}")
    if app.id.encode("utf-16-le") not in data:
        faults.append(f"{started} does not use {app.id}")
    return faults


def entry(path):
    ini = configparser.RawConfigParser(strict=True)
    ini.optionxform = str
    try:
        ini.read_string(path.read_text() if path.is_file() else "")
    except (configparser.DuplicateSectionError, configparser.DuplicateOptionError) as e:
        raise Twice(e.message.splitlines()[0]) from e
    return {s: dict(ini[s]) for s in ini.sections()}


def differ(what, found, want):
    return [] if found == want else [f"{what}: {found}, not {want}"]


def same(name, path, want):
    """Faults of a file that must be this one, byte for byte: another reader could take a changed line another way."""
    found = path.read_bytes() if path.is_file() else b""
    if found == want:
        return []
    if name.endswith(".png"):
        return [f"its {name} is not the one in packaging/brand"]
    more, less = ([line for line in a.decode("utf-8", "replace").splitlines() if line.encode() not in b.splitlines()]
                  for a, b in ((found, want), (want, found)))
    return [f"its {name} says {more}, not {less}" if more or less else f"its {name} has its lines in another order"]


def links(tree, *inside):
    """Links in these places. A check would read what they lead to here, and the phone something else."""
    return [str(p.relative_to(tree)) for p in sorted(tree.rglob("*"))
            if p.is_symlink() and (not inside or p.relative_to(tree).parts[0] in inside)]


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
    led = links(tree, "export", "metadata")
    if led:
        return [f"links where only files belong: {led}"]
    faults = programs(tree, app, f"files/bin/{app.program}", app.folder)
    faults += differ("its programs", sorted(p.name for p in tree.glob("files/bin/*")), [app.program])
    export = tree / "export"
    found = {str(p.relative_to(export)): p for p in export.rglob("*") if not p.is_dir()}
    faults += differ("its exported files", sorted(found), sorted(app.exports))
    for name in sorted(found.keys() & app.exports.keys()):
        faults += same(name.removeprefix("share/"), found[name], app.exports[name])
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
    # flatpak before 1.16 adds x11 to fallback-x11. Every version then opens X11 only where there is no Wayland.
    sockets = reach.get(("Context", "sockets"), set())
    if "fallback-x11" in sockets:
        sockets.discard("x11")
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
        led = links(tree) + links(control)
        if led:
            return [f"links where only files belong: {led}"]
        manifest = read_json(control / "manifest")
        faults = programs(tree, app, app.program, app.click)
        faults += differ("the click is", manifest.get("name"), app.click)
        faults += differ("its name", manifest.get("title"), app.name)
        # The hooks say what is started and under which profile, so nothing may be added to them.
        template = (ROOT / "packaging/click/manifest.json.in").read_text().replace("@KY_EXECUTABLE@", app.program)
        faults += differ("its hooks", manifest.get("hooks"), json.loads(template)["hooks"])
        for name in ("kyauth.apparmor", "push-helper.apparmor"):
            found, want = read_json(tree / name), read_json(ROOT / "packaging/click" / name)
            found["policy_version"] = want["policy_version"] = ""  # the build fills it in
            faults += differ(f"{name} allows", found, want)
        faults += same("kyauth.desktop", tree / "kyauth.desktop", app.launcher)
        faults += same("kyauth.png", tree / "kyauth.png", (app.art / "click.png").read_bytes())
        faults += same("push-helper", tree / "push-helper", (ROOT / "packaging/click/push-helper").read_bytes())
        faults += differ("its push helper", read_json(tree / "push-helper.json"), {"exec": "push-helper", "app_id": f"{app.click}_{app.program}"})
        return faults


def unreadable(path, error):
    """One line on why nothing can be said about a file."""
    said = getattr(error, "stderr", None) or str(error) or type(error).__name__
    print(f"{path}: could not be checked: {said.strip().splitlines()[-1]}", file=sys.stderr)
    sys.exit(2)


def main(brand, files):
    try:
        app = App(brand)
    except Exception as e:  # noqa: BLE001 - without what it should be, no file can pass
        unreadable("cmake/brand.cmake", e)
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
