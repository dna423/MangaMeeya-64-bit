cmake_minimum_required(VERSION 3.20)
project(MangaMeeyaX64 VERSION 1.40.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

if(MSVC)
    message(FATAL_ERROR "MangaMeeyaX64 currently requires llvm-mingw / MinGW-w64 (static .a dependencies); MSVC is not supported.")
else()
    add_compile_options(-Wall -Wextra -Wno-unused-parameter)
    add_link_options(-static)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
        add_compile_options(-gcodeview)
        add_link_options(-Wl,--pdb=)
    endif()
endif()

# 1. Third-party static dependencies (zero external codec DLLs except x64 7z.dll)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# zlib
set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
add_subdirectory(third_party/zlib EXCLUDE_FROM_ALL)
if(TARGET zlibstatic)
    set(MM_ZLIB_TARGET zlibstatic)
else()
    set(MM_ZLIB_TARGET zlib)
endif()

# libpng
set(PNG_SHARED OFF CACHE BOOL "" FORCE)
set(PNG_STATIC ON CACHE BOOL "" FORCE)
set(PNG_TESTS OFF CACHE BOOL "" FORCE)
set(PNG_TOOLS OFF CACHE BOOL "" FORCE)
set(PNG_EXECUTABLES OFF CACHE BOOL "" FORCE)
set(PNG_FRAMEWORK OFF CACHE BOOL "" FORCE)
set(ZLIB_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib;${CMAKE_CURRENT_BINARY_DIR}/third_party/zlib" CACHE PATH "" FORCE)
set(ZLIB_LIBRARY "${CMAKE_CURRENT_BINARY_DIR}/third_party/zlib/libzlibstatic.a" CACHE STRING "" FORCE)
add_subdirectory(third_party/libpng EXCLUDE_FROM_ALL)

# libjpeg-turbo (prebuilt separately with NASM SIMD into build_deps/libjpeg-turbo)
set(MM_JPEG_BUILD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build_deps/libjpeg-turbo")
add_library(jpeg-static STATIC IMPORTED GLOBAL)
set_target_properties(jpeg-static PROPERTIES
    IMPORTED_LOCATION "${MM_JPEG_BUILD_DIR}/libjpeg.a"
)

# libwebp + webpdemux
set(WEBP_BUILD_ANIM_UTILS OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_CWEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_DWEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_GIF2WEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_IMG2WEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_VWEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_WEBPINFO OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_LIBWEBPMUX ON CACHE BOOL "" FORCE)
set(WEBP_BUILD_WEBPMUX OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_EXTRAS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/libwebp EXCLUDE_FROM_ALL)

# lcms2 (CMYK / AdobeRGB / Display P3 ICC -> sRGB, strictly static!)
set(LCMS2_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(LCMS2_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(LCMS2_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LCMS2_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/lcms2 EXCLUDE_FROM_ALL)
if(TARGET lcms2_static)
    set(MM_LCMS2_TARGET lcms2_static)
else()
    set(MM_LCMS2_TARGET lcms2)
endif()

# libavif + prebuilt static dav1d (zero Windows Store AV1 extension dependency!)
set(MM_DAV1D_BUILD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build_deps/dav1d")
add_library(dav1d::dav1d STATIC IMPORTED GLOBAL)
set_target_properties(dav1d::dav1d PROPERTIES
    IMPORTED_LOCATION "${MM_DAV1D_BUILD_DIR}/src/libdav1d.a"
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dav1d/include;${MM_DAV1D_BUILD_DIR}/include"
)
set(AVIF_CODEC_DAV1D "SYSTEM" CACHE STRING "" FORCE)
set(AVIF_CODEC_AOM "OFF" CACHE STRING "" FORCE)
set(AVIF_CODEC_LIBGAV1 "OFF" CACHE STRING "" FORCE)
set(AVIF_CODEC_RAV1E "OFF" CACHE STRING "" FORCE)
set(AVIF_CODEC_SVT "OFF" CACHE STRING "" FORCE)
set(AVIF_LIBYUV "OFF" CACHE STRING "" FORCE)
set(AVIF_LIBSHARPYUV "OFF" CACHE STRING "" FORCE)
set(AVIF_ZLIBPNG "OFF" CACHE STRING "" FORCE)
set(AVIF_JPEG "OFF" CACHE STRING "" FORCE)
set(AVIF_BUILD_APPS OFF CACHE BOOL "" FORCE)
set(AVIF_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(AVIF_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(AVIF_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/libavif EXCLUDE_FROM_ALL)

# 2. Precompiled DXBC Shader Header (compiled from shaders/lanczos3.hlsl via fxc.exe /O3 /Ges)
# Eliminates runtime D3DCompile latency and drops d3dcompiler_47.dll dependency completely!

# 3. Core Static Library
add_library(mm_sqlite STATIC third_party/sqlite/sqlite3.c)
target_include_directories(mm_sqlite PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite")
target_compile_definitions(mm_sqlite PRIVATE SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION=1)
if(NOT MSVC)
    target_compile_options(mm_sqlite PRIVATE -w)
endif()

add_library(mm_core STATIC
    src/logger.cpp
    src/path_sort.cpp
    src/archive_7z.cpp
    src/decoder.cpp
    src/webm_decoder.cpp
    src/config.cpp
    src/scroll_physics.cpp
    src/cache_pool.cpp
    src/thumb_store.cpp
    src/thumb_browser.cpp
    src/thumb_search.cpp
    src/rotation_store.cpp
    src/gamepad.cpp
    src/shell_os.cpp
)

target_include_directories(mm_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/7zip/CPP"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libjpeg-turbo/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/build_deps/libjpeg-turbo"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libpng"
    "${CMAKE_CURRENT_BINARY_DIR}/third_party/libpng"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libwebp/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lcms2/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libavif/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite"
)

target_link_libraries(mm_core PUBLIC
    jpeg-static
    png_static
    ${MM_ZLIB_TARGET}
    webp
    webpdemux
    ${MM_LCMS2_TARGET}
    avif
    mm_sqlite
    bcrypt
    shlwapi
    ole32
    oleaut32
    mfplat
    mfreadwrite
    mfuuid
    propsys
    windowscodecs
    uuid
    shell32
    comdlg32
)

# 4. D3D11 Renderer Static Library
add_library(mm_render STATIC
    src/renderer_d3d11.cpp
)
target_include_directories(mm_render PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders"
)
target_link_libraries(mm_render PUBLIC
    mm_core
    d3d11
    dxgi
    d2d1
    dwrite
)

# 5. GUI Application (with embedded MangaMeeya icon resource)
enable_language(RC)
add_executable(MangaMeeyaX64 WIN32
    src/main.cpp
    src/app_navigation.cpp
    src/app_thumbs.cpp
    src/app_search.cpp
    src/app_webtoon.cpp
    src/app_input.cpp
    src/dialogs.cpp
    resources/app.rc
)
target_link_libraries(MangaMeeyaX64 PRIVATE mm_render shell32 comctl32 comdlg32)
if(NOT MSVC)
    target_link_options(MangaMeeyaX64 PRIVATE -municode)
endif()

# 6. CLI Harness & Unit/GPU Tests
add_executable(mmx64_cli src/cli_harness.cpp)
target_link_libraries(mmx64_cli PRIVATE mm_core)
if(NOT MSVC)
    target_link_options(mmx64_cli PRIVATE -municode)
endif()

set(MM_ANY_TEST FALSE)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/phase1_tests.cpp")
    set(MM_ANY_TEST TRUE)
    add_executable(phase1_tests tests/phase1_tests.cpp)
    target_link_libraries(phase1_tests PRIVATE mm_core)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/phase2_tests.cpp")
    set(MM_ANY_TEST TRUE)
    add_executable(phase2_tests tests/phase2_tests.cpp)
    target_link_libraries(phase2_tests PRIVATE mm_render)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/phase3_tests.cpp")
    set(MM_ANY_TEST TRUE)
    add_executable(phase3_tests tests/phase3_tests.cpp)
    target_link_libraries(phase3_tests PRIVATE mm_render)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/phase4_tests.cpp")
    set(MM_ANY_TEST TRUE)
    add_executable(phase4_tests tests/phase4_tests.cpp)
    target_link_libraries(phase4_tests PRIVATE mm_render)
endif()
if(MM_ANY_TEST)
    enable_testing()
    foreach(mm_test phase1_tests phase2_tests phase3_tests phase4_tests)
        if(TARGET ${mm_test})
            add_test(NAME ${mm_test} COMMAND ${mm_test})
        endif()
    endforeach()
endif()
