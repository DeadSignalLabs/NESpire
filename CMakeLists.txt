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

# --- GPU renderer -------------------------------------------------------------
# Shaders are compiled to SPIR-V (as C initialiser lists) when glslc is found;
# otherwise the committed copies in src/render/shaders are used. Regenerate
# those with tools/compile_shaders.sh after changing a shader.
find_program(NESPIRE_GLSLC NAMES glslc DOC "glslc, to compile shaders at build time")
set(NESPIRE_SHADERS compose)
set(NESPIRE_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shaders")
set(NESPIRE_SHADER_OUTPUTS)
if(NESPIRE_GLSLC)
  set(NESPIRE_SHADER_INCLUDE "${CMAKE_CURRENT_BINARY_DIR}/shaders")
  file(MAKE_DIRECTORY "${NESPIRE_SHADER_INCLUDE}")
  foreach(shader ${NESPIRE_SHADERS})
    set(out "${NESPIRE_SHADER_INCLUDE}/${shader}.spv.inc")
    add_custom_command(
      OUTPUT "${out}"
      COMMAND "${NESPIRE_GLSLC}" -O --target-env=vulkan1.1 -mfmt=num -o "${out}"
              "${NESPIRE_SHADER_DIR}/${shader}.comp"
      DEPENDS "${NESPIRE_SHADER_DIR}/${shader}.comp"
      COMMENT "Compiling ${shader}.comp")
    list(APPEND NESPIRE_SHADER_OUTPUTS "${out}")
  endforeach()
else()
  message(STATUS "glslc not found: using the committed SPIR-V in src/render/shaders")
  set(NESPIRE_SHADER_INCLUDE "${NESPIRE_SHADER_DIR}")
endif()

add_library(nespire_gpu STATIC src/render/gpu_compose.cpp ${NESPIRE_SHADER_OUTPUTS})
target_include_directories(nespire_gpu PRIVATE "${NESPIRE_SHADER_INCLUDE}")
target_link_libraries(nespire_gpu PUBLIC nespire_core Vulkan::Headers)
target_compile_definitions(nespire_gpu PUBLIC VK_NO_PROTOTYPES)
if(NOT MSVC)
  target_compile_options(nespire_gpu PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
endif()

# --- libretro core ------------------------------------------------------------
add_library(nespire_libretro SHARED
  src/libretro/libretro.cpp
  src/render/vulkan_presenter.cpp
)
target_link_libraries(nespire_libretro PRIVATE nespire_core nespire_gpu Vulkan::Headers)
# libretro_vulkan.h includes <libretro.h> without a folder prefix.
target_include_directories(nespire_libretro PRIVATE third_party/libretro)
target_compile_definitions(nespire_libretro PRIVATE VK_NO_PROTOTYPES)
set_target_properties(nespire_libretro PROPERTIES PREFIX "")
if(NOT MSVC)
  # {VK_STRUCTURE_TYPE_...} zero-fills the rest; that is the intended idiom.
  target_compile_options(nespire_libretro PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
  # Export only the retro_* entry points.
  target_link_options(nespire_libretro PRIVATE
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/libretro/link.T"
    "-Wl,--no-undefined")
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
  # Draws frames of each ROM with the GPU compose pass and compares them
  # with the reference PPU. Loads libvulkan at run time.
  add_executable(gpu_compare tests/gpu_compare.cpp)
  target_link_libraries(gpu_compare PRIVATE nespire_gpu ${CMAKE_DL_LIBS})

  add_test(NAME test_roms
           COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_test_roms.sh"
                   "$<TARGET_FILE:rom_test>" "${NESPIRE_TEST_ROM_DIR}")
endif()
