# SPDX-License-Identifier: GPL-3.0-or-later AND MIT
# This file, usage, vcpkg.json and the three .diff files are copied from vcpkg's
# builtin port, ports/rtlsdr at the manifest baseline, vcpkg commit
# 9eec002df1cd109f8f104cd966a763daf9751489; Copyright (c) Microsoft Corporation,
# MIT license in vcpkg-ports/LICENSE-vcpkg.txt. dsd-neo's changes (the source
# pin, the rebased .diff files, the patch series below and these comments) are
# GPL-3.0-or-later.
# Overlay of vcpkg's builtin rtlsdr port (stuck at 2.0.2, which predates the
# RTL-SDR Blog V4 Lite). Pinned to the arancormonk/rtl-sdr mirror at the same
# commit as RTL_SDR_SHA in tools/ci-dependency-pins.env: osmocom v2.0.3, the
# first release with RTL-SDR Blog V4 and V4 Lite (R828D/R828S) support.
# dependencies.diff/library-linkage.diff/tools.diff are vcpkg's port patches
# rebased onto that snapshot (the builtin ones no longer apply cleanly).
# Drop this overlay only once the builtin port ships >= 2.0.3 and the dsd-neo
# patch series below can be applied there (or no longer needs applying): an
# unpatched 2.0.3 lacks the release fixes, and the release checks refuse it.
# See docs/supply-chain-guardrails.md for the refresh process.

# dsd-neo's librtlsdr patches, the files the Android app's vendored copy
# carries (tools/usb_dependency_patches.sh), applied after vcpkg's own. vcpkg
# keys its binary cache on this port's own files, so the series digest is
# recorded here, which makes a patch change a new cache key.
# tools/check_vcpkg_overlay_pins.sh (guardrails CI and pre-push) fails while the
# digest is stale and --fix records the new one; the check below only runs when
# the cache misses, since a hit reuses the old build.
set(DSD_NEO_PATCH_SERIES
    0002-librtlsdr-check-async-buffer-allocation.patch
    0003-librtlsdr-account-for-every-transfer.patch
    0004-librtlsdr-bound-the-transfer-drain.patch
    0007-librtlsdr-record-an-r82xx-register-once-written.patch
    0008-librtlsdr-repeat-a-refused-tuner-power-down.patch
)
set(DSD_NEO_PATCH_SERIES_SHA256
    152ca588d9b0b2972f8c071ae38d41e4d72f4be51ec1dabf2f1c70767bb44486
)
set(dsd_neo_patches "")
set(dsd_neo_series_text "")
foreach(name IN LISTS DSD_NEO_PATCH_SERIES)
    set(path
        "${CMAKE_CURRENT_LIST_DIR}/../../android/third_party/patches/${name}"
    )
    file(READ "${path}" text)
    string(APPEND dsd_neo_series_text "${text}")
    list(APPEND dsd_neo_patches "${path}")
endforeach()
string(SHA256 dsd_neo_series_sha256 "${dsd_neo_series_text}")
if(NOT dsd_neo_series_sha256 STREQUAL DSD_NEO_PATCH_SERIES_SHA256)
    message(
        FATAL_ERROR
        "The librtlsdr patch series changed (SHA256 ${dsd_neo_series_sha256}); "
        "run tools/check_vcpkg_overlay_pins.sh --fix"
    )
endif()

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO arancormonk/rtl-sdr
    REF 797f8143266d983c56d8f35d2d442527529dd8a5
    SHA512 7a5885ea217dd848eb9a7eec97c1e55e3ca6e2a2163971237d95e55e2ab9ef957b8f7c7f91b35b5410fd68d8e54d3868ff48bd016a3d675ba9a41e85b144f2de
    PATCHES
        dependencies.diff
        library-linkage.diff
        tools.diff
        ${dsd_neo_patches}
)

vcpkg_check_features(OUT_FEATURE_OPTIONS options
    FEATURES
        tools   BUILD_TOOLS
)

vcpkg_find_acquire_program(PKGCONFIG)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        ${options}
        "-DPKG_CONFIG_EXECUTABLE=${PKGCONFIG}"
        "-DCMAKE_REQUIRE_FIND_PACKAGE_PkgConfig=1"
        "-DCMAKE_DISABLE_FIND_PACKAGE_Git=1"
    OPTIONS_DEBUG
        -DBUILD_TOOLS=OFF
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/rtlsdr)
vcpkg_copy_pdbs()
vcpkg_fixup_pkgconfig()

if(VCPKG_TARGET_IS_WINDOWS AND VCPKG_LIBRARY_LINKAGE STREQUAL "static")
    vcpkg_replace_string("${CURRENT_PACKAGES_DIR}/lib/pkgconfig/librtlsdr.pc" " -lrtlsdr" " -lrtlsdr_static")
    if(NOT VCPKG_BUILD_TYPE)
        vcpkg_replace_string("${CURRENT_PACKAGES_DIR}/debug/lib/pkgconfig/librtlsdr.pc" " -lrtlsdr" " -lrtlsdr_static")
    endif()
endif()

if("tools" IN_LIST FEATURES)
    vcpkg_copy_tools(TOOL_NAMES rtl_adsb rtl_biast rtl_eeprom rtl_fm rtl_power rtl_sdr rtl_tcp rtl_test  AUTO_CLEAN)
endif()

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")

file(
    INSTALL "${CURRENT_PORT_DIR}/usage"
    DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}"
)
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/COPYING")
