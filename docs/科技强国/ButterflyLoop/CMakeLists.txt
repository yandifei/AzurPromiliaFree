cmake_minimum_required(VERSION 3.22)
project(ButterflyLoop LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(CabbirdSDK CONFIG REQUIRED)
cabbird_add_plugin(butterfly_loop SOURCES plugin.cpp MANIFEST manifest.json
    PACKAGE_NAME ButterflyLoop OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/package/ButterflyLoop")
target_include_directories(butterfly_loop PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor")
target_compile_definitions(butterfly_loop PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX
    _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING)
target_compile_options(butterfly_loop PRIVATE /utf-8)
