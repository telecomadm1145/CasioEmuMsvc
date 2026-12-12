cmake_minimum_required(VERSION 3.10...3.22)

# Note: IOS variable is only available AFTER project(). Use CMAKE_SYSTEM_NAME before project().
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum iOS deployment version" FORCE)
elseif(APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS deployment version" FORCE)
endif()

project(GAME)

# After project(), set Xcode attributes so ALL targets (SDL2, SDL2_image, etc.) inherit the correct deployment target
if(IOS)
    set(CMAKE_XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET "14.0" CACHE STRING "" FORCE)
else()
    if(APPLE)
        set(CMAKE_XCODE_ATTRIBUTE_MACOSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "" FORCE)
    endif()
endif()

set(SDL_TEST OFF CACHE BOOL "Disable building the SDL_test library" FORCE)
option(BUILD_EXECUTABLE "Build a statically linked executable" OFF)
option(BUILD_MCP_PLUGIN "Build the MCP debugger plugin" ON)

if(NOT DEFINED BUILD_EXECUTABLE)
    if(ANDROID OR IOS)
        set(BUILD_EXECUTABLE OFF)
        message(STATUS "Auto-setting BUILD_EXECUTABLE: OFF (Mobile platform)")
    else()
        set(BUILD_EXECUTABLE ON)
        message(STATUS "Auto-setting BUILD_EXECUTABLE: ON (Desktop platform)")
    endif()
endif()

if(IOS)
    # let Xcode handle the team selection, remove the "-" default which causes an error.
    set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_STYLE "Automatic")
endif()

set(BUILD_EXECUTABLE ${BUILD_EXECUTABLE} CACHE BOOL "Build the project as an executable")

if(BUILD_EXECUTABLE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries" FORCE)
    message(STATUS "Executable build enabled. Subprojects will be built as static libraries.")
else()
    set(BUILD_SHARED_LIBS ON CACHE BOOL "Build shared libraries" FORCE)
endif()

if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
if(MSVC)
    if(BUILD_EXECUTABLE)
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    else()
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
    endif()

    # Enable PDB generation for Release build configuration
    string(REPLACE "/Zi" "" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
    string(REPLACE "/Z7" "" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /Zi")

    string(REPLACE "/Zi" "" CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE}")
    string(REPLACE "/Z7" "" CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE}")
    set(CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE} /Zi")

    string(REPLACE "/DEBUG" "" CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE}")
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} /DEBUG /OPT:REF /OPT:ICF")

    string(REPLACE "/DEBUG" "" CMAKE_SHARED_LINKER_FLAGS_RELEASE "${CMAKE_SHARED_LINKER_FLAGS_RELEASE}")
    set(CMAKE_SHARED_LINKER_FLAGS_RELEASE "${CMAKE_SHARED_LINKER_FLAGS_RELEASE} /DEBUG /OPT:REF /OPT:ICF")
endif()

# armeabi-v7a requires cpufeatures library
#include(AndroidNdkModules)
#android_ndk_import_module_cpufeatures()


# SDL sources are in a subfolder named "SDL"
add_subdirectory(SDL)

# On iOS, SDL2 builds as its own dylib (libSDL2.dylib) separate from the
# main executable's dylib. SDLUIKitDelegate is defined in
# SDL/src/video/uikit/SDL_uikitappdelegate.m and only referenced from
# outside libSDL2.dylib -- CasioEmuAppDelegate.mm subclasses it in the
# 'main' target. Nothing inside libSDL2.dylib itself calls it, so with
# -dead_strip on (Xcode's default dylib link), the linker treats that
# class's Objective-C metadata as unused and strips it from the dylib.
# main then fails to link with "Undefined symbols ... _OBJC_CLASS_$_SDLUIKitDelegate"
# even though SDL_uikitappdelegate.m compiled without error. -ObjC forces
# the linker to keep every class/category from any object file that
# defines one, which is exactly what's needed here.
if(IOS AND TARGET SDL2)
    target_link_options(SDL2 PRIVATE "-ObjC")
endif()

# Compilation of companion libraries
set(SDL2IMAGE_AVIF OFF CACHE BOOL "Disable AVIF" FORCE)
set(SDL2IMAGE_WEBP OFF CACHE BOOL "Disable WEBP" FORCE)
set(SDL2IMAGE_JXL OFF CACHE BOOL "Disable JXL" FORCE)
set(SDL2IMAGE_TIF OFF CACHE BOOL "Disable TIFF" FORCE)
add_subdirectory(SDL_image)
#add_subdirectory(SDL_mixer)
#add_subdirectory(SDL_ttf)

#set(TEMP_BUILD_EXECUTABLE ${BUILD_EXECUTABLE})
#set(BUILD_EXECUTABLE OFF CACHE BOOL "" FORCE)
#add_subdirectory(cpu_features)
#set(BUILD_EXECUTABLE ${TEMP_BUILD_EXECUTABLE} CACHE BOOL "" FORCE)

# add_subdirectory(lua)

if(NOT ANDROID AND NOT IOS)
    set(BUILD_EXAMPLES OFF CACHE BOOL "Disable discord-rpc examples" FORCE)
    add_subdirectory(discord-rpc)
    # discord-rpc turns on LTO for Release; GNU ld cannot read the resulting bitcode
    # archive when clang links the app on Linux.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET discord-rpc)
        set_property(TARGET discord-rpc PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE FALSE)
    endif()
endif()

# Your game and its CMakeLists.txt are in a subfolder named "src"
add_subdirectory(CasioEmuMsvc)

if(WIN32 AND BUILD_EXECUTABLE AND BUILD_MCP_PLUGIN)
    add_subdirectory(McpPlugin)
endif()