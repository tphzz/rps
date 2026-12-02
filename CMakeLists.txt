cmake_minimum_required(VERSION 3.22...3.25)

project(rps-plugin-scanner
    VERSION 0.2.1
    DESCRIPTION "RPS"
    LANGUAGES C CXX
)

# Windows vcpkg triplets produce MSVC-ABI binaries. Using GNU-targeting
# clang++ (e.g. MSYS2 clang64) with those libraries causes linker failures
# such as missing LIBCMTD/OLDNAMES import libs.
if(WIN32
   AND VCPKG_TARGET_TRIPLET MATCHES "^[^-]+-windows($|-)"
   AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
   AND NOT CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    message(FATAL_ERROR
        "Incompatible toolchain combination detected:\n"
        "  compiler: ${CMAKE_CXX_COMPILER}\n"
        "  triplet:  ${VCPKG_TARGET_TRIPLET}\n\n"
        "The selected vcpkg triplet uses MSVC ABI libraries, but this clang++ "
        "targets GNU/MinGW. Use one of:\n"
        "  1) clang-cl or cl.exe in a matching Visual Studio developer environment\n"
        "  2) clang++ with a MinGW triplet (for example x64-mingw-static).")
endif()

# Enforce strictly C++23
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(APPLE)
    # AppleClang gained C++23 flag support in CMake 3.22.4.
    # https://www.kitware.com/cmake-3-22-4-available-for-download/
    if(CMAKE_VERSION VERSION_LESS 3.22.4)
        message(FATAL_ERROR "macOS builds require CMake 3.22.4 or newer for AppleClang C++23 support.")
    endif()
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 23)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
    set(CMAKE_OBJCXX_EXTENSIONS OFF)
endif()

# A compiler targeting the MSVC ABI can still use a GNU-style driver.
set(RPS_MSVC_FRONTEND OFF)
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC"
   OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(RPS_MSVC_FRONTEND ON)
endif()

# Register tests from subdirectories without introducing a second test option.
option(RPS_BUILD_COORDINATOR_TESTS "Build RPS unit tests" ON)
enable_testing()

# MSVC global flags (applied to ALL targets, including third-party):
#   /EHa   — async exception handling, allows __try/__except with C++ objects.
#            Required because we wrap all plugin calls in SEH for crash safety.
#   /Zc:__cplusplus — report correct __cplusplus value (MSVC defaults to 199711L).
#            Needed by VST3 SDK's SMTG_CPP20 macro and std::filesystem::u8string.
if(RPS_MSVC_FRONTEND)
    # Force-replace /EHsc with /EHa in the cached CMAKE_CXX_FLAGS.
    # Must use CACHE FORCE because CMake caches this variable after compiler detection.
    string(REPLACE "/EHsc" "/EHa" _fixed_cxx_flags "${CMAKE_CXX_FLAGS}")
    if(NOT "${_fixed_cxx_flags}" MATCHES "/EHa")
        string(APPEND _fixed_cxx_flags " /EHa")
    endif()
    if(NOT "${_fixed_cxx_flags}" MATCHES "/Zc:__cplusplus")
        string(APPEND _fixed_cxx_flags " /Zc:__cplusplus")
    endif()
    set(CMAKE_CXX_FLAGS "${_fixed_cxx_flags}" CACHE STRING "" FORCE)
endif()

# Force static MSVC runtime to match static vcpkg dependencies (e.g. gRPC)
# We auto-enable this if we detect a static vcpkg triplet
if(VCPKG_TARGET_TRIPLET MATCHES "-static" AND NOT DEFINED RPS_MSVC_STATIC_RUNTIME)
    set(RPS_MSVC_STATIC_RUNTIME ON CACHE BOOL "Use static MSVC runtime (/MT)" FORCE)
else()
    option(RPS_MSVC_STATIC_RUNTIME "Use static MSVC runtime (/MT)" OFF)
endif()

