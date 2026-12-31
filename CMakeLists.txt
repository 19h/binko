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
find_package(ZLIB REQUIRED)

add_library(bink2dec STATIC
    src/core/cpu_features.cpp
    src/core/memory.cpp
    src/core/io.cpp
    src/core/switch_value.cpp
    src/core/async_pool.cpp
    src/core/parallel_grid.cpp
    src/core/runtime_math.cpp
    src/video/subtitles.cpp
    src/video/frame_list.cpp
    src/video/blitter.cpp
    src/video/input_normalize/input_normalize.cpp
    src/video/input_normalize/filters.cpp
    src/video/input_normalize/resample.cpp
    src/video/input_normalize/color_space.cpp
    src/video/input_normalize/hdr_convert.cpp
    src/video/input_normalize/hdr_tables.cpp
    src/video/decoder/decoder.cpp
    src/video/decoder/frame_decode.cpp
    src/video/decoder/playback.cpp
    src/video/bink1/decoder.cpp
    src/video/bink1/encoder/encoder.cpp
    src/video/bink1/encoder/analysis.cpp
    src/video/bink1/encoder/bitstream.cpp
    src/video/bink1/encoder/serialize.cpp
    src/video/bink2/decoder/decoder.cpp
    src/video/bink2/decoder/entropy.cpp
    src/video/bink2/decoder/blocks.cpp
    src/video/bink2/decoder/deblock.cpp
    src/video/bink2/decoder/rows.cpp
    src/video/bink2/encoder/encoder.cpp
    src/video/bink2/encoder/transform.cpp
    src/video/bink2/encoder/coefficients.cpp
    src/video/bink2/encoder/motion.cpp
    src/video/bink2/encoder/inter_plane.cpp
    src/video/bink2/encoder/sb.cpp
    src/video/bink2/encoder/rate.cpp
    src/video/bink2/encoder/inter_frame.cpp
    src/audio/fft.cpp
    src/audio/audio.cpp
    src/audio/audio_encoder.cpp
    src/audio/sound_source.cpp
    src/audio/sound_list.cpp
    src/container/container_writer.cpp
    src/encoder/clip_sound.cpp
    src/encoder/rate_control.cpp
    src/encoder/codec_switch.cpp
    src/encoder/rate_switch.cpp
    src/encoder/filter_switch.cpp
    src/encoder/input_list.cpp
    src/encoder/frame_queue.cpp
    src/encoder/sequence_encoder.cpp
    src/formats/common/media_format.cpp
    src/formats/avi/demuxer.cpp
    src/formats/avi/avi_reader.cpp
    src/formats/wav_reader.cpp
    src/formats/y4m_reader.cpp
    src/formats/smacker_reader.cpp
    src/formats/player_file.cpp
    src/formats/image/exr.cpp
    src/api/c_api.cpp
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
        ZLIB::ZLIB
)

# The encoders reproduce the reference bit for bit, so every float operation must
# round on its own. Fused multiply-adds (e.g. from -march=native) change results.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bink2dec PUBLIC -ffp-contract=off)
elseif(MSVC)
    target_compile_options(bink2dec PUBLIC /fp:precise)
endif()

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

