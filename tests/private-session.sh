#!/bin/sh
# private-session.sh <dbus-run-session> <test>: a session bus and a runtime folder of the test's own, so that
# nothing it starts can reach or replace a part of the person's session.
set -eu
here=$(dirname "$0")
bus=$1
shift
XDG_RUNTIME_DIR=$(mktemp -d) # mode 0700
trap 'rm -rf "$XDG_RUNTIME_DIR"' EXIT
export XDG_RUNTIME_DIR KYAUTH_TEST_PRIVATE_BUS=1
"$bus" "--config-file=$here/dbus-session.conf" -- "$@"
