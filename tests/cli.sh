#!/bin/sh
# SPDX-License-Identifier: EUPL-1.2
#
# Command line smoke test: option parsing, exit codes, and the paths that
# must fail cleanly when no bridge, compositor or X server is around.

set -u

bin=${1:?usage: cli.sh /path/to/wayland-share-bridge}
failures=0
export LC_ALL=C

fail() {
	echo "FAIL: $*" >&2
	failures=$((failures + 1))
}

expect_status() {
	want=$1
	desc=$2
	shift 2
	"$@" >/dev/null 2>&1
	got=$?
	[ "$got" -eq "$want" ] || fail "$desc: exit $got, expected $want"
}

out=$("$bin" --version 2>&1) || fail "--version failed"
case $out in
	*wayland-share-bridge*) ;;
	*) fail "--version output: $out" ;;
esac

out=$("$bin" --help 2>&1) || fail "--help failed"
case $out in
	*--fps*) ;;
	*) fail "--help does not mention --fps" ;;
esac
case $out in
	*--quality*) ;;
	*) fail "--help does not mention --quality" ;;
esac

expect_status 1 "invalid --fps" "$bin" --fps=4
expect_status 1 "invalid --quality" "$bin" --quality=nope
expect_status 1 "invalid --source" "$bin" --source=bogus

# A private bus makes sure this cannot reach a real running instance.
if command -v dbus-run-session >/dev/null 2>&1; then
	dbus-run-session -- "$bin" --status >/dev/null 2>&1
	[ $? -ne 0 ] || fail "--status without a running instance succeeded"
else
	echo "dbus-run-session not found; skipping --status" >&2
fi

# No compositor: listing sources must fail instead of hanging.
WAYLAND_DISPLAY=wayland-does-not-exist "$bin" --list-sources >/dev/null 2>&1
[ $? -eq 1 ] || fail "--list-sources without a compositor did not exit 1"

if [ "$failures" -ne 0 ]; then
	echo "$failures CLI check(s) failed" >&2
	exit 1
fi
echo "all CLI tests passed"
