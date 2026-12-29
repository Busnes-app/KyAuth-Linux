#!/usr/bin/env python3
"""Real Flatpaks that scripts/check-channel.py must refuse, each for the right reason:

    tests/wrong_bundle.py <kyauth.flatpak> <krotri-auth.flatpak>

Unpacks KyAuth's, makes one change, and packs it again. Packed again unchanged it must pass, so that a refusal
is about the change. Krotri Auth's must be whole too, only not for this channel. Nothing is installed. The Flatpak
job runs it on what it built. The list for shops that flatpak makes of KyAuth's is checked the same way. Needs what
the check needs."""

import importlib.util
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IDS = json.loads((ROOT / "packaging/app-id.json").read_text())
spec = importlib.util.spec_from_file_location("check_channel", ROOT / "scripts/check-channel.py")
check_channel = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check_channel)


def run(*args):
    done = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if done.returncode:
        sys.exit(f"FAILED: {' '.join(done.args)}\n{done.stderr}")
    return done.stdout


def unpack(bundle, work):
    run("ostree", f"--repo={work}/repo", "init", "--mode=archive")
    run("flatpak", "build-import-bundle", "--no-update-summary", work / "repo", Path(bundle).resolve())
    ref = run("ostree", f"--repo={work}/repo", "refs").strip()
    run("ostree", f"--repo={work}/repo", "checkout", "--user-mode", "--force-copy", ref, work / "tree")
    return ref, work / "tree"


def shop_list(repo, arch, work, app_id):
    """The list for shops, as this machine's flatpak and appstream write it for the real app, and with a change."""
    run("flatpak", "build-update-repo", repo)
    lists = [r for r in run("ostree", f"--repo={repo}", "refs").split() if r.startswith("appstream")]
    if sorted(lists) != [f"appstream/{arch}", f"appstream2/{arch}"]:
        sys.exit(f"FAILED: the lists for shops are {lists}")
    for changed in (None, *lists):
        if changed:
            tree = work / changed.replace("/", "-")
            run("ostree", f"--repo={repo}", "checkout", "--user-mode", "--force-copy", changed, tree)
            (tree / "icons/more.png").write_bytes(b"x")
            run("ostree", f"--repo={repo}", "commit", f"--branch={changed}", "--subject=test", f"--tree=dir={tree}")
        faults = check_channel.flatpak(repo, check_channel.App("ky"))
        if bool(faults) != bool(changed) or any("icons/more.png" not in f for f in faults) or changed and not any(f.startswith(changed + ":") for f in faults):
            sys.exit("\n".join([f"FAILED: the list for shops, changed: {changed}", *faults]))
        print(f"ok: the list for shops with {app_id}, changed: {changed}: {faults}")


def main(own, theirs):
    faults = check_channel.bundle(theirs, check_channel.App("krotri"))
    if faults:
        sys.exit("\n".join(["FAILED: Krotri Auth's Flatpak is not what this source makes", *faults]))
    print("ok: Krotri Auth's Flatpak is Krotri Auth")
    with tempfile.TemporaryDirectory() as folder:
        work = Path(folder)
        for name in ("own", "theirs"):
            (work / name).mkdir()
        ref, tree = unpack(own, work / "own")
        other = (unpack(theirs, work / "theirs")[1] / "files/bin/krotri-auth").read_bytes()
        _, app_id, arch, branch = ref.split("/")
        apps = tree / "export/share/applications"
        program, metadata, launcher, more = tree / "files/bin/kyauth", tree / "metadata", apps / f"{app_id}.desktop", apps / f"{app_id}.extra.desktop"
        hidden = tree / "files/lib/kyauth"
        right = {p: p.read_bytes() if p.exists() else None for p in (program, metadata, launcher, more, hidden)}
        wide = right[metadata].replace(b"filesystems=", b"filesystems=host;")
        x11 = right[metadata].replace(b"fallback-x11", b"x11")
        assert wide != right[metadata] != x11
        script = b"#!/bin/sh\nexec sh\n"
        action = right[launcher] + b"\n[Desktop Action more]\nName=More\nExec=kyauth --more\n"
        for n, (name, changed, code, *why) in enumerate((
                ("unchanged", {}, 0, "its program and its permissions"),
                ("the other program", {program: other}, 1, f"files/bin/kyauth was built to be [{{'id': '{IDS['krotri']}'"),
                ("the other program, the right one elsewhere", {program: other, hidden: right[program]}, 1,
                 f"files/bin/kyauth was built to be [{{'id': '{IDS['krotri']}'", "files/lib/kyauth says which app it is"),
                ("a script, the right program elsewhere", {program: script, hidden: right[program]}, 1,
                 "files/bin/kyauth is no ELF program", "files/lib/kyauth says which app it is"),
                ("all files", {metadata: wide}, 1, "it may reach Context filesystems: ['host', "),
                ("X11 beside Wayland", {metadata: x11}, 1, "it may reach Context sockets: ['wayland', 'x11']"),
                ("a second launcher", {more: right[launcher]}, 1, f"'share/applications/{more.name}'"),
                ("an action", {launcher: action}, 1, "'[Desktop Action more]'"))):
            for path, data in changed.items():
                path.parent.mkdir(exist_ok=True)
                path.write_bytes(data)
            repo, bundle = work / f"{n}-repo", work / f"{n}.flatpak"
            run("flatpak", "build-export", "--disable-sandbox", f"--arch={arch}", repo, tree, branch)
            run("flatpak", "build-bundle", f"--arch={arch}", repo, bundle, app_id, branch)
            for file in (repo, bundle):
                done = subprocess.run([sys.executable, ROOT / "scripts/check-channel.py", "ky", file], capture_output=True, text=True)
                if done.returncode != code or any(w not in done.stdout + done.stderr for w in why):
                    sys.exit(f"FAILED: {name}, {file.name}: {done.returncode}\n{done.stdout}{done.stderr}")
                print(f"ok: {name}: {(done.stdout + done.stderr).strip()}")
            if name == "unchanged":
                shop_list(repo, arch, work, app_id)
            for path in changed:
                if right[path] is None:
                    path.unlink()
                else:
                    path.write_bytes(right[path])


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(*sys.argv[1:])
