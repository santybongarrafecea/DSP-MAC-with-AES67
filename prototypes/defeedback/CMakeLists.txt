cmake_minimum_required(VERSION 3.16)
project(defeedback CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-Wall -Wextra -O3 -ffast-math)
if(NOT APPLE)
  add_compile_options(-march=native)
endif()

add_executable(defeedback src/main.cpp)
add_library(sim SHARED src/sim.cpp)  # para entrenar y evaluar desde Python
