#!/usr/bin/env python3
"""Real Flatpaks that scripts/check-channel.py must refuse, each for the right reason:

    tests/wrong_bundle.py <kyauth.flatpak> <krotri-auth.flatpak>

Unpacks KyAuth's, changes one thing, and packs it again. Packed again unchanged it must pass, so that a refusal
is about the change. Krotri Auth's must be whole too, only not for this channel. Nothing is installed. The Flatpak
job runs it on what it built. Needs what the check needs."""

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
        right = {p: p.read_bytes() if p.exists() else None for p in (program, metadata, launcher, more)}
        wide = right[metadata].replace(b"filesystems=", b"filesystems=host;")
        x11 = right[metadata].replace(b"fallback-x11", b"x11")
        assert wide != right[metadata] != x11
        for n, (name, path, data, code, why) in enumerate((
                ("unchanged", program, right[program], 0, "its program and its permissions"),
                ("the other program", program, other, 1, f"was built to be [('kyauth', {{'id': '{IDS['krotri']}'"),
                ("all files", metadata, wide, 1, "it may reach Context filesystems: ['host', "),
                ("X11 beside Wayland", metadata, x11, 1, "it may reach Context sockets: ['wayland', 'x11']"),
                ("a second launcher", more, right[launcher], 1, f"'share/applications/{more.name}'"),
                ("an action", launcher, right[launcher] + b"\n[Desktop Action more]\nName=More\nExec=kyauth --more\n", 1, "'[Desktop Action more]'"))):
            path.write_bytes(data)
            repo, bundle = work / f"{n}-repo", work / f"{n}.flatpak"
            run("flatpak", "build-export", "--disable-sandbox", f"--arch={arch}", repo, tree, branch)
            run("flatpak", "build-bundle", f"--arch={arch}", repo, bundle, app_id, branch)
            for file in (repo, bundle):
                done = subprocess.run([sys.executable, ROOT / "scripts/check-channel.py", "ky", file], capture_output=True, text=True)
                if done.returncode != code or why not in done.stdout + done.stderr:
                    sys.exit(f"FAILED: {name}, {file.name}: {done.returncode}\n{done.stdout}{done.stderr}")
                print(f"ok: {name}: {(done.stdout + done.stderr).strip()}")
            if right[path] is None:
                path.unlink()
            else:
                path.write_bytes(right[path])


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(*sys.argv[1:])
