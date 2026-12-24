#!/bin/bash
# After ctest: fails if a test skipped or did not report. A skipped test protects nobody.
#
#     tests/no-skips.sh <build folder> <ky|krotri>
#
# Two may skip. One needs root to make another user's file, so it runs here again as root. The other needs a
# released KyAuth, and Krotri Auth has none to run beside.
set -euo pipefail
build=$1 brand=$2
log=$build/Testing/Temporary/LastTest.log
theirs="TestDisk::erasingALink(another user's vault)"
allowed=(-e "$theirs")
[ "$brand" = ky ] || allowed+=(-e "TestTwoApps::besideAReleasedCopy()")

want=$(find "$build" -maxdepth 1 -type f -executable -name 'test_*' | wc -l)
ran=$(grep -c '^Totals: ' "$log" || true)
if [ "$want" = 0 ] || [ "$ran" != "$want" ]; then
    echo "$ran of $want test programs reported a result" >&2
    exit 1
fi
if grep '^SKIP' "$log" | grep -vF "${allowed[@]}" >&2; then
    echo "These tests did not run" >&2
    exit 1
fi
root=(sudo)
[ "$(id -u)" != 0 ] || root=()
out=$("${root[@]}" "$build/test_disk" erasingALink) || { echo "$out" >&2; exit 1; }
if ! grep -F "PASS   : $theirs" <<<"$out"; then
    echo "$theirs did not run as root" >&2
    exit 1
fi
echo "$ran test programs, nothing left out"
