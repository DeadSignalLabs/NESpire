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

# --- libretro core ------------------------------------------------------------
add_library(nespire_libretro SHARED
  src/libretro/libretro.cpp
  src/render/vulkan_presenter.cpp
)
target_link_libraries(nespire_libretro PRIVATE nespire_core Vulkan::Headers)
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
  add_test(NAME test_roms
           COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_test_roms.sh"
                   "$<TARGET_FILE:rom_test>" "${NESPIRE_TEST_ROM_DIR}")
endif()
