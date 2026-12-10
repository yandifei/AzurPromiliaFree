cmake_minimum_required(VERSION 3.22)
project(GlobalExtermination LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(CabbirdSDK CONFIG REQUIRED)
cabbird_add_plugin(global_extermination SOURCES plugin.cpp MANIFEST manifest.json
    PACKAGE_NAME GlobalExtermination OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/package/GlobalExtermination")
target_include_directories(global_extermination PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor")
target_compile_definitions(global_extermination PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX
    _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING)
target_compile_options(global_extermination PRIVATE /utf-8)
