#!/usr/bin/env python3
"""Fails unless every file is the app that belongs in a channel, by its ID and by its name.

    check-channel.py ky repo-x86_64 repo-aarch64 kyauth.busnes_0.6.1_arm64.click

Takes OSTree repositories from flatpak-builder and clicks. An update replaces the app a person
already has, so KyAuth's channel may hold nothing but KyAuth. The IDs are in packaging/app-id.json.
Krotri Auth has no channel yet, so nothing may be published as krotri.
Needs ostree and dpkg-deb."""

import json
import subprocess
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]


def run(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True).stdout


def flatpak(repo, app_id):
    """The names of the apps in the repository. Refs of any other ID are an error."""
    names = []
    for ref in run("ostree", f"--repo={repo}", "refs").split():
        kind, _, rest = ref.partition("/")
        owner = rest.split("/")[0]
        if kind == "app" and owner == app_id:
            entry = run("ostree", f"--repo={repo}", "cat", ref, f"/export/share/applications/{app_id}.desktop")
            names += [line[5:] for line in entry.splitlines() if line.startswith("Name=")]
        elif not (kind in ("appstream", "appstream2") or kind == "runtime" and owner.startswith(app_id + ".")):
            sys.exit(f"{repo}: {ref} is not {app_id}")
    return names


def click(path, click_name):
    manifest = json.loads(run("dpkg-deb", "-I", path, "manifest"))
    if manifest["name"] != click_name:
        sys.exit(f"{path}: the click is {manifest['name']}, not {click_name}")
    return [manifest["title"]]


def main(app, files):
    app_id = json.loads((root / "packaging/app-id.json").read_text())[app]
    if app == "krotri":  # delete this once docs/DISTRIBUTION.md's list is done
        sys.exit(f"Krotri Auth ({app_id}) cannot be published yet: it has no address and no signing key of its own. "
                 "See docs/DISTRIBUTION.md.")
    brand = json.loads((root / f"packaging/brand/{app}/brand-build.json").read_text())
    want = brand["products"]["kyauth"]["native"]["name"]
    _, vendor, name = app_id.split(".")
    if not files:
        sys.exit("No files to check.")
    for path in files:
        found = click(path, f"{name}.{vendor}") if path.endswith(".click") else flatpak(path, app_id)
        if found != [want]:
            sys.exit(f"{path}: holds {found or 'no app'}, not {want}")
        print(f"{path}: {want}, {app_id}")


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in ("ky", "krotri"):
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2:])
