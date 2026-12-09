# shellcheck shell=bash
# SPDX-License-Identifier: GPL-2.0-or-later
# What the setup builds: the upstream sources and the commits our patches apply to (sourced).
FEDORA=${VGD_FEDORA:-44}

# host
VIRGL_URL=https://gitlab.freedesktop.org/virgl/virglrenderer.git
VIRGL_SPEC=patches/virglrenderer/main/virglrenderer.spec      # its %global commit, its patches beside it
RUTABAGA_URL=https://github.com/magma-gpu/rutabaga_gfx.git
RUTABAGA_BASE=4fb9f32055d8e001cc9450e92db76fc6fc16804e        # v0.1.85 + patches/rutabaga_gfx/changes.diff
QEMU_URL=https://gitlab.com/qemu-project/qemu.git
QEMU_BASE=c61ea024f6d58261394b1b408e0f220e30c136a4            # upstream QEMU our series applies to (master 2026-10-14;
                                                              # 3876503faff5 until 2026-10-15)
QEMU_SERIES=patches/qemu/series                               # our QEMU: QEMU_BASE + these patches (git am), the
                                                              # source of truth since 2026-10-14 (not the qemu-gui fork)

# guest
# (2026-11-18) per release: VGD_FEDORA=45 for the niri VM's Fedora 45 build (src/vms/f44-niri/build-f44-niri.sh)
case $FEDORA in
45) CLOUD_IMAGE=Fedora-Cloud-Base-Generic-45-1.4.x86_64.qcow2
	CLOUD_CHECKSUM=Fedora-Cloud-45-1.4-x86_64-CHECKSUM ;;
*) CLOUD_IMAGE=Fedora-Cloud-Base-Generic-44-1.7.x86_64.qcow2
	CLOUD_CHECKSUM=Fedora-Cloud-44-1.7-x86_64-CHECKSUM ;;
esac
CLOUD_URL=https://download.fedoraproject.org/pub/fedora/linux/releases/$FEDORA/Cloud/x86_64/images
# Plasma in the guest: "fedora" = Fedora's own packages (the default since 2026-11-01: Fedora 44's updates have
# Plasma 6.8.2), "beta" = the KDE SIG's COPR below (6.7.91 Plasma 6.8 beta, what the desktop's guests ran from
# 2026-10-06). GUEST_PLASMA= overrides; the host's is HOST_PLASMA (setup/steps/host-kde.sh), fedora by default too.
GUEST_PLASMA_DEFAULT=fedora
GUEST_PLASMA_COPR=@kdesig/kde-beta

