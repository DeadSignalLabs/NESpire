cmake_minimum_required(VERSION 3.20)
project(NESpire VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(NESPIRE_BUILD_TESTS "Build the test programs" ON)

# Headers only: the core gets every Vulkan function from the frontend
# (get_instance_proc_addr / get_device_proc_addr), so it never links
# libvulkan. Cross sysroots often ship the headers without the library.
find_package(Vulkan QUIET)
if(NOT Vulkan_INCLUDE_DIR)
  message(FATAL_ERROR "Vulkan headers not found (vulkan/vulkan.h)")
endif()
if(NOT TARGET Vulkan::Headers)
  add_library(Vulkan::Headers INTERFACE IMPORTED)
  set_target_properties(Vulkan::Headers PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${Vulkan_INCLUDE_DIR}")
endif()

# --- Emulation core (no frontend, no GPU) -----------------------------------
add_library(nespire_core STATIC
  src/core/apu.cpp
  src/core/cpu.cpp
  src/core/cartridge.cpp
  src/core/console.cpp
  src/core/mapper.cpp
  src/core/palette.cpp
  src/core/ppu.cpp
)
target_include_directories(nespire_core PUBLIC src third_party)
if(MSVC)
  target_compile_options(nespire_core PRIVATE /W4)
else()
  target_compile_options(nespire_core PRIVATE -Wall -Wextra)
endif()

# --- Renderers ----------------------------------------------------------------
# Shaders are compiled to SPIR-V at build time, as C initializer lists that
# the renderer #includes. Without a compiler the build uses the copies
# committed in src/render/shaders (tools/compile_shaders.sh regenerates them;
# run it after changing a shader). Point NESPIRE_GLSLC at glslc or
# glslangValidator if neither is on PATH (the Android NDK ships glslc).
find_program(NESPIRE_GLSLC NAMES glslc glslangValidator
             HINTS "$ENV{VULKAN_SDK}/bin"
             DOC "glslc or glslangValidator, to compile the shaders")
set(NESPIRE_SHADERS compose compose_layers compose_resolve)
set(NESPIRE_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders")
set(NESPIRE_SHADER_OUTPUTS)
if(NESPIRE_GLSLC)
  set(NESPIRE_SHADER_INCLUDE "${CMAKE_CURRENT_BINARY_DIR}/shaders")
  file(MAKE_DIRECTORY "${NESPIRE_SHADER_INCLUDE}")
  get_filename_component(glslc_name "${NESPIRE_GLSLC}" NAME_WE)
  foreach(shader ${NESPIRE_SHADERS})
    set(src "${NESPIRE_SHADER_DIR}/${shader}.comp")
    set(out "${NESPIRE_SHADER_INCLUDE}/${shader}.spv.inc")
    if(glslc_name STREQUAL "glslangValidator")
      set(cmd "${NESPIRE_GLSLC}" -V --target-env vulkan1.1 -Os -x -o "${out}" "${src}")
    else()
      set(cmd "${NESPIRE_GLSLC}" -O --target-env=vulkan1.1 -mfmt=num -o "${out}" "${src}")
    endif()
    add_custom_command(OUTPUT "${out}" COMMAND ${cmd} DEPENDS "${src}"
                       COMMENT "Compiling ${shader}.comp to SPIR-V" VERBATIM)
    list(APPEND NESPIRE_SHADER_OUTPUTS "${out}")
  endforeach()
  message(STATUS "Shaders: compiled with ${NESPIRE_GLSLC}")
else()
  set(NESPIRE_SHADER_INCLUDE "${NESPIRE_SHADER_DIR}")
  message(WARNING "No glslc or glslangValidator found: using the committed SPIR-V in "
                  "src/render/shaders, which may be older than the GLSL next to it")
endif()

# --- HD packs -------------------------------------------------------------------
# Reads Mesen-format packs (hires.txt and PNG images) and matches the tiles a
# frame drew against them. libpng reads the images; Raspberry Pi OS ships it.
# Found directly rather than with FindPNG, which also wants zlib's
# development files (cross sysroots often have only the runtime library;
# libpng's shared library pulls zlib in itself). Named by file because the
# Pi toolchain otherwise only looks for static libraries.
find_path(NESPIRE_PNG_INCLUDE png.h PATH_SUFFIXES libpng16)
find_library(NESPIRE_PNG_LIBRARY NAMES libpng16.so png16 png
             PATH_SUFFIXES "${CMAKE_SYSTEM_PROCESSOR}-linux-gnu")
if(NOT NESPIRE_PNG_INCLUDE OR NOT NESPIRE_PNG_LIBRARY)
  message(FATAL_ERROR "libpng not found (Debian/Ubuntu: apt install libpng-dev)")
endif()
add_library(nespire_png INTERFACE)
target_include_directories(nespire_png INTERFACE "${NESPIRE_PNG_INCLUDE}")
target_link_libraries(nespire_png INTERFACE "${NESPIRE_PNG_LIBRARY}")
if(MINGW)
  # A static libpng (MXE) leaves zlib to us.
  find_package(ZLIB REQUIRED)
  target_link_libraries(nespire_png INTERFACE ZLIB::ZLIB)
endif()
# HD pack audio decodes Ogg Vorbis with the vendored stb_vorbis (one C
# file, built here with the options hd_audio.cpp declares it with).
add_library(nespire_hd STATIC
  src/hd/hd_pack.cpp
  src/hd/hd_audio.cpp
  src/hd/rom_patch.cpp
  src/hd/effect_manifest.cpp
  third_party/stb/stb_vorbis.c
)
target_link_libraries(nespire_hd PUBLIC nespire_core nespire_png)
set_source_files_properties(third_party/stb/stb_vorbis.c PROPERTIES
  COMPILE_DEFINITIONS "STB_VORBIS_NO_PUSHDATA_API;STB_VORBIS_NO_STDIO")
if(NOT MSVC)
  target_compile_options(nespire_hd PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)
  # Vendored: kept as fetched, so its warnings aren't ours to fix.
  set_property(SOURCE third_party/stb/stb_vorbis.c APPEND PROPERTY COMPILE_OPTIONS -w)
endif()

# CPU compose of a frame log (tests) and the GPU compose pass.
add_library(nespire_render STATIC
  src/render/log_compose.cpp
  src/render/gpu_compose.cpp
  ${NESPIRE_SHADER_OUTPUTS}
)
target_include_directories(nespire_render PRIVATE "${NESPIRE_SHADER_INCLUDE}")
target_link_libraries(nespire_render PUBLIC nespire_core nespire_hd Vulkan::Headers)
target_compile_definitions(nespire_render PUBLIC VK_NO_PROTOTYPES)
if(NOT MSVC)
  target_compile_options(nespire_render PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
endif()

# --- libretro core ------------------------------------------------------------
add_library(nespire_libretro SHARED
  src/libretro/libretro.cpp
  src/render/vulkan_presenter.cpp
)
target_link_libraries(nespire_libretro PRIVATE nespire_core nespire_render Vulkan::Headers)
# libretro_vulkan.h includes <libretro.h> without a folder prefix.
target_include_directories(nespire_libretro PRIVATE third_party/libretro)
target_compile_definitions(nespire_libretro PRIVATE VK_NO_PROTOTYPES)
set_target_properties(nespire_libretro PROPERTIES PREFIX "")
if(NOT MSVC)
  # {VK_STRUCTURE_TYPE_...} zero-fills the rest; that is the intended idiom.
  target_compile_options(nespire_libretro PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
  if(WIN32)
    # libretro.h marks the retro_* entry points dllexport, so nothing else
    # is exported. Static runtime: the DLL needs nothing beside it.
    target_link_options(nespire_libretro PRIVATE -static)
  else()
    # Export only the retro_* entry points.
    target_link_options(nespire_libretro PRIVATE
      "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/link.T"
      "-Wl,--no-undefined")
  endif()
endif()

# --- Tests --------------------------------------------------------------------
if(NESPIRE_BUILD_TESTS)
  enable_testing()
  add_executable(cpu_harte tests/cpu_harte.cpp)
  target_link_libraries(cpu_harte PRIVATE nespire_core)
  set(NESPIRE_HARTE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/nes6502/v1"
      CACHE PATH "Folder holding Tom Harte's nes6502 JSON files")
  add_test(NAME cpu_harte COMMAND cpu_harte "${NESPIRE_HARTE_DIR}")

  add_executable(rom_test tests/rom_test.cpp)
  target_link_libraries(rom_test PRIVATE nespire_core)
  set(NESPIRE_TEST_ROM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/nes-test-roms"
      CACHE PATH "Checkout of christopherpow/nes-test-roms")
  add_test(NAME test_roms
           COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_test_roms.sh"
                   "$<TARGET_FILE:rom_test>" "${NESPIRE_TEST_ROM_DIR}")

  # Boards no test ROM covers, checked on synthetic ROMs (needs no data).
  add_executable(mapper_test tests/mapper_test.cpp)
  target_link_libraries(mapper_test PRIVATE nespire_core)
  if(NOT MSVC)
    target_compile_options(mapper_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME mapper_test COMMAND mapper_test)

  # iNES / NES 2.0 header parsing, on synthetic images (needs no data).
  add_executable(cartridge_test tests/cartridge_test.cpp)
  target_link_libraries(cartridge_test PRIVATE nespire_core)
  if(NOT MSVC)
    target_compile_options(cartridge_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME cartridge_test COMMAND cartridge_test)

  # NES-on-a-chip model: swapped duty cycles, .pal files (needs no data).
  add_executable(noac_test tests/noac_test.cpp)
  target_link_libraries(noac_test PRIVATE nespire_core)
  if(NOT MSVC)
    target_compile_options(noac_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME noac_test COMMAND noac_test)

  # HD pack conditions, on hand-made frame logs (needs no data or GPU).
  add_executable(hd_conditions_test tests/hd_conditions_test.cpp)
  target_link_libraries(hd_conditions_test PRIVATE nespire_hd)
  if(NOT MSVC)
    target_compile_options(hd_conditions_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME hd_conditions_test COMMAND hd_conditions_test)

  # HD pack audio, ROM patches (SHA-1, IPS) and their pack lines. Makes its
  # Ogg files with oggenc; skips the playback checks without it.
  add_executable(hd_audio_test tests/hd_audio_test.cpp)
  target_link_libraries(hd_audio_test PRIVATE nespire_hd)
  if(NOT MSVC)
    target_compile_options(hd_audio_test PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME hd_audio_test COMMAND hd_audio_test)
  set_tests_properties(hd_audio_test PROPERTIES SKIP_RETURN_CODE 77)

  # Draws ROMs with the frame log (on the CPU and with the GPU compose pass)
  # and compares every frame with the reference PPU. Loads libvulkan at run
  # time; with no Vulkan device it checks the CPU compose only.
  add_executable(gpu_compare tests/gpu_compare.cpp)
  target_link_libraries(gpu_compare PRIVATE nespire_render ${CMAKE_DL_LIBS})
  if(NOT MSVC)
    target_compile_options(gpu_compare PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
  endif()
  add_test(NAME gpu_compare
           COMMAND gpu_compare --frames 300 --dir "${NESPIRE_TEST_ROM_DIR}")

  # Makes HD packs from a ROM and checks the compose pass draws them right.
  add_executable(hd_pack_test tests/hd_pack_test.cpp)
  target_link_libraries(hd_pack_test PRIVATE nespire_render nespire_png ${CMAKE_DL_LIBS})
  if(NOT MSVC)
    target_compile_options(hd_pack_test PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
  endif()
endif()
