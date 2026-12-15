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
)
target_include_directories(aes67_ptp PUBLIC src)
target_compile_options(aes67_ptp PRIVATE -Wall -Wextra -Wpedantic)

add_executable(ptpmon tools/ptpmon.cpp)
target_link_libraries(ptpmon PRIVATE aes67_ptp)

enable_testing()
foreach(t test_messages test_servo test_slave)
  add_executable(${t} tests/${t}.cpp)
  target_link_libraries(${t} PRIVATE aes67_ptp)
  add_test(NAME ${t} COMMAND ${t})
endforeach()
