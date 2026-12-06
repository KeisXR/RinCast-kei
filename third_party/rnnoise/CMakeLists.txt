# RNNoise 0.2 (BSD-3-Clause) as a static library. Not linked into rincast-core:
# the built-in model weights belong only in the PC streamer (and opt-in tests),
# not in the headset APK. Use: add_subdirectory(.../third_party/rnnoise) and
# target_link_libraries(<target> PRIVATE rnnoise).
#
# Portable build: no x86 run-time CPU detection (its opus_select_arch() would
# collide with libopus). x86-64 uses the SSE2 kernels (baseline on every x64
# CPU), ARM64 uses NEON, everything else the generic C path.
cmake_minimum_required(VERSION 3.22)

if(TARGET rnnoise)
  return()
endif()

add_library(rnnoise STATIC
  src/denoise.c
  src/rnn.c
  src/pitch.c
  src/kiss_fft.c
  src/celt_lpc.c
  src/nnet.c
  src/nnet_default.c
  src/parse_lpcnet_weights.c
  src/rnnoise_data.c
  src/rnnoise_tables.c
)
target_include_directories(rnnoise
  PUBLIC ${CMAKE_CURRENT_LIST_DIR}/include
  PRIVATE ${CMAKE_CURRENT_LIST_DIR}/src
)
target_compile_definitions(rnnoise PRIVATE RNNOISE_BUILD _USE_MATH_DEFINES)
set_target_properties(rnnoise PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)

if(MSVC)
  target_compile_definitions(rnnoise PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(rnnoise PRIVATE /W0 /wd4068)
  # MSVC never predefines __SSE2__; every x64 CPU has it, so opt into the SSE2 kernels.
  if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|x64")
    target_compile_definitions(rnnoise PRIVATE OPUS_X86_MAY_HAVE_SSE OPUS_X86_MAY_HAVE_SSE2)
  endif()
else()
  target_compile_options(rnnoise PRIVATE -w)
  find_library(RNNOISE_LIBM m)
  if(RNNOISE_LIBM)
    target_link_libraries(rnnoise PRIVATE ${RNNOISE_LIBM})
  endif()
endif()

# Static linking next to libopus: RNNoise 0.2 already renames its copies of the
# Opus/LPCNet internals (celt_lpc, pitch_*, kiss_fft, compute_generic_*,
# parse_weights, ...) to rnn_* in its own headers, and with RTCD off it never
# defines opus_select_arch. The only remaining unprefixed globals are generic
# names; prefix them too so nothing else in a final link can collide.
# (Checked with `dumpbin /SYMBOLS rnnoise.lib` against opus.lib: no overlap.)
set(RNNOISE_PRIVATE_RENAMES
  compute_rnn
  eband20ms
)
foreach(sym IN LISTS RNNOISE_PRIVATE_RENAMES)
  target_compile_definitions(rnnoise PRIVATE ${sym}=rnnoise_priv_${sym})
endforeach()
