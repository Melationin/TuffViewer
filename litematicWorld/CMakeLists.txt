cmake_minimum_required(VERSION 3.24)
project(litematicWorld LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Use only the shared kernels. All world-host code lives in this directory.
set(TUFF_KERNELS_ONLY ON)
set(TUFF_BUILD_TESTS OFF)
set(BUILD_TESTING OFF)
set(TUFF_USE_FAST_LINKER OFF)
set(TUFF_ALLOCATOR system CACHE STRING "Allocator for the simulation")
set(TUFFMC_SOURCE_DIR "" CACHE PATH "Local TuffMC checkout instead of the pinned dependency")
if(TUFFMC_SOURCE_DIR)
  add_subdirectory("${TUFFMC_SOURCE_DIR}" kernels EXCLUDE_FROM_ALL)
else()
  include(FetchContent)
  FetchContent_Declare(tuffmc
    GIT_REPOSITORY https://github.com/Melationin/TuffMC.git
    GIT_TAG a6d9a7266d13e08cdf296cfcaaf339477babd9ad
    GIT_SUBMODULES "")
  FetchContent_MakeAvailable(tuffmc)
  set(TUFFMC_SOURCE_DIR "${tuffmc_SOURCE_DIR}")
endif()

add_library(litematic_simulation STATIC
  src/simulation/fixed_grid_world.cpp
  src/simulation/fixed_grid_world_64.cpp
  src/simulation/litematic_import.cpp
  src/simulation/litematic_world.cpp)
target_include_directories(litematic_simulation PUBLIC include)
target_link_libraries(litematic_simulation PUBLIC tuff_simulation_kernels)
if(MINGW)
  foreach(target litematic_simulation tuff_block_data tuff_kernel_objects tuff_item_data)
    target_compile_options(${target} PRIVATE -Wa,-mbig-obj)
  endforeach()
endif()

set(TUFF_RECIPE_DIR "${TUFFMC_SOURCE_DIR}/assets/recipe26_1" CACHE PATH "Extracted Java 26.1 recipe JSON files")
file(GLOB recipes CONFIGURE_DEPENDS "${TUFF_RECIPE_DIR}/*.json")
if(recipes)
  find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
  set(tags "${TUFFMC_SOURCE_DIR}/src/generated/item_tags.inc")
  set(data "${CMAKE_CURRENT_BINARY_DIR}/projection_recipes_data.inc")
  add_custom_command(OUTPUT "${data}"
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_projection_recipes.py"
            --tags "${tags}" --recipes "${TUFF_RECIPE_DIR}" --output "${data}"
    DEPENDS tools/generate_projection_recipes.py "${tags}" ${recipes}
    VERBATIM)
  target_sources(litematic_simulation PRIVATE src/simulation/projection_recipes.cpp "${data}")
  target_include_directories(litematic_simulation PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_definitions(litematic_simulation PUBLIC TUFF_PROJECTION_RECIPES=1)
else()
  message(STATUS "No TUFF_RECIPE_DIR data: built-in crafting and smelting are disabled")
endif()

add_executable(litematicWorld src/simulation/projection_main.cpp)
target_link_libraries(litematicWorld PRIVATE litematic_simulation tuff_allocator)

option(LITEMATIC_WORLD_TESTS "Build projection world tests" OFF)
if(LITEMATIC_WORLD_TESTS)
  enable_testing()
  find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
  set(cases projection_world projection_dispense)
  if(recipes)
    list(APPEND cases projection_recipes)
  else()
    set(cli_args --no-recipes)
  endif()
  foreach(name IN LISTS cases)
    add_executable(${name}_test tests/standalone_${name}_test.cpp)
    target_link_libraries(${name}_test PRIVATE litematic_simulation tuff_allocator)
    if(MSVC)
      target_compile_options(${name}_test PRIVATE /UNDEBUG /utf-8)
    else()
      target_compile_options(${name}_test PRIVATE -UNDEBUG -O0)
    endif()
    add_test(NAME ${name} COMMAND ${name}_test)
  endforeach()
  add_test(NAME projection_cli COMMAND Python3::Interpreter
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/projection_cli_smoke.py" --exe $<TARGET_FILE:litematicWorld> ${cli_args})
endif()