# Reading of video, picture and sound files for the encoder. It has readers of its
# own for the picture formats, since the usual libraries give other pixels than RAD.
add_library(bink2clip STATIC
    src/api/c_encoder.cpp
    src/encoder/clip_encoder.cpp
    src/encoder/clip_source.cpp
    src/encoder/encode_options.cpp
    src/video/frame_converter.cpp
    src/audio/sound_mixer.cpp
    src/formats/image/reader.cpp
    src/formats/image/bmp.cpp
    src/formats/image/jpeg.cpp
    src/formats/image/png.cpp
    src/formats/image/tga.cpp
    src/formats/image/tiff.cpp
    src/formats/mov/codecs.cpp
    src/formats/mov/jpeg.cpp
    src/formats/mov/png.cpp
    src/formats/mov/prores.cpp
    src/formats/mov/reader.cpp
)
add_library(bink2::clip ALIAS bink2clip)
target_link_libraries(bink2clip PUBLIC bink2::dec PRIVATE ZLIB::ZLIB)
target_include_directories(bink2clip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bink2clip PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

if(BINK2_BUILD_TOOLS)
    add_executable(bink2_info tools/bink2_info.cpp)
    target_link_libraries(bink2_info PRIVATE bink2::dec)
    add_executable(bink2_encode tools/bink2_encode.cpp)
    target_link_libraries(bink2_encode PRIVATE bink2::clip)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(bink2_info PRIVATE -Wall -Wextra -Wpedantic)
        target_compile_options(bink2_encode PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(BINK2_BUILD_TESTS)
    enable_testing()
    add_executable(bink2_tests
        tests/test_main.cpp
        tests/core/test_bit_writer.cpp
        tests/core/test_parallel_grid.cpp
        tests/core/test_runtime_math.cpp
        tests/core/test_switch_value.cpp
        tests/audio/test_audio_encoder.cpp
        tests/audio/test_fft_audio.cpp
        tests/audio/test_sound_list.cpp
        tests/audio/test_sound_source.cpp
        tests/audio/test_wav_reader.cpp
        tests/video/test_bink1.cpp
        tests/video/test_bink1_encoder.cpp
        tests/video/test_bink2.cpp
        tests/video/test_bink2_encoder.cpp
        tests/video/test_bitstream_subtitles.cpp
        tests/video/test_blitter.cpp
        tests/video/test_frame_list.cpp
        tests/video/input_normalize/sdr.cpp
        tests/video/input_normalize/hdr.cpp
        tests/video/input_normalize/color_filter.cpp
        tests/video/input_normalize/exr.cpp
        tests/encoder/test_bink_input.cpp
        tests/encoder/test_clip.cpp
        tests/encoder/test_codec_switch.cpp
        tests/encoder/test_container_writer.cpp
        tests/encoder/test_filter_switch.cpp
        tests/encoder/test_frame_queue.cpp
        tests/encoder/test_rate_control.cpp
        tests/encoder/test_rate_switch.cpp
        tests/formats/test_avi_reader.cpp
        tests/formats/test_exr_reader.cpp
        tests/formats/test_mov.cpp
        tests/formats/test_smacker.cpp
        tests/formats/test_y4m_reader.cpp
    )
    target_link_libraries(bink2_tests PRIVATE bink2::clip)
    target_include_directories(bink2_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(bink2_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME bink2_full_suite COMMAND bink2_tests)

    # Hashes of what RAD's encoders made from random clips and streams of sound.
    set(BINK2_NATIVE ${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder/oracle/native)
    add_library(bink2_random STATIC ${BINK2_NATIVE}/corpus.cpp ${BINK2_NATIVE}/random_clip.cpp
                                    ${BINK2_NATIVE}/random_file.cpp ${BINK2_NATIVE}/random_prores.cpp
                                    ${BINK2_NATIVE}/random_sound.cpp)
    target_include_directories(bink2_random PUBLIC ${BINK2_NATIVE} ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(bink2_random PUBLIC bink2::clip)
    add_executable(check_corpus ${BINK2_NATIVE}/check_corpus.cpp)
    target_link_libraries(check_corpus PRIVATE bink2_random)
    add_test(NAME native_corpus_matches_rad COMMAND check_corpus ${BINK2_NATIVE}/corpus.txt)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(bink2_random PUBLIC -Wall -Wextra -Wpedantic -Wshadow)
    endif()
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND AND TARGET bink2_encode)
        add_test(NAME cli_oracle_byte_exact
                 COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder/oracle/run_cli_oracle.py
                         --encoder $<TARGET_FILE:bink2_encode>)
        set_tests_properties(cli_oracle_byte_exact PROPERTIES SKIP_RETURN_CODE 77)
        # Hashes of files RAD made from generated clips; needs numpy.
        execute_process(COMMAND ${Python3_EXECUTABLE} -c "import numpy"
                        RESULT_VARIABLE BINK2_NO_NUMPY OUTPUT_QUIET ERROR_QUIET)
        if(NOT BINK2_NO_NUMPY)
            add_test(NAME fuzz_corpus_matches_rad
                     COMMAND ${Python3_EXECUTABLE}
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder/oracle/rad_fuzz.py
                         --check ${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder/oracle/fuzz_corpus.json
                         --encoder $<TARGET_FILE:bink2_encode>)
        endif()
    endif()
endif()
