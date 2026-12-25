cmake_minimum_required(VERSION 3.24)
project(obs_music_player VERSION 0.8.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

set(DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.deps" CACHE PATH "Path to OBS / Qt6 SDK deps")
set(QT6_DIR "${DEPS_DIR}/qt6-obs30" CACHE PATH "Path to OBS 30-compatible Qt6 SDK")
set(OBS_HEADERS_DIR "${DEPS_DIR}/obs-studio-30.0.0" CACHE PATH "Path to OBS 30.0.0 headers")
set(OBS_LIBS_DIR "${DEPS_DIR}/obs-libs" CACHE PATH "Path to obs.lib and obs-frontend-api.lib")
set(RUST_LIB_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../target/release/music_player_core.lib" CACHE FILEPATH "Path to Rust staticlib")

list(APPEND CMAKE_PREFIX_PATH "${QT6_DIR}")
find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)

add_library(obs_music_player MODULE
    audio-source.hpp
    audio-source.cpp
    desktop-exclude-source.hpp
    desktop-exclude-source.cpp
    player-dock.hpp
    player-dock.cpp
    update-ui.hpp
    update-ui.cpp
    module-entry.cpp
    music-ffi.h
)

set_target_properties(obs_music_player PROPERTIES
    PREFIX ""
    OUTPUT_NAME "obs_music_player"
)

set(OBS_FRONTEND_INCLUDE_DIR "${OBS_HEADERS_DIR}/frontend/api")
if(NOT EXISTS "${OBS_FRONTEND_INCLUDE_DIR}/obs-frontend-api.h")
    set(OBS_FRONTEND_INCLUDE_DIR "${OBS_HEADERS_DIR}/UI/obs-frontend-api")
endif()

target_include_directories(obs_music_player PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${OBS_HEADERS_DIR}/libobs"
    "${OBS_FRONTEND_INCLUDE_DIR}"
)

target_link_libraries(obs_music_player PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    "${OBS_LIBS_DIR}/obs.lib"
    "${OBS_LIBS_DIR}/obs-frontend-api.lib"
    "${RUST_LIB_PATH}"
    ws2_32
    bcrypt
    userenv
    ntdll
    advapi32
    crypt32
    secur32
    ncrypt
    shell32
    ole32
    oleaut32
    winmm
    mmdevapi
    avrt
    ksuser
    propsys
    runtimeobject
    user32
)

if(MSVC)
    target_compile_options(obs_music_player PRIVATE /W3 /utf-8 /EHsc)
    if(Qt6_VERSION VERSION_LESS "6.6.0")
        target_compile_options(obs_music_player PRIVATE "/FI${CMAKE_CURRENT_SOURCE_DIR}/msvc-qt65-compat.hpp")
    endif()
endif()
