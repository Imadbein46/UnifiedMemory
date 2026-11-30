cmake_minimum_required(VERSION 3.18)
project(UnifiedMemoryASI LANGUAGES C CXX)

if(NOT WIN32)
  message(FATAL_ERROR "UnifiedMemory.asi is Windows-only. Use MSVC (VS 2019/2022) or MinGW-w64.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static CRT: no Visual C++ redistributable needed on the player's machine.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# --- MinHook (BSD-2-Clause) -------------------------------------------------
# SOURCE_SUBDIR points at a folder that does not exist, so FetchContent only
# downloads the sources and we compile them ourselves (no dependency on
# MinHook's own CMake target names).
include(FetchContent)
FetchContent_Declare(minhook
  GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
  GIT_TAG        v1.3.4
  SOURCE_SUBDIR  _download_only)
FetchContent_MakeAvailable(minhook)

file(GLOB_RECURSE MINHOOK_SOURCES CONFIGURE_DEPENDS "${minhook_SOURCE_DIR}/src/*.c")
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  list(FILTER MINHOOK_SOURCES EXCLUDE REGEX "hde32\\.c$")
else()
  list(FILTER MINHOOK_SOURCES EXCLUDE REGEX "hde64\\.c$")
endif()

add_library(minhook_static STATIC ${MINHOOK_SOURCES})
target_include_directories(minhook_static
  PUBLIC  "${minhook_SOURCE_DIR}/include"
  PRIVATE "${minhook_SOURCE_DIR}/src")

# --- the plugin -------------------------------------------------------------
add_library(UnifiedMemory SHARED src/UnifiedMemory.cpp)
target_include_directories(UnifiedMemory PRIVATE src)
target_link_libraries(UnifiedMemory PRIVATE minhook_static user32 gdi32 advapi32 psapi)
set_target_properties(UnifiedMemory PROPERTIES PREFIX "" SUFFIX ".asi")

if(MSVC)
  target_compile_options(UnifiedMemory PRIVATE /W4 /permissive- /utf-8)
else()
  target_compile_options(UnifiedMemory PRIVATE -Wall -Wextra)
  target_link_options(UnifiedMemory PRIVATE -static -static-libgcc -static-libstdc++)
endif()

# Copy the default INI next to the built .asi
add_custom_command(TARGET UnifiedMemory POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_SOURCE_DIR}/UnifiedMemory.ini" "$<TARGET_FILE_DIR:UnifiedMemory>/UnifiedMemory.ini")
