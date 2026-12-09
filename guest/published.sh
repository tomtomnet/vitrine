#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# A build of vitrine's package repository in place of one here, else the
# build here: what vitrine's Builds window runs for each guest package and
# for the Mesa for Flatpak apps.
#   guest/published.sh [--no-build] PACKAGE   else build-rpms.sh --verbose PACKAGE
#   guest/published.sh [--no-build] flatpak   else build-flatpak.sh --verbose
#
# The repository (https://github.com/tomtomnet/vitrine-packages) builds them
# with these scripts from vitrine's commits, and records each build's inputs
# (build-rpms.sh's, build-flatpak.sh's --print-inputs): the build it has of
# the inputs this tree has is the one a build here would make.  It goes into
# the folder the build would make, with the build's .inputs and .inputs.list
# (and .published: where from), its signatures checked with the
# repository's key (guest/packages-key.asc) in a Fedora container: each
# package's, and each commit's of the Flatpak repository.  Its packages have
# .vpN after their release (the repository's build number), and the
# medium's then have them too.
#
# The build here runs as it would without this script when it is up to date
# or its build before has these inputs (the build script says so, and brings
# that one back), when the repository has no build of these inputs, when the
# download or a signature fails (a warning says so), and with PUBLISHED
# empty.  With --no-build, that last build does not run: the status is 3
# (vitrine then waits for the memory a build takes, and runs the build
# script itself); being up to date, or bringing back the build before, the
# build script still says.
# Environment: the build scripts' (FEDORA_RELEASE [44], RPMS_DIR,
#   FLATPAK_DIR, FEDORA_IMAGE), and PUBLISHED
#   [https://tomtomnet.github.io/vitrine-packages; empty: always the build
#   here].
# Lines starting with "vitrine-build: ", as the build scripts': phase,
#   warning, and "downloaded: DIRECTORY", after which nothing else runs.
set -u
here=$(cd -- "$(dirname -- "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)
no_build=0
if [ "${1:-}" = --no-build ]; then
	no_build=1
	shift
