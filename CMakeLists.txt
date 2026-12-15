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
)
find_package(Threads REQUIRED)
target_link_libraries(aes67_ptp PUBLIC Threads::Threads)
target_include_directories(aes67_ptp PUBLIC src)
target_compile_options(aes67_ptp PRIVATE -Wall -Wextra -Wpedantic)

add_executable(ptpmon tools/ptpmon.cpp)
target_link_libraries(ptpmon PRIVATE aes67_ptp)
add_executable(aes67-sapls tools/aes67_sapls.cpp)
target_link_libraries(aes67-sapls PRIVATE aes67_ptp)
add_executable(aes67-dsp tools/aes67_dsp.cpp)
target_link_libraries(aes67-dsp PRIVATE aes67_ptp)

enable_testing()
foreach(t test_messages test_servo test_slave test_aes67)
  add_executable(${t} tests/${t}.cpp)
  target_link_libraries(${t} PRIVATE aes67_ptp)
  add_test(NAME ${t} COMMAND ${t})
endforeach()
