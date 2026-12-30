cmake_minimum_required(VERSION 3.20)
project(tuff_dda_renderer VERSION 0.1.5 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT WIN32)
  message(FATAL_ERROR "tuff_dda_renderer currently targets Windows (WIC PNG writer + Vulkan 1.3).")
endif()

# Pick dependencies for the active compiler, never mix a vcpkg MSVC CRT into MinGW.
if(MINGW)
  add_link_options(-static -static-libgcc -static-libstdc++)
  add_compile_options(-finput-charset=UTF-8 -fexec-charset=UTF-8)
  set(ZLIB_USE_STATIC_LIBS ON)
endif()

option(TUFF_WITH_OIDN "Include neural denoising for path tracing" ON)
option(TUFF_USE_ZLIB_NG "Use native zlib-ng for desktop decompression" ON)
if(TUFF_USE_ZLIB_NG)
  enable_language(C)
  include(FetchContent)
  function(dda_add_zlib_ng)
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_TESTING OFF)
    set(ZLIB_COMPAT OFF)
    set(ZLIB_ALIASES OFF)
    if(POLICY CMP0135)
      cmake_policy(SET CMP0135 NEW)
    endif()
    FetchContent_Declare(zlib_ng
      URL "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib-ng-2.3.3.tar.gz"
      URL_HASH SHA256=f9c65aa9c852eb8255b636fd9f07ce1c406f061ec19a2e7d508b318ca0c907d1)
    FetchContent_MakeAvailable(zlib_ng)
  endfunction()
  dda_add_zlib_ng()
else()
  find_package(ZLIB REQUIRED)
endif()

# Locate Vulkan SDK (for Vulkan 1.3 Compute headers/lib, GLM, VMA, and glslc)
if(DEFINED ENV{VULKAN_SDK} AND EXISTS "$ENV{VULKAN_SDK}/Include/vulkan/vulkan.h")
  set(DDA_VULKAN_SDK "$ENV{VULKAN_SDK}")
else()
  message(FATAL_ERROR "Vulkan SDK not found. Set VULKAN_SDK or install Vulkan SDK.")
endif()
file(TO_CMAKE_PATH "${DDA_VULKAN_SDK}" DDA_VULKAN_SDK)
find_program(DDA_GLSLC_EXECUTABLE NAMES glslc HINTS "${DDA_VULKAN_SDK}/Bin" REQUIRED)


if(MINGW)
  # GNU ld can import the system loader directly.
  set(DDA_VULKAN_LOADER "$ENV{SystemRoot}/System32/vulkan-1.dll")
else()
  set(DDA_VULKAN_LOADER "${DDA_VULKAN_SDK}/Lib/vulkan-1.lib")
endif()
find_package(Threads REQUIRED)

