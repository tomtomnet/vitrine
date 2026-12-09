#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The installer's version locks (guest/tools/install: lock_installed and
# versionlock, taken out of it as they are, with a stand-in for rpm: an
# installed set in a file): the tools themselves are locked with vitrine's
# builds, so that a dnf upgrade with vitrine's package repository added does
# not put its build of them (a release with .vpN) in the medium's place;
# Fedora's Plasma at KWin's version is held with vitrine's KWin; the user's
# own locks stay, and the tools' earlier ones go.
set -u
here=$(dirname "$(readlink -f "$0")")
install=$here/../tools/install
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=0
bad() { echo "FAIL: $*"; fail=1; }
python3 -c 'import tomllib' 2> /dev/null || { echo "no python3 with tomllib here: skipped"; exit 0; }

mkdir -p "$work/bin"
# rpm -q --qf FORMAT NAME... and rpm -qa --qf FORMAT, from NAME|EPOCH|VERSION|RELEASE lines in $FAKE/db
cat > "$work/bin/rpm" <<'EOF'
#!/bin/bash
python3 -I - "$@" <<'PY'
import os, sys
db = [l.rstrip("\n").split("|") for l in open(os.path.join(os.environ["FAKE"], "db")) if l.strip()]
args = sys.argv[1:]
fmt = args[args.index("--qf") + 1]
names = [a for a in args if not a.startswith("-") and a != fmt]
def show(n, e, v, r):
    return (fmt.replace("%{NAME}", n).replace("%{EPOCHNUM}", e).replace("%{VERSION}", v)
               .replace("%{RELEASE}", r).replace("\\n", "\n"))
rc = 0
if "-qa" in args:
    sys.stdout.write("".join(show(*p) for p in db))
else:
    for n in names:
        hit = [p for p in db if p[0] == n]
        if hit:
            sys.stdout.write(show(*hit[0]))
        else:
            print(f"package {n} is not installed"); rc = 1
sys.exit(rc)
PY
EOF
chmod +x "$work/bin/rpm"
export PATH=$work/bin:$PATH FAKE=$work

# the installer's functions, as they are
for f in versionlock lock_installed tools_locks; do
	body=$(awk -v f="$f" '!on && index($0, f "() {") == 1 { on = 1; print; next }
		on { print; if ($0 ~ /^}/) exit }' "$install")
	[ -n "$body" ] || { echo "FAIL: no $f in the installer"; exit 1; }
	eval "$body"
done
lockfile=$work/versionlock.toml
packages_txt=$work/packages.txt

# a KDE guest with this medium's builds, the tools from vitrine's package
# repository; Fedora's Plasma 6.8.4 around vitrine's KWin
cat > "$work/db" <<'EOF'
vitrine-guest-tools|0|0.1.0|55.fc45.vp3
mesa-dri-drivers|0|26.2.8|1.xe.fc45.vp2
kwin|0|6.8.4|1.1.g28v4m.fc45
plasma-workspace|0|6.8.4|1.fc45
kf6-kcoreaddons|0|6.32.0|1.fc45
EOF
cat > "$packages_txt" <<'EOF'
vitrine-guest-tools 0.1.0-55.fc45.vp3 noarch vitrine-guest-tools-0.1.0-55.fc45.vp3.noarch.rpm
mesa-dri-drivers 26.2.8-1.xe.fc45.vp2 x86_64 mesa-dri-drivers-26.2.8-1.xe.fc45.vp2.x86_64.rpm
kwin 6.8.4-1.1.g28v4m.fc45 x86_64 kwin-6.8.4-1.1.g28v4m.fc45.x86_64.rpm
EOF
# the user's own lock, and one the tools made before
cat > "$lockfile" <<'EOF'
version = "1.0"

[[packages]]
name = "htop"
comment = "mine"
[[packages.conditions]]
key = "evr"
comparator = "="
value = "0:3.4.1-1.fc45"

[[packages]]
name = "mesa-libgbm"
comment = "vitrine-guest-tools: vitrine's build"
[[packages.conditions]]
key = "evr"
comparator = "="
value = "0:26.2.6-2.xe.fc45"
EOF
mesa=(mesa-dri-drivers) media_driver=() kwin_pkgs=(kwin) kwayland_pkgs=() kpipewire_pkgs=() proxy_pkgs=()
qt_locked=() kf_locked=() use_kwin=1 KWIN_VERSION=6.8.4 kf_version=
lock_installed || bad "lock_installed failed"
got=$(tools_locks | LC_ALL=C sort)
want=$(printf '%s\n' kwin=0:6.8.4-1.1.g28v4m.fc45 mesa-dri-drivers=0:26.2.8-1.xe.fc45.vp2 \
	plasma-workspace=0:6.8.4-1.fc45 vitrine-guest-tools=0:0.1.0-55.fc45.vp3 | LC_ALL=C sort)
[ "$got" = "$want" ] || bad "the tools' locks: $(echo $got), not $(echo $want)"
grep -q '^name = "htop"$' "$lockfile" || bad "the user's own lock went"
grep -A1 '^name = "vitrine-guest-tools"$' "$lockfile" | grep -q "vitrine's build" ||
	bad "the tools are not locked as vitrine's build"
python3 -I -c 'import sys, tomllib; tomllib.load(open(sys.argv[1], "rb"))' "$lockfile" || bad "not TOML"

# a GNOME guest (no vitrine's KWin): the tools and Mesa still locked, no Plasma held
kwin_pkgs=() use_kwin=0
lock_installed || bad "lock_installed failed (GNOME)"
got=$(tools_locks | LC_ALL=C sort)
want=$(printf '%s\n' mesa-dri-drivers=0:26.2.8-1.xe.fc45.vp2 vitrine-guest-tools=0:0.1.0-55.fc45.vp3 | LC_ALL=C sort)
[ "$got" = "$want" ] || bad "GNOME guest: $(echo $got), not $(echo $want)"

[ $fail = 0 ] && echo "locks: ok"
exit $fail
