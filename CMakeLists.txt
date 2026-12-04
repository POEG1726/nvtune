cmake_minimum_required(VERSION 3.20)
project(nvtune VERSION 0.4.0 LANGUAGES CXX)

if(NOT MSVC)
  message(FATAL_ERROR "nvtune is built with MSVC (Visual Studio 2022, x64). See README.md.")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "nvtune must be built for x64 (nvapi64.dll / nvml.dll are 64-bit).")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static CRT: nvtune.exe runs without installing the VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(NVTUNE_WARNINGS /W4 /WX /permissive- /utf-8 /EHsc /Zc:__cplusplus)
set(NVTUNE_HARDENING /guard:cf /sdl)
set(NVTUNE_LINK_HARDENING /guard:cf /CETCOMPAT /DYNAMICBASE /NXCOMPAT)

# Platform-independent logic + mock backend (also used by the tests).
add_library(nvtune_core STATIC
  src/core/json.cpp
  src/core/core.cpp
  src/core/app.cpp
  src/core/hash.cpp
  src/core/vbios.cpp
  src/core/override.cpp
  src/core/fabric.cpp
  src/mock/mock_backend.cpp
  src/mock/mock_override_host.cpp
  src/mock/synthetic_vbios.cpp
)
target_compile_options(nvtune_core PRIVATE ${NVTUNE_WARNINGS} ${NVTUNE_HARDENING})

add_executable(nvtune
  src/main.cpp
  src/win/real_backend.cpp
  src/win/override_host_win.cpp
)
target_link_libraries(nvtune PRIVATE nvtune_core setupapi advapi32 shell32 ole32)
target_compile_options(nvtune PRIVATE ${NVTUNE_WARNINGS} ${NVTUNE_HARDENING})
target_compile_definitions(nvtune PRIVATE UNICODE _UNICODE)
target_link_options(nvtune PRIVATE ${NVTUNE_LINK_HARDENING})

add_executable(nvtune_tests tests/test_main.cpp)
target_link_libraries(nvtune_tests PRIVATE nvtune_core)
target_compile_options(nvtune_tests PRIVATE ${NVTUNE_WARNINGS})

enable_testing()
add_test(NAME nvtune_tests COMMAND nvtune_tests)
