# Android app shell: Qt Quick UI + JNI lifecycle glue around the engine.
# Built only for ANDROID with DSD_ENABLE_QT_UI=ON (see the root CMakeLists).

# Release packages leave out Qt's QML debugger plugins by CMAKE_BUILD_TYPE (below), which a
# multi-config generator leaves empty: its --config Release APK would keep them.
get_property(
    _dsd_android_multi_config
    GLOBAL
    PROPERTY GENERATOR_IS_MULTI_CONFIG
)
if(_dsd_android_multi_config)
    message(
        FATAL_ERROR
        "The Android app is packaged with a single-configuration generator (Ninja, as android-ci uses with the android-app preset) and CMAKE_BUILD_TYPE; ${CMAKE_GENERATOR} would keep Qt's QML debugger plugins in a release APK."
    )
endif()

find_package(
    Qt6
    REQUIRED
    COMPONENTS Core Gui Qml Quick QuickControls2 QuickDialogs2
)

qt_policy(SET QTP0002 NEW)

qt_add_executable(
    dsd-neo-app
    main.cpp
    decoder_host_android.cpp
    decoder_host_android_documents.cpp
    decoder_host_android_files.cpp
    decoder_host_android_imports.cpp
    decoder_host_android_lifecycle.cpp
    decoder_host_android_recordings.cpp
    decoder_host_android_sign_in.cpp
    display_scale.cpp
    dsdneo_jni.cpp
    presentation_scale.cpp
    session_objects.cpp
    start_argv.cpp
    teardown_receiver.cpp
)

set_target_properties(dsd-neo-app PROPERTIES AUTOMOC ON)

# Qt's QML debugger and profiler back ends (the qmltooling plugins) serve only a debugging
# session that a debug build opens; nothing in the app loads them. Release packages leave
# them out, debug packages keep them. androiddeployqt deploys the plugins this command
# selects, and it takes the same configurations as release that Qt's own deployment does.
if(CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo|MinSizeRel)$")
    qt_import_plugins(dsd-neo-app EXCLUDE_BY_TYPE qmltooling)
endif()

# display_scale.cpp re-announces the display density Qt's Android plugin changes without an event; no
# public API raises those events, so it uses Qt's platform API.
find_package(Qt6 REQUIRED COMPONENTS GuiPrivate)

# The Kotlin service binds to this same library, so the service and the UI share one
# instance of the engine's globals (ground rule 4: one decoder per process).
target_link_libraries(
    dsd-neo-app
    PRIVATE
        dsd-neo_warnings
        dsd-neo_ui_qt
        dsd-neo_engine
        dsd-neo_feature_rtlsdr
        dsd-neo_feature_codec2
        Qt6::GuiPrivate
        ${LIBS}
        log
)

# The host rejects NaN and infinite densities, ratios and font sizes (presentation_scale.cpp): keep IEEE
# semantics under the global fast-math option, as dsd-neo_ui_qt does.
target_compile_options(dsd-neo-app PRIVATE -fno-fast-math)

target_include_directories(dsd-neo-app SYSTEM PRIVATE ${_PUBLIC_INCLUDES})
target_include_directories(dsd-neo-app PRIVATE "${PROJECT_SOURCE_DIR}/include")

# Statically linked third-party code (OpenSSL, libsndfile, ...) must not export its
# symbols into the app process.
target_link_options(dsd-neo-app PRIVATE "-Wl,--exclude-libs,ALL")

# 16 KB LOAD alignment is a Play requirement for targetSdk 35+. NDK r28+ does this by
# default; r27 (the NDK Qt 6.11 is qualified with) needs it spelled out.
target_link_options(dsd-neo-app PRIVATE "-Wl,-z,max-page-size=16384")

# Every shipped asset carries the license/notice set (docs/release-assets-checklist.md),
# and androiddeployqt packages nothing but QT_ANDROID_PACKAGE_SOURCE_DIR. So point that at
# a staged copy in the build tree and add the license files under assets/, which Gradle
# packages into the APK. Staging runs on every build rather than at configure time, so
# edits to android/package/ still reach the APK without re-running CMake.
set(dsd_neo_android_package_dir "${CMAKE_CURRENT_BINARY_DIR}/package")

# The app links vcpkg's static libraries (vcpkg-triplets/arm64-android-static.cmake), so the
# package carries the copyright file each port installs.
if(NOT DEFINED VCPKG_INSTALLED_DIR OR NOT DEFINED VCPKG_TARGET_TRIPLET)
    message(
        FATAL_ERROR
        "The Android app is built with vcpkg (the android-app preset): its package carries the notices of the libraries vcpkg installs"
    )
endif()
set(dsd_neo_vcpkg_share_dir
    "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share"
)

# The directions to the source of the Qt this APK carries, as the release publishes them beside
# every APK, written by the same tool from the build's own Qt kit: the archives of its
# version and the Public Suffix List's source at the commit its SBOM names. The qt record's
# android_release map stages this file into the APK, where the licences screen lists it.
# They also say where the source and build scripts of this APK are: android-ci passes the
# repository at the commit it builds, as the published copy names it.
set(DSD_ANDROID_SOURCE_URL
    ""
    CACHE STRING
    "Where the source and build scripts of this APK are, at the revision it is built from"
)
if(DSD_ANDROID_SOURCE_URL)
    set(dsd_neo_source "${DSD_ANDROID_SOURCE_URL}")
