# SPDX-License-Identifier: GPL-2.0-only
# Scaffold daemon for Intel 7000-series (3165) and its offline self-test.
# Reuses the radio pipe headers from iwxradio; no firmware is needed yet.
cmake_minimum_required(VERSION 3.20)
project(iwmradio CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

set(IWM_DEFS UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  set(IWM_OPTS /W3 /EHsc -Wno-address-of-packed-member -Wno-gnu-variable-sized-type-not-at-end
      -Wno-zero-length-array -Wno-unused-function -Wno-microsoft-anon-tag)
else()
  set(IWM_OPTS /W3 /EHsc /wd4005)
endif()

# Phase 5: the daemon links the real regproxy client (proxy.cpp) and the AWE
# page pool (iwm_dma_pool.cpp). proxy.cpp needs iwx_pci.h and the regproxy
# IOCTL header from the repo tree; both are header-only.
add_executable(nekodrop-radio-iwm
  src/main.cpp src/iwm_proxy.cpp src/iwm_dma_pool.cpp ../iwxradio/src/proxy.cpp)
target_include_directories(nekodrop-radio-iwm PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../iwxradio/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../driver/regproxy")
target_compile_definitions(nekodrop-radio-iwm PRIVATE ${IWM_DEFS})
target_compile_options(nekodrop-radio-iwm PRIVATE ${IWM_OPTS})
target_link_libraries(nekodrop-radio-iwm PRIVATE setupapi winmm advapi32 bcrypt)

add_executable(iwm_selftest tests/selftest.cpp)
target_include_directories(iwm_selftest PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../iwxradio/src")
target_compile_definitions(iwm_selftest PRIVATE ${IWM_DEFS})
target_compile_options(iwm_selftest PRIVATE ${IWM_OPTS})
target_link_libraries(iwm_selftest PRIVATE bcrypt)
