cmake_minimum_required(VERSION 3.10 FATAL_ERROR)
project(
  Vortexruntime
  DESCRIPTION "Implementation CUDA runtime API with vortex"
  LANGUAGES CXX)
set(LIB_NAME vortexRuntime)
set(CMAKE_VERBOSE_MAKEFILE ON)

# Bind the runtime and thread pool to the same selected Toolkit.
if(DEFINED ENV{CUDA_PATH} AND NOT "$ENV{CUDA_PATH}" STREQUAL "")
  get_filename_component(cuda_root "$ENV{CUDA_PATH}" REALPATH)
  foreach(header cuda_runtime.h cuda.h driver_types.h)
    if(NOT EXISTS "${cuda_root}/include/${header}")
      message(FATAL_ERROR "CUDA_PATH is missing include/${header}: ${cuda_root}")
    endif()
  endforeach()
  set(CUPBOP_CUDA_INCLUDE "${cuda_root}/include")
else()
  set(cuda_root "stub")
  set(CUPBOP_CUDA_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/include/cuda_stub")
endif()
if(DEFINED CUPBOP_CONFIGURED_CUDA AND NOT cuda_root STREQUAL CUPBOP_CONFIGURED_CUDA)
  message(FATAL_ERROR "CUDA_PATH changed in this build tree. Select a separate build directory.")
endif()
set(CUPBOP_CONFIGURED_CUDA "${cuda_root}" CACHE INTERNAL "CUDA runtime ABI")
file(WRITE "${CMAKE_BINARY_DIR}/cupbop-cuda-root" "${cuda_root}\n")
message(STATUS "CUDA include: ${CUPBOP_CUDA_INCLUDE}")
add_subdirectory(threadPool)
set(VORTEX_RUNTIME_INCLUDES
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/threadPool/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../compilation/KernelTranslation/include"
  "${CUPBOP_CUDA_INCLUDE}"
  "$ENV{VORTEX_HOME}/runtime/include"
  "$ENV{VORTEX_HOME}/kernel/include"
  "$ENV{VORTEX_HOME}/build/hw"
  # Vortex 3.0 layout: sources under sw/, generated VX_types.h under <build>/sw
  "$ENV{VORTEX_HOME}/sw/runtime/include"
  "$ENV{VORTEX_HOME}/sw/kernel/include"
  "$ENV{VORTEX_HOME}/sw/common"
  "$ENV{VORTEX_HOME}/hw"
  "$ENV{VORTEX_PATH}/sw"
  "$ENV{VORTEX_PATH}/hw"
)

message(STATUS "VORTEX_PATH: $ENV{VORTEX_PATH}")
message(STATUS "VORTEX_HOME: $ENV{VORTEX_HOME}")

file(GLOB proj_SOURCES "./src/vortex/host/*.cpp")

# --- 1) 기본 runtime: 원본 심볼(cudaMalloc, cudaMemcpy, ...)
add_library(vortexRuntime SHARED ${proj_SOURCES})
target_include_directories(vortexRuntime PRIVATE ${VORTEX_RUNTIME_INCLUDES})
target_link_libraries(vortexRuntime PRIVATE ThreadPool)

# --- 2) torch runtime: *_vortex 심볼만 export되도록 컴파일 타임 매크로 켬
add_library(vortexRuntime_torch SHARED ${proj_SOURCES})
target_include_directories(vortexRuntime_torch PRIVATE ${VORTEX_RUNTIME_INCLUDES})
target_link_libraries(vortexRuntime_torch PRIVATE ThreadPool)

# 여기서만 심볼 rename 매크로 ON
target_compile_definitions(vortexRuntime_torch PRIVATE VORTEX_RENAME_CUDA_SYMBOLS=1)

# 출력 디렉터리
set(TORCH_OUTDIR "${CMAKE_CURRENT_BINARY_DIR}/pytorch")
file(MAKE_DIRECTORY "${TORCH_OUTDIR}")

set_target_properties(vortexRuntime_torch PROPERTIES
  OUTPUT_NAME "vortexRuntime_torch"
  LIBRARY_OUTPUT_DIRECTORY "${TORCH_OUTDIR}"
  LIBRARY_OUTPUT_DIRECTORY_DEBUG "${TORCH_OUTDIR}"
  LIBRARY_OUTPUT_DIRECTORY_RELEASE "${TORCH_OUTDIR}"
  LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO "${TORCH_OUTDIR}"
  LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL "${TORCH_OUTDIR}"
)

add_subdirectory(src/vortex)