# Our KDE builds, per machine: the packages patched, and the patch set for each version of them
# (patches/PACKAGE/sets/SERIES.series): kde_set_for ROLE PACKAGE VERSION -> "SERIES TAG [EXCLUDED...]".
# TAG goes into the RPM release (N.1.TAG; N.TAG before 2026-12-09); the excluded patches' names start with these numbers. 6.8.0
# drops guest KWin's 0033, fixed upstream (findings/host-set-6.8.0-plan.md); the host's hl becomes h18.
# The desktop (2026-10-12): host KWin hl on Plasma 6.7.91; guests KWin g21a + KPipeWire k2. Since
# 2026-10-13 setup builds guest KWin g21b = g21a + 0046 (the nested window follows the host's scale,
# findings/laptop-screen-checks-2026-10-13.md); since 19:30 g21g = g21b + 0047 (QML effect swapchains
# pooled, opt-in) + 0048 v3 (their scanout buffers in the layers' format, opt-in) + 0050 (QML effects
# composited, opt-in: KWIN_QUICKEFFECT_COMPOSITE=1 in session.conf - better on the laptop at 1200p, worse on
# the desktop at 4K, 2026-10-13 night); older sets: VGD_GUEST_KWIN_SET=g21b. For 6.8.0 the guest set is g22 =
# g21b without 0033: the three Overview experiments (0047 pool, 0048 format, 0050 composite) gave the desktop
# nothing (night 2026-10-13/14) and the user wants little code (2026-10-14) - they stay in patches/kwin.
# 2026-10-14 02:10: + 0051 (the nested grab, Ctrl+Alt+G, takes effect at once - it waited for the guest's next
# repaint): g21i = g21g + 0051 (6.7.91, the desktop's guests since 02:12), g21j = g21b + 0051 (6.8.0's base).
HOST_KDE_PACKAGES="kwin"
GUEST_KDE_PACKAGES="kwin kpipewire"
# HOST_KSVG_K2 [1] / HOST_KIRIGAMI_F1 [1] (2026-10-23, the Arc Pro B50 desktop): the host's Plasma popups re-uploaded
# their frames at each opening too (popup-frame-reuploads) - on the B50 a ~7 ms GPU job per launcher opening that KWin
# waited for: with KSvg k2 + Kirigami f1 the launcher 72-78 -> 61-69 ms at 4K 120, Super 8/s repeats 6-9 -> 0.2 a
# second (findings/b50-vs-amd-plan-2026-10-21.md); =0 keeps Fedora's
[ "${HOST_KSVG_K2:-1}" = 1 ] && HOST_KDE_PACKAGES+=" kf6-ksvg"
[ "${HOST_KIRIGAMI_F1:-1}" = 1 ] && HOST_KDE_PACKAGES+=" kf6-kirigami"
# HOST_QT_Q4 [1] (2026-10-24): Qt's Wayland shm pool reuse on the host too - the guests' rule applies to the host since
# 2026-10-20 (a measured gain: bare 4K resizes Konsole 85-88 -> 111-114, Dolphin 62 -> 99-102 images a second,
# findings/qt-shm-pool-reuse-2026-10-09.md); the desktop has run it since 10-20 22:27, setup did not build it. Every
# installed qtbase subpackage is replaced from the same build (host-kde.sh): never a part of the set. =0 keeps Fedora's.
[ "${HOST_QT_Q4:-1}" = 1 ] && HOST_KDE_PACKAGES+=" qt6-qtbase"
# GUEST_QT_Q2 [1]: Qt's Wayland shm pool reuse (qtbase, findings/qt-shm-pool-reuse-2026-10-09.md) - the
# guests' default since 2026-10-14: the user saw resizes smoother with it side by side (window title 230-240
# against 190-200 fps with QT_WAYLAND_SHM_NO_REUSE=1); GUEST_QT_Q2=0 keeps Fedora's Qt. Set q4 (patch v3) since
# 2026-10-14 03:30: q2 kept a shrunk window's largest pools (84 MiB against 7.3 stock), q4 bounds them at twice
# the window's buffers with q2's speed (bare metal too: Konsole +33 %, Dolphin +65 % sizes shown per second)
[ "${GUEST_QT_Q2:-1}" = 1 ] && GUEST_KDE_PACKAGES+=" qt6-qtbase"
# GUEST_KSVG_K1 [1]: KSvg k1 (patches/ksvg, findings/popup-frame-reuploads-2026-10-15.md) - the guests' default
# since 2026-10-15: Plasma's popups no longer upload their themed frames again at each opening (the launcher:
# 141-407 uploads -> 1, render -30 %, the same pixels); GUEST_KSVG_K1=0 keeps Fedora's kf6-ksvg. Set k2 since
# 2026-10-15 05:10: k1's kept copies bounded in bytes (kcp2: the same 0 copies by a third tour of the popups)
[ "${GUEST_KSVG_K1:-1}" = 1 ] && GUEST_KDE_PACKAGES+=" kf6-ksvg"
# GUEST_KIRIGAMI_F1 [1]: Kirigami f1 (patches/kirigami) - the guests' default since 2026-10-15: frameContrastChanged() only
# when the value changes (Plasma's style set it again at every color sync; a popup's items reacted ~1,600 times per
# opening and closing): the launcher's slots 19 -> 6.6 ms of the GUI thread, sync -1.4 ms, the same pixels (kca1)
[ "${GUEST_KIRIGAMI_F1:-1}" = 1 ] && GUEST_KDE_PACKAGES+=" kf6-kirigami"
# GUEST_PLASMA_W1 [0 until checked]: plasma-workspace w1 (patches/plasma-workspace, 2026-10-17): the task manager's
# Wayland model batches window geometry changes - with a 4000 Hz mouse, every step of a window drag was a dataChanged
# through the proxy models into QML, and the guest's panel froze for seconds behind them
# (findings/plasmashell-freeze-hunt-2026-10-17.md)
[ "${GUEST_PLASMA_W1:-0}" = 1 ] && GUEST_KDE_PACKAGES+=" plasma-workspace"
# a package's folder under patches/
kde_patch_dir() { case $1 in qt6-qtbase) echo qtbase ;; kf6-ksvg) echo ksvg ;; kf6-kirigami) echo kirigami ;; *) echo "$1" ;; esac; }
# Host KWin 0082 (a layer with no damage keeps its buffer) is left out of host builds since 2026-11-01: with a host
# window over a nested VM, the host reported the guest's frames discarded and Firefox in the guest froze
# (findings/firefox-webgl-freeze-composited-vm-2026-11-01.md). The patch stays in patches/kwin and in the sets'
# series, for a corrected version; a build without it is tagged SET_no82 (kwin-6.8.2-1.h681a_no82.fc44).
# VGD_HOST_KWIN_0082=1 builds it in again.
vgd_kwin_sets=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../patches/kwin/sets" && pwd)   # absolute: callers cd
host_kwin_set() {   # SERIES -> "SERIES TAG [EXCLUDED]"
	if [ "${VGD_HOST_KWIN_0082:-0}" != 1 ] && grep -q '^0082-' "$vgd_kwin_sets/$1.series" 2> /dev/null; then
		echo "$1 ${1}_no82 0082"
	else
		echo "$1 $1"
	fi
}
kde_set_for() {
	case $1/$2/$3 in
	host/kwin/6.7.91) host_kwin_set "${VGD_HOST_KWIN_SET:-hl39y}" ;;   # hl39yn / hl39zn (2026-11-01, NOT built yet) = hl39yc / hl39zc + 0089 (Night Light after blending: sRGB windows keep their planes under Night Light, on with $XDG_RUNTIME_DIR/kwin-night-light-after-blending); hl39yc / hl39zc (2026-10-31, NOT built yet) = hl39y / hl39z + 0088 (upstream 01222b41: plane colour pipelines off by default, as in 6.8; Night Light + a window on a plane gave wrong colours on the B50: findings/night-light-plane-colours-2026-10-31.md); hl39y (2026-10-24) = hl39x + 0082 (a layer with no damage keeps its buffer, on with $XDG_RUNTIME_DIR/kwin-skip-empty-layer-render: host-session); hl39x (2026-10-24) = hl39w + 0081 (an empty render is not content, on with $XDG_RUNTIME_DIR/kwin-empty-render-not-content: host-session); hl39w = hl39u + 0079 (the scanout slack at run time, inert) + 0080 (the active window a plane candidate, on with $XDG_RUNTIME_DIR/kwin-active-window-candidate: host-session); hl39u = hl39t + 0078 (the direct-scanout journal's variance cap, on with $XDG_RUNTIME_DIR/kwin-scanout-variance-cap: host-session); hl39t (2026-10-23) = hl39j + 0074 (lone-frame lead, off) + 0070 (layer surfaces) + 0075 (no udmabuf import on xe) + 0077 (effects start one refresh in, on with $XDG_RUNTIME_DIR/kwin-animation-start-step: host-session); before:   # hl + 0039 (pointer locks on the subsurface under the pointer: vmview's grab); hl39j (2026-10-20) = hl39i + 0068.hl (upstream e3f5caef: pointer constraints without a commit)
	host/kwin/6.8.0) echo "hl39-68 h18" ;;   # the same on the v6.8.0 tag (2026-10-08): the patches as on 6.7.91
	host/kwin/6.8.4) host_kwin_set "${VGD_HOST_KWIN_SET_684:-h684c}" ;;   # h684c (2026-12-03, Plasma 6.8.4 in Fedora 45's updates) = h683c on 6.8.4: 0094 dropped (6.8.4's ShmPool destructor closes the descriptors first and unmaps on a worker thread, asyncMunmap: the same fix), 0090 in a .684 version (context only: EglContext is a QObject in 6.8.4); note 6.8.4's release builds turn overlay planes off on every driver (6.8.3: on for i915/xe) - KWIN_USE_OVERLAYS=1 for a B50 host's windowed-VM scanout
	host/kwin/6.8.3) host_kwin_set "${VGD_HOST_KWIN_SET_683:-h683a}" ;;   # h683a (2026-11-15, Plasma 6.8.3 in Fedora 45's updates) = h681zz2 on 6.8.3: 0010 dropped (upstream's "fix scheduling with triple buffering and commit timing" is the same fix), 0074 / 0075 / 0083 / 0093 in .683 versions (upstream renamed the render loop's counts and moved the udmabuf check), the rest as they were; fuzz 0 on Fedora's 6.8.3 (no spec patches)
	host/kwin/6.8.*) host_kwin_set "${VGD_HOST_KWIN_SET_68:-h681zz2}" ;;  # h681zz2 (2026-11-15 07:40: the default) = h681zz + 0102 (a pointer confined to a subsurface whose parent went first no longer crashes the compositor: 0039's chain walked with null checks) + 0103 (0090's upload buffer keeps its fence after a 1 s wait timed out: the next upload waits again instead of overwriting pixels the GPU still reads) - both from the 11-15 patch review, built pinned to h681zy's buildroot (37 patches, no warning in the files changed), not run yet (findings/night-2026-11-15-b50.md). h681zz (2026-11-15: the default until 07:40) = h681zy with 0012-presentation-time-v4-content-update-deadline (the deadline at version 4: wayland-protocols 1.50 made version 3 its fixed_rate/variable_rate kinds, and a client built against 1.50 binding 3 was dropped by the old 0012's event - vitrine's view, findings/presentation-time-v3-clash-2026-11-15.md; guests need g27v4 for the deadline). h681zy (2026-11-04: the default until 11-15; = h681zu + 0092 (new textures' big uploads through 0090's buffer) + 0093 (a wl_shm buffer's udmabuf made when first asked for) + 0094 (shm memory let go on a thread) + 0095 (the Overview keeps its views) + 0096 (the GPU clock read once a second); the B50's maximize of a CPU-drawn window 42 -> 8-13 ms longest interval, the Overview from its second opening 37-45 -> 16-20 ms, window operations a third fewer refreshes shown twice: kua6, findings/kde-maximize-upload-b50-2026-11-04.md; the desktop runs it since 10:21). Before: h681zu (2026-11-03: the default until 11-04; = h681zn + 0090, the persistent upload buffer, KWIN_UPLOAD_BUFFER=0 off; the desktop runs it since 11-03 10:58: the Firefox launcher stutter gone in the session, ffm682; on the 780M an existing minimize hiccup more frequent, findings/780m-4k240-bare-2026-11-03.md). Before: h681zn (2026-11-01, for Fedora 44's 6.8.2) = h681a + 0083 (udmabuf import at run time) + 0089 (Night Light after blending, off unless switched on) - as hl39zn without 0088 (upstream in 6.8); 29 patches at fuzz 0 on 6.8.2 with 0082 out; h681a (2026-10-25) = hl39y on 6.8.1: 0068 dropped (upstream), 0003/0039/0060/0077 in .68 versions (findings/kwin-6.8.1-port-notes-2026-10-24.md); before: hl39-681 (an older set): 6.8.1 on: Plasma/6.8 after 2026-10-08 (VRR repaint driver): 0003/0039 .68
	guest/kwin/6.7.91) echo "${VGD_GUEST_KWIN_SET:-g21imc16} ${VGD_GUEST_KWIN_SET:-g21imc16}" ;;   # g21imc16 (2026-10-31, 09:05) = g21imc15 + 0087 (frames whose presentation feedback the host loses are dropped after 100 ms: Hyprland 0.57 lost it and the nested desktop froze; with 0087 the VM runs under Hyprland at KDE latency, hyprgk16; on the KDE host level in five alternated arms, gkab4). g21imc15 (2026-10-31, 06:40) = g21imc14 + 0086 (the nested output's geometry, viewports and subsurface positions sent only when they change; level in two A/Bs, 9 rounds: keys, launcher, CPU; Super 8/s repeats 6-25 vs 16-39, not significant; gkab2, gkab3). g21imc14 (2026-10-31, 05:50) = g21imc13 + 0085 (the nested layer sets its image description only when its color changes: a new one went to the host every frame; QEMU -4.4 % CPU, latency level, bench/ab/guest_kwin_ab_1031.sh gkab1). g21imc13 (2026-10-31) = g21imc12 + 0084 (the nested backend starts without wp_single_pixel_buffer_manager_v1: niri has none; built with setup/tools/kde-rpm-pinned.sh against g21imc12's buildroot). g21imc12 (2026-10-24) = g21imc11 + 0073 (KWIN_WAYLAND_SCANOUT_BUFFERS: the nested output's buffers made for scanout - an Intel xe host scans only those out; setup's customize.sh sets the variable for GUEST_MESA_INTEL=1 guests since the same day - before, setup's guests had neither). g21imc11 (2026-10-20) = g21imc7 + 0068 (upstream e3f5caef: pointer constraints without a commit). Before:   # g21i + 0060 v2/0061/0062/0063 (2026-10-18: drags, cursor-plane tests and pointer motion to clients bounded; 0062 acts in main-line guests only) + 0064 (wl_output follows the host refresh learned from presentation feedback)
	guest/kwin/6.8.0) echo "g21j73 g23 0033" ;;   # g21j73 (2026-10-24) = g21j + 0073 (applies, checked on Plasma/6.8).   # lean (g21b + 0051): without the Overview experiments 0047/0048/0050
	guest/kwin/6.8.3) _ks=${VGD_GUEST_KWIN_SET_683:-g21jmc97v4m-683}; case $_ks in g21jmc97v4-683) _kt=g27v4 ;; g21jmc97v4d-683) _kt=g27v4d ;; g21jmc98v4-683) _kt=g28v4 ;; g21jmc98v4d-683) _kt=g28v4d ;; g21jmc97v4m-683) _kt=g27v4m ;; g21jmc97v4dm-683) _kt=g27v4dm ;; g21jmc98v4m-683) _kt=g28v4m ;; g21jmc98v4dm-683) _kt=g28v4dm ;; *) _kt=${_ks//-/_} ;; esac; echo "$_ks $_kt 0033" ;;   # (2026-11-16 21:20) the default g21jmc97v4m-683 (g27v4m): the m sets = the -683 ones + the host's 0008 (upstream-maximize-size-tolerance: the maximize effect's exact size check cancelled its animation on float-noise widths - in the nested guest too, which no guest set carried; the user saw it in vitrine's g28v4); the -683 sets (2026-11-15) = the -681 ones on 6.8.3: 0023 dropped (upstream, as the host's 0010), 0010 / 0011 / 0039 in .683 versions (6.8.3's render loop counts), the rest as they were; fuzz 0 on Fedora 44's 6.8.3 (updates-testing on 11-15, stable from 11-16: FEDORA-2026-5cc225ea97)
	guest/kwin/6.8.*) _ks=${VGD_GUEST_KWIN_SET_68:-g21jmc97v4-681}; case $_ks in g21jmc97v4-681) _kt=g27v4 ;; g21jmc97v4d-681) _kt=g27v4d ;; g21jmc98v4-681) _kt=g28v4 ;; g21jmc98v4d-681) _kt=g28v4d ;; g21jmc97-681) _kt=g27 ;; g21jmc96-681) _kt=g26 ;; g21jmc91-681) _kt=g25 ;; g21jmc87-681) _kt=g24 ;; *) _kt=${_ks//-/_}_no33 ;; esac; echo "$_ks $_kt 0033" ;;   # g21jmc97v4-681 as g27v4 (2026-11-15: the default) = g27 with 0029-...-v4, 0031-...v5, 0041-...v5 (the host deadline at presentation-time version 4, as host h681zz offers it; with an older host KWin the same event at version 3 is still taken; findings/presentation-time-v3-clash-2026-11-15.md); g21jmc98v4-681 as g28v4 = g27v4 + 0098 (the scroll fix, g28; builds only against KWayland w1, patches/kwayland/0001, which setup does not build: vitrine's guest KWin). # g21jmc97-681 as g27 (2026-11-05 08:0x: the default until 11-15) = g26 + 0097 (frame callbacks and presentation feedback asked on the content layer: a GNOME host discarded all of them on the black main surface; GNOME host keys 8.36 -> 7.89 ms mean, Super 8/s repeats 17-46 -> 6-20, KDE host neutral; needs the proxy with fe4eacc for its stats; findings/desktop-campaign-2026-11-05.md phases 8-9). # g21jmc96-681 as g26 (2026-11-05) = g25 + 0095 (the Overview keeps its views) + 0096 (GL_TIMESTAMP read once a second), the host's h681zx/zy changes: the guest Overview's later openings 35-44 -> 18 ms to a first frame, maximizes unchanged (vka2, findings/desktop-campaign-2026-11-05.md). # g21jmc91-681 as g25 (2026-11-04) = g24 + 0091 (the nested cursor handed to the host as wl_shm: a GNOME host makes it a hardware cursor and keeps scanning the full-screen VM out - keys ~1.5 ms and drags ~2 ms sooner there, fast Super level, KDE hosts unchanged; findings/gnome-vs-kde-b50-2026-11-04.md). # g21jmc87-681 as g24 (2026-11-01, for Fedora 44's 6.8.2) = g21jmc73-681 + 0084..0087 (the 6.7.91 guests' g21imc16 fixes since 10-30: black background, image descriptions, unchanged geometry, lost feedback) without 0033 (upstream): 56 patches at fuzz 0 on 6.8.2; the 6.7.91 set's Overview experiments 0047/0048/0050 stay out on 6.8 (2026-10-14). Before: g21j73-681 as g23.   # g21j73-681 (2026-10-24) = g21j-681 + 0073.   # 6.8.1 on: 0003/0035/0042 in their .68 versions; 2026-10-25: 0024/0028/0037 too (the 6.8.1 release: its cursor timer and timeline changes; checked at fuzz 0 on the tarball)
	guest/kpipewire/6.7.91 | guest/kpipewire/6.8.*) echo "k2 k2" ;;
	guest/qt6-qtbase/6.11.2) echo "${VGD_GUEST_QT_SET:-q4} ${VGD_GUEST_QT_SET:-q4}" ;;   # q7 = q4 + pointer motion at most once per ms (2026-10-17)
	guest/kf6-ksvg/6.31.0 | guest/kf6-ksvg/6.32.0) echo "${VGD_GUEST_KSVG_SET:-k2} ${VGD_GUEST_KSVG_SET:-k2}" ;;   # k2 = k1 with the kept copies bounded (LRU, as KImageCache keeps at 100 %); k1 kept up to 1024 of any size
	guest/kf6-kirigami/6.31.0 | guest/kf6-kirigami/6.32.0) echo "f1 f1" ;;
	host/kf6-ksvg/6.31.0 | host/kf6-ksvg/6.32.0) echo "${VGD_HOST_KSVG_SET:-k2} ${VGD_HOST_KSVG_SET:-k2}" ;;
	host/kf6-kirigami/6.31.0 | host/kf6-kirigami/6.32.0) echo "f1 f1" ;;
	host/qt6-qtbase/6.11.2) echo "${VGD_HOST_QT_SET:-q4} ${VGD_HOST_QT_SET:-q4}" ;;   # as the guests' (2026-10-24)
	guest/plasma-workspace/6.7.* | guest/plasma-workspace/6.8.*) echo "${VGD_GUEST_PW_SET:-w1} ${VGD_GUEST_PW_SET:-w1}" ;;   # 6.7.5: Fedora 44's own Plasma (vitrine's guests); w2 = w1 + every 8 ms
	*) return 1 ;;
	esac
}
