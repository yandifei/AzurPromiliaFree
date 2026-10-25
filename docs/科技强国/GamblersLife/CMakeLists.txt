cmake_minimum_required(VERSION 3.22)
project(GamblersLife LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(CabbirdSDK CONFIG REQUIRED)
cabbird_add_plugin(gamblers_life SOURCES plugin.cpp MANIFEST manifest.json
    PACKAGE_NAME GamblersLife OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/package/GamblersLife")
target_include_directories(gamblers_life PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor")
target_compile_definitions(gamblers_life PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(gamblers_life PRIVATE /utf-8)
