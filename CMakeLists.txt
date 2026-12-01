cmake_minimum_required(VERSION 3.16)
project(CopperDownloadManager VERSION 1.0.1 LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Single-source version. tools/check_version_consistency.py verifies that
# app.rc, the Inno Setup script and the THIRD-PARTY notices all agree with
# this PROJECT_VERSION, so bumping the release version is a one-line change
# here plus those (tool-checked) mirror updates.
# ---------------------------------------------------------------------------
configure_file("${CMAKE_SOURCE_DIR}/cmake/copper_version.h.in"
               "${CMAKE_CURRENT_BINARY_DIR}/include/copper_version.h" @ONLY)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/Zc:__cplusplus /permissive- /MP)
    add_definitions(-D_SILENCE_ALL_CXX17_DEPRECATION_WARNINGS)
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

# Qt 6.6-6.9's FindWrapOpenGL.cmake falls back to a literal "-framework AGL"
# when find_library(AGL) fails. Apple removed the AGL framework from the
# macOS SDK (14+ / Xcode 15+), so that fallback breaks linking on modern
# SDKs ("ld: framework 'AGL' not found"). Pre-create the WrapOpenGL::WrapOpenGL
# target so Qt's module takes its early-return path and uses OpenGL directly.
if(APPLE AND NOT TARGET WrapOpenGL::WrapOpenGL)
    find_package(OpenGL QUIET)
    if(OpenGL_FOUND)
        add_library(WrapOpenGL::WrapOpenGL INTERFACE IMPORTED)
        set(_fincept_ogl_path "")
        if(TARGET OpenGL::GL)
            get_target_property(_fincept_ogl_loc OpenGL::GL IMPORTED_LOCATION)
            if(_fincept_ogl_loc AND NOT _fincept_ogl_loc MATCHES "/([^/]+)\\.framework$")
                get_filename_component(_fincept_ogl_path "${_fincept_ogl_loc}" DIRECTORY)
            endif()
        endif()
        if(NOT _fincept_ogl_path)
            set(_fincept_ogl_path "-framework OpenGL")
        endif()
        target_link_libraries(WrapOpenGL::WrapOpenGL INTERFACE "${_fincept_ogl_path}")
        set(WrapOpenGL_FOUND ON)
    endif()
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Widgets Network Sql Gui)
# Optional: the Linguist tools compile the .ts catalogs. When absent the app
# still builds and simply runs in English.
find_package(Qt6 COMPONENTS LinguistTools QUIET)

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(LIBTORRENT QUIET libtorrent-rasterbar)
endif()

if(LIBTORRENT_FOUND)
    include_directories(${LIBTORRENT_INCLUDE_DIRS})
    add_definitions(-DHAVE_LIBTORRENT)
    message(STATUS "libtorrent found - torrent support enabled")
else()
    message(STATUS "libtorrent not found - torrent support disabled (using aria2c)")
endif()

if(WIN32)
    add_definitions(-DPLATFORM_WINDOWS)
    enable_language(RC)
elseif(APPLE)
    add_definitions(-DPLATFORM_MACOS)
else()
    add_definitions(-DPLATFORM_LINUX)
endif()

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE HEADERS CONFIGURE_DEPENDS "include/*.h")

set(RESOURCE_FILES resources.qrc)

set(ALL_SOURCES main.cpp ${SOURCES} ${HEADERS} ${RESOURCE_FILES})

