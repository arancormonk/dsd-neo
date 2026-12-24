# SPDX-License-Identifier: GPL-3.0-or-later
# Pinned for reproducible Windows/vcpkg builds. See docs/supply-chain-guardrails.md
# for the refresh process.
vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO arancormonk/codec2
    REF 8445b53a14c9b19a7f847acfe0c9a38f51a8d555
    SHA512 895d3c7e5378b425a56f87bb7c482d2b6ec3fc328f55f03e24f6662bf90212629077760f7a44ab9347984b701ca65e455e332ef7463a96cbf0cd71813b848c76
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        -DUNITTEST=OFF
        -DLPCNET=OFF
        -DCODEC2_BUILD_PROGRAMS=OFF
        -DCODEC2_BUILD_DEMOS=OFF
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/${PORT})
vcpkg_fixup_pkgconfig()

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/share")

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/COPYING")
