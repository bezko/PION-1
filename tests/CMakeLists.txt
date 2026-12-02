# Host test harness for the PION/1 DSP core.
#
# The DSP sources are compiled for the host so that the algorithms can be
# verified without hardware.  This is a separate CMake project so that the
# host build never picks up the Pico SDK.

cmake_minimum_required(VERSION 3.13)
project(PION1_TESTS C)

set(CMAKE_C_STANDARD 11)

set(PION1_ROOT ${CMAKE_CURRENT_LIST_DIR}/..)

set(PION1_SYNTH_SOURCES
    ${PION1_ROOT}/src/dsp/dac.c
    ${PION1_ROOT}/src/dsp/fdn.c
    ${PION1_ROOT}/src/dsp/sine_amp.c
    ${PION1_ROOT}/src/synth.c
    ${PION1_ROOT}/src/synth_table.c
)

add_executable(test_dsp
    test_dsp.c
    ${PION1_ROOT}/src/dsp/bitops.c
    ${PION1_SYNTH_SOURCES}
    ${PION1_ROOT}/src/dsp/mixer.c
    ${PION1_ROOT}/src/dsp/resample.c
    ${PION1_ROOT}/src/dsp/sine_table.c
    ${PION1_ROOT}/src/dsp/voices.c
    ${PION1_ROOT}/src/dsp/fdn.c
    ${PION1_ROOT}/src/midi.c
    ${PION1_ROOT}/src/params.c
)

target_include_directories(test_dsp PRIVATE
    ${PION1_ROOT}/src
    ${PION1_ROOT}/src/dsp
)

target_compile_options(test_dsp PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wshadow
)

target_link_libraries(test_dsp PRIVATE m)

enable_testing()
add_test(NAME dsp COMMAND test_dsp)

# ---------------------------------------------------------------------------
# Host renderer: renders the oscillator primitives to a WAV file so the
# result can be listened to and inspected without the hardware.
# ---------------------------------------------------------------------------
add_executable(render_host
    ${PION1_ROOT}/tools/render_host.c
    ${PION1_ROOT}/src/dsp/bitops.c
    ${PION1_ROOT}/src/dsp/dac.c
    ${PION1_ROOT}/src/dsp/mixer.c
    ${PION1_ROOT}/src/dsp/resample.c
    ${PION1_ROOT}/src/dsp/sine_amp.c
    ${PION1_ROOT}/src/dsp/sine_table.c
    ${PION1_ROOT}/src/dsp/voices.c
)

target_include_directories(render_host PRIVATE
    ${PION1_ROOT}/src
    ${PION1_ROOT}/src/dsp
)

target_compile_options(render_host PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wshadow
)

target_link_libraries(render_host PRIVATE m)

# ---------------------------------------------------------------------------
# Note renderer: plays a note list through exactly the synth the firmware
# runs (same voices, same FM, same envelope) and writes a WAV.  This is how a
# phrase is auditioned without the board.
# ---------------------------------------------------------------------------
add_executable(render_notes
    ${PION1_ROOT}/tools/render_notes.c
    ${PION1_ROOT}/src/dsp/resample.c
    ${PION1_SYNTH_SOURCES}
)

target_include_directories(render_notes PRIVATE
    ${PION1_ROOT}/src
    ${PION1_ROOT}/src/dsp
)

target_compile_options(render_notes PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wshadow
)

target_link_libraries(render_notes PRIVATE m)

# ---------------------------------------------------------------------------
# Bit-stream dump: one byte per bit at the 500 kHz bit rate, for the
# measurement script (tools/analyse_stream.py) and for a logic analyser.
# ---------------------------------------------------------------------------
add_executable(dump_bits
    ${PION1_ROOT}/tools/dump_bits.c
    ${PION1_SYNTH_SOURCES}
)

target_include_directories(dump_bits PRIVATE
    ${PION1_ROOT}/src
    ${PION1_ROOT}/src/dsp
)

target_compile_options(dump_bits PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wshadow
)

target_link_libraries(dump_bits PRIVATE m)

# ---------------------------------------------------------------------------
# Synth audition renderer: walks the oscillator voice through its own
# features (FM, bit-domain shaping) and writes both the reconstructed WAV
# and the raw 500 kHz bit stream that the playback pin actually shifts out.
# ---------------------------------------------------------------------------
add_executable(render_synth
    ${PION1_ROOT}/tools/render_synth.c
    ${PION1_ROOT}/src/dsp/bitops.c
    ${PION1_ROOT}/src/dsp/dac.c
    ${PION1_ROOT}/src/dsp/mixer.c
    ${PION1_ROOT}/src/dsp/resample.c
    ${PION1_ROOT}/src/dsp/sine_amp.c
    ${PION1_ROOT}/src/dsp/sine_table.c
    ${PION1_ROOT}/src/dsp/voices.c
)

target_include_directories(render_synth PRIVATE
    ${PION1_ROOT}/src
    ${PION1_ROOT}/src/dsp
)

target_compile_options(render_synth PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wshadow
)

target_link_libraries(render_synth PRIVATE m)
