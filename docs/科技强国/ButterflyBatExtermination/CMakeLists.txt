cmake_minimum_required(VERSION 3.22)
project(ButterflyBatExtermination LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(CabbirdSDK CONFIG REQUIRED)
cabbird_add_plugin(butterfly_bat_extermination SOURCES plugin.cpp MANIFEST manifest.json
    PACKAGE_NAME ButterflyBatExtermination OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/package/ButterflyBatExtermination")
target_include_directories(butterfly_bat_extermination PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor")
target_compile_definitions(butterfly_bat_extermination PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX
    _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING)
target_compile_options(butterfly_bat_extermination PRIVATE /utf-8)

