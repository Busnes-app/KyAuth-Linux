#!/bin/bash
# After the tests: fails if one skipped, did not report, is not in tests/must-run.txt, or is there and did not run.
# A test that is gone protects nobody.
#
#     tests/no-skips.sh <ky|krotri|flatpak> <build folder>    after ctest
#     tests/no-skips.sh channel <log>                         after python3 -m unittest -v tests/test_channel.py
#
# Two may skip. One needs root to make another user's file, so it runs here again as root. The other needs the
# released KyAuth programs, and Krotri Auth has none to run beside. A Flatpak's build has neither, so both skip
# there, and the ordinary CI jobs run them.
#
# The list is per test function. A row that goes missing from a test's table is not noticed.
set -euo pipefail
mode=$1 build=$2
list=$(dirname "$0")/must-run.txt
fail() { echo "$*" >&2; exit 1; }
compare() { # what ran, with the lines of the list that grep finds
    local out
    if ! out=$(diff <(grep "$@" "$list" | sed 's/ # Qt 6$//' | LC_ALL=C sort) <(LC_ALL=C sort -u)); then
        grep '^[<>]' <<<"$out" | sed 's/^</Did not run:/; s/^>/Not in must-run.txt:/' >&2
        exit 1
    fi
}

if [ "$mode" = channel ]; then
    grep -qx 'OK' "$build" || fail "The channel tests did not pass whole" # "OK (skipped=1)" is not whole
    sed -nE 's/^(test_[a-z0-9_]+) \(.*/channel \1/p' "$build" | compare '^channel '
    echo "$(grep -c '^channel ' "$list") channel tests, nothing left out"
    exit 0
fi

log=$build/Testing/Temporary/LastTest.log
theirs="TestDisk::anotherUsersFilesStay()"
allowed=(-e "$theirs")
[ "$mode" = ky ] || allowed+=(-e "TestTwoApps::besideAReleasedCopy(")

want=$(find "$build" -maxdepth 1 -type f -executable -name 'test_*' | wc -l)
ran=$(grep -c '^Totals: ' "$log" || true)
if [ "$want" = 0 ] || [ "$ran" != "$want" ]; then
    fail "$ran of $want test programs reported a result"
fi
others='^(#|channel |$)'
! grep -qF 'Using QtTest library 5.' "$log" || others+='| # Qt 6$'
awk '/^[0-9]+\/[0-9]+ Testing: / { test = $3; print test }
     match($0, /^(PASS  |FAIL! |XFAIL |XPASS |SKIP  ) : [A-Za-z0-9_]+::[A-Za-z0-9_]+/) { split(substr($0, 10), name, "("); if (name[1] !~ /TestCase$/) print test, name[1] }' "$log" |
    compare -vE "$others"
if grep '^SKIP' "$log" | grep -vF "${allowed[@]}" >&2; then
    fail "These tests did not run"
fi
if [ "$mode" != flatpak ]; then
    root=(sudo)
    [ "$(id -u)" != 0 ] || root=()
    out=$("${root[@]}" "$build/test_disk" anotherUsersFilesStay) || fail "$out"
    grep -qF "PASS   : $theirs" <<<"$out" || fail "$theirs did not run as root"
fi
echo "$ran test programs, nothing left out"