else()
    set(dsd_neo_source
        "https://github.com/arancormonk/dsd-neo (this APK was built locally, and the revision it was built from is not recorded)"
    )
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
get_filename_component(dsd_neo_qt_kit "${Qt6Core_DIR}/../../.." ABSOLUTE)
file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/qt-source")
execute_process(
    COMMAND
        ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tools/qt_source_directions.py directions
        --qt-version "${Qt6Core_VERSION}" --qt-kit "${dsd_neo_qt_kit}" --system
        android --package "this app" --dsd-source "${dsd_neo_source}" --output
        "${PROJECT_BINARY_DIR}/qt-source/qt-source.txt"
    COMMAND_ERROR_IS_FATAL ANY
)
# Written at configure time, so a change to the tool or to the kit's files it reads
# configures again.
set_property(
    DIRECTORY
    APPEND
    PROPERTY
        CMAKE_CONFIGURE_DEPENDS
            "${PROJECT_SOURCE_DIR}/tools/qt_source_directions.py"
            "${dsd_neo_qt_kit}/mkspecs/qconfig.pri"
            "${dsd_neo_qt_kit}/sbom/qtbase-${Qt6Core_VERSION}.spdx.json"
            "${dsd_neo_qt_kit}/sbom/qtdeclarative-${Qt6Core_VERSION}.spdx.json"
            "${dsd_neo_qt_kit}/sbom/qtsvg-${Qt6Core_VERSION}.spdx.json"
)

# Stage once at configure time as well, so the directory androiddeployqt is pointed at
# already exists when Qt writes the deployment settings.
execute_process(
    COMMAND
        ${CMAKE_COMMAND} -DREPO_DIR=${PROJECT_SOURCE_DIR}
        -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/package
        -DBUILD_DIR=${PROJECT_BINARY_DIR}
        -DMBELIB_NOTICE_DIR=${DSD_MBELIB_NOTICE_DIR}
        -DVCPKG_SHARE_DIR=${dsd_neo_vcpkg_share_dir}
        -DSTAGE_DIR=${dsd_neo_android_package_dir} -P
        ${PROJECT_SOURCE_DIR}/cmake/stage_android_package.cmake
    COMMAND_ERROR_IS_FATAL ANY
)

add_custom_target(
    dsd-neo-app_stage_package
    COMMAND
        ${CMAKE_COMMAND} -DREPO_DIR=${PROJECT_SOURCE_DIR}
        -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/package
        -DBUILD_DIR=${PROJECT_BINARY_DIR}
        -DMBELIB_NOTICE_DIR=${DSD_MBELIB_NOTICE_DIR}
        -DVCPKG_SHARE_DIR=${dsd_neo_vcpkg_share_dir}
        -DSTAGE_DIR=${dsd_neo_android_package_dir} -P
        ${PROJECT_SOURCE_DIR}/cmake/stage_android_package.cmake
    COMMENT "Staging the Android package source with license files"
    VERBATIM
)

add_dependencies(dsd-neo-app dsd-neo-app_stage_package)

# Qt's APK rule depends on the app library and on the staged files, and the build looks at
# those before the step above updates them: an edit under package/ then reached the APK only
# on the second build. So the library is linked again when a file there changes, or when the
# list of them does, which is what a deletion changes.
string(
    REGEX REPLACE "([][*?])"
    "[\\1]"
    dsd_neo_android_package_pattern
    "${CMAKE_CURRENT_SOURCE_DIR}/package"
)
file(
    GLOB_RECURSE dsd_neo_android_package_files
    CONFIGURE_DEPENDS
    LIST_DIRECTORIES false
    "${dsd_neo_android_package_pattern}/*"
)
list(JOIN dsd_neo_android_package_files "\n" dsd_neo_android_package_list)
set(dsd_neo_android_package_stamp
    "${CMAKE_CURRENT_BINARY_DIR}/package-files.txt"
)
file(
    CONFIGURE
    OUTPUT "${dsd_neo_android_package_stamp}"
    CONTENT "${dsd_neo_android_package_list}\n"
    @ONLY
)
set_property(
    TARGET dsd-neo-app
    APPEND
    PROPERTY
        LINK_DEPENDS
            ${dsd_neo_android_package_files}
            "${dsd_neo_android_package_stamp}"
)

set_property(
    TARGET dsd-neo-app
    PROPERTY QT_ANDROID_PACKAGE_SOURCE_DIR "${dsd_neo_android_package_dir}"
)
set_property(TARGET dsd-neo-app PROPERTY QT_ANDROID_MIN_SDK_VERSION 29)

# The app's package name, which build.gradle also takes as its namespace. AGP
# ignores a package attribute in the source manifest (and warns about it), so
# androiddeployqt reads the name from here instead.
set_property(
    TARGET dsd-neo-app
    PROPERTY QT_ANDROID_PACKAGE_NAME "io.github.arancormonk.dsdneo"
)

