cmake_minimum_required(VERSION 3.24)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_C_COMPILER "clang" CACHE STRING "C compiler" FORCE)
set(CMAKE_CXX_COMPILER "clang++" CACHE STRING "C++ compiler" FORCE)

# set (CMAKE_C_FLAGS "" CACHE STRING "C flags" FORCE)
# set (CMAKE_CXX_FLAGS "" CACHE STRING "C++ flags" FORCE)

project(NRage_Input_V2.4 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
set(CMAKE_INSTALL_RPATH "$ORIGIN/../../rt")
set(CMAKE_BUILD_RPATH "$ORIGIN/../../rt")
set(CMAKE_BUILD_WITH_INSTALL_RPATH TRUE)

# Optional: keep the source tree clean by using an out-of-source build.
if("${CMAKE_SOURCE_DIR}" STREQUAL "${CMAKE_BINARY_DIR}")
    message(WARNING "In-source build detected. It is recommended to build in a separate directory.")
endif()

get_filename_component(SRC_ROOT ${CMAKE_SOURCE_DIR}/.. ABSOLUTE)
set(SRC_DIR ${SRC_ROOT})

set(DOWS ${CMAKE_SOURCE_DIR}/dows-release)

add_compile_options(
    -mssse3
    -fms-extensions
    -ivfsoverlay ${DOWS}/win.yaml
    -Wall -Wextra
    -Wno-missing-field-initializers
    -Wno-empty-body
    -Wno-unused-parameter
    -ffast-math
    -ggdb
#    -fsanitize=address
)
#add_link_options(-fsanitize=address)

# TODO: enable LTO for Release when ready.
# add_compile_options($<$<CONFIG:Release>:-flto=thin>)

add_custom_command(
    OUTPUT ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/NRage_Input_V2.4.res
    COMMAND env ASAN_OPTIONS=detect_leaks=0 ${DOWS}/wrc
        -DIDC_STATIC=-1
        -I${SRC_DIR}
        -I${DOWS}/include
        -I${DOWS}/idl
        -o ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/NRage_Input_V2.4.res
        ${SRC_DIR}/NRagePluginV2.rc
    DEPENDS ${SRC_DIR}/NRagePluginV2.rc ${SRC_DIR}/resource.h
    COMMENT "Compiling NRagePluginV2.rc with wrc"
    VERBATIM
)
add_custom_target(nrage_res ALL DEPENDS ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/NRage_Input_V2.4.res)

set(NRAGE_SOURCES
    ${SRC_DIR}/Debug.cpp
    ${SRC_DIR}/ControllerInput.cpp
    ${SRC_DIR}/DirectInput.cpp
    ${SRC_DIR}/FileAccess.cpp
    ${SRC_DIR}/GBCart.cpp
    ${SRC_DIR}/goombasav/goombasav.c
    ${SRC_DIR}/goombasav/minilzo-2.06/minilzo.c
    ${SRC_DIR}/Interface.cpp
    ${SRC_DIR}/International.cpp
    ${SRC_DIR}/Luna.cpp
    ${SRC_DIR}/NRagePluginV2.cpp
    ${SRC_DIR}/PakIO.cpp
    ${SRC_DIR}/XInputController.cpp
)

add_library(NRage_Input_V2 SHARED ${NRAGE_SOURCES})

set_target_properties(NRage_Input_V2 PROPERTIES
    OUTPUT_NAME "NRage_Input_V2.4"
)

target_compile_definitions(NRage_Input_V2 PRIVATE
    NRAGE_EXPORTS
    DOWS __WINESRC__ WINE_UNICODE_NATIVE WINE_UNIX_LIB _M_X64
    WINVER=0x0600 _WIN32_WINNT=0x0600 _WIN32_IE=0x0600 _RICHEDIT_VER=0x0300
    _CRT_SECURE_NO_WARNINGS
)

target_include_directories(NRage_Input_V2 PRIVATE
    # Virtual case-insensitive root defined by ${DOWS}/win.yaml (vfs overlay).
    # Lets includes like <Windows.h> / <windows.h> resolve regardless of casing.
    /dows
    ${SRC_DIR}
    ${DOWS}/include
    ${DOWS}/include/ddk
    ${DOWS}/idl
)

target_link_libraries(NRage_Input_V2 PRIVATE
    ${DOWS}/lib/libxinput.so
    ${DOWS}/lib/libdinput.so
    freetype
    pthread
    dl
    m
)

target_link_options(NRage_Input_V2 PRIVATE
    "-Wl,--version-script=${CMAKE_SOURCE_DIR}/nrage.sym")

add_dependencies(NRage_Input_V2 nrage_res)
