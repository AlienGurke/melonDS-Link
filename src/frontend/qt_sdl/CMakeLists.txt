include(CMakeDependentOption)

include(FixInterfaceIncludes)

# melonDS Link: Dashboard-Link inside ("Play time > Open dashboard"): the newest from its
# website, else the copy in LinkDashboard.html
set(LINK_DASHBOARD_DIR ${CMAKE_CURRENT_BINARY_DIR}/link_dashboard)
file(MAKE_DIRECTORY ${LINK_DASHBOARD_DIR})
file(DOWNLOAD https://aliengurke.github.io/Dashboard-Link/index.html ${LINK_DASHBOARD_DIR}/download.html
     STATUS LINK_DASHBOARD_STATUS TIMEOUT 30)
list(GET LINK_DASHBOARD_STATUS 0 LINK_DASHBOARD_CODE)
set(LINK_DASHBOARD_SIZE 0)
if (EXISTS ${LINK_DASHBOARD_DIR}/download.html)
    file(SIZE ${LINK_DASHBOARD_DIR}/download.html LINK_DASHBOARD_SIZE)
endif()
if (LINK_DASHBOARD_CODE EQUAL 0 AND LINK_DASHBOARD_SIZE GREATER 10000)
    configure_file(${LINK_DASHBOARD_DIR}/download.html ${LINK_DASHBOARD_DIR}/dashboard.html COPYONLY)
    message(STATUS "melonDS Link: dashboard from the website")
else()
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/LinkDashboard.html ${LINK_DASHBOARD_DIR}/dashboard.html COPYONLY)
    message(STATUS "melonDS Link: dashboard from LinkDashboard.html")
endif()
file(WRITE ${LINK_DASHBOARD_DIR}/link_dashboard.qrc
     "<RCC><qresource prefix=\"/link\"><file>dashboard.html</file></qresource></RCC>\n")

set(SOURCES_QT_SDL
    main.cpp
    main_shaders.h
    Screen.cpp
    Window.cpp
    EmuInstance.cpp
    EmuInstanceAudio.cpp
    EmuInstanceInput.cpp
    LinkClient.cpp
    LinkSession.cpp
    LinkPacing.cpp
    LinkH264.cpp
    LinkRomDialog.cpp
    LinkLang.cpp
    LinkActivity.cpp
    LinkActivitySync.cpp
    LinkDiscord.cpp
    LinkFullscreen.cpp
    lz4/lz4.c
    EmuThread.cpp
    CheatImportDialog.cpp
    CheatsDialog.cpp
    Config.cpp
    DateTimeDialog.cpp
    EmuSettingsDialog.cpp
    PowerManagement/PowerManagementDialog.cpp
    PowerManagement/resources/battery.qrc
    InputConfig/InputConfigDialog.cpp
    InputConfig/MapButton.h
    InputConfig/resources/ds.qrc
    VideoSettingsDialog.cpp
    CameraSettingsDialog.cpp
    AudioSettingsDialog.cpp
    FirmwareSettingsDialog.cpp
    PathSettingsDialog.cpp
    MPSettingsDialog.cpp
    WifiSettingsDialog.cpp
    InterfaceSettingsDialog.cpp
    ROMInfoDialog.cpp
    RAMInfoDialog.cpp
    TitleManagerDialog.cpp
    OSD_shaders.h
    font.h
    Platform.cpp
    Platform_AAC.cpp
    QPathInput.h
    SaveManager.cpp
    CameraManager.cpp
    AboutDialog.cpp
    AboutDialog.h
    AboutDialog.ui
    ARCodeQDecl.h

    ArchiveUtil.h
    ArchiveUtil.cpp

    ../ScreenLayout.cpp
    ../mic_blow.h

    ../glad/glad.c
    ../duckstation/gl/context.cpp

    ${CMAKE_SOURCE_DIR}/res/melon.qrc
    ${CMAKE_CURRENT_BINARY_DIR}/link_dashboard/link_dashboard.qrc

    CLI.h
    CLI.cpp

    LANDialog.cpp
    NetplayDialog.cpp
)

option(USE_QT6 "Use Qt 6 instead of Qt 5" ON)

if (USE_QT6)
    find_package(Qt6 COMPONENTS Core Gui Widgets Network Multimedia OpenGL OpenGLWidgets Svg REQUIRED)
    set(QT_LINK_LIBS Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::Multimedia Qt6::OpenGL Qt6::OpenGLWidgets)