if(WIN32
   AND RPS_MSVC_STATIC_RUNTIME
   AND (MSVC OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC"))
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    # Resolve LNK4098 by ignoring the runtime we're not using for each config.
    # Keep this only for cl.exe-style drivers; clang++ (MSVC target) does not
    # accept raw '/NODEFAULTLIB:...' in CMAKE_EXE_LINKER_FLAGS.
    if(RPS_MSVC_FRONTEND)
        set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} /NODEFAULTLIB:LIBCMTD")
        set(CMAKE_EXE_LINKER_FLAGS_DEBUG "${CMAKE_EXE_LINKER_FLAGS_DEBUG} /NODEFAULTLIB:LIBCMT")
    endif()
endif()

# Disable Boost Auto-Linking on Windows (CMake handles libraries explicitly)
add_definitions(-DBOOST_ALL_NO_LIB)

# Strict warnings — applied only to our own targets, not third-party code
add_library(rps_warnings INTERFACE)
if(RPS_MSVC_FRONTEND)
    target_compile_options(rps_warnings INTERFACE /W4 /WX /permissive- /utf-8
        /wd4324           # structure padded due to alignas — intentional for cache-line atomics
        /wd4267           # size_t to int conversion — unavoidable in protobuf generated code
    )
else()
    target_compile_options(rps_warnings INTERFACE -Wall -Wextra -Wpedantic -Werror)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # Boost.WinAPI/Interprocess uses nested anonymous types — suppress Clang warning
        target_compile_options(rps_warnings INTERFACE -Wno-nested-anon-types)
    endif()
endif()

if(WIN32)
    target_compile_definitions(rps_warnings INTERFACE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
        _WIN32_WINNT=0x0A00    # Target Windows 10+ (suppresses Boost.Asio warning)
    )
endif()

# Force static linking
if(WIN32 AND NOT MSVC AND NOT CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static -static-libgcc -static-libstdc++")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -static -static-libgcc -static-libstdc++")
endif()

# Boost: managed entirely by vcpkg
# Config mode is supported by CMake 3.22 and avoids the FindBoost/CMP0167 policy.
# https://cmake.org/cmake/help/v3.22/command/find_package.html#config-mode
find_package(Boost CONFIG REQUIRED COMPONENTS json program_options filesystem process interprocess uuid dll date_time crc)

# Find SQLite3
# Prefer the static library; fall back to shared via find_package
find_library(SQLITE3_STATIC_LIBRARY NAMES libsqlite3.a sqlite3.a)
if(SQLITE3_STATIC_LIBRARY)
    find_path(SQLITE3_INCLUDE_DIR NAMES sqlite3.h REQUIRED)
    add_library(SQLite3::SQLite3 UNKNOWN IMPORTED)
    set_target_properties(SQLite3::SQLite3 PROPERTIES
        IMPORTED_LOCATION "${SQLITE3_STATIC_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${SQLITE3_INCLUDE_DIR}"
    )
else()
    find_package(SQLite3 REQUIRED)
    # CMake 4.3 renamed the imported target; retain compatibility with 3.22.
    # https://cmake.org/cmake/help/v4.3/module/FindSQLite3.html#imported-targets
    if(NOT TARGET SQLite3::SQLite3)
        add_library(SQLite3::SQLite3 ALIAS SQLite::SQLite3)
    endif()
endif()

# Optional: VST2.4 plugin scanning (requires the proprietary VST2 SDK)
# Enable with: cmake -DRPS_ENABLE_VST2=ON
option(RPS_ENABLE_VST2 "Enable VST2.4 plugin scanning (requires VST2 SDK)" OFF)
if(RPS_ENABLE_VST2)
    set(RPS_VST2_SDK_PATH "${CMAKE_SOURCE_DIR}/libs/rps-core/include/rps/core/vstsdk2.4" CACHE PATH "Path to VST2.4 SDK root")
    if(NOT EXISTS "${RPS_VST2_SDK_PATH}/pluginterfaces/vst2.x/aeffect.h")
        message(FATAL_ERROR
            "VST2.4 SDK not found at: ${RPS_VST2_SDK_PATH}/pluginterfaces/vst2.x/aeffect.h\n"
            "Set -DRPS_VST2_SDK_PATH=/external/path/to/vstsdk2.4.\n"
            "Keep the proprietary SDK outside the source checkout."
        )
    endif()
    message(STATUS "VST2.4 support ENABLED (SDK: ${RPS_VST2_SDK_PATH})")
endif()

# Include directories for libraries
add_subdirectory(libs/rps-core)
add_subdirectory(libs/rps-proto)
add_subdirectory(libs/rps-ipc)
add_subdirectory(libs/rps-audio)
add_subdirectory(libs/rps-engine)
add_subdirectory(libs/rps-gui)
add_subdirectory(libs/rps-coordinator)

# Include directories for applications
add_subdirectory(apps/rps-standalone)
add_subdirectory(apps/rps-pluginscanner)
add_subdirectory(apps/rps-server)
add_subdirectory(apps/rps-vstscannermaster)
add_subdirectory(apps/rps-pluginhost)

# Example clients
add_subdirectory(examples/cpp)

