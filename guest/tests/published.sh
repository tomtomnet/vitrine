#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# guest/published.sh, as it is, with stand-ins for podman (the container's
# download: done, none of these inputs, failed) and for the build scripts
# (their inputs, and a build that says it ran):
#   a download goes into the build's folder with the build's .inputs and
#   .inputs.list, the one it replaces kept as PACKAGE.previous; the build
#   runs instead, and nothing is downloaded, when the package is up to date,
#   when its build before has these inputs, when the repository has no build
#   of them (or the download fails: a warning), with PUBLISHED empty, and
#   when the inputs' lines are not the hash's, and in its place, with
#   --no-build, status 3; the Mesa for Flatpak apps likewise.
set -u
here=$(dirname "$(readlink -f "$0")")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=0
bad() { echo "FAIL: $*"; fail=1; }
command -v flock > /dev/null || { echo "no flock here: skipped"; exit 0; }

g=$work/guest
mkdir -p "$g/flatpak" "$g/mesa" "$work/bin"
cp "$here/../published.sh" "$g/"
echo "a key" > "$g/packages-key.asc"
lines="1111  kwin/kwin.spec
2222  rpm-build-inside.sh"
hash=$(printf '%s\n' "$lines" | sha256sum | cut -d' ' -f1)
# build-rpms.sh: the inputs of any package are $lines (FAKE_LINES: others)
cat > "$g/build-rpms.sh" <<EOF
#!/bin/bash
case \$1 in
--print-inputs) echo "\$2 $hash" ;;
--print-inputs-list) printf '%s\n' "\${FAKE_LINES:-$lines}" ;;
--verbose) echo "build \$2" >> "$work/calls"; echo "vitrine-build: built: \$RPMS_DIR/\$2" ;;
esac
EOF
# build-flatpak.sh: its inputs' hash as the real one makes it
printf '[25.08]\npatches=mesa/a.patch\n' > "$g/flatpak/branches.conf"
echo "a patch" > "$g/mesa/a.patch"
cat > "$g/build-flatpak.sh" <<'EOF'
#!/bin/bash
here=$(dirname "$0")
case $1 in
--print-inputs)
	echo "flatpak $({ printf '%s\0' build-flatpak.sh flatpak/branches.conf mesa/a.patch; } |
		LC_ALL=C sort -zu | (cd "$here" && xargs -0 sha256sum) | sha256sum | cut -d' ' -f1)" ;;
--verbose) echo "build flatpak" >> "$CALLS"; echo "vitrine-build: built: $FLATPAK_DIR" ;;
esac
EOF
# podman run ... -v NEW:/out ...: as FAKE_PODMAN says
cat > "$work/bin/podman" <<'EOF'
#!/bin/bash
echo "podman" >> "$CALLS"
outdir=
for a in "$@"; do
	case $a in *:/out) outdir=${a%:/out} ;; esac
done
case $FAKE_PODMAN in
ok)
	if [ -n "$FLATPAK_DIR" ] && [[ " $* " == *flatpak.txt* ]]; then
		mkdir -p "$outdir/repo"; echo s > "$outdir/repo/summary"; echo "25.08 26.2.8 c" > "$outdir/branches"
	else
		echo rpm > "$outdir/kwin-6.8.4-1.1.g28v4m.fc45.vp1.x86_64.rpm"
	fi
	exit 0 ;;
none) exit 3 ;;
*) echo "cannot download" >&2; exit 4 ;;
esac
EOF
chmod +x "$work/bin/podman"
export PATH=$work/bin:$PATH CALLS=$work/calls FEDORA_RELEASE=45 RPMS_DIR=$work/rpms FLATPAK_DIR=
export PUBLISHED=https://example.invalid/vitrine-packages
run() { : > "$work/calls"; bash "$g/published.sh" "$@" > "$work/out" 2>&1; }
calls() { tr '\n' ' ' < "$work/calls" | sed 's/ $//'; }

