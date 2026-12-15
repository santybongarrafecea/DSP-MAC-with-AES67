cmake_minimum_required(VERSION 3.16)
project(dsp_mac_aes67 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_library(aes67_ptp
  src/ptp/messages.cpp
  src/ptp/servo.cpp
  src/ptp/slave.cpp
  src/net/local_clock.cpp
  src/net/ptp_sockets.cpp
  src/net/udp_multicast.cpp
  src/aes67/rtp.cpp
  src/aes67/sdp.cpp
  src/aes67/rx_buffer.cpp
  src/engine/aes67_engine.cpp
  src/engine/discovery.cpp
  src/host/builtin.cpp
  src/host/rack.cpp
  src/util/json.cpp
  src/control/ws_server.cpp
  src/control/mixer_api.cpp
  src/mixer/catalog.cpp
  src/mixer/mixer.cpp
  src/host/plugin_scanner.cpp
)
if(APPLE)
  enable_language(OBJCXX)
  target_sources(aes67_ptp PRIVATE src/host/au_processor.cpp src/host/editor_mac.mm)
  set_source_files_properties(src/host/editor_mac.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
  target_link_libraries(aes67_ptp PUBLIC "-framework AudioToolbox" "-framework CoreFoundation"
    "-framework AppKit" "-framework CoreAudioKit" "-framework ScreenCaptureKit"
    "-framework CoreMedia" "-framework CoreVideo" "-framework CoreImage" "-framework ImageIO")
else()
  target_sources(aes67_ptp PRIVATE src/host/editor_stub.cpp)
endif()
option(DSP_WITH_VST3 "Cargar plugins VST3 (descarga el SDK de Steinberg)" ON)
if(DSP_WITH_VST3)
  include(cmake/vst3.cmake)
  target_sources(aes67_ptp PRIVATE src/host/vst3_processor.cpp)
  target_link_libraries(aes67_ptp PUBLIC vst3_hosting)
  target_compile_definitions(aes67_ptp PUBLIC DSP_WITH_VST3=1)
endif()
find_package(Threads REQUIRED)
target_link_libraries(aes67_ptp PUBLIC Threads::Threads)
target_include_directories(aes67_ptp PUBLIC src)
target_compile_options(aes67_ptp PRIVATE -Wall -Wextra -Wpedantic)

add_executable(ptpmon tools/ptpmon.cpp)
target_link_libraries(ptpmon PRIVATE aes67_ptp)
add_executable(aes67-sapls tools/aes67_sapls.cpp)
target_link_libraries(aes67-sapls PRIVATE aes67_ptp)
# UI web dentro del ejecutable.
set(WEB_FILES ${CMAKE_SOURCE_DIR}/web/index.html)
set(WEB_CPP ${CMAKE_BINARY_DIR}/web_assets.cpp)
add_custom_command(
  OUTPUT ${WEB_CPP}
  COMMAND ${CMAKE_COMMAND} -DOUT=${WEB_CPP} "-DFILES=${WEB_FILES}" -DBASE=${CMAKE_SOURCE_DIR}/web
          -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
  DEPENDS ${WEB_FILES} ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
  COMMENT "Incluyendo la UI web")

set(VERSION_CPP ${CMAKE_BINARY_DIR}/version.cpp)
add_custom_target(dsp_version
  COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR} -DOUT=${VERSION_CPP} -P ${CMAKE_SOURCE_DIR}/cmake/version.cmake
  BYPRODUCTS ${VERSION_CPP})
add_executable(aes67-dsp tools/aes67_dsp.cpp tools/demo_plugins.cpp ${WEB_CPP} ${VERSION_CPP})
add_dependencies(aes67-dsp dsp_version)
target_link_libraries(aes67-dsp PRIVATE aes67_ptp)
if(APPLE)
  add_executable(au-list tools/au_list.cpp)
  target_link_libraries(au-list PRIVATE aes67_ptp)
endif()

enable_testing()
foreach(t test_messages test_servo test_slave test_aes67 test_rack test_control)
  add_executable(${t} tests/${t}.cpp)
  target_link_libraries(${t} PRIVATE aes67_ptp)
  add_test(NAME ${t} COMMAND ${t})
endforeach()

if(DSP_WITH_VST3)
  dsp_add_test_vst3(DspTestGain tests/vst3/test_plugin.cpp ${CMAKE_BINARY_DIR}/test-vst3)
  dsp_add_test_vst3(DspTestHang tests/vst3/test_plugin.cpp ${CMAKE_BINARY_DIR}/test-vst3-bad)
  target_compile_definitions(DspTestHang PRIVATE DSP_TEST_HANG=1)
  dsp_add_test_vst3(DspTestCrash tests/vst3/test_plugin.cpp ${CMAKE_BINARY_DIR}/test-vst3-bad)
  target_compile_definitions(DspTestCrash PRIVATE DSP_TEST_CRASH=1)
  add_executable(test_scanner tests/test_scanner.cpp)
  target_link_libraries(test_scanner PRIVATE aes67_ptp)
  target_compile_definitions(test_scanner PRIVATE TEST_VST3_DIR="${CMAKE_BINARY_DIR}/test-vst3"
                             TEST_VST3_BAD_DIR="${CMAKE_BINARY_DIR}/test-vst3-bad")
  add_dependencies(test_scanner DspTestGain DspTestHang DspTestCrash)
  add_test(NAME test_scanner COMMAND test_scanner)
  add_executable(test_vst3 tests/test_vst3.cpp)
  target_link_libraries(test_vst3 PRIVATE aes67_ptp)
  target_compile_definitions(test_vst3 PRIVATE TEST_VST3_DIR="${CMAKE_BINARY_DIR}/test-vst3")
  add_dependencies(test_vst3 DspTestGain)
  add_test(NAME test_vst3 COMMAND test_vst3)
endif()

if(APPLE)
  add_executable(test_au tests/test_au.cpp)
  target_link_libraries(test_au PRIVATE aes67_ptp)
  add_test(NAME test_au COMMAND test_au)
  add_executable(test_editor tests/test_editor.cpp)
  target_link_libraries(test_editor PRIVATE aes67_ptp)
  add_test(NAME test_editor COMMAND test_editor)
  set_tests_properties(test_editor PROPERTIES TIMEOUT 60)
endif()