# The UI's QML ships as plain qt_add_resources from src/ui/qt (no qt_add_qml_module),
# and this directory has no .qml files of its own — androiddeployqt's default scan
# root. Point qmlimportscanner at the real QML sources, or it sees no imports and
# packages no QML plugins (QtQuick.Dialogs' among them: the wizard would fail to
# load and the app would die on launch).
set_property(
    TARGET dsd-neo-app
    PROPERTY QT_QML_ROOT_PATH "${PROJECT_SOURCE_DIR}/src/ui/qt/qml"
)
set_property(TARGET dsd-neo-app PROPERTY QT_ANDROID_TARGET_SDK_VERSION 36)
# Pinned rather than whichever platform is installed newest: the manifest's
# configChanges uses assetsPaths, which aapt2 knows only from android-36 (#782).
# CI installs this platform from ANDROID_COMPILE_SDK in tools/ci-dependency-pins.env;
# launch_policy in tests/android/run_jvm_tests.py keeps the two equal, and equal to
# the platform the configChanges list was audited for (AUDITED_COMPILE_SDK).
set_property(TARGET dsd-neo-app PROPERTY QT_ANDROID_COMPILE_SDK_VERSION 36)

# Without these two androiddeployqt substitutes the CMake target name into
# android:label and drops android:icon outright, so the app installs as
# "dsd-neo-app" with the stock Android robot. Both are resource references
# resolved out of android/package/res.
set_property(TARGET dsd-neo-app PROPERTY QT_ANDROID_APP_NAME "@string/app_name")
set_property(
    TARGET dsd-neo-app
    PROPERTY QT_ANDROID_APP_ICON "@mipmap/ic_launcher"
)

# The CLI banner and the terminal UI header both print GIT_TAG (set in the root
# CMakeLists), but the Qt UI shows no version at all, so android:versionName is
# the app's only version surface. Use the same string, so a nightly APK
# identifies itself the way a nightly desktop build does. Android's versionName
# carries no "v" prefix, and on a tag GIT_TAG is exactly "vX.Y.Z", so this
# resolves to plain PROJECT_VERSION for releases and for git-less tarballs.
string(REGEX REPLACE "^v" "" dsd_neo_android_version_name "${GIT_TAG}")
set_property(
    TARGET dsd-neo-app
    PROPERTY QT_ANDROID_VERSION_NAME "${dsd_neo_android_version_name}"
)

# Android compares version codes, not names, so the hardcoded 1 this replaces
# made every build look like the same release and blocked upgrade installs.
#
# PROJECT_VERSION alone is not enough either: it only moves at release time and
# the tag sits on the bump commit itself, so every nightly in a release window
# would carry the same code as the release it follows. Scale the release code up
# and add git describe's commit distance - tagged builds stay round, nightlies
# increment, and the next release clears every nightly before it.
#
# Minor and patch are assumed to stay below 100 and a release window below 1000
# commits. The scheme tops out at major version 210, against the platform's
# 2100000000 ceiling.
if(GIT_TAG MATCHES "^v[0-9]+\\.[0-9]+\\.[0-9]+-([0-9]+)-g[0-9a-f]+$")
    set(dsd_neo_android_commit_distance "${CMAKE_MATCH_1}")
else()
    # A tag, or a tarball with no git metadata: this is the release itself.
    set(dsd_neo_android_commit_distance 0)
endif()

if(dsd_neo_android_commit_distance GREATER 999)
    message(
        FATAL_ERROR
        "${dsd_neo_android_commit_distance} commits since the last release tag "
        "overflows the Android version code's nightly field. Cut a release, or "
        "widen the multiplier below and in the android-ci launcher-identity check."
    )
endif()

math(
    EXPR dsd_neo_android_version_code
    "(${PROJECT_VERSION_MAJOR} * 10000 + ${PROJECT_VERSION_MINOR} * 100 + ${PROJECT_VERSION_PATCH}) * 1000 + ${dsd_neo_android_commit_distance}"
)
set_property(
    TARGET dsd-neo-app
    PROPERTY QT_ANDROID_VERSION_CODE "${dsd_neo_android_version_code}"
)
set_property(TARGET dsd-neo-app PROPERTY QT_ANDROID_ABIS "arm64-v8a")

# #782: once super.onCreate() starts Qt's main(), nothing in the app may add, remove or reallocate an environment
# entry: on bionic an added variable can free the environ array under another thread's getenv(). Semgrep keeps the
# writers out of our sources; this refuses a library that imports one from anywhere, vendored and static dependencies
# included (ANDROID_LINK_ENV_WRITERS_* test the check itself on the host).
add_custom_command(
    TARGET dsd-neo-app
    POST_BUILD
    COMMAND
        ${CMAKE_COMMAND} "-DNM=${CMAKE_NM}"
        "-DLIBRARY=$<TARGET_FILE:dsd-neo-app>" -P
        "${PROJECT_SOURCE_DIR}/cmake/check_no_environment_writers.cmake"
    COMMENT "Checking that the app library imports no environment writer"
    VERBATIM
)