if(WIN32)
    # The version/icon resource is compiled from a copy inside the build tree
    # rather than the source tree. The build and source trees can sit under a
    # path containing spaces (e.g. "C:\...\Copper Download Manager\..."), and
    # MinGW windres re-tokenizes "-I <path with spaces>" into broken flag words
    # when it forwards them to its cc1 preprocessor - even when quoted. app.rc
    # has no #include directives (all values are literals), so it needs no
    # include dirs at all. We therefore invoke windres DIRECTLY from a custom
    # command with no include flags, producing a plain object file that is
    # linked into the executable. This is robust regardless of spaces in the
    # source or binary path.
    set(RESRC_DIR "${CMAKE_BINARY_DIR}/_resrc")
    set(RESRC_RC "${RESRC_DIR}/app.rc")
    set(RESRC_OBJ "${RESRC_DIR}/app.rc.o")
    configure_file("${CMAKE_SOURCE_DIR}/app.rc" "${RESRC_RC}" COPYONLY)
    file(COPY "${CMAKE_SOURCE_DIR}/Assets/app.ico" DESTINATION "${RESRC_DIR}/Assets")

    # Version-tree normalization. GNU windres (binutils 2.39 and some newer
    # MinGW trees) emits the RT_VERSION subtree with a SECOND-LEVEL *named*
    # entry whose name string is "VS_VERSION_INFO"; Windows' version API
    # requires a numeric language-id entry there. Windres' own object is
    # therefore linked with a tree Windows cannot read, and every version
    # reader (Explorer, PowerShell, GetFileVersionInfo) reports an empty
    # version. tools/fix_version_resource.py converts that entry to id 1 in
    # place and is deliberately a no-op when the tree is already correct, so
    # it is safe for both broken and fixed windres versions.
    # Python must actually be runnable: some Windows installs expose a Windows
    # Store "python3.exe" app-execution alias that find_program picks up but that
    # fails with "The system cannot find the file specified" when executed. Prefer
    # a real interpreter and validate each candidate at configure time.
    set(PYTHON_CANDIDATES python python3 py)
    foreach(_copper_py_name IN LISTS PYTHON_CANDIDATES)
        find_program(RC_FIXER_PYTHON NAMES ${_copper_py_name})
        if(RC_FIXER_PYTHON)
            execute_process(COMMAND "${RC_FIXER_PYTHON}" -c "pass"
                            RESULT_VARIABLE _copper_py_result OUTPUT_QUIET ERROR_QUIET)
            if(_copper_py_result EQUAL 0)
                message(STATUS "A runnable Python interpreter found: ${RC_FIXER_PYTHON}")
                break()
            endif()
            message(STATUS "Ignoring non-runnable Python candidate: ${RC_FIXER_PYTHON}")
            unset(RC_FIXER_PYTHON CACHE)
        endif()
    endforeach()
    if(NOT RC_FIXER_PYTHON)
        message(FATAL_ERROR "A runnable Python is required to post-process the windres version resource; install Python or add it to PATH")
    endif()
    add_custom_command(
        OUTPUT "${RESRC_OBJ}"
        COMMAND ${CMAKE_RC_COMPILER} -O coff "${RESRC_RC}" -o "${RESRC_OBJ}"
        COMMAND "${RC_FIXER_PYTHON}" "${CMAKE_SOURCE_DIR}/tools/fix_version_resource.py" "${RESRC_OBJ}"
        DEPENDS "${RESRC_RC}" "${CMAKE_SOURCE_DIR}/tools/fix_version_resource.py"
        COMMENT "Compiling Windows resource (windres + version-tree fix)"
        VERBATIM
    )
    list(APPEND ALL_SOURCES "${RESRC_OBJ}")
    # Keep a reference to the resource for the target dependency/order below.
    set(COPPER_WINRES_OBJ "${RESRC_OBJ}")
endif()

if(APPLE)
    set(MACOSX_BUNDLE_ICON_FILE app.ico)
    set(APP_ICON "${CMAKE_SOURCE_DIR}/Assets/app.ico")
    set_source_files_properties(${APP_ICON} PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources"
    )
    add_executable(${PROJECT_NAME} MACOSX_BUNDLE ${ALL_SOURCES} ${APP_ICON})
    set_target_properties(${PROJECT_NAME} PROPERTIES
        MACOSX_BUNDLE_BUNDLE_NAME "Copper Download Manager"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.copper.downloadmanager"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_SOURCE_DIR}/Info.plist.in"
    )
else()
    add_executable(${PROJECT_NAME} ${ALL_SOURCES})
endif()

# Project include dirs and the LOG_DIR define are for C++ sources only.
# GNU windres re-tokenizes arguments and does not honor quotes, so passing a
# path containing spaces (as in ".../Copper Download Manager/...") to the
# resource compiler breaks preprocessing ("fatal error: Manager/include/db").
# Guard them with $<COMPILE_LANGUAGE:RESOURCE> so the RC step receives none.
target_include_directories(${PROJECT_NAME} PRIVATE
    "$<$<NOT:$<COMPILE_LANGUAGE:RC>>:${CMAKE_SOURCE_DIR}/include>"
    "$<$<NOT:$<COMPILE_LANGUAGE:RC>>:${CMAKE_SOURCE_DIR}/include/core>"
    "$<$<NOT:$<COMPILE_LANGUAGE:RC>>:${CMAKE_SOURCE_DIR}/include/ui>"
    "$<$<NOT:$<COMPILE_LANGUAGE:RC>>:${CMAKE_SOURCE_DIR}/include/utils>"
    "$<$<NOT:$<COMPILE_LANGUAGE:RC>>:${CMAKE_SOURCE_DIR}/include/torrent>"
    "$<$<NOT:$<COMPILE_LANGUAGE:RC>>:${CMAKE_SOURCE_DIR}/include/db>"
    "$<$<NOT:$<COMPILE_LANGUAGE:RC>>:${CMAKE_CURRENT_BINARY_DIR}/include>"
)
target_link_libraries(${PROJECT_NAME} Qt6::Core Qt6::Widgets Qt6::Network Qt6::Sql Qt6::Gui)

