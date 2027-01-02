cmake_minimum_required(VERSION 3.22)
project(rincast-headset-tests LANGUAGES CXX)
add_executable(passthrough-geometry-tests passthrough_geometry_tests.cpp)
target_compile_features(passthrough-geometry-tests PRIVATE cxx_std_20)
enable_testing()
add_executable(projection-pose-tests projection_pose_tests.cpp)
target_compile_features(projection-pose-tests PRIVATE cxx_std_20)
target_include_directories(projection-pose-tests PRIVATE ../app/src/main/cpp)
add_test(NAME projection-pose COMMAND projection-pose-tests)
add_test(NAME passthrough-geometry COMMAND passthrough-geometry-tests)
add_executable(desktop-input-tests desktop_input_tests.cpp ../app/src/main/cpp/app/desktop_input.cpp)
target_compile_features(desktop-input-tests PRIVATE cxx_std_20)
add_test(NAME desktop-input COMMAND desktop-input-tests)

# Per-PC monitor layouts: settings round trip and the pose math. No graphics headers needed.
add_executable(monitor-layout-tests monitor_layout_tests.cpp ../app/src/main/cpp/app/settings.cpp)
target_compile_features(monitor-layout-tests PRIVATE cxx_std_20)
target_include_directories(monitor-layout-tests PRIVATE ../app/src/main/cpp ../../shared/include ../../third_party)
target_compile_definitions(monitor-layout-tests PRIVATE NOMINMAX)
if(MSVC)
  target_compile_options(monitor-layout-tests PRIVATE /utf-8)
endif()
add_test(NAME monitor-layout COMMAND monitor-layout-tests)

# The desktop picture adjustments' reference math and their settings: no graphics headers needed.
add_executable(desktop-post-tests desktop_post_tests.cpp ../app/src/main/cpp/app/settings.cpp)
target_compile_features(desktop-post-tests PRIVATE cxx_std_20)
target_include_directories(desktop-post-tests PRIVATE ../app/src/main/cpp ../../shared/include ../../third_party)
target_compile_definitions(desktop-post-tests PRIVATE NOMINMAX)
add_test(NAME desktop-post COMMAND desktop-post-tests)

add_executable(multi-host-tests multi_host_tests.cpp ../app/src/main/cpp/app/settings.cpp)
target_compile_features(multi-host-tests PRIVATE cxx_std_20)
target_include_directories(multi-host-tests PRIVATE ../app/src/main/cpp ../../shared/include ../../third_party)
target_compile_definitions(multi-host-tests PRIVATE NOMINMAX)
if(MSVC)
  target_compile_options(multi-host-tests PRIVATE /utf-8)
endif()
add_test(NAME multi-host COMMAND multi-host-tests)

# Microphone settings: noise suppression's round trip and what the PC is told.
add_executable(mic-settings-tests mic_settings_tests.cpp ../app/src/main/cpp/app/settings.cpp)
target_compile_features(mic-settings-tests PRIVATE cxx_std_20)
target_include_directories(mic-settings-tests PRIVATE ../app/src/main/cpp ../../shared/include ../../third_party)
target_compile_definitions(mic-settings-tests PRIVATE NOMINMAX)
if(MSVC)
  target_compile_options(mic-settings-tests PRIVATE /utf-8)
endif()
add_test(NAME mic-settings COMMAND mic-settings-tests)

# Thumbstick touch gating (drift suppression): filter logic and settings round trip.
add_executable(thumbstick-filter-tests thumbstick_filter_tests.cpp ../app/src/main/cpp/app/settings.cpp)
target_compile_features(thumbstick-filter-tests PRIVATE cxx_std_20)
target_include_directories(thumbstick-filter-tests PRIVATE ../app/src/main/cpp ../../shared/include ../../third_party)
target_compile_definitions(thumbstick-filter-tests PRIVATE NOMINMAX)
if(MSVC)
  target_compile_options(thumbstick-filter-tests PRIVATE /utf-8)
endif()
add_test(NAME thumbstick-filter COMMAND thumbstick-filter-tests)

# Extended display refresh rate normalization, UI tier curation, and high-Hz phase bounds.
add_executable(refresh-rate-tests refresh_rate_tests.cpp)
target_compile_features(refresh-rate-tests PRIVATE cxx_std_20)
target_include_directories(refresh-rate-tests PRIVATE ../app/src/main/cpp)
target_compile_definitions(refresh-rate-tests PRIVATE NOMINMAX)
if(MSVC)
  target_compile_options(refresh-rate-tests PRIVATE /utf-8)
endif()
add_test(NAME refresh-rate COMMAND refresh-rate-tests)

