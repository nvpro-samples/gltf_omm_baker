cmake_minimum_required(VERSION 3.22 FATAL_ERROR)
get_filename_component(PROJECT_NAME ${CMAKE_CURRENT_SOURCE_DIR} NAME)
project(${PROJECT_NAME} LANGUAGES C CXX)

# console-only tool: disable GUI/GPU related nvpro_core2 modules,
# keep nvimageformats (KTX2 + Zstd) and third_party (meshoptimizer, stb, nlohmann_json).
option(NVPRO2_ENABLE_nvaftermath "" OFF)
option(NVPRO2_ENABLE_nvapp "" OFF)
option(NVPRO2_ENABLE_nvgl "" OFF)
option(NVPRO2_ENABLE_nvgpu_monitor "" OFF)
option(NVPRO2_ENABLE_nvgui "" OFF)
option(NVPRO2_ENABLE_nvshaders_host "" OFF)
option(NVPRO2_ENABLE_nvslang "" OFF)
option(NVPRO2_ENABLE_nvvk "" OFF)
option(NVPRO2_ENABLE_nvvkglsl "" OFF)
option(NVPRO2_ENABLE_nvvkgltf "" OFF)

# Add the cmake folder to the module path
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Optional NVIDIA OMM SDK bake backend.
# Must be found BEFORE nvpro_core2: both provide a `glm` target, and only
# nvpro_core2 guards against a pre-existing one (see cmake/FindOMMSDK.cmake).
option(USE_OMM_SDK "Use NVIDIA OMM SDK CPU baker backend" ON)
if(USE_OMM_SDK)
  find_package(OMMSDK REQUIRED)
endif()

find_package(NvproCore2 REQUIRED)

set_property(GLOBAL PROPERTY USE_FOLDERS ON)
set(CMAKE_CXX_STANDARD 20)

#####################################################################################
# Source files for this project
#
file(GLOB SOURCE_FILES src/*.cpp src/*.hpp)
# backend-specific files are added conditionally below
list(FILTER SOURCE_FILES EXCLUDE REGEX "baker_omm_sdk")

add_executable(${PROJECT_NAME} ${SOURCE_FILES})
set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT ${PROJECT_NAME})

# our patched cgltf (thirdparty/cgltf/cgltf.h) must win over nvpro2's copy:
# put our thirdparty dir first on the include path and do NOT link the `cgltf` target.
target_include_directories(${PROJECT_NAME} BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty)

target_link_libraries(${PROJECT_NAME} PRIVATE
  nvpro2::nvutils
  nvpro2::nvimageformats
  meshoptimizer
  stb
  nlohmann_json
)

#####################################################################################
# Optional NVIDIA OMM SDK bake backend (found earlier, before nvpro_core2)
#
if(USE_OMM_SDK)
  target_link_libraries(${PROJECT_NAME} PRIVATE omm-lib)
  target_compile_definitions(${PROJECT_NAME} PRIVATE USE_OMM_SDK)
  target_sources(${PROJECT_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/baker_omm_sdk.cpp)
endif()

#####################################################################################
# finalize project
#
source_group("Source Files" FILES ${SOURCE_FILES})

add_project_definitions(${PROJECT_NAME})
copy_to_runtime_and_install(${PROJECT_NAME} AUTO)
