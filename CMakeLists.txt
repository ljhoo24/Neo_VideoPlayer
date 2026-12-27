cmake_minimum_required(VERSION 3.20)

# Prefer an explicit tool path or PATH, with the VS developer shell as fallback.
if(CMAKE_HOST_WIN32 AND CMAKE_GENERATOR STREQUAL "Ninja" AND DEFINED ENV{VSINSTALLDIR})
    find_program(CMAKE_MAKE_PROGRAM NAMES ninja
        PATHS "$ENV{VSINSTALLDIR}/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja")
endif()

project(VideoPlayer
    VERSION   1.0.16
    LANGUAGES CXX
)

include(CTest)

# ================================================================
# C++20
# ================================================================
set(CMAKE_CXX_STANDARD          20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS        OFF)

# Qt MOC / RCC / UIC — must be ON before find_package(Qt...)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

# ================================================================
# Qt 6.5+ (QStyleHints::colorScheme and Qt 6 event APIs are used)
# ================================================================
# Respect Qt6_DIR, Qt6_ROOT and CMAKE_PREFIX_PATH. Otherwise look for
# the newest compatible MSVC kit installed by the Windows Qt installer.
if(DEFINED ENV{QTDIR})
    list(APPEND CMAKE_PREFIX_PATH "$ENV{QTDIR}")
elseif(WIN32 AND MSVC AND NOT CMAKE_PREFIX_PATH AND NOT DEFINED ENV{CMAKE_PREFIX_PATH})
    file(GLOB _qt_kits "C:/Qt/6.*/msvc*_64")
    list(FILTER _qt_kits INCLUDE REGEX "/msvc[0-9]+_64$")
    list(SORT _qt_kits COMPARE NATURAL ORDER DESCENDING)
    list(APPEND CMAKE_PREFIX_PATH ${_qt_kits})
endif()
find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets Sql Network)
message(STATUS "VideoPlayer: using Qt ${Qt6_VERSION}")
set(QT_LIBS Qt6::Widgets Qt6::Sql Qt6::Network)

# ================================================================
# libmpv
#
# On Windows: download the dev package from
#   https://sourceforge.net/projects/mpv-player-windows/files/libmpv/
# then unzip to e.g. C:/tools/mpv-dev-x86_64  (the default below).
#
# Override via cmake -DMPV_ROOT=<your-path>
# ================================================================
if(NOT DEFINED MPV_ROOT)
    if(DEFINED ENV{MPV_ROOT})
        set(MPV_ROOT "$ENV{MPV_ROOT}" CACHE PATH "Root directory of the libmpv dev package")
    elseif(WIN32)
        set(MPV_ROOT "C:/tools/mpv-dev-x86_64"
            CACHE PATH "Root directory of the libmpv dev package")
    else()
        set(MPV_ROOT "/usr/local"
            CACHE PATH "Root directory of the libmpv dev package")
    endif()
endif()

find_path(MPV_INCLUDE_DIR
    NAMES mpv/client.h
    HINTS "${MPV_ROOT}/include"
    PATHS "/usr/include" "/usr/local/include"
    REQUIRED
)

# The shinchiro dev build ships mpv.lib (generated from libmpv-2.dll)
find_library(MPV_LIBRARY
    NAMES mpv libmpv
    HINTS "${MPV_ROOT}" "${MPV_ROOT}/lib" "${MPV_ROOT}/lib/x64"
    PATHS "/usr/lib" "/usr/local/lib"
    REQUIRED
)

message(STATUS "mpv include : ${MPV_INCLUDE_DIR}")
message(STATUS "mpv library : ${MPV_LIBRARY}")

# ================================================================
# Target
# ================================================================
set(SOURCES
    VideoPlayer/main.cpp
    VideoPlayer/MainWindow.cpp
    VideoPlayer/DatabaseManager.cpp
    VideoPlayer/MainWindowImport.cpp
    VideoPlayer/MainWindowLibrary.cpp
    VideoPlayer/LibraryLinks.cpp
    VideoPlayer/MainWindowThumbnails.cpp
    VideoPlayer/PlaybackLinks.cpp
    VideoPlayer/MainWindowSheetScenes.cpp
    VideoPlayer/SingleInstance.cpp
    VideoPlayer/MediaImportJob.cpp
    VideoPlayer/IndexSheetGenerator.cpp
    VideoPlayer/MpvPlayerWidget.cpp
    VideoPlayer/PlaylistModel.cpp
    VideoPlayer/MainWindowPeople.cpp
    VideoPlayer/PeoplePlan.cpp
    VideoPlayer/OptionsDialog.cpp
    VideoPlayer/IconFont.cpp
    VideoPlayer/ThemeManager.cpp
    VideoPlayer/resources/resources.qrc
)

