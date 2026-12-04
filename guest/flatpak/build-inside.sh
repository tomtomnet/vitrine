#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# In build-flatpak.sh's container (freedesktop-sdk's BuildStream image, as
# root: the user outside), for one runtime branch: freedesktop-sdk at COMMIT
# in /src, Mesa's patches and options, the build, and its export as
# org.freedesktop.Platform.GL.default//BRANCH and //BRANCH-extra into the
# OSTree repository /out/repo, and the same for each runtime branch of
# SERVES, which gets this build as its own extension.  /guest is guest/
# (read-only), /root/.cache BuildStream's cache.
#   build-inside.sh BRANCH COMMIT IMAGE-ID MESA JOBS SERVES PATCH...
# SERVES: runtime branches, space-separated in one argument, "" for none.
# PATCH: by its path in guest/, in the order they apply.
set -euo pipefail
branch=$1 commit=$2 image_id=$3 mesa=$4 jobs=$5 serves=$6
shift 6
target=flatpak-images/mesa-extra.bst
say() { echo "vitrine-build: $*"; }
die() { say "error: $*" >&2; exit 1; }

say "phase: fetching freedesktop-sdk $branch"
cd /src
if [ ! -d .git ]; then
	git init -q .
	git remote add origin https://gitlab.com/freedesktop-sdk/freedesktop-sdk.git
fi
git fetch -q --depth 1 origin "$commit"
git checkout -q -f FETCH_HEAD
git clean -q -fdx
# the image of its CI: another one may not build it as the cache has it
ci=$(sed -n 's/^ *DOCKER_IMAGE_ID: *"\{0,1\}\([0-9a-f]*\)"\{0,1\} *$/\1/p' .gitlab-ci.yml | head -n 1)
[ "$ci" = "$image_id" ] ||
	die "freedesktop-sdk's CI builds release/$branch at ${commit:0:12} in the image bst2:${ci:-?}, not bst2:$image_id: set image=bst2:${ci:-?} in guest/flatpak/branches.conf"

say "phase: patching Mesa $mesa"
sources=elements/extensions/mesa/mesa-sources.yml
options=elements/extensions/mesa/mesa.yml
have=$(sed -n 's/^  ref: mesa-\([0-9.]*\)-0-g.*/\1/p' "$sources" | head -n 1)
[ "$have" = "$mesa" ] ||
	die "freedesktop-sdk's release/$branch at ${commit:0:12} builds Mesa ${have:-?}, not $mesa: guest/flatpak/branches.conf has patches for $mesa"
mkdir -p patches/mesa
for p in "$@"; do
	name=$(basename "$p")
	[ ! -e "patches/mesa/$name" ] || die "two patches named $name"
	cp "/guest/$p" "patches/mesa/$name"
	printf -- '- kind: patch\n  path: patches/mesa/%s\n' "$name" >> "$sources"
done
# the native contexts: Intel's (Xe, i915) and AMD's, on in place of what the
# recipe says, else after its -Dteflon=true
grep -q -- '^ *-Dteflon=true$' "$options" || die "$options has no -Dteflon=true line to add Mesa's options after"
for opt in intel-virtio-experimental amdgpu-virtio; do
	if grep -q -- "-D$opt=" "$options"; then
		sed -i "s/-D$opt=[^ ]*/-D$opt=true/" "$options"
	else
		sed -i "s/^\( *\)-Dteflon=true$/&\n\1-D$opt=true/" "$options"
	fi
done
git status --short

# all but Mesa from freedesktop-sdk's cache, as its CI built them: else the
# build would be the whole runtime's, hours long.  Mesa's own elements (and
# the image of it) are the only ones built: its LLVM, libclc and libdrm come
# from the cache too.
mesa_only='^(extensions/mesa/mesa|flatpak-images/mesa)'
stale() {
	die "freedesktop-sdk's cache no longer has its builds of release/$branch at ${commit:0:12} ($1): move guest/flatpak/branches.conf to a newer commit of it"
}
say "phase: looking for freedesktop-sdk's builds of $branch"
show=$(bst --no-colors artifact show --deps all "$target")
missing=$(printf '%s\n' "$show" | awk '/^ *not cached / { print $NF }' | grep -v -E "$mesa_only" || true)
if [ -n "$missing" ]; then
	echo "not built in freedesktop-sdk's cache:"
	printf '  %s\n' $missing
	stale "$(printf '%s\n' $missing | wc -l) missing, $(printf '%s\n' $missing | head -n 1) first"
fi

# The cache's index outlives its files: an element it lists may still fail to
# download, and BuildStream then builds it, and all it is built from.  So the
# build stops at the first element it sets out to build that is not Mesa's.
say "phase: building Mesa $mesa for $branch"
bst_out=/tmp/bst-build.out stray=/tmp/bst-stray
rm -f "$bst_out" "$stray"
: > "$bst_out"
PYTHONUNBUFFERED=1 bst --no-colors --max-jobs "$jobs" build --retry-failed "$target" >> "$bst_out" 2>&1 &
bst_pid=$!
# its output into the log as it comes; a build job's first line names its
# element: "[--:--:--][1fc62893][   build:bootstrap/glibc.bst   ] START   ..."
tail -n +1 -f --pid="$bst_pid" "$bst_out" | awk -v allow="$mesa_only" -v stray="$stray" -v pid="$bst_pid" '
	{ print; fflush() }
	match($0, /\]\[ *build:[^]]*\] START /) {
		e = substr($0, RSTART, RLENGTH)
		sub(/^\]\[ *build:/, "", e)
		sub(/ *\] START $/, "", e)
		if (e !~ allow) {
			print e > stray
			close(stray)
			system("kill -TERM " pid)
			exit
		}
	}' || true
if [ -s "$stray" ]; then
	# BuildStream ends its jobs on SIGTERM; then it goes, whatever it does
	for _ in $(seq 60); do
		kill -0 "$bst_pid" 2> /dev/null || break
		sleep 0.5
	done
	kill -KILL "$bst_pid" 2> /dev/null || true
	wait "$bst_pid" 2> /dev/null || true
	stale "its files are gone: BuildStream set out to build $(cat "$stray")"
fi
rc=0
wait "$bst_pid" || rc=$?
[ "$rc" = 0 ] || die "bst build failed (status $rc)"
rm -rf "/out/tree-$branch"
bst --no-colors artifact checkout "$target" --directory "/out/tree-$branch"
cat "/out/tree-$branch/metadata"

# each runtime's extension names that runtime: the recipe's metadata, with
# the branch of the one it goes to
metadata=/out/tree-$branch/metadata
cp "$metadata" /out/metadata-$branch
grep -q "/x86_64/$branch\$" "$metadata" || die "the build's metadata does not name the runtime $branch"
for r in "$branch" $serves; do
	say "phase: exporting $r"
	sed "s|/x86_64/$branch\$|/x86_64/$r|" "/out/metadata-$branch" > "$metadata"
	# stamped now: flatpak replaces a commit only with a later one
	for b in "$r" "$r-extra"; do
		flatpak build-export --runtime --timestamp=NOW \
			--subject="vitrine's Mesa $mesa (Xe and AMD native contexts) as GL.default//$b" \
			/out/repo "/out/tree-$branch" "$b"
	done
done
rm -rf "/out/tree-$branch" "/out/metadata-$branch"