if(LIBTORRENT_FOUND)
    target_link_libraries(${PROJECT_NAME} ${LIBTORRENT_LIBRARIES})
endif()

if(WIN32)
    target_link_libraries(${PROJECT_NAME} ws2_32 shell32)
    # Link as a GUI application (subsystem 2) for ALL Windows compilers, not
    # only MSVC. Without this, MinGW builds the executable as a console app
    # (subsystem 3), which opens an unwanted log/terminal window on launch
    # displaying qDebug() output.
    set_target_properties(${PROJECT_NAME} PROPERTIES WIN32_EXECUTABLE TRUE)
endif()

if(UNIX AND NOT APPLE)
    target_link_libraries(${PROJECT_NAME} pthread)
endif()

# Native messaging host: small Qt Core console executable spawned by the browser
# to forward extension requests to the desktop app over the named pipe. It must
# link Core only (no Widgets/GUI) and stay a console subsystem app so stdin/stdout
# native messaging works when the browser launches it.
add_executable(copper_native_host nativehost/main.cpp)
set_target_properties(copper_native_host PROPERTIES
    WIN32_EXECUTABLE FALSE
)
target_include_directories(copper_native_host PRIVATE "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(copper_native_host Qt6::Core Qt6::Network)
if(WIN32)
    target_link_libraries(copper_native_host ws2_32)
endif()

# Ship the host next to the app exe and into the deploy folder.
if(WIN32)
    # Deployment target varies by build type: Debug builds land in the repo
    # "debug/<version>" folder, Release builds keep installer/release/<version>.
    # windeployqt flags follow the same split. The installed Qt for MinGW ships
    # only release runtime DLLs, so the Debug deploy reuses them (the app itself
    # still compiles with -O0 -g and active asserts).
    # windeployqt also copies Qt's own translations (qtbase_*.qm) into the
    # deploy folder's translations/ subdir, so standard dialogs (QFileDialog,
    # message-box buttons, ...) are localised too.
    set(DEPLOY_DIR "${CMAKE_SOURCE_DIR}/installer/release/${PROJECT_VERSION}")
    set(DEPLOY_FLAGS --release --no-opengl-sw)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        set(DEPLOY_DIR "${CMAKE_SOURCE_DIR}/debug/${PROJECT_VERSION}")
        set(DEPLOY_FLAGS --no-opengl-sw)
    endif()
    add_custom_command(TARGET copper_native_host POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:copper_native_host>" "${DEPLOY_DIR}/"
        COMMENT "Deploying native messaging host to ${DEPLOY_DIR}/"
    )
endif()

install(TARGETS copper_native_host RUNTIME DESTINATION bin)

install(TARGETS ${PROJECT_NAME}
    BUNDLE DESTINATION .
    RUNTIME DESTINATION bin
)

# ---------------------------------------------------------------------------
# Translations. The .ts catalogs are compiled to .qm and embedded in the
# executable as ":/translations/copper_<code>.qm", so every packaging format
# (portable zip, .deb, .dmg) ships translations with no separate deploy step.
# Skipped gracefully when the Qt Linguist tools are not installed.
# ---------------------------------------------------------------------------
set(COPPER_TS_FILES
    "${CMAKE_SOURCE_DIR}/translations/copper_en.ts"
    "${CMAKE_SOURCE_DIR}/translations/copper_fr.ts"
    "${CMAKE_SOURCE_DIR}/translations/copper_ar.ts"
    "${CMAKE_SOURCE_DIR}/translations/copper_es.ts"
    "${CMAKE_SOURCE_DIR}/translations/copper_pt_BR.ts"
)
if(TARGET Qt6::lrelease AND TARGET Qt6::rcc)
    # lrelease compiles each .ts to a .qm; rcc then embeds them under the
    # /translations resource prefix. We drive these tools directly instead of
    # using qt_add_translations() because that macro feeds the generated
    # resource back into the lupdate project's SOURCES genex, which CMake
    # rejects as "Evaluation file written multiple times with different
    # content" (and it mishandles absolute paths containing spaces, as in this
    # project's directory name).
    set(_copper_qm_dir "${CMAKE_CURRENT_BINARY_DIR}/translations")
    set(_copper_qm_files "")
    set(_copper_qrc_content "<!DOCTYPE RCC><RCC version=\"1.0\">\n<qresource prefix=\"/translations\">\n")
    foreach(_ts_file IN LISTS COPPER_TS_FILES)
        get_filename_component(_ts_stem "${_ts_file}" NAME_WE)
        set(_qm_file "${_copper_qm_dir}/${_ts_stem}.qm")
        add_custom_command(
            OUTPUT "${_qm_file}"
            COMMAND Qt6::lrelease "${_ts_file}" -qm "${_qm_file}"
            DEPENDS "${_ts_file}"
            COMMENT "Compiling translation ${_ts_stem}.qm"
            VERBATIM
        )
        list(APPEND _copper_qm_files "${_qm_file}")
        string(APPEND _copper_qrc_content "    <file alias=\"${_ts_stem}.qm\">${_qm_file}</file>\n")
    endforeach()
    string(APPEND _copper_qrc_content "</qresource>\n</RCC>\n")
    set(_copper_qrc_file "${CMAKE_CURRENT_BINARY_DIR}/copper_translations.qrc")
    file(WRITE "${_copper_qrc_file}" "${_copper_qrc_content}")

    set(_copper_qrc_cpp "${CMAKE_CURRENT_BINARY_DIR}/qrc_copper_translations.cpp")
    add_custom_command(
        OUTPUT "${_copper_qrc_cpp}"
        COMMAND Qt6::rcc --name copper_translations --output "${_copper_qrc_cpp}" "${_copper_qrc_file}"
        DEPENDS "${_copper_qrc_file}" ${_copper_qm_files}
        COMMENT "Embedding translations into the executable"
        VERBATIM
    )
    target_sources(${PROJECT_NAME} PRIVATE "${_copper_qrc_cpp}")
    message(STATUS "Translations enabled: en, fr, ar, es, pt_BR (embedded)")
else()
    message(STATUS "Qt LinguistTools not found - building English-only")
endif()

if(WIN32)
    find_program(WINDEPLOYQT_EXECUTABLE windeployqt HINTS "${QT_DIR}/../../../bin" "${_qt_bin_dir}")
    if(NOT WINDEPLOYQT_EXECUTABLE)
        set(WINDEPLOYQT_EXECUTABLE "${CMAKE_PREFIX_PATH}/bin/windeployqt.exe")
    endif()

    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${PROJECT_NAME}>" "${DEPLOY_DIR}/"
        COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_SOURCE_DIR}/THIRD-PARTY-NOTICES.txt" "${DEPLOY_DIR}/"
        COMMAND "${WINDEPLOYQT_EXECUTABLE}" ${DEPLOY_FLAGS} --dir "${DEPLOY_DIR}" "$<TARGET_FILE:${PROJECT_NAME}>"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:copper_native_host>" "${DEPLOY_DIR}/"
        COMMAND ${CMAKE_COMMAND} -E remove -f "${DEPLOY_DIR}/sqldrivers/qsqlibase.dll" "${DEPLOY_DIR}/sqldrivers/qsqlmimer.dll" "${DEPLOY_DIR}/sqldrivers/qsqloci.dll" "${DEPLOY_DIR}/sqldrivers/qsqlodbc.dll" "${DEPLOY_DIR}/sqldrivers/qsqlpsql.dll"
        COMMENT "Deploying to ${DEPLOY_DIR}/"
    )
