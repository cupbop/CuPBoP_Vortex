cmake_minimum_required(VERSION 3.10)

# C project
project(
  ThreadPool
  DESCRIPTION "Using pthread to implement ThreadPool"
  LANGUAGES CXX)

set(CMAKE_VERBOSE_MAKEFILE ON)
set(LIB_NAME ThreadPool)

set(CMAKE_CXX_STANDARD 14)
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()
include_directories(./include)
include_directories("${CUPBOP_CUDA_INCLUDE}")

file(GLOB proj_SOURCES "src/*.cpp")
add_library(${LIB_NAME} SHARED ${proj_SOURCES})
