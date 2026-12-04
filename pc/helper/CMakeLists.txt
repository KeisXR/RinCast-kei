# RinCast Helper: optional SYSTEM service that injects the headset's input where the
# unelevated streamer can't (windows that run as administrator, the secure desktop).
add_executable(rincast-helper WIN32 src/main.cpp src/helper.rc)
set_target_properties(rincast-helper PROPERTIES OUTPUT_NAME "RinCast Helper")
target_include_directories(rincast-helper PRIVATE ../common)
target_compile_definitions(rincast-helper PRIVATE UNICODE _UNICODE)
target_link_libraries(rincast-helper PRIVATE advapi32 shell32 ole32 user32 wtsapi32)
if(MSVC)
  target_compile_options(rincast-helper PRIVATE /W3 /utf-8 /permissive-)
  target_link_options(rincast-helper PRIVATE /MANIFEST:NO)
endif()
