#!/usr/bin/env python3
"""Writes Krotri Auth's names into the release workflow and the Flatpak repository's page.

Only Krotri Auth is published. Everything a build carries is filled by cmake/brand.cmake instead,
for either brand. The names come from packaging/brand/krotri/brand-build.json, ky-ui's generated
build input. Run this from anywhere and commit what it writes; `--check` fails if anything is stale."""

import json
import re
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]
products = json.loads((root / "packaging/brand/krotri/brand-build.json").read_text())["products"]
name = products["kyauth"]["native"]["name"]
identity = products["kyidentity"]["native"]["name"]
for value in (name, identity):
    # Safe as-is in shell, YAML and HTML.
    if not re.fullmatch(r"[\w .-]+", value):
        sys.exit(f"brand name {value!r} needs escaping this script does not do")

approvals = f"Authenticator codes and {identity} sign-in approvals"
site = f"""<h1>{name} for Nura and Linux desktops</h1>
<p>Authenticator codes and {identity} push sign-in approvals. This is {name}'s signed Flatpak
repository: install from it once and <code>flatpak update</code> keeps {name} current.</p>"""
# Packaging fields: (file, pattern, replacement), each pattern matching exactly once.
files = {}
fields = [
    ("packaging/flatpak/site/index.html.in", r"<title>.*</title>", f"<title>{name} Flatpak repository</title>"),
    ("packaging/flatpak/site/index.html.in", r"(?s)<h1>.*?</h1>\n<p>.*?</p>", site),
    # The Flatpak remote's title and comment, shown by software centres.
    (".github/workflows/release.yml", r'build-update-repo --title=(?:"[^"]*"|\S+)', f'build-update-repo --title="{name}"'),
    (".github/workflows/release.yml", r'echo "Title=.*"', f'echo "Title={name}"'),
    (".github/workflows/release.yml", r'echo "Comment=.*"', f'echo "Comment={approvals}"'),
]
for path, pattern, repl in fields:
    text = files.get(path) or (root / path).read_text()
    new, n = re.subn(pattern, lambda _: repl, text)
    if n != 1:
        sys.exit(f"{path}: {pattern!r} matched {n} times, not once")
    files[path] = new

stale = [p for p, text in files.items() if not (root / p).exists() or (root / p).read_text() != text]
if "--check" in sys.argv[1:]:
    if stale:
        sys.exit("Stale brand output; run scripts/brand.py and commit:\n" + "\n".join(stale))
else:
    for p in stale:
        (root / p).write_text(files[p])
print(f"brand: {name}, {len(stale)} file(s) {'stale' if '--check' in sys.argv else 'written'}")
