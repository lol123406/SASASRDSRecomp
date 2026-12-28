cmake_minimum_required(VERSION 3.20)
project(sasr C)

# Generated sources come from `recomp/recomp.py` (default output: gen/).
set(SASR_GEN_DIR "${CMAKE_SOURCE_DIR}/gen" CACHE PATH "Recompiler output directory")
if(ANDROID)
  set(SASR_BUILD_HOST OFF CACHE BOOL "" FORCE)
endif()
option(SASR_BUILD_HOST "Build the desktop bring-up driver" ON)
option(SASR_TRACE "Record recent guest function entries (debug)" OFF)
set(SASR_WATCH "" CACHE STRING "Debug write watch: guest word address (e.g. 0x021032E4), empty = off")
if(SASR_WATCH)
  add_compile_definitions(SASR_WATCH=${SASR_WATCH})
endif()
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
  # 32-bit ARM exists for the Shield (Tegra 4: Cortex-A15): hardware divide and VFPv4, which the NDK's generic armv7-a
  # leaves out. For an older 32-bit CPU (Cortex-A8/A9) pass -DSASR_ARM32_FLAGS="".
  set(SASR_ARM32_FLAGS "-march=armv7ve -mtune=cortex-a15 -mfpu=neon-vfpv4" CACHE STRING "extra compiler flags of the armeabi-v7a build")
  if(ANDROID_ABI STREQUAL "armeabi-v7a" AND SASR_ARM32_FLAGS)
    separate_arguments(SASR_ARM32_LIST UNIX_COMMAND "${SASR_ARM32_FLAGS}")
    add_compile_options(${SASR_ARM32_LIST})
  endif()
  # Profile-guided layout (docs/ANDROID_PLATFORM_NOTES.md): the recompiled game is over 30 MB of code, and what runs of it
  # must fit the instruction cache. gen: a build that counts (debug.sasr.pgo=FRAME writes the profile); use: the real one.
  set(SASR_PGO "auto" CACHE STRING "gen, use, off, or auto = use when the profile exists")
  set(SASR_PGO_FILE "${CMAKE_SOURCE_DIR}/scripts/pgo/${ANDROID_ABI}.profdata")
  if(SASR_PGO STREQUAL "gen")
    add_compile_options(-fprofile-instr-generate)
    add_link_options(-fprofile-instr-generate)
    add_compile_definitions(SASR_PGO_GEN=1)
  elseif(SASR_PGO STREQUAL "use" OR (SASR_PGO STREQUAL "auto" AND EXISTS "${SASR_PGO_FILE}"))
    add_compile_options("-fprofile-instr-use=${SASR_PGO_FILE}" -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled)
    add_link_options(-Wl,-z,keep-text-section-prefix)
  endif()
endif()

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  set(SASR_WARN -Wall -Wextra -Wno-unused-parameter)
  # Guest state is type-punned throughout (IO16/IO32 views of the u8 register file, palette/OAM
  # arrays, mixed-width accesses to the same words), so type-based alias analysis is off everywhere.
  # Measured on arm64 (2026-12-17): with it on, clang -O3 made the game diverge from the host by
  # frame 60 (wrong values in heap/static data, black menus); armv7 and x64 happened to be fine.
  add_compile_options(-fno-strict-aliasing)
  # The generated code: labels are emitted for every branch target; keep wrapping arithmetic.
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
  runtime/src/romfs.c
  runtime/src/modzip.c
  runtime/src/assets.c
  runtime/src/boot.c
  runtime/src/gx.c
  runtime/src/gx_interp.c
  runtime/src/inscript.c
  runtime/src/debugstate.c
  runtime/src/video/ds2d.c
  runtime/src/video/raster3d.c
  runtime/src/video/texture.c
  runtime/src/arm7hle.c
  runtime/src/wm7.c
  runtime/src/net_udp.c
  runtime/src/save.c
  runtime/src/sound/snd_driver.c
  runtime/src/sound/snd_hw.c
  runtime/src/sound/snd_tables.c
  runtime/src/sound/snd_music.c
  runtime/src/sound/snd_fx.c
  third_party/minimp3/minimp3_impl.c
  runtime/src/apk.c
  runtime/src/hq.c
  runtime/src/inflate.c
  runtime/src/forest.c
  runtime/src/hle/hq_track.c
  runtime/src/hle/hq_racer.c
  runtime/src/hle/scene_light.c
  runtime/src/hle/sound_voices.c
  runtime/src/hle/racer_reactions.c
  runtime/src/hle/shiny.c
  runtime/src/log.c
  runtime/src/coro.c
  runtime/src/threads.c
  runtime/src/hle/nitro_os.c
  runtime/src/hle/sdk_load.c
  runtime/src/hle/movie.c
  runtime/src/hle/camera.c
  runtime/src/hle/minimap.c
  runtime/src/hle/shadow.c
  runtime/src/hle/fidelity.c
  runtime/src/hle/frame_tick.c
  runtime/src/hle/track_registry.c
  runtime/src/hle/track_objects.c
  runtime/src/hle/track_sounds.c
  runtime/src/hle/heap.c
  runtime/src/hle/fe_natives.c
  runtime/src/hle/rival_pool.c
  runtime/src/hle/analog.c
  runtime/src/hle/cheats.c
  runtime/src/touchpad.c
  runtime/src/portcfg.c)
target_include_directories(sasr_runtime PUBLIC runtime/include)
if(WIN32)
  target_link_libraries(sasr_runtime PUBLIC ws2_32)   # wm7.c / net_udp.c (local multiplayer)
endif()
target_compile_options(sasr_runtime PRIVATE ${SASR_WARN} -fwrapv)
target_include_directories(sasr_runtime PRIVATE third_party/minimp3)
# Vendored decoder (official APK music): compiled as is, without the project's warnings.
set_source_files_properties(third_party/minimp3/minimp3_impl.c PROPERTIES COMPILE_OPTIONS "-w")

if(SASR_BUILD_HOST)
  add_executable(sasr_host platform/host/main.c platform/host/win_gl.c platform/host/audio_win.c platform/gl/gl_renderer.c platform/gl/ui_layout.c platform/gl/ui_panels.c platform/gl/race_minimap.c platform/gl/touch_overlay.c platform/gl/video_settings.c platform/gl/hq_draw.c platform/gl/hq_racer_draw.c platform/gl/shiny_draw.c platform/gl/bloom_draw.c)
  if(WIN32)
    target_link_libraries(sasr_host PRIVATE opengl32 gdi32 user32 winmm)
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
  add_library(sasr SHARED platform/android/android_main.c platform/android/audio_sles.c platform/android/crash_report.c platform/android/storage.c platform/android/sprof.c platform/gl/gl_renderer.c platform/gl/ui_layout.c platform/gl/ui_panels.c platform/gl/race_minimap.c platform/gl/touch_overlay.c platform/gl/video_settings.c platform/gl/hq_draw.c platform/gl/hq_racer_draw.c platform/gl/shiny_draw.c platform/gl/bloom_draw.c)
  target_compile_options(sasr PRIVATE ${SASR_WARN})
  target_link_libraries(sasr PRIVATE native_app_glue sasr_runtime sasr_gen sasr_runtime android log EGL GLESv2 OpenSLES dl m)
  # Keep the activity entry point; drop unused sections.
  target_link_options(sasr PRIVATE -u ANativeActivity_onCreate -Wl,--gc-sections -Wl,--build-id=sha1)
endif()