# OpenXR swapchain acquire/wait/release state machine (timeout retry without invalid release).
add_executable(swapchain-state-tests swapchain_state_tests.cpp)
target_compile_features(swapchain-state-tests PRIVATE cxx_std_20)
target_include_directories(swapchain-state-tests PRIVATE ../app/src/main/cpp)
target_compile_definitions(swapchain-state-tests PRIVATE NOMINMAX)
if(MSVC)
  target_compile_options(swapchain-state-tests PRIVATE /utf-8)
endif()
add_test(NAME swapchain-state COMMAND swapchain-state-tests)

add_executable(vr-frame-recovery-tests vr_frame_recovery_tests.cpp)
target_compile_features(vr-frame-recovery-tests PRIVATE cxx_std_20)
target_include_directories(vr-frame-recovery-tests PRIVATE ../app/src/main/cpp ../../shared/include)
add_test(NAME vr-frame-recovery COMMAND vr-frame-recovery-tests)

# Desktop VR background: bitrate-density adaptive blur math and settings persistence.
add_executable(vr-backdrop-tests vr_backdrop_tests.cpp ../app/src/main/cpp/app/settings.cpp)
target_compile_features(vr-backdrop-tests PRIVATE cxx_std_20)
target_include_directories(vr-backdrop-tests PRIVATE ../app/src/main/cpp ../../shared/include ../../third_party)
target_compile_definitions(vr-backdrop-tests PRIVATE NOMINMAX)
if(MSVC)
  target_compile_options(vr-backdrop-tests PRIVATE /utf-8)
endif()
add_test(NAME vr-backdrop COMMAND vr-backdrop-tests)

# Optional host test of the actual OpenXR mask lifecycle. GLES headers are needed
# by xr_context.h, but no graphics libraries or headset are used by this test.
set(RINCAST_GLES_HEADERS "" CACHE PATH "Directory containing EGL/, GLES2/, GLES3/ and KHR/ headers")
if(RINCAST_GLES_HEADERS)
  add_executable(keyboard-input-tests keyboard_input_tests.cpp
    ../app/src/main/cpp/app/desktop_input.cpp
    ../app/src/main/cpp/keyboard/keyboard.cpp ../app/src/main/cpp/keyboard/kb_layout.cpp
    ../app/src/main/cpp/keyboard/kb_swipe.cpp)
  target_compile_features(keyboard-input-tests PRIVATE cxx_std_20)
  target_include_directories(keyboard-input-tests PRIVATE
    ${RINCAST_GLES_HEADERS} ../app/src/main/cpp ../../shared/include ../../third_party)
  target_compile_definitions(keyboard-input-tests PRIVATE NOMINMAX)
  if(MSVC)
    target_compile_options(keyboard-input-tests PRIVATE /utf-8)
  endif()
  add_test(NAME keyboard-input COMMAND keyboard-input-tests)
  set_tests_properties(keyboard-input PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../app/src/main/assets")
  add_executable(passthrough-runtime-tests passthrough_runtime_tests.cpp ../app/src/main/cpp/xr/passthrough_mask.cpp)
  target_compile_features(passthrough-runtime-tests PRIVATE cxx_std_20)
  target_include_directories(passthrough-runtime-tests PRIVATE
    ${RINCAST_GLES_HEADERS} ../../third_party/openxr ../../shared/include)
  target_compile_definitions(passthrough-runtime-tests PRIVATE NOMINMAX)
  add_test(NAME passthrough-runtime COMMAND passthrough-runtime-tests)
  add_executable(window-pinning-tests window_pinning_tests.cpp
    ../app/src/main/cpp/ui/window.cpp ../app/src/main/cpp/app/settings.cpp)
  target_compile_features(window-pinning-tests PRIVATE cxx_std_20)
  target_include_directories(window-pinning-tests PRIVATE
    ${RINCAST_GLES_HEADERS} ../app/src/main/cpp ../../shared/include ../../third_party)
  target_compile_definitions(window-pinning-tests PRIVATE NOMINMAX)
  add_test(NAME window-pinning COMMAND window-pinning-tests)
  add_executable(screen-snap-tests screen_snap_tests.cpp
    ../app/src/main/cpp/ui/window.cpp)
  target_compile_features(screen-snap-tests PRIVATE cxx_std_20)
  target_include_directories(screen-snap-tests PRIVATE
    ${RINCAST_GLES_HEADERS} ../app/src/main/cpp ../../shared/include ../../third_party)
  target_compile_definitions(screen-snap-tests PRIVATE NOMINMAX)
  add_test(NAME screen-snap COMMAND screen-snap-tests)
endif()
