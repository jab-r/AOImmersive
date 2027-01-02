# Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
# GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
# The Mac sender. Use build.sh, which fetches and builds RAVENNAKIT's
# dependencies first.
cmake_minimum_required(VERSION 3.22)
project(aoimmersive_mac LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(RAV_EXAMPLES OFF CACHE BOOL "" FORCE)
set(RAV_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(../third_party/ravennakit ravennakit EXCLUDE_FROM_ALL)

find_package(FLAC CONFIG REQUIRED)

set(WARN -Wall -Wextra -Wpedantic)
set(RX_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../receiver/src)
set(TX ${CMAKE_CURRENT_SOURCE_DIR}/../sender)   # shared with the Linux sender

add_library(txcore STATIC ${TX}/src/ptp_track.c ${RX_SRC}/unicast.c ${RX_SRC}/discover.c ${TX}/src/audio_file.c ${TX}/src/arriving.c ${TX}/src/dsd_file.c ${TX}/src/m4a.cpp ${TX}/src/rtp_out.c
    ${TX}/src/player.cpp ${TX}/src/live.cpp ${TX}/src/play_queue.cpp ${TX}/src/speakers.cpp ${TX}/src/mix.cpp ${TX}/src/tx.cpp ${TX}/src/unicast_server.cpp
    ${TX}/src/correct.cpp ${TX}/src/binaural.cpp
    src/host_time_mac.c ${RX_SRC}/rtp.c)
target_include_directories(txcore PUBLIC ${TX}/src ${RX_SRC})
target_compile_options(txcore PRIVATE ${WARN})
target_link_libraries(txcore PUBLIC FLAC::FLAC)

# Apple's decoder, as it came: without our warnings.
set(ALAC ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/alac)
add_library(alac STATIC ${ALAC}/ALACDecoder.cpp ${ALAC}/ALACBitUtilities.c ${ALAC}/EndianPortable.c
    ${ALAC}/ag_dec.c ${ALAC}/dp_dec.c ${ALAC}/matrix_dec.c)
target_include_directories(alac SYSTEM PUBLIC ${ALAC})
target_compile_options(alac PRIVATE -w)
target_compile_definitions(alac PRIVATE TARGET_RT_LITTLE_ENDIAN=1)
target_link_libraries(txcore PRIVATE alac)

# The processing of the sound, room correction and the rendering for
# headphones, if the Convolver project is checked out beside this one.
# -DCONVOLVER= builds without.
set(CONVOLVER ${CMAKE_CURRENT_SOURCE_DIR}/../../Convolver CACHE PATH "Convolver checkout")
# Convolver renders for headphones with the Open Audio Renderer, if that is
# checked out beside this project as well and build.sh has had it built, by
# its own build, into oar/ here. It is some sixty libraries. -DOAR= builds
# without.
set(OAR ${CMAKE_CURRENT_SOURCE_DIR}/../../oar CACHE PATH "Open Audio Renderer checkout")
if(CONVOLVER AND EXISTS ${CONVOLVER}/src/convolver.cpp)
    if(NOT EXISTS ${CONVOLVER}/src/headphones.cpp)
        message(FATAL_ERROR "${CONVOLVER} is older than this sender needs, it has no src/headphones.cpp: "
                            "update it, or build with CONVOLVER=")
    endif()
    file(GLOB FIR_SRC ${CONVOLVER}/src/*.cpp)
    add_library(convolver STATIC ${FIR_SRC})
    target_include_directories(convolver PUBLIC ${CONVOLVER}/src)
    target_include_directories(convolver SYSTEM PRIVATE ${CONVOLVER}/third_party/pocketfft)
    target_compile_definitions(convolver INTERFACE HAVE_CONVOLVER)
    target_link_libraries(txcore PUBLIC convolver)
    set(OAR_LIBS "")
    if(OAR AND EXISTS ${OAR}/include/oar.h)
        file(GLOB_RECURSE OAR_LIBS ${CMAKE_BINARY_DIR}/oar/*.a)
    endif()
    if(OAR_LIBS)
        target_include_directories(convolver SYSTEM PRIVATE ${OAR}/include)
        target_compile_definitions(convolver PRIVATE HAVE_OAR)
        target_link_libraries(convolver PUBLIC ${OAR_LIBS} "-framework CoreFoundation")
    endif()
endif()

add_executable(ravenna-tx src/ravenna_tx.cpp src/coreaudio_input.cpp)
target_compile_options(ravenna-tx PRIVATE ${WARN})
target_link_libraries(ravenna-tx PRIVATE txcore ravennakit "-framework CoreAudio" "-framework AudioToolbox" "-framework CoreFoundation")

# What the web player runs to play files; here it hands them to a room's ravenna-tx.
add_executable(ravenna-play src/ravenna_play.c)
target_compile_options(ravenna-play PRIVATE ${WARN})
target_link_libraries(ravenna-play PRIVATE txcore)

# What the page of ravenna_control.py asks about this Mac's sound devices.
add_executable(sound-devices src/sound_devices.c)
target_compile_options(sound-devices PRIVATE ${WARN})
target_link_libraries(sound-devices PRIVATE "-framework CoreAudio" "-framework CoreFoundation")

# The virtual audio device: one driver, a sound device for each room. Not
# installed by the build; see install-vad.sh.
# libASPL's sources as they came, the generated ones included, without our
# warnings; its own build writes into its folder and does not nest.
file(GLOB ASPL_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libASPL/src/*.cpp)
add_library(libASPL STATIC EXCLUDE_FROM_ALL ${ASPL_SRC})
target_include_directories(libASPL SYSTEM PUBLIC ../third_party/libASPL/include)
target_compile_options(libASPL PRIVATE -w)
set_target_properties(libASPL PROPERTIES POSITION_INDEPENDENT_CODE ON PREFIX "")
add_library(vad MODULE vad/vad.cpp)   # built by default, with the rest
target_compile_options(vad PRIVATE ${WARN} -fblocks)
target_link_libraries(vad PRIVATE libASPL "-framework CoreAudio" "-framework CoreFoundation")
set_target_properties(vad PROPERTIES OUTPUT_NAME AOImmersive PREFIX "" SUFFIX "" BUNDLE TRUE BUNDLE_EXTENSION driver
    MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/vad/Info.plist.in)

add_executable(vad-test test/vad_test.cpp)
target_compile_options(vad-test PRIVATE ${WARN})
target_link_libraries(vad-test PRIVATE "-framework CoreAudio" "-framework CoreFoundation")
add_dependencies(vad-test vad)

add_executable(ptp-test-master test/ptp_test_master.c)
target_include_directories(ptp-test-master PRIVATE ${TX}/test)
target_compile_options(ptp-test-master PRIVATE ${WARN})
foreach(t ptp_track_test audio_file_test dsd_file_test rtp_check)
    string(REPLACE "_" "-" name ${t})
    add_executable(${name} ${TX}/test/${t}.c)
    target_compile_options(${name} PRIVATE ${WARN})
endforeach()
target_link_libraries(ptp-track-test PRIVATE txcore)
target_link_libraries(audio-file-test PRIVATE txcore)
target_link_libraries(dsd-file-test PRIVATE txcore)
add_executable(speakers-test ${TX}/test/speakers_test.cpp)
target_compile_options(speakers-test PRIVATE ${WARN})
target_link_libraries(speakers-test PRIVATE txcore)
add_executable(mix-test ${TX}/test/mix_test.cpp)
target_compile_options(mix-test PRIVATE ${WARN})
target_link_libraries(mix-test PRIVATE txcore)
add_executable(correct-test ${TX}/test/correct_test.cpp)
target_compile_options(correct-test PRIVATE ${WARN})
target_link_libraries(correct-test PRIVATE txcore)
add_executable(binaural-test ${TX}/test/binaural_test.cpp)
target_compile_options(binaural-test PRIVATE ${WARN})
target_link_libraries(binaural-test PRIVATE txcore)
add_executable(play-queue-test ${TX}/test/play_queue_test.cpp)
target_compile_options(play-queue-test PRIVATE ${WARN})
target_link_libraries(play-queue-test PRIVATE txcore)
add_executable(find-card-test ${TX}/test/find_card_test.cpp ${RX_SRC}/find_card.c)
target_compile_options(find-card-test PRIVATE ${WARN})
target_link_libraries(find-card-test PRIVATE txcore)
add_executable(audio-dump ${TX}/test/audio_dump.cpp)
target_compile_options(audio-dump PRIVATE ${WARN})
target_link_libraries(audio-dump PRIVATE txcore)
add_library(loopback-shim SHARED test/loopback_shim.c)
