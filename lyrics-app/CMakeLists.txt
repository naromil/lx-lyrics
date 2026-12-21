cmake_minimum_required(VERSION 3.21)
project(lx-lyrics-app VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# Support Debug and Release single-config generators.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release)
endif()

# Network is for the local socket between the players' relays and the app
# (QLocalServer); nothing here opens a network connection.
find_package(Qt6 6.4 REQUIRED COMPONENTS
    Widgets
    Network
)

# Lyric acquisition happens in the app now (the host sends the file path), so
# the app decodes legacy encodings with ICU, reads embedded tags with TagLib,
# and inflates Kugou .krc sidecars with zlib.
find_package(ICU REQUIRED COMPONENTS uc)
find_package(ZLIB REQUIRED)

# TagLib: prefer the CONFIG package (target TagLib::tag), fall back to
# pkg-config (target PkgConfig::TagLib) on installs that ship no CMake files.
find_package(PkgConfig QUIET)
find_package(TagLib CONFIG QUIET)
if(NOT TARGET TagLib::tag)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(TagLib REQUIRED IMPORTED_TARGET taglib)
    set(LX_TAGLIB_TARGET PkgConfig::TagLib)
else()
    set(LX_TAGLIB_TARGET TagLib::tag)
endif()

# The global-shortcut helper the app starts. Optional on purpose: the app treats
# a missing helper as "no shortcut" (one log line), so a system without GIO must
# keep building the app.
if(PkgConfig_FOUND)
    pkg_check_modules(GIO QUIET IMPORTED_TARGET gio-2.0)
endif()
if(GIO_FOUND)
    add_executable(lx-lyrics-hotkey src/hotkey/lx-lyrics-hotkey.c)
    set_target_properties(lx-lyrics-hotkey PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
    )
    target_compile_options(lx-lyrics-hotkey PRIVATE -Wall -Wextra)
    target_link_libraries(lx-lyrics-hotkey PRIVATE PkgConfig::GIO)

    # Drives the helper's real Activated handler with the portal's exact
    # four-argument payload (tst_hotkey_helper.c includes the source).
    add_executable(lyrics-app-hotkey-tests tests/tst_hotkey_helper.c)
    set_target_properties(lyrics-app-hotkey-tests PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
    )
    target_compile_options(lyrics-app-hotkey-tests PRIVATE -Wall -Wextra)
    target_link_libraries(lyrics-app-hotkey-tests PRIVATE PkgConfig::GIO)
    add_test(NAME hotkey_helper COMMAND lyrics-app-hotkey-tests)

    message(STATUS "lx-lyrics-hotkey: enabled (gio-2.0 ${GIO_VERSION})")
else()
    message(STATUS "lx-lyrics-hotkey: skipped (gio-2.0 not found)")
endif()

add_executable(lx-lyrics-app
    src/main.cpp
    src/app/appcontext.h
    src/app/clioptions.h
    src/app/globalhotkey.cpp
    src/app/globalhotkey.h
    src/app/lyriccontroller.cpp
    src/app/lyriccontroller.h
    src/app/spectrumbridge.cpp
    src/app/spectrumbridge.h
    src/app/spectrumtransport.cpp
    src/app/spectrumtransport.h
    src/app/traymenu.cpp
    src/app/traymenu.h
    src/bridge/pausehide.cpp
    src/bridge/pausehide.h
    src/config/desktoplyricconfig.cpp
    src/config/desktoplyricconfig.h
    src/engine/lrcparser.cpp
    src/engine/lrcparser.h
    src/engine/wordparser.cpp
    src/engine/wordparser.h
    src/engine/lyricplayer.cpp
    src/engine/lyricplayer.h
    src/engine/lyricclock.cpp
    src/engine/lyricclock.h
    src/engine/lyricselector.cpp
    src/engine/lyricselector.h
    src/host/feedreader.cpp
    src/host/feedreader.h
    src/host/feedrelay.cpp
    src/host/feedrelay.h
    src/host/feedsocket.h
    src/host/feedtypes.h
    src/host/orphansweep.cpp
    src/host/orphansweep.h
    src/host/parentwatch.cpp
    src/host/parentwatch.h
    src/host/pipeio.cpp
    src/host/pipeio.h
    src/host/playerhub.cpp
    src/host/playerhub.h
    src/host/tracklyrics.cpp
    src/host/tracklyrics.h
    src/i18n/translationmanager.cpp
    src/i18n/translationmanager.h
    src/renderer/controlbar.cpp
    src/renderer/controlbar.h
    src/renderer/lyricrenderer.cpp
    src/renderer/lyricrenderer.h
    src/renderer/spectrumwidget.cpp
    src/renderer/spectrumwidget.h
    src/settings/colorpickerbutton.cpp
    src/settings/colorpickerbutton.h
    src/settings/settingsdialog.cpp
    src/settings/settingsdialog.h
    src/window/lyricwindow.cpp
    src/window/lyricwindow.h
    translations.qrc
    resources.qrc
)

target_include_directories(lx-lyrics-app PRIVATE src/)

target_link_libraries(lx-lyrics-app PRIVATE
    Qt6::Widgets
    Qt6::Network
    ICU::uc
    ZLIB::ZLIB
    ${LX_TAGLIB_TARGET}
)

# Tests for the pure lyric parsing engine.
enable_testing()
find_package(Qt6 6.4 REQUIRED COMPONENTS Test)

add_executable(lyrics-app-tests
    tests/tst_engine.cpp
    src/engine/lrcparser.cpp
    src/engine/wordparser.cpp
    src/engine/lyricselector.cpp
    src/engine/lyricselector.h
)

target_include_directories(lyrics-app-tests PRIVATE src/)

target_link_libraries(lyrics-app-tests PRIVATE
    Qt6::Test
)

add_test(NAME engine COMMAND lyrics-app-tests)

# Tests for the LyricPlayer timed lyric player engine.
add_executable(lyrics-app-lyricplayer-tests
    tests/tst_lyricplayer.cpp
    src/engine/lrcparser.cpp
    src/engine/wordparser.cpp
    src/engine/lyricclock.cpp
    src/engine/lyricplayer.cpp
)

target_include_directories(lyrics-app-lyricplayer-tests PRIVATE src/)

target_link_libraries(lyrics-app-lyricplayer-tests PRIVATE
    Qt6::Test
)

add_test(NAME lyricplayer COMMAND lyrics-app-lyricplayer-tests)

# Tests for the player feed (docs/protocol.md v2): the app's FeedReader and the
# plugin's FeedWriter are BOTH compiled in — they are the two halves of the
# wire contract, and FeedWriter is Fooyin-header-free precisely so it can be
# (the same cross-project pattern the deleted protocol suite used). pipeio.cpp
# is here so the EOF path runs against a real pipe.
add_executable(lyrics-app-feed-tests
    tests/tst_feed.cpp
    src/host/feedreader.cpp
    src/host/feedreader.h
    src/host/feedtypes.h
    src/host/pipeio.cpp
    src/host/pipeio.h
    src/host/tracklyrics.cpp
    src/host/tracklyrics.h
    ../plugins/fooyin/src/feedwriter.cpp
    ../plugins/fooyin/src/feedwriter.h
)

target_include_directories(lyrics-app-feed-tests PRIVATE src/ ../plugins/fooyin/src)

target_compile_definitions(lyrics-app-feed-tests PRIVATE
    LX_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
)

target_link_libraries(lyrics-app-feed-tests PRIVATE
    Qt6::Test
    ICU::uc
    ZLIB::ZLIB
    ${LX_TAGLIB_TARGET}
)

add_test(NAME feed COMMAND lyrics-app-feed-tests)

# Tests for the DesktopLyricConfig persistence store and the
# TranslationManager that resolves common.langId into a language pack.
add_executable(lyrics-app-config-tests
    tests/tst_config.cpp
    src/config/desktoplyricconfig.cpp
    src/config/desktoplyricconfig.h
    src/i18n/translationmanager.cpp
    src/i18n/translationmanager.h
    translations.qrc
)

target_include_directories(lyrics-app-config-tests PRIVATE src/)

target_link_libraries(lyrics-app-config-tests PRIVATE
    Qt6::Test
    Qt6::Gui
)

add_test(NAME config COMMAND lyrics-app-config-tests)

# Tests for the LyricRenderer transition + scroll engines (headless/offscreen:
# fast line changes must not snap colors/zoom back, and the scroll must keep
# up with line changes that outpace the animation).
add_executable(lyrics-app-renderer-tests
    tests/tst_renderer.cpp
    src/renderer/lyricrenderer.cpp
)

target_include_directories(lyrics-app-renderer-tests PRIVATE src/)

target_link_libraries(lyrics-app-renderer-tests PRIVATE
    Qt6::Test
    Qt6::Widgets
)

add_test(NAME renderer COMMAND lyrics-app-renderer-tests)

# Tests for the lyric pipeline controller: an empty lyric shows the no-lyrics
# placeholder, an all-static lyric (invalid timestamps) shows its centered
# static lines, never a blank pane (headless/offscreen).
add_executable(lyrics-app-controller-tests
    tests/tst_controller.cpp
    src/app/appcontext.h
    src/app/lyriccontroller.cpp
    src/app/spectrumbridge.cpp
    src/app/spectrumtransport.cpp
    src/bridge/pausehide.cpp
    src/host/feedreader.cpp
    src/host/feedreader.h
    src/host/playerhub.cpp
    src/host/playerhub.h
    src/host/feedtypes.h
    src/host/tracklyrics.cpp
    src/host/tracklyrics.h
    src/window/lyricwindow.cpp
    src/renderer/lyricrenderer.cpp
    src/renderer/controlbar.cpp
    src/renderer/spectrumwidget.cpp
    src/settings/settingsdialog.cpp
    src/settings/colorpickerbutton.cpp
    src/config/desktoplyricconfig.cpp
    src/engine/lrcparser.cpp
    src/engine/wordparser.cpp
    src/engine/lyricselector.cpp
    src/engine/lyricclock.cpp
    src/engine/lyricplayer.cpp
    src/i18n/translationmanager.cpp
    translations.qrc
)

target_include_directories(lyrics-app-controller-tests PRIVATE src/)

target_link_libraries(lyrics-app-controller-tests PRIVATE
    Qt6::Test
    Qt6::Widgets
    Qt6::Network
    ICU::uc
    ZLIB::ZLIB
    ${LX_TAGLIB_TARGET}
)

add_test(NAME controller COMMAND lyrics-app-controller-tests)

# Tests for the orphan sweep (src/host/orphansweep.{h,cpp}): real forked decoys
# prove a sweep kills only orphaned `lx-lyrics-app --player-feed` processes.
add_executable(lyrics-app-orphan-tests
    tests/tst_orphan.cpp
    src/host/orphansweep.cpp
    src/host/orphansweep.h
)

target_include_directories(lyrics-app-orphan-tests PRIVATE src/)

target_link_libraries(lyrics-app-orphan-tests PRIVATE
    Qt6::Test
    Qt6::Network
)

add_test(NAME orphan COMMAND lyrics-app-orphan-tests)

# Tests for the one-app wiring (docs/protocol.md §2): PlayerHub, which follows
# the last player to start, and FeedRelay, the process each adapter spawns.
add_executable(lyrics-app-hub-tests
    tests/tst_hub.cpp
    src/host/feedreader.cpp
    src/host/feedreader.h
    src/host/feedrelay.cpp
    src/host/feedrelay.h
    src/host/feedtypes.h
    src/host/playerhub.cpp
    src/host/playerhub.h
    src/host/tracklyrics.cpp
    src/host/tracklyrics.h
)

target_include_directories(lyrics-app-hub-tests PRIVATE src/)

target_link_libraries(lyrics-app-hub-tests PRIVATE
    Qt6::Test
    Qt6::Network
    ICU::uc
    ZLIB::ZLIB
    ${LX_TAGLIB_TARGET}
)

add_test(NAME hub COMMAND lyrics-app-hub-tests)
