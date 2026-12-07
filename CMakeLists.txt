cmake_minimum_required(VERSION 3.15)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE INTERNAL "")

# Fix for GCC on macOS - set library paths BEFORE project() call
if(APPLE)
    # Prefer the Apple clang toolchain
    if(NOT CMAKE_C_COMPILER)
        set(CMAKE_C_COMPILER "/usr/bin/clang" CACHE FILEPATH "" FORCE)
    endif()
    if(NOT CMAKE_CXX_COMPILER)
        set(CMAKE_CXX_COMPILER "/usr/bin/clang++" CACHE FILEPATH "" FORCE)
    endif()

    set(CMAKE_EXE_LINKER_FLAGS_INIT "-L/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk/usr/lib")
    set(CMAKE_SHARED_LINKER_FLAGS_INIT "-L/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk/usr/lib")
    set(CMAKE_MODULE_LINKER_FLAGS_INIT "-L/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk/usr/lib")
endif()

project(PathSpace LANGUAGES C CXX)

# Define the C++ standard to use
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Prototype: encode generic NodeData values with the C++26 static-reflection codec
# (src/pathspace/type/ReflectionCodec.hpp) instead of Alpaca. Same wire format; see
# docs/Plan_Reflection_Serialization.md. Needs P2996 static reflection, e.g. GCC 16: cmake -DCMAKE_CXX_COMPILER=g++-16 -DPATHSPACE_REFLECTION_SERIALIZATION=ON
option(PATHSPACE_REFLECTION_SERIALIZATION "Serialize generic values with the C++26 reflection codec (needs P2996, e.g. GCC 16)" OFF)
if(PATHSPACE_REFLECTION_SERIALIZATION)
    set(CMAKE_CXX_STANDARD 26)
    set(PATHSPACE_REFLECTION_FLAGS "-freflection")
    include(CheckCXXSourceCompiles)
    set(_pathspace_saved_required_flags "${CMAKE_REQUIRED_FLAGS}")
    set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} -std=c++26 ${PATHSPACE_REFLECTION_FLAGS}")
    check_cxx_source_compiles("
        #include <meta>
        #if !defined(__cpp_impl_reflection)
        #error no reflection
        #endif
        struct Probe { int a; double b; };
        static_assert(std::meta::nonstatic_data_members_of(
            ^^Probe, std::meta::access_context::unchecked()).size() == 2);
        int main() { return 0; }
    " PATHSPACE_COMPILER_HAS_REFLECTION)
    set(CMAKE_REQUIRED_FLAGS "${_pathspace_saved_required_flags}")
    if(NOT PATHSPACE_COMPILER_HAS_REFLECTION)
        message(FATAL_ERROR
            "PATHSPACE_REFLECTION_SERIALIZATION=ON needs a compiler with C++26 static reflection (P2996); "
            "${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION} does not "
            "provide them. Use e.g. GCC 16 (-DCMAKE_CXX_COMPILER=g++-16) or turn the option OFF.")
    endif()
endif()

# Add options for sanitizers
option(ENABLE_THREAD_SANITIZER "Enable Thread Sanitizer" OFF)
# ASan is on by default for non-Release builds; Release builds default to off
# (pass -DENABLE_ADDRESS_SANITIZER=ON to override).
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set(PATHSPACE_ASAN_DEFAULT OFF)
else()
    set(PATHSPACE_ASAN_DEFAULT ON)
endif()
option(ENABLE_ADDRESS_SANITIZER "Enable Address Sanitizer" ${PATHSPACE_ASAN_DEFAULT})
option(ENABLE_UNDEFINED_SANITIZER "Enable Undefined Behavior Sanitizer" OFF)
option(ENABLE_CODE_COVERAGE "Enable coverage instrumentation (gcov/llvm-cov)" OFF)

# Check if Clang is used, set it to use libc++
if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    #add_compile_options(-D__cpp_concepts=202002L)
    #add_compile_options(-Wno-builtin-macro-redefined)
    add_compile_options(-stdlib=libc++)
    add_link_options(-stdlib=libc++)
    #add_link_options(-lc++abi)
    #set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fuse-ld=lld")
endif()

# Apply sanitizer flags if enabled
if(ENABLE_THREAD_SANITIZER)
    add_compile_options(-fsanitize=thread)
    add_link_options(-fsanitize=thread)
elseif(ENABLE_ADDRESS_SANITIZER)
    add_compile_options(-fsanitize=address)
    add_link_options(-fsanitize=address)
elseif(ENABLE_UNDEFINED_SANITIZER)
    add_compile_options(-fsanitize=undefined)
    add_link_options(-fsanitize=undefined)
endif()

if(ENABLE_CODE_COVERAGE)
    add_compile_options(--coverage)
    add_link_options(--coverage)
    add_compile_definitions(PATHSPACE_COVERAGE_BUILD=1)
endif()

# Some libc++ SDKs lack std::bad_expected_access<void> symbols in the dylib.
# Detect linkability up-front and enable a local shim if needed.
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_STANDARD 23)
if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} -stdlib=libc++")
endif()
check_cxx_source_compiles("
    #include <expected>
    struct BadVoid : std::bad_expected_access<void> {
        BadVoid() : std::bad_expected_access<void>() {}
        using std::bad_expected_access<void>::what;
    };
    int main() {
        BadVoid v;
        return v.what()[0] == 0;
    }
" PATHSPACE_STD_EXPECTED_LINKS)
if (NOT PATHSPACE_STD_EXPECTED_LINKS)
    set(PATHSPACE_NEEDS_EXPECTED_SHIM ON)
endif()

# Architectural features permanently enabled (no gating)
enable_testing()
# Warning policy. Applied per target via pathspace_enable_warnings().
option(PATHSPACE_WARNINGS "Build PathSpace targets with extra compiler warnings" ON)
option(PATHSPACE_WERROR "Treat compiler warnings as errors (used by CI)" OFF)
option(PATHSPACE_CLANG_TIDY "Run clang-tidy on the PathSpace library during the build (needs clang-tidy)" OFF)
function(pathspace_enable_warnings target)
    if(NOT PATHSPACE_WARNINGS)
        return()
    endif()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    # -Wshadow is enforced for the library only; nested SUBCASEs in tests shadow by design.
    cmake_parse_arguments(PARSE_ARGV 1 PSW "SHADOW" "" "")
    if(PSW_SHADOW)
        target_compile_options(${target} PRIVATE -Wshadow)
    endif()
    if(PATHSPACE_WERROR)
        target_compile_options(${target} PRIVATE -Werror)
    endif()
endfunction()

add_subdirectory(src/pathspace)
add_subdirectory(tests)
add_subdirectory(bench)

# Documentation (Doxygen)
option(ENABLE_DOXYGEN "Enable generating Doxygen API documentation (target: docs)" OFF)
find_package(Doxygen QUIET)

if(ENABLE_DOXYGEN AND DOXYGEN_FOUND)
    set(DOXYGEN_OUTPUT_DIR "${CMAKE_SOURCE_DIR}/docs/doxygen")
    file(MAKE_DIRECTORY "${DOXYGEN_OUTPUT_DIR}")

    set(DOXYFILE_PATH "${CMAKE_BINARY_DIR}/Doxyfile")

    file(WRITE "${DOXYFILE_PATH}"
"PROJECT_NAME           = PathSpace
PROJECT_NUMBER         = ${PROJECT_VERSION}
OUTPUT_DIRECTORY       = ${DOXYGEN_OUTPUT_DIR}
GENERATE_HTML          = YES
HTML_OUTPUT            = html
GENERATE_LATEX         = NO
QUIET                  = YES
WARN_AS_ERROR          = NO
EXTRACT_ALL            = YES
EXTRACT_PRIVATE        = NO
EXTRACT_STATIC         = NO
INPUT                  = ${CMAKE_SOURCE_DIR}/src/pathspace ${CMAKE_SOURCE_DIR}/README.md ${CMAKE_SOURCE_DIR}/docs
RECURSIVE              = YES
FILE_PATTERNS          = *.hpp *.h *.cpp *.md
USE_MDFILE_AS_MAINPAGE = ${CMAKE_SOURCE_DIR}/README.md
")

    add_custom_command(
        OUTPUT "${DOXYGEN_OUTPUT_DIR}/html/index.html"
        COMMAND "${DOXYGEN_EXECUTABLE}" "${DOXYFILE_PATH}"
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
        COMMENT "Generating API documentation with Doxygen"
        VERBATIM
    )

    add_custom_target(docs DEPENDS "${DOXYGEN_OUTPUT_DIR}/html/index.html")
elseif(ENABLE_DOXYGEN)
    message(WARNING "Doxygen requested but not found; 'docs' target will be unavailable.")
endif()

if(CMAKE_EXPORT_COMPILE_COMMANDS)
    add_custom_target(
        copy-compile-commands ALL
        ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_BINARY_DIR}/compile_commands.json
        ${CMAKE_SOURCE_DIR}/compile_commands.json
        DEPENDS ${CMAKE_BINARY_DIR}/compile_commands.json
    )
endif()