endif()

# ---------------------------------------------------------------------------
# Unit tests (QtTest): dependency-light utilities only, so the binary builds
# without the GUI stack and runs headless (CI + local `ctest`). Kept optional
# so a Qt without the Test module still builds the app.
# ---------------------------------------------------------------------------
option(COPPER_BUILD_TESTS "Build the copper_tests unit-test binary" ON)
if(COPPER_BUILD_TESTS)
    find_package(Qt6 COMPONENTS Test QUIET)
    if(TARGET Qt6::Test)
        add_executable(copper_tests
            tests/unit_tests.cpp
            src/utils/DependencyVerifier.cpp
            src/utils/ApiToken.cpp
            src/utils/NativeMessaging.cpp
            src/utils/UrlDetector.cpp
            src/utils/Logger.cpp
            src/utils/InjectedHeaders.cpp
            src/utils/CapturePreflight.cpp
            src/utils/YtDlpArgs.cpp
            # Headers listed so AUTOMOC runs on Q_OBJECT classes (same rule
            # the main target gets from the HEADERS glob).
            include/utils/DependencyVerifier.h
            include/utils/ApiToken.h
            include/utils/NativeMessaging.h
            include/utils/UrlDetector.h
            include/utils/Logger.h
            include/utils/InjectedHeaders.h
            include/utils/CapturePreflight.h
            include/utils/YtDlpArgs.h
            include/utils/YtDlpJobSpec.h
            resources.qrc
        )
        # Also embed the translation catalogs so the runtime lookup
        # ":/translations/copper_<code>.qm" is exercised by the tests.
        if(DEFINED _copper_qrc_cpp)
            target_sources(copper_tests PRIVATE "${_copper_qrc_cpp}")
        endif()
        target_include_directories(copper_tests PRIVATE
            "${CMAKE_SOURCE_DIR}/include"
            "${CMAKE_SOURCE_DIR}/include/utils"
            "${CMAKE_SOURCE_DIR}/include/core"
            "${CMAKE_CURRENT_BINARY_DIR}/include"
        )
        target_link_libraries(copper_tests Qt6::Core Qt6::Network Qt6::Test)
        if(WIN32)
            target_link_libraries(copper_tests ws2_32)
        endif()
        enable_testing()
        add_test(NAME unit_tests COMMAND copper_tests)
        message(STATUS "Unit tests enabled (copper_tests)")
    else()
        message(STATUS "Qt6 Test module not found - skipping copper_tests")
    endif()