# 1. downloaded: the build's folder, no build
FAKE_PODMAN=ok run kwin
grep -qx "vitrine-build: downloaded: $work/rpms/kwin" "$work/out" || bad "1: $(cat "$work/out")"
[ "$(calls)" = podman ] || bad "1: calls $(calls)"
[ -f "$work/rpms/kwin/kwin-6.8.4-1.1.g28v4m.fc45.vp1.x86_64.rpm" ] || bad "1: no package"
[ "$(cat "$work/rpms/kwin/.inputs")" = "$hash" ] || bad "1: .inputs"
[ "$(cat "$work/rpms/kwin/.inputs.list")" = "$lines" ] || bad "1: .inputs.list"
grep -q "^from $PUBLISHED$" "$work/rpms/kwin/.published" || bad "1: .published"
[ "$(stat -c %a "$work/rpms/kwin")" = 755 ] || bad "1: mode $(stat -c %a "$work/rpms/kwin")"
ls -A "$work/rpms" | grep -q published && bad "1: a temporary folder left"

# 2. up to date: the build script's, nothing downloaded
FAKE_PODMAN=ok run kwin
[ "$(calls)" = "build kwin" ] || bad "2: calls $(calls)"

# 3. its build before has these inputs: the build script brings it back
mv "$work/rpms/kwin" "$work/rpms/kwin.previous"
mkdir -p "$work/rpms/kwin" && echo other > "$work/rpms/kwin/.inputs"
FAKE_PODMAN=ok run kwin
[ "$(calls)" = "build kwin" ] || bad "3: calls $(calls)"

# 4. another build there: downloaded, that one kept as the build before
rm -rf "$work/rpms/kwin.previous"
FAKE_PODMAN=ok run kwin
[ "$(calls)" = podman ] || bad "4: calls $(calls)"
[ "$(cat "$work/rpms/kwin.previous/.inputs" 2> /dev/null)" = other ] || bad "4: the build before not kept"
[ "$(cat "$work/rpms/kwin/.inputs")" = "$hash" ] || bad "4: .inputs"

# 5. none of these inputs in the repository: the build
FAKE_PODMAN=none run mesa
[ "$(calls)" = "podman build mesa" ] || bad "5: calls $(calls)"
[ ! -e "$work/rpms/mesa" ] || bad "5: a folder made"
ls -A "$work/rpms" | grep -q published && bad "5: a temporary folder left"

# 6. a failed download: a warning, then the build
FAKE_PODMAN=fail run mesa
[ "$(calls)" = "podman build mesa" ] || bad "6: calls $(calls)"
grep -q "^vitrine-build: warning: " "$work/out" || bad "6: no warning"

# 7. PUBLISHED empty: the build alone
PUBLISHED= FAKE_PODMAN=ok run mesa
[ "$(calls)" = "build mesa" ] || bad "7: calls $(calls)"

# 8. the inputs' lines are not the hash's: the build alone
FAKE_LINES="something else" FAKE_PODMAN=ok run mesa
[ "$(calls)" = "build mesa" ] || bad "8: calls $(calls)"

# 9. --no-build: status 3 in place of the build; up to date, the build script's
FAKE_PODMAN=none run --no-build mesa
st=$?
[ $st = 3 ] && [ "$(calls)" = podman ] || bad "9: --no-build: status $st, calls $(calls)"
PUBLISHED= run --no-build mesa
st=$?
[ $st = 3 ] && [ -z "$(calls)" ] || bad "9: --no-build, PUBLISHED empty: status $st, calls $(calls)"
FAKE_PODMAN=ok run --no-build kwin
st=$?
[ $st = 0 ] && [ "$(calls)" = "build kwin" ] || bad "9: --no-build, up to date: status $st, calls $(calls)"

# 10. the Mesa for Flatpak apps: downloaded with its branches; up to date then
export FLATPAK_DIR=$work/flatpak
FAKE_PODMAN=ok run flatpak
grep -qx "vitrine-build: downloaded: $work/flatpak" "$work/out" || bad "10: $(cat "$work/out")"
[ -s "$work/flatpak/repo/summary" ] && [ -s "$work/flatpak/branches" ] || bad "10: no repository"
[ "$(cat "$work/flatpak/.inputs")" = "$(bash "$g/build-flatpak.sh" --print-inputs | cut -d' ' -f2)" ] ||
	bad "10: .inputs"
FAKE_PODMAN=ok run flatpak
[ "$(calls)" = "build flatpak" ] || bad "10: again: calls $(calls)"

[ $fail = 0 ] && echo "published: ok"
exit $fail