else()
    find_package(Qt5 COMPONENTS Core Gui Widgets Network Multimedia Svg REQUIRED)
    set(QT_LINK_LIBS Qt5::Core Qt5::Gui Qt5::Widgets Qt5::Network Qt5::Multimedia)
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)

if (BUILD_STATIC)
    list(APPEND PKG_CONFIG_EXECUTABLE "--static")
endif()

pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
pkg_check_modules(LibArchive REQUIRED IMPORTED_TARGET libarchive)
pkg_check_modules(Zstd REQUIRED IMPORTED_TARGET libzstd)
pkg_check_modules(Faad REQUIRED IMPORTED_TARGET faad2)

fix_interface_includes(PkgConfig::SDL2 PkgConfig::LibArchive)

add_compile_definitions(ARCHIVE_SUPPORT_ENABLED)

add_executable(melonDS ${SOURCES_QT_SDL})

# melonDS Link: SoundTouch (LGPL-2.1, soundtouch/COPYING.TXT; Azahar's copy) - the sound while
# fast forwarding: faster, at the same pitch and without crackling
file(GLOB LINK_SOUNDTOUCH_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/soundtouch/source/SoundTouch/*.cpp)
add_library(link_soundtouch STATIC ${LINK_SOUNDTOUCH_SOURCES})
target_include_directories(link_soundtouch PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/soundtouch/include)
target_compile_definitions(link_soundtouch PUBLIC SOUNDTOUCH_INTEGER_SAMPLES)
if (NOT MSVC)
    target_compile_options(link_soundtouch PRIVATE -O3 -w)
endif()
target_link_libraries(melonDS PRIVATE link_soundtouch)

# melonDS Link: discord-rpc (MIT, discord-rpc/LICENSE; mGBA's copy) - the game in the Discord status
set(LINK_DISCORD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/discord-rpc)
set(LINK_DISCORD_SOURCES ${LINK_DISCORD_DIR}/src/discord_rpc.cpp ${LINK_DISCORD_DIR}/src/rpc_connection.cpp
    ${LINK_DISCORD_DIR}/src/serialization.cpp)
if (WIN32)
    list(APPEND LINK_DISCORD_SOURCES ${LINK_DISCORD_DIR}/src/connection_win.cpp ${LINK_DISCORD_DIR}/src/discord_register_win.cpp)
elseif (APPLE)
    list(APPEND LINK_DISCORD_SOURCES ${LINK_DISCORD_DIR}/src/connection_unix.cpp ${LINK_DISCORD_DIR}/src/discord_register_osx.m)
else()
    list(APPEND LINK_DISCORD_SOURCES ${LINK_DISCORD_DIR}/src/connection_unix.cpp ${LINK_DISCORD_DIR}/src/discord_register_linux.cpp)
endif()
add_library(link_discord STATIC ${LINK_DISCORD_SOURCES})
target_include_directories(link_discord PUBLIC ${LINK_DISCORD_DIR}/include)
set_target_properties(link_discord PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
if (WIN32)
    target_compile_definitions(link_discord PRIVATE DISCORD_WINDOWS)
    target_link_libraries(link_discord PRIVATE psapi advapi32)
elseif (APPLE)
    target_compile_definitions(link_discord PRIVATE DISCORD_OSX)
    target_link_libraries(link_discord PRIVATE "-framework AppKit")
else()
    target_compile_definitions(link_discord PRIVATE DISCORD_LINUX)
endif()
if (NOT MSVC)
    target_compile_options(link_discord PRIVATE -w)
endif()
target_link_libraries(melonDS PRIVATE link_discord)

add_subdirectory("../../net"
    ${CMAKE_BINARY_DIR}/net)

target_link_libraries(melonDS PRIVATE net-utils)

if (WIN32)
    target_link_libraries(melonDS PUBLIC opengl32)
    target_link_libraries(melonDS PRIVATE qwave winmm) # melonDS Link: WiFi priority classes, 1 ms timer

    target_sources(melonDS PRIVATE
        ../duckstation/gl/context_wgl.cpp

        ../glad/glad_wgl.c
    )

    if (MINGW AND CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
        set_property(TARGET melonDS PROPERTY AUTORCC_OPTIONS "--no-zstd")
    endif()

    if (BUILD_STATIC)
        find_package(SDL2 CONFIG COMPONENTS SDL2main)
        if (TARGET SDL2::SDL2main)
            target_link_libraries(melonDS PRIVATE SDL2::SDL2main)
        endif()
    endif()
elseif (APPLE)
    if (NOT USE_QT6)
        find_library(COCOA_LIB Cocoa)
        target_link_libraries(melonDS PRIVATE ${COCOA_LIB})
    endif()
    find_library(OPENGL_LIB OpenGL)
    target_link_libraries(melonDS PRIVATE ${OPENGL_LIB})
    target_sources(melonDS PRIVATE
        ../duckstation/gl/context_agl.mm
    )
    set_source_files_properties(
        ../duckstation/gl/context_agl.mm
        PROPERTIES COMPILE_OPTIONS "-Wno-deprecated-declarations"
    )
else()
    find_package(X11 REQUIRED)
    find_package(EGL REQUIRED)

    option(ENABLE_WAYLAND "Enable Wayland support" ON)

    if (ENABLE_WAYLAND)
        # we only need ECM for Wayland
        # so we only require it from here
        find_package(ECM REQUIRED NO_MODULE)
        list(APPEND CMAKE_MODULE_PATH "${ECM_MODULE_PATH}")

        find_package(Wayland REQUIRED Client)

        target_compile_definitions(melonDS PRIVATE WAYLAND_ENABLED)

        target_sources(melonDS PRIVATE
            ../duckstation/gl/context_egl_wayland.cpp
        )
    endif()

    target_sources(melonDS PRIVATE
        ../duckstation/gl/context_egl.cpp
        ../duckstation/gl/context_egl_x11.cpp
        ../duckstation/gl/context_glx.cpp
        ../duckstation/gl/x11_window.cpp

        ../glad/glad_egl.c
        ../glad/glad_glx.c
    )
    target_link_libraries(melonDS PRIVATE "${X11_LIBRARIES}" "${EGL_LIBRARIES}")
    target_include_directories(melonDS PRIVATE "${X11_INCLUDE_DIR}")
    add_compile_definitions(QAPPLICATION_CLASS=QApplication)
endif()


if (BUILD_STATIC)
    qt_import_plugins(melonDS INCLUDE Qt::QSvgPlugin)
    if (WIN32 AND USE_QT6)
        qt_import_plugins(melonDS INCLUDE Qt::QModernWindowsStylePlugin)
    endif()
    if (USE_VCPKG AND UNIX AND NOT APPLE)
        pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
        target_link_libraries(melonDS PRIVATE PkgConfig::ALSA)
    elseif (NOT APPLE)
        target_link_options(melonDS PRIVATE -static)
    endif()
endif()

target_include_directories(melonDS PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/..")

if (USE_QT6)
    target_include_directories(melonDS PUBLIC ${Qt6Gui_PRIVATE_INCLUDE_DIRS})
else()
    target_include_directories(melonDS PUBLIC ${Qt5Gui_PRIVATE_INCLUDE_DIRS})
endif()
target_link_libraries(melonDS PRIVATE core)
target_link_libraries(melonDS PRIVATE PkgConfig::SDL2 PkgConfig::LibArchive PkgConfig::Zstd PkgConfig::Faad)
target_link_libraries(melonDS PRIVATE ${QT_LINK_LIBS} ${CMAKE_DL_LIBS})

if (WIN32)
    option(PORTABLE "Make a portable build that looks for its configuration in the current directory" ON)

    if (PORTABLE)
        target_compile_definitions(melonDS PRIVATE WIN32_PORTABLE)
    endif()

    # linker map, to find out where a crash happened (melonDS Link)
    if (CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC" OR MSVC)
        target_link_options(melonDS PRIVATE "-Wl,/MAP:${CMAKE_BINARY_DIR}/melonDS.map")
    else()
        target_link_options(melonDS PRIVATE "-Wl,-Map=${CMAKE_BINARY_DIR}/melonDS.map")
    endif()

    string(REPLACE . , MELON_RC_VERSION ${melonDS_VERSION})
    configure_file("${CMAKE_SOURCE_DIR}/res/melon.rc.in" "${CMAKE_BINARY_DIR}/res/melon.rc")
    target_sources(melonDS PUBLIC "${CMAKE_BINARY_DIR}/res/melon.rc")
    target_include_directories(melonDS PRIVATE "${CMAKE_BINARY_DIR}/res")

    if (${ARCHITECTURE} STREQUAL x86_64)
        set(WIN32_ARCHITECTURE amd64)
    elseif (${ARCHITECTURE} STREQUAL x86)
        set(WIN32_ARCHITECTURE x86)
    elseif (${ARCHITECTURE} MATCHES "ARM(64)?")
        string(TOLOWER "${ARCHITECTURE}" WIN32_ARCHITECTURE)
    endif()


    target_link_libraries(melonDS PRIVATE ws2_32 iphlpapi)
    set_target_properties(melonDS PROPERTIES WIN32_EXECUTABLE $<IF:$<CONFIG:Debug>,OFF,ON>)

    if (MINGW)
        configure_file("${CMAKE_SOURCE_DIR}/res/xp.manifest.in" "${CMAKE_BINARY_DIR}/res/xp.manifest")
    else()
        # Work around faad2 unconditionally linking libm even on Windows
        if (USE_VCPKG)
            add_library(m STATIC)
            target_link_libraries(melonDS PUBLIC m)
        endif()
    endif()
endif()

if (APPLE)
    # Copy icon into the bundle
    set(RESOURCE_FILES "${CMAKE_SOURCE_DIR}/res/melon.icns")
    target_sources(melonDS PUBLIC "${RESOURCE_FILES}")

    set_target_properties(melonDS PROPERTIES
        MACOSX_BUNDLE true
        MACOSX_BUNDLE_INFO_PLIST ${CMAKE_SOURCE_DIR}/res/melon.plist.in
        OUTPUT_NAME melonDS
        RESOURCE "${RESOURCE_FILES}")


    option(MACOS_BUNDLE_LIBS "Bundle libraries with the app on macOS" OFF)
    option(MACOS_BUILD_DMG "Build DMG image of the macOS application bundle" OFF)

    if (MACOS_BUNDLE_LIBS)
        if (MACOS_BUILD_DMG)
            set(DMGARG "--dmg")
        endif()
        add_custom_command(TARGET melonDS POST_BUILD
            COMMAND ${CMAKE_SOURCE_DIR}/tools/mac-libs.rb ${DMGARG} ${CMAKE_BINARY_DIR}
            COMMENT "Bundling macOS libraries...")
    endif()
endif()

if (UNIX AND NOT APPLE)
    foreach(SIZE 16 32 48 64 128 256)
        install(FILES ${CMAKE_SOURCE_DIR}/res/icon/melon_${SIZE}x${SIZE}.png
            DESTINATION ${CMAKE_INSTALL_PREFIX}/share/icons/hicolor/${SIZE}x${SIZE}/apps
            RENAME net.kuribo64.melonDS.png)
    endforeach()

    install(FILES ${CMAKE_SOURCE_DIR}/res/net.kuribo64.melonDS.desktop DESTINATION ${CMAKE_INSTALL_PREFIX}/share/applications)
    install(TARGETS melonDS BUNDLE DESTINATION ${CMAKE_BINARY_DIR} RUNTIME DESTINATION ${CMAKE_INSTALL_PREFIX}/bin)

    if (NOT USE_QT6)
        set_target_properties(melonDS PROPERTIES
            INTERPROCEDURAL_OPTIMIZATION OFF
            INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
    endif()
elseif(APPLE)
    install(TARGETS melonDS BUNDLE DESTINATION "${CMAKE_INSTALL_PREFIX}/Applications")
endif()

if (ENABLE_OGLRENDERER)
    set(MELONDS_GL_HEADER \"frontend/glad/glad.h\" CACHE STRING "Path to a header that contains OpenGL function and type declarations.")

    target_compile_definitions(melonDS PUBLIC OGLRENDERER_ENABLED)
    target_compile_definitions(melonDS PUBLIC MELONDS_GL_HEADER=${MELONDS_GL_HEADER})
    target_compile_definitions(core PUBLIC MELONDS_GL_HEADER=${MELONDS_GL_HEADER})
endif()

# melonDS Link: the bottom screen as H.264 for the New 3DS (its hardware decoder), if
# OpenH264 is there (Windows: from vcpkg); without it the picture goes as tiles
find_path(OPENH264_INCLUDE_DIR wels/codec_api.h)
find_library(OPENH264_LIBRARY NAMES openh264)
if (OPENH264_INCLUDE_DIR AND OPENH264_LIBRARY)
    message(STATUS "melonDS Link: H.264 with ${OPENH264_LIBRARY}")
    target_include_directories(melonDS PRIVATE ${OPENH264_INCLUDE_DIR})
    target_link_libraries(melonDS PRIVATE ${OPENH264_LIBRARY})
    target_compile_definitions(melonDS PRIVATE LINK_HAVE_OPENH264)
else()
    message(STATUS "melonDS Link: no OpenH264 - the bottom screen goes as tiles only")
endif()
