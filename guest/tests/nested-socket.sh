#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The nested KWin's socket under a fixed name: kwin_wayland_wrapper's helper
# links $XDG_RUNTIME_DIR/crosvm-desktop-guest to the socket the real wrapper
# gave kwin_wayland (its --socket), and the session hands that name to the
# proxy's clipboard and to the stats overlay. KWin 6.8 picks wayland-1, where
# the session said wayland-0 up to guest tools 0.1.0-55: the clipboard crossed
# in neither direction. The helper runs as it is in the wrapper, with a
# stand-in pgrep giving a stand-in kwin_wayland started with --socket.
set -u
here=$(dirname "$(readlink -f "$0")")
wrapper=$here/../tools/nested/kwin_wayland_wrapper
session=$here/../tools/nested/session
work=$(mktemp -d)
kwin= sock=
cleanup() {
    [ -z "$kwin" ] || kill "$kwin" 2> /dev/null
    [ -z "$sock" ] || kill "$sock" 2> /dev/null
    rm -rf "$work"
}
trap cleanup EXIT
fail=0
bad() { echo "FAIL: $1"; fail=1; }

# the session: the clipboard (both lines) and the overlay on the link, none on wayland-0
[ "$(grep -c -- '--clipboard-guest-display crosvm-desktop-guest' "$session")" = 2 ] ||
    bad "session: the proxy's clipboard not given crosvm-desktop-guest on both lines"
grep -q 'WAYLAND_DISPLAY=crosvm-desktop-guest QT_QPA_PLATFORM=wayland' "$session" ||
    bad "session: the stats overlay not on crosvm-desktop-guest"
! grep -n 'wayland-0' "$session" | grep -v '^[0-9]*:#' | grep -q . ||
    bad "session: still names wayland-0"

# the wrapper's helper, from its `if [ -n "${XDG_RUNTIME_DIR:-}" ]; then` to its fi
awk '/^    if \[ -n "\$\{XDG_RUNTIME_DIR:-\}" \]; then$/ { on = 1 } on { print } on && /^    fi$/ { exit }' \
    "$wrapper" > "$work/helper"
grep -q 'ln -sfn "$name" "$XDG_RUNTIME_DIR/crosvm-desktop-guest"' "$work/helper" ||
    { echo "FAIL: no link helper found in kwin_wayland_wrapper"; exit 1; }

mkdir -p "$work/run" "$work/bin"
# kwin_wayland as the real wrapper starts it: --socket NAME on its command line
python3 -I -c 'import time; time.sleep(60)' --socket wayland-1 &
kwin=$!
# the socket appears a little after KWin starts
python3 -I -c 'import socket, sys, time
time.sleep(0.3); s = socket.socket(socket.AF_UNIX); s.bind(sys.argv[1]); time.sleep(60)' "$work/run/wayland-1" &
sock=$!
printf '#!/bin/sh\n[ "$1 $3 $4" = "-P -x kwin_wayland" ] && echo %s\n' "$kwin" > "$work/bin/pgrep"
chmod +x "$work/bin/pgrep"
# a link of an earlier session to another socket is replaced
ln -s wayland-0 "$work/run/crosvm-desktop-guest"
XDG_RUNTIME_DIR=$work/run PATH=$work/bin:$PATH sh "$work/helper"
for _ in $(seq 50); do
    [ "$(readlink "$work/run/crosvm-desktop-guest")" = wayland-1 ] && break
    sleep 0.1
done
[ "$(readlink "$work/run/crosvm-desktop-guest")" = wayland-1 ] ||
    bad "the link is $(readlink "$work/run/crosvm-desktop-guest"), not wayland-1"
[ -S "$work/run/crosvm-desktop-guest" ] || bad "the link does not reach the socket"

[ "$fail" = 0 ] && echo "nested socket: OK"
exit $fail
