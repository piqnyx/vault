# =============================================================================
# Beehive - Universal CMake Configuration
# =============================================================================

cmake_minimum_required(VERSION 3.22)

# Set project name and version
get_filename_component(PROJECT_NAME ${CMAKE_CURRENT_SOURCE_DIR} NAME)
project(${PROJECT_NAME} VERSION 1.0.0 LANGUAGES C CXX)

# Enable CPU-specific optimizations for native build
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64|i.86")
    add_compile_options(-march=native)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
    add_compile_options(-march=native)
endif()

# Modern C++ standard
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Sanitizers
# set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -fsanitize=undefined -g")
# set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -fsanitize=address -g")
# set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -fsanitize=thread -g")

# Automatically define sanitizer feature macros by active debug flags.
if(CMAKE_CXX_FLAGS_DEBUG MATCHES "-fsanitize=thread")
    add_definitions(-DBEEHIVE_TSAN_ENABLED)
endif()

if(CMAKE_CXX_FLAGS_DEBUG MATCHES "-fsanitize=address")
    add_definitions(-DBEEHIVE_ASAN_ENABLED)
endif()

if(CMAKE_CXX_FLAGS_DEBUG MATCHES "-fsanitize=undefined")
    add_definitions(-DBEEHIVE_UBSAN_ENABLED)
endif()

message(STATUS "=== Beehive ===")
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "System: ${CMAKE_SYSTEM_NAME}")
message(STATUS "Architecture: ${CMAKE_SYSTEM_PROCESSOR}")
message(STATUS "Tests enabled: ${BUILD_TESTS}")

# =============================================================================
# Output Directories
# =============================================================================

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# =============================================================================
# Architecture & Platform Detection
# =============================================================================

# Detect architecture family for general optimizations
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|X86_64|amd64|AMD64|x86|X86|i386|i686)")
    set(ARCH_FAMILY "x86")
    message(STATUS "Architecture family: Intel/AMD x86")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64|arm|ARM)")
    set(ARCH_FAMILY "arm")
    message(STATUS "Architecture family: ARM")
else()
    set(ARCH_FAMILY "unknown")
    message(STATUS "Architecture family: Unknown (${CMAKE_SYSTEM_PROCESSOR})")
endif()

# Platform detection
if(WIN32)
    set(PLATFORM_FAMILY "windows")
    message(STATUS "Platform family: Windows")
elseif(UNIX AND NOT APPLE)
    set(PLATFORM_FAMILY "linux")
    message(STATUS "Platform family: Linux")
elseif(APPLE)
    set(PLATFORM_FAMILY "macos")
    message(STATUS "Platform family: macOS")
else()
    set(PLATFORM_FAMILY "unknown")
    message(STATUS "Platform family: Unknown")
endif()

# =============================================================================
# Project Configuration Variables
# =============================================================================

# Toggle for including tests in build
option(BUILD_TESTS "Build test suite" ON)

# Configure file search patterns and directories
# Core source directories (always included)
set(CORE_SOURCE_DIRS
    "src"
    "include"
    # Add more core directories here as needed:
    # "lib"
    # "modules" 
    # "plugins"
)

# Optional source directories (can be toggled)
set(OPTIONAL_SOURCE_DIRS)
if(BUILD_TESTS)
    list(APPEND OPTIONAL_SOURCE_DIRS "tests")
endif()

# Combine all source directories
set(SOURCE_SEARCH_DIRS ${CORE_SOURCE_DIRS} ${OPTIONAL_SOURCE_DIRS})

# Configure file extensions for different types
# Add new source extensions here if needed (e.g., ".cc", ".cxx")
set(SOURCE_EXTENSIONS
    "*.cpp"
    "*.c"
    # Add more source extensions here as needed:
    # "*.cc"
    # "*.cxx"
)

# Add new header extensions here if needed (e.g., ".hh", ".hxx")
set(HEADER_EXTENSIONS
    "*.hpp"
    "*.h"
    # Add more header extensions here as needed:
    # "*.hh"
    # "*.hxx"
)

# Directories to exclude from search (build artifacts, docs, etc.)
set(EXCLUDED_DIRS "build" "cmake" "res" "opt" "out" "install" "docs" "examples" "old")

message(STATUS "")
message(STATUS "=== File Search Configuration ===")
message(STATUS "Search directories:")
foreach(search_dir ${SOURCE_SEARCH_DIRS})
    message(STATUS "  📁 ${search_dir}")
endforeach()
message(STATUS "Source extensions:")
foreach(extension ${SOURCE_EXTENSIONS})
    message(STATUS "  📄 ${extension}")
endforeach()
message(STATUS "Header extensions:")
foreach(extension ${HEADER_EXTENSIONS})
    message(STATUS "  📋 ${extension}")
endforeach()
message(STATUS "Excluded directories:")
foreach(excluded_dir ${EXCLUDED_DIRS})
    message(STATUS "  🚫 ${excluded_dir}")
endforeach()

# Build search patterns for source files
set(SOURCE_PATTERNS "")
foreach(search_dir ${SOURCE_SEARCH_DIRS})
    foreach(extension ${SOURCE_EXTENSIONS})
        list(APPEND SOURCE_PATTERNS "${search_dir}/${extension}")
    endforeach()
endforeach()

