cmake_minimum_required(VERSION 3.20)
project(sasr C)

# Generated sources come from `recomp/recomp.py` (default output: gen/).
set(SASR_GEN_DIR "${CMAKE_SOURCE_DIR}/gen" CACHE PATH "Recompiler output directory")
if(ANDROID)
  set(SASR_BUILD_HOST OFF CACHE BOOL "" FORCE)
endif()
option(SASR_BUILD_HOST "Build the desktop bring-up driver" ON)
option(SASR_TRACE "Record recent guest function entries (debug)" OFF)
if(SASR_TRACE)
  add_compile_definitions(SASR_TRACE=1)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

if(ANDROID)
  add_compile_options(-ffunction-sections -fdata-sections)
endif()

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  set(SASR_WARN -Wall -Wextra -Wno-unused-parameter)
  # The generated code: labels are emitted for every branch target; strict aliasing is not an
  # issue (all guest memory goes through memcpy-style accessors) but keep wrapping arithmetic.
  set(SASR_GEN_FLAGS -fwrapv -Wno-unused-label -Wno-unused-variable)
endif()

file(GLOB SASR_GEN_SOURCES CONFIGURE_DEPENDS "${SASR_GEN_DIR}/recomp_*.c")
if(NOT SASR_GEN_SOURCES)
  message(FATAL_ERROR "No generated sources in ${SASR_GEN_DIR}: run .venv/Scripts/python.exe -I recomp/recomp.py first")
endif()

add_library(sasr_gen STATIC ${SASR_GEN_SOURCES} "${SASR_GEN_DIR}/sasr_functable.c")
target_include_directories(sasr_gen PUBLIC runtime/include "${SASR_GEN_DIR}")
target_compile_options(sasr_gen PRIVATE ${SASR_GEN_FLAGS})

add_library(sasr_runtime STATIC
  runtime/src/cpu.c
  runtime/src/mem.c
  runtime/src/io.c
  runtime/src/sched.c
  runtime/src/swi.c
  runtime/src/card.c
  runtime/src/boot.c
  runtime/src/gx.c
  runtime/src/inscript.c
  runtime/src/video/ds2d.c
  runtime/src/video/raster3d.c
  runtime/src/video/texture.c
  runtime/src/arm7hle.c
  runtime/src/log.c
  runtime/src/coro.c
  runtime/src/threads.c
  runtime/src/hle/nitro_os.c)
target_include_directories(sasr_runtime PUBLIC runtime/include)
target_compile_options(sasr_runtime PRIVATE ${SASR_WARN} -fwrapv)

if(SASR_BUILD_HOST)
  add_executable(sasr_host platform/host/main.c platform/host/win_gl.c platform/gl/gl_renderer.c)
  if(WIN32)
    target_link_libraries(sasr_host PRIVATE opengl32 gdi32 user32)
  endif()
  # Generated code and runtime reference each other.
  target_link_libraries(sasr_host PRIVATE sasr_runtime sasr_gen sasr_runtime)
  target_compile_options(sasr_host PRIVATE ${SASR_WARN})
endif()

if(ANDROID)
  # NativeActivity shared library: platform/android + the shared GL renderer.
  add_library(native_app_glue STATIC ${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c)
  target_include_directories(native_app_glue PUBLIC ${ANDROID_NDK}/sources/android/native_app_glue)
  # The glue's entry point is renamed so android_main.c can wrap it (UI-thread JNI setup).
  target_compile_definitions(native_app_glue PRIVATE ANativeActivity_onCreate=sasr_glue_onCreate)
  add_library(sasr SHARED platform/android/android_main.c platform/gl/gl_renderer.c)
  target_compile_options(sasr PRIVATE ${SASR_WARN})
  target_link_libraries(sasr PRIVATE native_app_glue sasr_runtime sasr_gen sasr_runtime android log EGL GLESv2 dl m)
  # Keep the activity entry point; drop unused sections.
  target_link_options(sasr PRIVATE -u ANativeActivity_onCreate -Wl,--gc-sections -Wl,--build-id=sha1)
endif()
