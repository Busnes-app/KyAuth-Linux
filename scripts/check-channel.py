#!/usr/bin/env python3
"""Fails unless every file holds the app that belongs in a channel, and nothing but that app.

    check-channel.py ky repo-x86_64 kyauth-x86_64.flatpak kyauth.busnes_0.6.1_arm64.click

Takes OSTree repositories from flatpak-builder, Flatpak bundles and clicks. An update replaces the app a
person already has, so KyAuth's channel may hold nothing but KyAuth. Everything is read out of the finished
file: the IDs and names, what the program inside was built to be, and every permission. The IDs are in
packaging/app-id.json, the permissions in packaging/flatpak and packaging/click.
Krotri Auth has no channel yet, so nothing may be published as krotri.
Needs ostree for a repository, flatpak too for a bundle, and dpkg-deb for a click."""

import configparser
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PROGRAMS = {"ky": "kyauth", "krotri": "krotri-auth"}
# What org.kde.Platform gives every app that runs on it.
RUNTIME = {
    "Context": {"filesystems": {"xdg-config/kdeglobals:ro"}},
    "Session Bus Policy": {"com.canonical.AppMenu.Registrar": {"talk"}, "org.kde.kconfig.notify": {"talk"},
                           "org.kde.KGlobalSettings": {"talk"}},
}
KEYS = {"socket": "sockets", "share": "shared", "device": "devices", "filesystem": "filesystems"}


class App:
    """What a brand's app is, on both platforms."""

    def __init__(self, brand):
        ids = json.loads((ROOT / "packaging/app-id.json").read_text())
        native = json.loads((ROOT / f"packaging/brand/{brand}/brand-build.json").read_text())["products"]["kyauth"]["native"]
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
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True).stdout


def programs(tree, app, folder):
    """Faults of the programs in an unpacked package: one was built to be this app, none to be another."""
    built, faults = [], []
    for path in sorted(p for p in tree.rglob("*") if p.is_file() and not p.is_symlink()):
        data = path.read_bytes()
        # Debug information repeats it, so the same one twice is one.
        built += [(path.name, json.loads(m)) for m in sorted(set(re.findall(rb"KY-APP-IDENTITY(\{[^{}]*\})", data)))]
        if data.startswith(b"\x7fELF"):
            faults += [f"{path.relative_to(tree)} names {other}" for other in app.others
                       if any(other.encode(code) in data for code in ("utf-8", "utf-16-le"))]
    if built != [(app.program, app.identity(folder))]:
        faults.append(f"the program in it was built to be {built or 'nothing this check knows'}, "
                      f"not {app.identity(folder)}")
    return faults


def entry(path):
    ini = configparser.RawConfigParser(strict=False)
    ini.optionxform = str
    ini.read_string(path.read_text())
    return {s: dict(ini[s]) for s in ini.sections()}


def differ(what, found, want):
    return [] if found == want else [f"{what}: {found}, not {want}"]


def allowed():
    """What finish-args in the manifest and the runtime allow, as flatpak writes it into the package."""
    text = next((ROOT / "packaging/flatpak").glob("*.yaml")).read_text()
    want = {section: {k: set(v) for k, v in keys.items()} for section, keys in RUNTIME.items()}
    block = re.search(r"^finish-args:\n((?:[ \t].*\n|\n)+)", text, re.M).group(1)
    for option, value in re.findall(r"^ *- --([a-z-]+)=(\S+)$", block, re.M):
        if option == "talk-name":
            want["Session Bus Policy"][value] = {"talk"}
        else:
            want["Context"].setdefault(KEYS[option], set()).add(value)
    return want, re.search(r'^runtime-version: "(.+)"$', text, re.M).group(1)


def flatpak(repo, app):
    """Faults of the apps in an OSTree repository."""
    faults, found = [], 0
    for ref in run("ostree", f"--repo={repo}", "refs").split():
        kind, _, rest = ref.partition("/")
        owner = rest.split("/")[0]
        if kind in ("appstream", "appstream2") or kind == "runtime" and owner in (f"{app.id}.Debug", f"{app.id}.Locale"):
            continue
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
    desktop = tree / f"export/share/applications/{app.id}.desktop"
    faults = programs(tree, app, app.folder)
    faults += differ("its programs", sorted(p.name for p in tree.glob("files/bin/*")), [app.program])
    faults += differ("files of another app", [p.name for p in tree.glob("export/**/*") if p.is_file()
                                              and not p.name.startswith(app.id + ".")], [])
    faults += differ("its name", entry(desktop)["Desktop Entry"].get("Name") if desktop.is_file() else None, app.name)
    metadata = entry(tree / "metadata")
    want, version = allowed()
    application = {k: "/".join(v.split("/")[::2]) if k in ("runtime", "sdk") else v
                   for k, v in metadata.pop("Application", {}).items()}
    faults += differ("the package is for", application, {
        "name": app.id, "command": app.program,
        "runtime": f"org.kde.Platform/{version}", "sdk": f"org.kde.Sdk/{version}"})
    for plain in ("Build", f"Extension {app.id}.Debug", f"Extension {app.id}.Locale"):
        metadata.pop(plain, None)
    reach = {s: {k: set(filter(None, v.split(";"))) for k, v in keys.items()} for s, keys in metadata.items()}
    return faults + differ("it may reach", reach, want)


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
        manifest = json.loads((control / "manifest").read_text())
        faults = programs(tree, app, app.click)
        faults += differ("the click is", manifest["name"], app.click)
        faults += differ("its name", manifest["title"], app.name)
        # The hooks say what is started and under which profile, so nothing may be added to them.
        template = (ROOT / "packaging/click/manifest.json.in").read_text().replace("@KY_EXECUTABLE@", app.program)
        faults += differ("its hooks", manifest["hooks"], json.loads(template)["hooks"])
        for name in ("kyauth.apparmor", "push-helper.apparmor"):
            found, want = (json.loads(p.read_text()) if p.is_file() else {}
                           for p in (tree / name, ROOT / "packaging/click" / name))
            found["policy_version"] = want["policy_version"] = "" # the build fills it in
            faults += differ(f"{name} allows", found, want)
        desktop = entry(tree / "kyauth.desktop")["Desktop Entry"] if (tree / "kyauth.desktop").is_file() else {}
        faults += differ("it starts", (desktop.get("Exec"), desktop.get("Name")), (app.program, app.label))
        helper = json.loads((tree / "push-helper.json").read_text()) if (tree / "push-helper.json").is_file() else {}
        faults += differ("its push helper", helper, {"exec": "push-helper", "app_id": f"{app.click}_{app.program}"})
        return faults


def main(brand, files):
    app = App(brand)
    if brand == "krotri":  # delete this once docs/DISTRIBUTION.md's list is done
        sys.exit(f"Krotri Auth ({app.id}) cannot be published yet: it has no address and no signing key of its own. "
                 "See docs/DISTRIBUTION.md.")
    if not files:
        sys.exit("No files to check.")
    for path in files:
        check = click if path.endswith(".click") else bundle if path.endswith(".flatpak") else flatpak
        faults = check(path, app)
        if faults:
            sys.exit("\n".join(f"{path}: {f}" for f in faults))
        print(f"{path}: {app.name}, {app.id}, its program and its permissions")


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in PROGRAMS:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2:])
