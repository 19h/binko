cmake_minimum_required(VERSION 3.25)

project(bink2dec
    VERSION 2.7.0
    DESCRIPTION "Authoritative modern C++23 Bink 1 & Bink 2 video/audio decoder"
    LANGUAGES CXX C
)

option(BINK2_BUILD_TESTS "Build unit and end-to-end test suite" ON)
option(BINK2_BUILD_TOOLS "Build bink2_info CLI utility" ON)
option(BINK2_ENABLE_SIMD "Enable x86-64 SSE2/SSSE3/AVX2 accelerated kernels" ON)
option(BINK2_ENABLE_SANITIZERS "Enable ASan + UBSan for development builds" OFF)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)

add_library(bink2dec STATIC
    src/cpu_features.cpp
    src/memory.cpp
    src/io.cpp
    src/subtitles.cpp
    src/fft.cpp
    src/audio.cpp
    src/blitter.cpp
    src/bink1_decoder.cpp
    src/bink2_decoder.cpp
    src/async_pool.cpp
    src/decoder.cpp
    src/c_api.cpp
)
add_library(bink2::dec ALIAS bink2dec)

target_include_directories(bink2dec
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(bink2dec
    PUBLIC
        Threads::Threads
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bink2dec PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
        -Wnon-virtual-dtor
        -Woverloaded-virtual
        -Wcast-align
        -Wformat=2
    )
    if(BINK2_ENABLE_SANITIZERS)
        target_compile_options(bink2dec PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(bink2dec PUBLIC -fsanitize=address,undefined)
    endif()
elseif(MSVC)
    target_compile_options(bink2dec PRIVATE /W4 /permissive- /Zc:__cplusplus)
endif()

# Per-TU SIMD target enabling so baseline binary runs on any x86-64 while runtime-dispatched
# functions can use SSSE3/SSE4.1/AVX2 via __attribute__((target(...))) on GCC/Clang.
if(BINK2_ENABLE_SIMD AND (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64"))
    target_compile_definitions(bink2dec PUBLIC BINK2_X86_64_SIMD=1)
else()
    target_compile_definitions(bink2dec PUBLIC BINK2_X86_64_SIMD=0)
endif()

if(BINK2_BUILD_TOOLS)
    add_executable(bink2_info tools/bink2_info.cpp)
    target_link_libraries(bink2_info PRIVATE bink2::dec)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(bink2_info PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(BINK2_BUILD_TESTS)
    enable_testing()
    add_executable(bink2_tests
        tests/test_main.cpp
        tests/test_bitstream_subtitles.cpp
        tests/test_fft_audio.cpp
        tests/test_blitter.cpp
        tests/test_bink1.cpp
        tests/test_bink2.cpp
    )
    target_link_libraries(bink2_tests PRIVATE bink2::dec)
    target_include_directories(bink2_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(bink2_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME bink2_full_suite COMMAND bink2_tests)
endif()