# Compile DDA and instanced graphics shaders
set(DDA_SHADER_SRC "${CMAKE_CURRENT_SOURCE_DIR}/shaders/raymarch_snapshot.comp")
set(DDA_SHADER_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/raymarch_parallel.comp.spv")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/shaders")
add_custom_command(
  OUTPUT "${DDA_SHADER_SPV}"
  COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O "${DDA_SHADER_SRC}" -o "${DDA_SHADER_SPV}"
  DEPENDS "${DDA_SHADER_SRC}" shaders/sky.glsl shaders/display.glsl shaders/sample_group.glsl "${CMAKE_CURRENT_SOURCE_DIR}/shaders/fluid.glsl"
  COMMENT "Compiling Vulkan 1.3 SPIR-V shader raymarch_snapshot.comp"
  VERBATIM
)
set(DDA_SINGLE_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/raymarch_single.comp.spv")
add_custom_command(OUTPUT "${DDA_SINGLE_SPV}"
  COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O -DDDA_SINGLE "${DDA_SHADER_SRC}" -o "${DDA_SINGLE_SPV}"
  DEPENDS "${DDA_SHADER_SRC}" shaders/sky.glsl shaders/display.glsl shaders/fluid.glsl VERBATIM)
set(DDA_RT_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/pathtrace_parallel.comp.spv")
add_custom_command(OUTPUT "${DDA_RT_SPV}"
  COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pathtrace_snapshot.comp" -o "${DDA_RT_SPV}"
  DEPENDS shaders/pathtrace_snapshot.comp shaders/display.glsl shaders/sample_group.glsl shaders/path_output.glsl shaders/path_sobol.glsl shaders/path_mis.glsl VERBATIM)
set(PT_PROBES)
foreach(mode dda query)
  set(spv "${CMAKE_CURRENT_BINARY_DIR}/shaders/count_${mode}.comp.spv")
  set(flags -DPATH_COUNT)
  if(NOT mode STREQUAL "dda")
    list(APPEND flags -DPATH_QUERY)
  endif()
  add_custom_command(OUTPUT "${spv}"
    COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O ${flags} "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pathtrace_snapshot.comp" -o "${spv}"
    DEPENDS shaders/pathtrace_snapshot.comp shaders/display.glsl shaders/sample_group.glsl shaders/path_query.glsl shaders/path_output.glsl shaders/path_sobol.glsl shaders/path_mis.glsl VERBATIM)
  list(APPEND PT_PROBES "${spv}")
endforeach()
set(DDA_QUERY_SHADERS "${CMAKE_CURRENT_BINARY_DIR}/shaders/path_query_parallel.comp.spv")
add_custom_command(OUTPUT "${DDA_QUERY_SHADERS}"
  COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O -DPATH_QUERY "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pathtrace_snapshot.comp" -o "${DDA_QUERY_SHADERS}"
  DEPENDS shaders/pathtrace_snapshot.comp shaders/display.glsl shaders/sample_group.glsl shaders/path_query.glsl shaders/path_output.glsl shaders/path_sobol.glsl shaders/path_mis.glsl VERBATIM)
if(TUFF_WITH_OIDN)
  set(DDA_DENOISE_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/path_oidn_guides.comp.spv")
  add_custom_command(OUTPUT "${DDA_DENOISE_SPV}"
    COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O "${CMAKE_CURRENT_SOURCE_DIR}/shaders/path_denoise.comp" -o "${DDA_DENOISE_SPV}"
    DEPENDS shaders/path_denoise.comp shaders/path_output.glsl VERBATIM)
endif()
set(DDA_ENTITY_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/composite.comp.spv")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/shaders/composite.comp.spv"
  COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O
          "${CMAKE_CURRENT_SOURCE_DIR}/shaders/composite.comp" -o "${CMAKE_CURRENT_BINARY_DIR}/shaders/composite.comp.spv"
  DEPENDS shaders/composite.comp shaders/sky.glsl VERBATIM)
foreach(mode single multi)
  set(spv "${CMAKE_CURRENT_BINARY_DIR}/shaders/dda_entities_${mode}.spv")
  set(defines -DDDA_ENTITIES)
  if(mode STREQUAL "single")
    list(APPEND defines -DDDA_SINGLE)
  endif()
  add_custom_command(OUTPUT "${spv}"
    COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O ${defines} "${DDA_SHADER_SRC}" -o "${spv}"
    DEPENDS "${DDA_SHADER_SRC}" shaders/sky.glsl shaders/display.glsl shaders/sample_group.glsl shaders/fluid.glsl VERBATIM)
  list(APPEND DDA_ENTITY_SPV "${spv}")
endforeach()
foreach(stage entity_instanced.vert entity_instanced.frag entity_seed.vert entity_seed.frag entity_bvh.frag)
  set(src "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${stage}")
  set(spv "${CMAKE_CURRENT_BINARY_DIR}/shaders/${stage}.spv")
  add_custom_command(OUTPUT "${spv}"
    COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O "${src}" -o "${spv}"
    DEPENDS "${src}" shaders/entity_material.glsl VERBATIM)
  list(APPEND DDA_ENTITY_SPV "${spv}")
endforeach()
set(query_spv "${CMAKE_CURRENT_BINARY_DIR}/shaders/entity_query.frag.spv")
add_custom_command(OUTPUT "${query_spv}"
  COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O -DENTITY_RAY_QUERY
          "${CMAKE_CURRENT_SOURCE_DIR}/shaders/entity_bvh.frag" -o "${query_spv}"
  DEPENDS shaders/entity_bvh.frag shaders/entity_material.glsl VERBATIM)
list(APPEND DDA_ENTITY_SPV "${query_spv}")
# A separate module permits early stencil writes without changing the
# discard/sample-mask behaviour of ordinary cutout geometry.
set(glass_spv "${CMAKE_CURRENT_BINARY_DIR}/shaders/entity_glass.frag.spv")
add_custom_command(OUTPUT "${glass_spv}"
  COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O -DEARLY_GLASS
          "${CMAKE_CURRENT_SOURCE_DIR}/shaders/entity_instanced.frag" -o "${glass_spv}"
  DEPENDS shaders/entity_instanced.frag shaders/entity_material.glsl VERBATIM)
list(APPEND DDA_ENTITY_SPV "${glass_spv}")
# Display-group Ray Query variants. Keep the baseline shaders free of RT capabilities.
function(add_display_query_shader name source)
  set(spv "${CMAKE_CURRENT_BINARY_DIR}/shaders/display_${name}.spv")
  add_custom_command(OUTPUT "${spv}"
    COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O -DDISPLAY_QUERY ${ARGN}
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${source}" -o "${spv}"
    DEPENDS shaders/${source} shaders/sky.glsl shaders/display.glsl shaders/sample_group.glsl shaders/fluid.glsl
            shaders/path_query.glsl shaders/path_output.glsl shaders/path_sobol.glsl shaders/path_mis.glsl VERBATIM)
  set(DDA_ENTITY_SPV ${DDA_ENTITY_SPV} "${spv}" PARENT_SCOPE)
endfunction()
add_display_query_shader(raymarch_parallel.comp raymarch_snapshot.comp)
add_display_query_shader(raymarch_single.comp raymarch_snapshot.comp -DDDA_SINGLE)
add_display_query_shader(dda_entities_single raymarch_snapshot.comp -DDDA_SINGLE -DDDA_ENTITIES)
add_display_query_shader(dda_entities_multi raymarch_snapshot.comp -DDDA_ENTITIES)
add_display_query_shader(pathtrace_parallel.comp pathtrace_snapshot.comp)
add_display_query_shader(path_query_parallel.comp pathtrace_snapshot.comp -DPATH_QUERY)
add_custom_target(dda_shaders DEPENDS "${DDA_SHADER_SPV}" "${DDA_SINGLE_SPV}" "${DDA_RT_SPV}" ${DDA_QUERY_SHADERS} ${DDA_DENOISE_SPV} ${DDA_ENTITY_SPV})

# Static library exposing include/dda_renderer/api.hpp
add_library(dda_renderer_lib STATIC
  src/api.cpp
  src/material_source.cpp
  src/tuff_render.cpp
  src/entity_mesher.cpp
  src/assets.cpp
  src/model_baker.cpp
  src/schematic_loader.cpp
  src/streaming_litematic.cpp
  src/headless_snapshot.cpp
  src/cpu_snapshot.cpp
  src/vma_impl.cpp
)
add_library(Tuff::Render ALIAS dda_renderer_lib)
add_dependencies(dda_renderer_lib dda_shaders)
target_include_directories(dda_renderer_lib
  PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
if(TUFF_WITH_OIDN)
  set(OIDN_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/oidn" CACHE PATH "Open Image Denoise SDK")
  target_include_directories(dda_renderer_lib SYSTEM PRIVATE "${OIDN_ROOT}/include")
else()
  target_compile_definitions(dda_renderer_lib PUBLIC TUFF_NO_OIDN)
endif()
target_include_directories(dda_renderer_lib SYSTEM PRIVATE
  "${DDA_VULKAN_SDK}/Include"
)
target_compile_definitions(dda_renderer_lib PRIVATE
  UNICODE
  _UNICODE
  NOMINMAX
  WIN32_LEAN_AND_MEAN
)
if(TUFF_USE_ZLIB_NG)
  target_compile_definitions(dda_renderer_lib PRIVATE TUFF_USE_ZLIB_NG)
  target_link_libraries(dda_renderer_lib PRIVATE zlib-ng::zlibstatic)
else()
  target_link_libraries(dda_renderer_lib PRIVATE ZLIB::ZLIB)
endif()
target_link_libraries(dda_renderer_lib PUBLIC
  Threads::Threads
  "${DDA_VULKAN_LOADER}"
  ole32
  windowscodecs
  psapi
  gdi32
)

configure_file(resources/fallback-4x4.zip fallback-4x4.zip COPYONLY)

set(render_shaders "${DDA_SHADER_SPV}" "${DDA_SINGLE_SPV}" "${DDA_RT_SPV}" ${DDA_QUERY_SHADERS} ${DDA_DENOISE_SPV} ${DDA_ENTITY_SPV})

# Offline CLI executable
add_executable(tuff_dda_render src/main.cpp)
target_link_libraries(tuff_dda_render PRIVATE Tuff::Render shell32)
target_compile_definitions(tuff_dda_render PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
set(render_targets tuff_dda_render)
if(TUFF_WITH_OIDN)
  set(oidn_files)
  foreach(lib OpenImageDenoise OpenImageDenoise_core OpenImageDenoise_device_cuda OpenImageDenoise_device_cpu tbb12 tbbbind tbbbind_2_0 tbbbind_2_5)
    list(APPEND oidn_files "${OIDN_ROOT}/bin/${lib}.dll")
  endforeach()
  list(APPEND oidn_files "${OIDN_ROOT}/doc/LICENSE.txt" "${OIDN_ROOT}/doc/third-party-programs.txt" "${OIDN_ROOT}/doc/third-party-programs-oneTBB.txt")
endif()

option(DDA_BUILD_VIEWER "Build the interactive Win32 schematic viewer" ON)
if(DDA_BUILD_VIEWER)
  set(IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui")
  add_library(dda_imgui STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp)
  target_include_directories(dda_imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)
  target_link_libraries(dda_imgui PUBLIC d3d11 d3dcompiler dwmapi)
  enable_language(RC)
  add_executable(tuff_viewer WIN32 src/viewer.cpp icons/viewer.rc)
  target_include_directories(tuff_viewer PRIVATE icons)
  set_source_files_properties(icons/viewer.rc PROPERTIES OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/icons/viewer.ico;${CMAKE_CURRENT_SOURCE_DIR}/icons/projection.ico")
  add_library(tuff_thumbnails STATIC src/thumbnail.cpp)
  target_compile_definitions(tuff_thumbnails PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(tuff_thumbnails PUBLIC Tuff::Render bcrypt shell32 shlwapi uuid)
  add_executable(MaterialSetup EXCLUDE_FROM_ALL packaging/materials.cpp)
  target_compile_definitions(MaterialSetup PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_include_directories(MaterialSetup PRIVATE src)
  target_link_libraries(MaterialSetup PRIVATE dda_renderer_lib winhttp bcrypt)
  add_executable(TuffThumb src/thumbnail_cli.cpp src/shell_registration.cpp)
  target_link_libraries(TuffThumb PRIVATE tuff_thumbnails advapi32)
  add_library(TuffThumbnail SHARED src/thumbnail_provider.cpp)
  set_target_properties(TuffThumbnail PROPERTIES PREFIX "")
  target_link_libraries(TuffThumbnail PRIVATE tuff_thumbnails)
  add_executable(thumbnail_smoke EXCLUDE_FROM_ALL tests/thumbnail_smoke.cpp)
  target_include_directories(thumbnail_smoke PRIVATE src)
  target_link_libraries(thumbnail_smoke PRIVATE tuff_thumbnails)
  add_dependencies(thumbnail_smoke TuffThumbnail)
  add_executable(shell_smoke EXCLUDE_FROM_ALL tests/shell_smoke.cpp)
  target_compile_definitions(shell_smoke PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(shell_smoke PRIVATE ole32 shell32 shlwapi gdi32 uuid)
  target_link_libraries(tuff_viewer PRIVATE tuff_thumbnails)
  add_executable(viewer_smoke EXCLUDE_FROM_ALL tests/viewer_smoke.cpp ${PT_PROBES})
  # Separate probes. No clock or counter code in the production shaders.
  set(profile_spv)
  foreach(mode clock counts clock_entities counts_entities)
    set(spv "${CMAKE_CURRENT_BINARY_DIR}/shaders/dda_${mode}.spv")
    set(defines -DDDA_PROFILE)
    if(mode MATCHES "_entities$")
      list(APPEND defines -DDDA_ENTITIES)
    endif()
    if(mode MATCHES "^clock")
      list(APPEND defines -DDDA_CLOCK)
    endif()
    add_custom_command(OUTPUT "${spv}"
      COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O ${defines} "${DDA_SHADER_SRC}" -o "${spv}"
      DEPENDS "${DDA_SHADER_SRC}" shaders/sky.glsl shaders/display.glsl shaders/sample_group.glsl shaders/dda_profile.glsl shaders/dda_fields.inc shaders/fluid.glsl
      VERBATIM)
    list(APPEND profile_spv "${spv}")
  endforeach()
  add_executable(dda_profile EXCLUDE_FROM_ALL tests/dda_profile.cpp ${profile_spv})
  target_include_directories(dda_profile PRIVATE src)
  target_link_libraries(dda_profile PRIVATE dda_renderer_lib)
  target_compile_definitions(dda_profile PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_include_directories(viewer_smoke PRIVATE src)
  target_include_directories(viewer_smoke SYSTEM PRIVATE "${DDA_VULKAN_SDK}/Include")
  target_link_libraries(viewer_smoke PRIVATE tuff_thumbnails dxgi)
  target_compile_definitions(viewer_smoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(tuff_viewer PRIVATE Tuff::Render dda_imgui dxgi comdlg32 shell32 imm32)
  target_compile_definitions(tuff_viewer PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  if(MINGW)
    target_link_options(tuff_viewer PRIVATE -municode)
    target_link_options(MaterialSetup PRIVATE -municode)
    target_link_options(TuffThumb PRIVATE -municode)
    target_link_options(thumbnail_smoke PRIVATE -municode)
    target_link_options(shell_smoke PRIVATE -municode)
    target_link_options(viewer_smoke PRIVATE -municode)
    target_link_options(dda_profile PRIVATE -municode)
  endif()
  if(TUFF_WITH_OIDN)
    install(FILES ${oidn_files} DESTINATION oidn COMPONENT Viewer)
  endif()
  install(TARGETS tuff_viewer tuff_dda_render TuffThumb TuffThumbnail RUNTIME DESTINATION . COMPONENT Viewer)
  install(FILES ${render_shaders} DESTINATION shaders COMPONENT Viewer)
  install(FILES LICENSE third_party/zlib-ng-LICENSE.md DESTINATION licenses COMPONENT Viewer)
  install(FILES third_party/imgui/LICENSE.txt DESTINATION licenses RENAME Dear-ImGui.txt COMPONENT Viewer)
  install(FILES docs/Viewer.md docs/Renderer.md docs/Materials.md DESTINATION docs COMPONENT Viewer)
  install(FILES packaging/Readme.txt resources/fallback-4x4.zip DESTINATION . COMPONENT Viewer)
  list(APPEND render_targets tuff_viewer viewer_smoke)
endif()

foreach(target IN LISTS render_targets)
  if(TUFF_WITH_OIDN)
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>/oidn"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${oidn_files} "$<TARGET_FILE_DIR:${target}>/oidn")
  endif()
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>/shaders"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${render_shaders}
            "$<TARGET_FILE_DIR:${target}>/shaders")
endforeach()
