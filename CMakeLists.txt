cmake_minimum_required(VERSION 3.24)

set(NYANDESK_VERSION "0.1.0" CACHE STRING "Application version (major.minor.patch)")

project(NyanDesk
    VERSION ${NYANDESK_VERSION}
    DESCRIPTION "Windows Remote Desktop Control Software (C++20 + Qt6 + Fluent Design)"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

if(NOT WIN32)
    message(FATAL_ERROR "Nyan-Desk currently targets Windows only.")
endif()

# Default hint for local Qt 6 installation if CMAKE_PREFIX_PATH is not provided
if(NOT DEFINED CMAKE_PREFIX_PATH AND EXISTS "D:/Qt/6.12.0/msvc2022_64")
    list(APPEND CMAKE_PREFIX_PATH "D:/Qt/6.12.0/msvc2022_64")
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network Test)

# Build bundled libopus 1.5.2 statically (48 kHz Stereo @ 48 kbps + In-Band FEC)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/opus EXCLUDE_FROM_ALL)

if(MSVC)
    add_compile_options(
        /utf-8
        $<$<COMPILE_LANGUAGE:CXX>:/W3>
        $<$<COMPILE_LANGUAGE:CXX>:/permissive->
        $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
    )
    add_compile_definitions(
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
        NTDDI_VERSION=0x0A00000C
    )
endif()

set(NYANDESK_CORE_SOURCES
    src/core/Logger.h
    src/core/Logger.cpp
    src/core/WireCodec.h
    src/core/Protocol.h
    src/core/Protocol.cpp
    src/core/Crypto.h
    src/core/Crypto.cpp
    src/core/AppSettings.h
    src/core/AppSettings.cpp

    src/capture/ScreenCapture.h
    src/capture/ScreenCapture.cpp
    src/capture/DxgiCapturer.h
    src/capture/DxgiCapturer.cpp
    src/capture/GdiCapturer.h
    src/capture/GdiCapturer.cpp

    src/codec/VideoCodec.h
    src/codec/VideoCodec.cpp
    src/codec/TileDeltaCodec.h
    src/codec/TileDeltaCodec.cpp
    src/codec/MfH264Codec.h
    src/codec/MfH264Codec.cpp
    src/codec/AudioCodec.h
    src/codec/AudioCodec.cpp

    src/audio/WasapiCapture.h
    src/audio/WasapiCapture.cpp
    src/audio/WasapiPlayer.h
    src/audio/WasapiPlayer.cpp

    src/input/InputInjector.h
    src/input/InputInjector.cpp

    src/transfer/FileTransferManager.h
    src/transfer/FileTransferManager.cpp

    src/network/ReliableUdpChannel.h
    src/network/ReliableUdpChannel.cpp
    src/network/RendezvousClient.h
    src/network/RendezvousClient.cpp
    src/network/SecureConnection.h
    src/network/SecureConnection.cpp
    src/network/LanDiscovery.h
    src/network/LanDiscovery.cpp
    src/network/RemoteHostServer.h
    src/network/RemoteHostServer.cpp
    src/network/RemoteClientSession.h
    src/network/RemoteClientSession.cpp
)

add_library(nyandesk_core STATIC ${NYANDESK_CORE_SOURCES})
target_include_directories(nyandesk_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(nyandesk_core PUBLIC
    NYANDESK_VERSION_STRING="${PROJECT_VERSION}"
    NYANDESK_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    NYANDESK_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    NYANDESK_VERSION_PATCH=${PROJECT_VERSION_PATCH}
)
target_link_libraries(nyandesk_core PUBLIC
    Qt6::Core
    Qt6::Gui
    Qt6::Network
    opus
    d3d11
    dxgi
    gdi32
    user32
    bcrypt
    mfplat
    mfuuid
    mfreadwrite
    wmcodecdspuuid
    ole32
    avrt
    mmdevapi
    ksuser
    shlwapi
    dwmapi
)

set(NYANDESK_UI_SOURCES
    src/ui/fluent/FluentTheme.h
    src/ui/fluent/FluentTheme.cpp
    src/ui/fluent/Win11WindowHelper.h
    src/ui/fluent/Win11WindowHelper.cpp
    src/ui/fluent/FluentWidgets.h
    src/ui/fluent/FluentWidgets.cpp
    src/ui/fluent/FluentWindow.h
    src/ui/fluent/FluentWindow.cpp

    src/ui/AccountLoginDialog.h
    src/ui/AccountLoginDialog.cpp
    src/ui/ConnectionApprovalDialog.h
    src/ui/ConnectionApprovalDialog.cpp
    src/ui/FileTransferDialog.h
    src/ui/FileTransferDialog.cpp
    src/ui/RemoteCanvasWidget.h
    src/ui/RemoteCanvasWidget.cpp
    src/ui/RemoteSessionWindow.h
    src/ui/RemoteSessionWindow.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
)

add_library(nyandesk_ui STATIC ${NYANDESK_UI_SOURCES})
target_include_directories(nyandesk_ui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(nyandesk_ui PUBLIC
    nyandesk_core
    Qt6::Widgets
    dwmapi
    uxtheme
    shell32
)

qt_add_executable(NyanDesk WIN32 src/main.cpp src/resources/icons.qrc)
target_link_libraries(NyanDesk PRIVATE nyandesk_ui)

# High-DPI per-monitor v2 manifest & Windows executable icon for crisp rendering on Windows 11
if(MSVC)
    target_sources(NyanDesk PRIVATE src/app.manifest src/resources/app.rc)
endif()

enable_testing()
add_executable(NyanDeskTests tests/CoreTests.cpp src/resources/icons.qrc)
target_link_libraries(NyanDeskTests PRIVATE
    nyandesk_ui
    Qt6::Test
)
add_test(NAME NyanDeskTests COMMAND NyanDeskTests)
get_filename_component(NYAN_QT6_ROOT "${Qt6_DIR}/../../.." ABSOLUTE)
set_tests_properties(NyanDeskTests PROPERTIES
    ENVIRONMENT "PATH=${NYAN_QT6_ROOT}/bin;$ENV{PATH};QT_PLUGIN_PATH=${NYAN_QT6_ROOT}/plugins;QT_QPA_PLATFORM=offscreen"
)
