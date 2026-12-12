# The guest tools: what builds them (build-rpms.sh, build-flatpak.sh,
# build-medium.sh) and the sources of their packages and of the Mesa for
# Flatpak apps (flatpak/), installed where the app looks for them
# (share/vitrine/guest); a build tree's app uses the source tree's guest/
include(GNUInstallDirs)
set(VITRINE_GUEST_DESTINATION ${CMAKE_INSTALL_DATADIR}/vitrine/guest)
# Installing never removes a file, and every file of a package's folder is
# among its inputs (build-rpms.sh's inputs_hash): a file a newer Vitrine
# dropped would stay in an installation made over an older one, and make the
# packages out of date for good.  The folder goes first, under the install's
# DESTDIR (the prefix is the configured one: the top-level guard refuses
# another).
if(IS_ABSOLUTE "${VITRINE_GUEST_DESTINATION}")
    set(vitrine_guest "${VITRINE_GUEST_DESTINATION}")
else()
    set(vitrine_guest "\${CMAKE_INSTALL_PREFIX}/${VITRINE_GUEST_DESTINATION}")
endif()
install(CODE "file(REMOVE_RECURSE \"\$ENV{DESTDIR}${vitrine_guest}\")")
install(PROGRAMS build-rpms.sh build-flatpak.sh build-medium.sh rpm-build-inside.sh published.sh
    DESTINATION ${VITRINE_GUEST_DESTINATION})
install(FILES components.conf packages-key.asc DESTINATION ${VITRINE_GUEST_DESTINATION})
# Every package's folder, as components.conf names them (spec=FOLDER/...): a
# list of its own here left the proxy and KPipeWire out of every installation
# until 2026-10-15, and its media came out without them (no nested desktop).
# The file changing configures again.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS components.conf)
file(STRINGS components.conf vitrine_guest_specs REGEX "^spec=")
set(vitrine_guest_packages)
foreach(spec IN LISTS vitrine_guest_specs)
    string(REGEX REPLACE "^spec=([^/]+)/.*$" "\\1" folder "${spec}")
    if(NOT IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${folder}")
        message(FATAL_ERROR "guest/components.conf names ${spec}: no folder ${folder}")
    endif()
    list(APPEND vitrine_guest_packages ${folder})
endforeach()
# the Mesa for Flatpak apps' (kind=flatpak), whose patches are guest/mesa's
# and its own
list(APPEND vitrine_guest_packages flatpak)
list(REMOVE_DUPLICATES vitrine_guest_packages)
# the installer and the agent keep their modes
install(DIRECTORY ${vitrine_guest_packages} DESTINATION ${VITRINE_GUEST_DESTINATION}
    USE_SOURCE_PERMISSIONS)
# the nested desktop session's KWin settings, for nested.conf as older guest
# tools shipped it and as this tree does (tests/nested-session.sh), and the
# boot check's lone-frame lead for the guest's own sessions
# (tests/gpu-check-lead.sh), and vitrine's Mesa for Flatpak apps in place of
# Flathub's and back (tests/flatpak-gl.sh), and the guest's clock on the
# host's, its corrections capped (tests/guest-clock.sh), and the installer's
# move of a guest's KDE Frameworks to the medium's release (tests/kf-move.sh)
# and its choice of the Intel media driver (tests/media-driver.sh), and its
# version locks, the tools' own package's too (tests/locks.sh), and
# vitrine's published builds in place of builds here (tests/published.sh),
# and the nested KWin's socket under the name the session gives the
# clipboard and the stats overlay (tests/nested-socket.sh)
if(BUILD_TESTING)
    add_test(NAME nestedsession COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/nested-session.sh)
    add_test(NAME gpuchecklead COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu-check-lead.sh)
    add_test(NAME flatpakgl COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/flatpak-gl.sh)
    add_test(NAME guestclock COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/guest-clock.sh)
    add_test(NAME kfmove COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/kf-move.sh)
    add_test(NAME mediadriver COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/media-driver.sh)
    add_test(NAME guestlocks COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/locks.sh)
    add_test(NAME publishedbuilds COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/published.sh)
    add_test(NAME nestedsocket COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/nested-socket.sh)
endif()