endif()

# ---------------------------------------------------------------------------
# Linux desktop integration (share/application .desktop + hi-res icon)
# ---------------------------------------------------------------------------
if(UNIX AND NOT APPLE)
    install(FILES "${CMAKE_SOURCE_DIR}/installer/linux/copper-download-manager.desktop"
            DESTINATION share/applications)
    install(FILES "${CMAKE_SOURCE_DIR}/Assets/app.png"
            DESTINATION share/icons/hicolor/512x512/apps
            RENAME copper-download-manager.png)
endif()

# ---------------------------------------------------------------------------
# Packaging: CPack. On Linux -> .deb; on macOS -> .dmg (DragNDrop).
# ---------------------------------------------------------------------------

set(CPACK_PACKAGE_NAME "copper-download-manager")
set(CPACK_PACKAGE_VENDOR "Copper")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_CONTACT "Copper Download Manager")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Copper Download Manager - multi-engine download manager with a browser extension")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_SOURCE_DIR}/THIRD-PARTY-NOTICES.txt")

if(UNIX AND NOT APPLE)
    set(CPACK_GENERATOR "DEB")
    # Depends on the same auxiliary binaries the app uses for its engines plus
    # the Qt runtime pieces (base libs + the sqlite Qt Sql driver + GL for
    # rendering). Aux downloads (yt-dlp/aria2/ffmpeg) still run from ~/.copper.
    set(CPACK_DEBIAN_PACKAGE_DEPENDS
        "libqt6core6 (>= 6.2), libqt6gui6 (>= 6.2), libqt6widgets6 (>= 6.2), libqt6network6 (>= 6.2), libqt6sql6 (>= 6.2), qt6-qpa-plugins, libgl1, libegl1, libstdc++6")
    set(CPACK_DEBIAN_PACKAGE_SECTION "net")
    set(CPACK_DEBIAN_PACKAGE_HOMEPAGE
        "https://github.com/MohamedSubarashi/Copper-Download-Manager")
    set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Copper")
elseif(APPLE)
    set(CPACK_GENERATOR "DragNDrop")
    set(CPACK_PACKAGE_ICON "${CMAKE_SOURCE_DIR}/Assets/app.ico")
    set(CPACK_DMG_DS_STORE_SETUP_SCRIPT_DIR "${CMAKE_CURRENT_BINARY_DIR}")
endif()

include(CPack)
