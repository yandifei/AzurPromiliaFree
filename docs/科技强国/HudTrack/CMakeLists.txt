cmake_minimum_required(VERSION 3.22)
project(HudTrack LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(CabbirdSDK CONFIG REQUIRED)
cabbird_add_plugin(hud_track SOURCES plugin.cpp MANIFEST manifest.json
    PACKAGE_NAME HudTrack OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/package/HudTrack")
target_include_directories(hud_track PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor")
target_compile_definitions(hud_track PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(hud_track PRIVATE /utf-8)