fi
what=${1:?"usage: published.sh [--no-build] PACKAGE|flatpak"}
site=${PUBLISHED-https://tomtomnet.github.io/vitrine-packages}
site=${site%/}
release=${FEDORA_RELEASE:-44}
image=${FEDORA_IMAGE:-registry.fedoraproject.org/fedora:$release}
data=${XDG_DATA_HOME:-$HOME/.local/share}/vitrine/guest-tools
key=$here/packages-key.asc

say() { echo "vitrine-build: $*"; }
if [ "$what" = flatpak ]; then
	build=(bash "$here/build-flatpak.sh" --verbose)
	out=${FLATPAK_DIR:-$data/flatpak}
else
	build=(bash "$here/build-rpms.sh" --verbose "$what")
	out=${RPMS_DIR:-$data/rpms/fc$release}/$what
fi
# the build script, as it would run: no lock of this script's held, no file
# of this run's left; with --no-build, status 3 in place of a build
the_build_script() {
	exec 9>&-
	[ -z "${new:-}" ] || rm -rf "$new"
	exec "${build[@]}"
}
here_instead() {
	if [ $no_build = 1 ]; then
		exec 9>&-
		[ -z "${new:-}" ] || rm -rf "$new"
		exit 3
	fi
	the_build_script
}
new=
[ -n "$site" ] && [ -f "$key" ] && command -v podman > /dev/null && command -v flock > /dev/null || here_instead

# its inputs, as the build records them; a build's recorded hash is these lines'
if [ "$what" = flatpak ]; then
	hash=$(bash "$here/build-flatpak.sh" --print-inputs 2> /dev/null | awk '$1 == "flatpak" { print $2 }')
	# build-flatpak.sh's inputs_lines: the script, flatpak/ and the patches
	# branches.conf names; the hash checks that these are its lines
	lines=$(
		{
			printf '%s\0' build-flatpak.sh
			(cd "$here" && find flatpak -type f -print0)
			sed -n 's/^[[:space:]]*patches[[:space:]]*=//p' "$here/flatpak/branches.conf" | tr -s ' \t' '\n' |
				grep -v '^$' | tr '\n' '\0'
		} | LC_ALL=C sort -zu | (cd "$here" && xargs -0 sha256sum)
	)
else
	hash=$(bash "$here/build-rpms.sh" --print-inputs "$what" 2> /dev/null | awk -v p="$what" '$1 == p { print $2 }')
	lines=$(bash "$here/build-rpms.sh" --print-inputs-list "$what" 2> /dev/null)
fi
[ -n "$hash" ] && [ "$(printf '%s\n' "$lines" | sha256sum | cut -d' ' -f1)" = "$hash" ] || here_instead
# up to date, or its build before has these inputs: the build script's
if [ "$(cat "$out/.inputs" 2> /dev/null)" = "$hash" ] ||
	[ "$(cat "$out.previous/.inputs" 2> /dev/null)" = "$hash" ]; then
	the_build_script
fi

# the build scripts' lock: none of theirs into this folder meanwhile, nor a
# medium made of it
mkdir -p "$(dirname "$out")"
if [ "$what" = flatpak ]; then
	exec 9> "$out.lock"
else
	exec 9> "$(dirname "$out")/.lock"
fi
flock -n 9 || here_instead
new=$(mktemp -d "$(dirname "$out")/.$(basename "$out").published.XXXXXX")
chmod 755 "$new"
trap 'rm -rf "$new"; say "error: stopped" >&2; exit 143' TERM INT HUP

say "phase: looking for vitrine's build of these inputs ($site)"
# 0: downloaded, 3: none of these inputs, else a failure (a message on stderr)
rc=0
if [ "$what" = flatpak ]; then
	podman run --rm --security-opt label=disable -v "$new:/out" -v "$key:/key.asc:ro" "$image" \
		bash -euc '
		site=$1 hash=$2
		# none there (a repository from before its indexes): none of these inputs
		code=$(curl -sSL --retry 2 --max-time 60 -o /tmp/index -w "%{http_code}" "$site/state/flatpak.txt") || exit 4
		[ "$code" != 404 ] || exit 3
		[ "$code" = 200 ] || { echo "$code from "$site/state/flatpak.txt"" >&2; exit 4; }
		[ "$(awk "\$1 == \"hash\" { print \$2 }" /tmp/index)" = "$hash" ] || exit 3
		base=$(awk "\$1 == \"base\" { print \$2; exit }" /tmp/index)
		echo "vitrine-build: phase: downloading the Mesa for Flatpak apps"
		dnf -y -q install ostree > /tmp/dnf.log 2>&1 || { tail -5 /tmp/dnf.log >&2; exit 4; }
		r=/out/repo
		ostree init --mode=archive --repo=$r
		ostree remote add --repo=$r --gpg-import=/key.asc published "$base"
		ostree pull --repo=$r --mirror --depth=0 published > /tmp/pull.log 2>&1 || { tail -5 /tmp/pull.log >&2; exit 4; }
		for ref in $(ostree refs --repo=$r); do
			ostree show --repo=$r --gpg-verify-remote=published "$ref" > /tmp/show.log 2>&1 &&
				grep -q "Good signature" /tmp/show.log || { cat /tmp/show.log >&2; exit 5; }
		done
		ostree remote delete --repo=$r published
		rm -rf $r/tmp/* $r/.lock
		[ -s $r/summary ] || { echo "no summary in $base" >&2; exit 5; }
		awk "\$1 == \"branch\" { print \$2, \$3, \$4 }" /tmp/index > /out/branches
		[ -s /out/branches ] || { echo "no branches in the index" >&2; exit 5; }
		' _ "$site" "$hash" || rc=$?
else
	podman run --rm --security-opt label=disable -v "$new:/out" -v "$key:/key.asc:ro" "$image" \
		bash -euc '
		site=$1 release=$2 package=$3 hash=$4
		# none there (a repository from before its indexes): none of these inputs
		code=$(curl -sSL --retry 2 --max-time 60 -o /tmp/index -w "%{http_code}" "$site/state/guest-fc$release.txt") || exit 4
		[ "$code" != 404 ] || exit 3
		[ "$code" = 200 ] || { echo "$code from "$site/state/guest-fc$release.txt"" >&2; exit 4; }
		read -r -a f <<< "$(awk -v p="$package" "\$1 == p { print; exit }" /tmp/index)"
		[ "${f[1]:-}" = "$hash" ] && [ ${#f[@]} -gt 2 ] || exit 3
		base=$(awk "\$1 == \"base\" { print \$2; exit }" /tmp/index)
		n=$((${#f[@]} - 2))
		echo "vitrine-build: phase: downloading $n package$([ $n = 1 ] || echo s)"
		mkdir /tmp/keys
		rpmkeys --root /tmp/keys --import /key.asc
		for n in "${f[@]:2}"; do
			curl -fsSL --retry 2 --max-time 600 -o /tmp/dl.rpm "$base$n" || { echo "cannot download $base$n" >&2; exit 4; }
			# its signature, by the repository'\''s key alone
			chk=$(rpmkeys --root /tmp/keys --checksig /tmp/dl.rpm) || { echo "$chk" >&2; exit 5; }
			case $chk in *": digests signatures OK") ;; *) echo "$n: $chk" >&2; exit 5 ;; esac
			# its own name: the repository'\''s has another character for those GitHub refuses
			mv /tmp/dl.rpm "/out/$(rpm -qp --nosignature --qf "%{NAME}-%{VERSION}-%{RELEASE}.%{ARCH}.rpm" /tmp/dl.rpm)"
		done
		' _ "$site" "$release" "$what" "$hash" || rc=$?
fi
case $rc in
0) ;;
3)
	say "phase: vitrine's package repository has no build of these inputs"
	here_instead
	;;
*)
	say "warning: vitrine's build of these inputs could not be downloaded (status $rc)"
	here_instead
	;;
esac

printf '%s\n' "$lines" > "$new/.inputs.list"
echo "$hash" > "$new/.inputs"
printf 'from %s\ndownloaded %s\n' "$site" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" > "$new/.published"
# in its place as a build's: the one it replaces stays, the one before that goes
rm -rf "$out.previous"
[ ! -d "$out" ] || mv "$out" "$out.previous"
mv "$new" "$out"
new=
[ "$what" != flatpak ] || rm -rf "$out.previous"
say "downloaded: $out"
