# FindOMMSDK.cmake
#
# Provides the NVIDIA Opacity Micro-Map SDK (https://github.com/NVIDIA-RTX/OMM)
# as the `omm-lib` target, configured for CPU-only baking (no GPU baker, no
# precompiled shaders, no viewer, no tests).
#
# The SDK uses git submodules for its external dependencies (glm, lz4, xxHash,
# stb), so unlike FindNGX.cmake it cannot be fetched as a release zip; it is
# cloned recursively instead (similar to FindNvproCore2.cmake).
#
# Usage:
# ```cmake
# find_package(OMMSDK REQUIRED)
# target_link_libraries(${PROJECT_NAME} PRIVATE omm-lib)
# ```
#
# Options (all cached):
# - OMM_SDK_ROOT_OVERRIDE: Optional path to a pre-existing OMM SDK checkout
#     (with submodules initialized), e.g. D:/_gitpublic/OMM. Skips cloning.
# - OMM_SDK_GIT_TAG: Git tag/branch to clone. Defaults to "v1.9.2".

set(OMM_SDK_ROOT_OVERRIDE "" CACHE PATH "Path to pre-existing OMM SDK checkout (skips download if set).")
set(OMM_SDK_GIT_TAG "v1.9.2" CACHE STRING "OMM SDK git tag to clone.")

if(OMM_SDK_ROOT_OVERRIDE)
  set(OMM_SDK_ROOT ${OMM_SDK_ROOT_OVERRIDE})
  message(STATUS "--> using OMM SDK under (user-provided): ${OMM_SDK_ROOT}")
else()
  set(OMM_SDK_ROOT ${CMAKE_BINARY_DIR}/_deps/OMM-${OMM_SDK_GIT_TAG})
  if(NOT EXISTS ${OMM_SDK_ROOT}/CMakeLists.txt)
    find_package(Git REQUIRED)
    message(STATUS "--> cloning OMM SDK ${OMM_SDK_GIT_TAG} into: ${OMM_SDK_ROOT}")
    execute_process(
      COMMAND ${GIT_EXECUTABLE} clone --recursive --shallow-submodules --depth 1
              --branch ${OMM_SDK_GIT_TAG} https://github.com/NVIDIA-RTX/OMM.git ${OMM_SDK_ROOT}
      RESULT_VARIABLE _OMM_CLONE_RESULT
    )
    if(NOT _OMM_CLONE_RESULT EQUAL 0)
      message(STATUS "FindOMMSDK: failed to clone OMM SDK (${_OMM_CLONE_RESULT})")
      set(OMM_SDK_ROOT "")
    endif()
  else()
    message(STATUS "--> using OMM SDK under: ${OMM_SDK_ROOT}")
  endif()
endif()

if(OMM_SDK_ROOT AND NOT EXISTS ${OMM_SDK_ROOT}/libraries/omm-lib/CMakeLists.txt)
  message(STATUS "FindOMMSDK: ${OMM_SDK_ROOT} does not contain libraries/omm-lib")
  set(OMM_SDK_ROOT "")
endif()

if(OMM_SDK_ROOT AND NOT TARGET omm-lib)
  # NOTE: must be included BEFORE nvpro_core2. The SDK's external/CMakeLists.txt
  # adds its glm submodule unconditionally, while nvpro_core2 guards its own glm
  # with if(NOT TARGET glm) and will happily reuse this one.
  if(TARGET glm)
    message(FATAL_ERROR "FindOMMSDK: a 'glm' target already exists. Call find_package(OMMSDK) before find_package(NvproCore2).")
  endif()

  # CPU-only configuration: static lib, no GPU shaders/viewer/tests/install.
  set(OMM_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
  set(OMM_ENABLE_PRECOMPILED_SHADERS_DXIL OFF CACHE BOOL "" FORCE)
  set(OMM_ENABLE_PRECOMPILED_SHADERS_SPIRV OFF CACHE BOOL "" FORCE)
  set(OMM_BUILD_VIEWER OFF CACHE BOOL "" FORCE)
  set(OMM_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
  set(OMM_BUILD_OMM_GPU_NVRHI OFF CACHE BOOL "" FORCE)
  set(OMM_LIB_INSTALL OFF CACHE BOOL "" FORCE)

  # shaders are disabled, so ShaderMake (and its DXC download) is never needed;
  # pre-defining the targets makes the SDK's external/CMakeLists.txt skip it.
  if(NOT TARGET ShaderMake)
    add_custom_target(ShaderMake)
    add_custom_target(ShaderMakeBlob)
    set_property(TARGET ShaderMake ShaderMakeBlob PROPERTY FOLDER "ThirdParty/OMM")
  endif()

  add_subdirectory(${OMM_SDK_ROOT} ${CMAKE_BINARY_DIR}/_deps/omm-build EXCLUDE_FROM_ALL)

  if(TARGET omm-lib)
    set_property(TARGET omm-lib PROPERTY FOLDER "ThirdParty/OMM")
  endif()

  # nvpro_core2's own glm target would add GLM_FORCE_RADIANS/GLM_ENABLE_EXPERIMENTAL/
  # GLM_FORCE_XYZW_ONLY as usage requirements. We can NOT add them to the SDK's shared
  # glm target: omm-lib uses glm::aligned_highp, which GLM_FORCE_XYZW_ONLY disables.
  # GLM_FORCE_RADIANS is the default since glm 0.9.6; the nvpro_core2 modules used by
  # this project compile fine without the other two (macro is added per-consumer below
  # if ever needed).
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(OMMSDK REQUIRED_VARS OMM_SDK_ROOT)