if(WIN32)
    add_executable(MediaFocusHost VideoPlayer/MediaFocusHost.cpp)
    target_link_libraries(MediaFocusHost PRIVATE Qt6::Core Qt6::Network)
    list(APPEND SOURCES VideoPlayer/app.rc)
    set_source_files_properties(VideoPlayer/app.rc PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/icon.ico")
endif()

set(HEADERS
    VideoPlayer/MainWindow.h
    VideoPlayer/DatabaseManager.h
    VideoPlayer/PlaybackPipe.h
    VideoPlayer/LibraryLinks.h
    VideoPlayer/SingleInstance.h
    VideoPlayer/MediaImportJob.h
    VideoPlayer/IndexSheetGenerator.h
    VideoPlayer/KoreanWidgetTranslator.h
    VideoPlayer/MpvPlayerWidget.h
    VideoPlayer/PlaylistModel.h
    VideoPlayer/PeoplePlan.h
    VideoPlayer/OptionsDialog.h
    VideoPlayer/IconFont.h
    VideoPlayer/ThemeManager.h
)

# WIN32 subsystem = no console window in release builds
add_executable(${PROJECT_NAME} WIN32 ${SOURCES} ${HEADERS})
if(WIN32)
    add_dependencies(${PROJECT_NAME} MediaFocusHost)
endif()

target_include_directories(${PROJECT_NAME}
    PRIVATE
        ${MPV_INCLUDE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/VideoPlayer
)

target_link_libraries(${PROJECT_NAME}
    PRIVATE
        ${QT_LIBS}
        ${MPV_LIBRARY}
)

# ================================================================
# Automated tests
#
# Run with isolated settings, a temporary library and Qt's offscreen platform.
# The sheet test decodes only its own synthetic fixture, with no audio or GPU.
# ================================================================
if(BUILD_TESTING)
    find_package(Qt6 6.5 REQUIRED COMPONENTS Test)

    add_executable(VideoPlayerCoreTests
        tests/VideoPlayerCoreTests.cpp
        VideoPlayer/DatabaseManager.cpp
        VideoPlayer/PlaylistModel.cpp
        VideoPlayer/DatabaseManager.h
        VideoPlayer/PlaylistModel.h
    )

    target_include_directories(VideoPlayerCoreTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/VideoPlayer
    )

    target_link_libraries(VideoPlayerCoreTests
        PRIVATE
            Qt6::Test
            Qt6::Widgets
            Qt6::Sql
    )

    # Use imported-target locations rather than assuming a particular Qt
    # directory layout (official SDK, system package and vcpkg layouts differ).
    if(NOT TARGET Qt6::QOffscreenIntegrationPlugin)
        message(FATAL_ERROR
            "Qt's offscreen platform plugin is required to run the tests")
    endif()
    add_test(NAME VideoPlayer.Core COMMAND
        "${CMAKE_COMMAND}"
            "-DVP_TEST_EXECUTABLE=$<TARGET_FILE:VideoPlayerCoreTests>"
            "-DVP_TEST_OUTPUT=${CMAKE_CURRENT_BINARY_DIR}/VideoPlayerCoreTests.txt"
            "-DVP_QT_PLUGIN_PATH=$<TARGET_FILE_DIR:Qt6::QOffscreenIntegrationPlugin>/.."
            "-DVP_QT_RUNTIME_PATH=$<TARGET_FILE_DIR:Qt6::Core>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/RunQtTest.cmake"
    )
    set_tests_properties(VideoPlayer.Core PROPERTIES TIMEOUT 60)

    set(UI_TEST_SOURCES ${SOURCES})
    list(REMOVE_ITEM UI_TEST_SOURCES VideoPlayer/main.cpp VideoPlayer/app.rc)
    add_executable(VideoPlayerUiTests tests/VideoPlayerUiTests.cpp ${UI_TEST_SOURCES} ${HEADERS})
    target_include_directories(VideoPlayerUiTests PRIVATE
        ${MPV_INCLUDE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/VideoPlayer)
    target_link_libraries(VideoPlayerUiTests PRIVATE Qt6::Test ${QT_LIBS} ${MPV_LIBRARY})
    # Also deploy libmpv when building only the test target on Windows.
    add_dependencies(VideoPlayerUiTests ${PROJECT_NAME})
    add_test(NAME VideoPlayer.Ui COMMAND
        "${CMAKE_COMMAND}"
            "-DVP_TEST_EXECUTABLE=$<TARGET_FILE:VideoPlayerUiTests>"
            "-DVP_TEST_OUTPUT=${CMAKE_CURRENT_BINARY_DIR}/VideoPlayerUiTests.txt"
            "-DVP_QT_PLUGIN_PATH=$<TARGET_FILE_DIR:Qt6::QOffscreenIntegrationPlugin>/.."
            "-DVP_QT_RUNTIME_PATH=$<TARGET_FILE_DIR:Qt6::Core>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/RunQtTest.cmake"
    )
    set_tests_properties(VideoPlayer.Ui PROPERTIES TIMEOUT 90)
endif()

# ================================================================
# Windows post-build: copy mpv DLL next to the .exe
# ================================================================
if(WIN32)
    # Shinchiro builds name the DLL libmpv-2.dll
    find_file(MPV_DLL
        NAMES libmpv-2.dll mpv-2.dll mpv-1.dll mpv.dll
        HINTS "${MPV_ROOT}" "${MPV_ROOT}/bin"
        NO_DEFAULT_PATH
    )
    if(MPV_DLL)
        # The import library (mpv.lib) resolves to the DLL by its ORIGINAL
        # name — for shinchiro dev builds that is "libmpv-2.dll". Copy it
        # under that exact name so the Windows loader finds it next to the
        # exe; renaming it (e.g. to mpv-2.dll) makes startup fail with
        # 0xC0000135 unless an mpv DLL happens to be on PATH.
        get_filename_component(MPV_DLL_NAME "${MPV_DLL}" NAME)
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MPV_DLL}"
                "$<TARGET_FILE_DIR:${PROJECT_NAME}>/${MPV_DLL_NAME}"
            COMMENT "Copying ${MPV_DLL_NAME}…"
        )
        message(STATUS "mpv DLL      : ${MPV_DLL} -> ${MPV_DLL_NAME}")
    else()
        message(WARNING "mpv DLL not found in ${MPV_ROOT}/bin – "
                        "copy it manually next to the executable.")
    endif()

    # Deploy Qt DLLs with windeployqt.
    find_program(WINDEPLOYQT windeployqt
        HINTS "${Qt6_DIR}/../../../bin")
    if(WINDEPLOYQT)
        # --compiler-runtime copies the MSVC runtime DLLs (vcruntime140*,
        # msvcp140*, …) next to the exe so the build runs on machines that
        # don't have the matching VC++ redistributable installed. Requires
        # the VS dev-environment vars (build from a Developer prompt).
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND "${WINDEPLOYQT}"
                    --no-translations
                    --compiler-runtime
                    "$<TARGET_FILE:${PROJECT_NAME}>"
            COMMENT "Running windeployqt…"
        )
    endif()
endif()

# ================================================================
# Bundle GLSL shaders next to the exe
#
# The NVIDIA Image Scaling (NIS) shader is loaded at runtime by mpv
# via the `glsl-shaders` property. It needs to sit beside the exe in
# a `shaders/` subdirectory — see MpvPlayerWidget::applyUpscalingProfile
# for the lookup. Copy on every build so editing the shader source
# without re-running CMake still produces a fresh copy in the build
# tree.
# ================================================================
set(VP_SHADER_FILES
    VideoPlayer/shaders/NVScaler.glsl
)

foreach(_shader ${VP_SHADER_FILES})
    get_filename_component(_shader_name "${_shader}" NAME)
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:${PROJECT_NAME}>/shaders"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/${_shader}"
            "$<TARGET_FILE_DIR:${PROJECT_NAME}>/shaders/${_shader_name}"
        COMMENT "Copying shader: ${_shader_name}"
    )
endforeach()