# Build search patterns for header files  
set(HEADER_PATTERNS "")
foreach(search_dir ${SOURCE_SEARCH_DIRS})
    foreach(extension ${HEADER_EXTENSIONS})
        list(APPEND HEADER_PATTERNS "${search_dir}/${extension}")
    endforeach()
endforeach()

# Find source files using configured patterns
file(GLOB_RECURSE PROJECT_SOURCES CONFIGURE_DEPENDS ${SOURCE_PATTERNS})

# Find header files using configured patterns
file(GLOB_RECURSE PROJECT_HEADERS CONFIGURE_DEPENDS ${HEADER_PATTERNS})

# Display found files with details
list(LENGTH PROJECT_SOURCES NUM_SOURCES)
list(LENGTH PROJECT_HEADERS NUM_HEADERS)

message(STATUS "")
message(STATUS "=== Source Files Discovery ===")
message(STATUS "Search patterns used:")
message(STATUS "  Sources: ${SOURCE_PATTERNS}")
message(STATUS "  Headers: ${HEADER_PATTERNS}")
message(STATUS "Total found: ${NUM_SOURCES} source files, ${NUM_HEADERS} header files")
message(STATUS "")

# Group and display source files by directory
message(STATUS "Found ${NUM_SOURCES} source files:")
set(PREV_DIR "")
foreach(source_file ${PROJECT_SOURCES})
    file(RELATIVE_PATH rel_path ${CMAKE_CURRENT_SOURCE_DIR} ${source_file})
    get_filename_component(file_dir ${rel_path} DIRECTORY)
    if(NOT file_dir STREQUAL PREV_DIR)
        message(STATUS "  📁 ${file_dir}/")
        set(PREV_DIR ${file_dir})
    endif()
    get_filename_component(file_name ${rel_path} NAME)
    message(STATUS "    📄 ${file_name}")
endforeach()

message(STATUS "")

# Group and display header files by directory  
message(STATUS "Found ${NUM_HEADERS} header files:")
set(PREV_DIR "")
list(SORT PROJECT_HEADERS)
foreach(header_file ${PROJECT_HEADERS})
    file(RELATIVE_PATH rel_path ${CMAKE_CURRENT_SOURCE_DIR} ${header_file})
    get_filename_component(file_dir ${rel_path} DIRECTORY)
    if(NOT file_dir STREQUAL PREV_DIR)
        message(STATUS "  📁 ${file_dir}/")
        set(PREV_DIR ${file_dir})
    endif()
    get_filename_component(file_name ${rel_path} NAME)
    message(STATUS "    📋 ${file_name}")
endforeach()
message(STATUS "")

# =============================================================================
# Main Target & Include Configuration
# =============================================================================

add_executable(${PROJECT_NAME} ${PROJECT_SOURCES} ${PROJECT_HEADERS})

# Find OpenSSL (needed for <openssl/evp.h> usage)
find_package(OpenSSL REQUIRED)
if(OpenSSL_FOUND)
    message(STATUS "Found OpenSSL: ${OpenSSL_VERSION}")
    target_link_libraries(${PROJECT_NAME} PRIVATE OpenSSL::Crypto)
    # OpenSSL::Crypto provides include directories and linking for modern CMake
else()
    message(WARNING "OpenSSL not found - crypto features may fail to build")
endif()

# Configure include directories for modern #include <path/file.hpp> style
# Adding root directory allows includes like: <include/crypto/hasher.hpp>, <tests/tests.hpp>
target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} # Root directory for absolute-style includes
)

# =============================================================================
# Compiler Configuration
# =============================================================================

# Basic compiler-specific flags
if(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE
        /W4 # High warning level
        /permissive- # Strict conformance
        $<$<CONFIG:Debug>:/Od /Zi> # Debug: No optimization, debug info
        $<$<CONFIG:Release>:/O2 /DNDEBUG> # Release: Optimize for speed
    )
else()
    target_compile_options(${PROJECT_NAME} PRIVATE
        -Wall -Wextra -Werror # Treat warnings as errors
        -Wpedantic # Strict ISO compliance
        -Wshadow -Wconversion -Wsign-conversion -Wdouble-promotion -Wformat=2
        -Wnull-dereference -Wcast-align -Woverloaded-virtual -Wnon-virtual-dtor
        -Wold-style-cast -Wuseless-cast -Wno-unused-variable -Wno-unused-parameter
        -fno-common -fstack-protector-strong -fPIC
        $<$<CONFIG:Debug>:-O0 -g -DDEBUG> # Debug: No optimization, debug symbols
        $<$<CONFIG:Release>:-O3 -DNDEBUG> # Release: Aggressive optimization
    )
endif()

# =============================================================================
# Platform-Specific Configuration
# =============================================================================

# Platform-specific compile definitions
target_compile_definitions(${PROJECT_NAME} PRIVATE
    BEEHIVE_ARCH_FAMILY_${ARCH_FAMILY}=1
    BEEHIVE_PLATFORM_${PLATFORM_FAMILY}=1
)

# Platform-specific libraries
#if(WIN32)
#    target_link_libraries(${PROJECT_NAME} PRIVATE ws2_32)
#endif()

# =============================================================================
# Summary
# =============================================================================

message(STATUS "")
message(STATUS "=== Build Summary ===")
message(STATUS "Project: ${PROJECT_NAME}")
message(STATUS "Architecture family: ${ARCH_FAMILY}")
message(STATUS "Platform family: ${PLATFORM_FAMILY}")
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "Output directory: ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
message(STATUS "====================")
message(STATUS "")
