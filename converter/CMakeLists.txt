cmake_minimum_required(VERSION 3.16)
project(skp2glb LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)

# SketchUp SDK path (set via -DSKETCHUP_SDK_ROOT=... or env var)
if(DEFINED ENV{SKETCHUP_SDK_ROOT})
  set(SKETCHUP_SDK_ROOT "$ENV{SKETCHUP_SDK_ROOT}")
endif()
if(NOT SKETCHUP_SDK_ROOT)
  message(FATAL_ERROR "Set SKETCHUP_SDK_ROOT to your SketchUp C API SDK root (e.g. -DSKETCHUP_SDK_ROOT=C:/SketchUpSDK)")
endif()

# tinygltf (header-only) for writing GLB
include(FetchContent)
FetchContent_Declare(
  tinygltf
  GIT_REPOSITORY https://github.com/syoyo/tinygltf.git
  GIT_TAG       v2.5.0
)
set(TINYGLTF_BUILD_LOADER_EXAMPLE OFF CACHE BOOL "")
FetchContent_Populate(tinygltf)

# SDK include and lib (support 2026 layout: headers + binaries/sketchup/x64, or older: lib/x64, bin/x64)
set(SDK_INC "${SKETCHUP_SDK_ROOT}/headers")
if(EXISTS "${SKETCHUP_SDK_ROOT}/binaries/sketchup/x64")
  set(SDK_LIB "${SKETCHUP_SDK_ROOT}/binaries/sketchup/x64")
  set(SDK_BIN "${SKETCHUP_SDK_ROOT}/binaries/sketchup/x64")
else()
  set(SDK_LIB "${SKETCHUP_SDK_ROOT}/lib/x64")
  set(SDK_BIN "${SKETCHUP_SDK_ROOT}/bin/x64")
endif()

if(NOT EXISTS "${SDK_INC}")
  message(FATAL_ERROR "SketchUp SDK headers not found at ${SDK_INC}. Check SKETCHUP_SDK_ROOT.")
endif()

add_executable(skp2glb src/main.cpp src/stb_image_write_impl.cpp)
target_include_directories(skp2glb PRIVATE
  ${SDK_INC}
  ${tinygltf_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)
target_link_directories(skp2glb PRIVATE ${SDK_LIB})
target_link_libraries(skp2glb PRIVATE SketchUpAPI)

# Copy DLLs to output so converter runs from build dir (optional)
if(WIN32 AND EXISTS "${SDK_BIN}/SketchUpAPI.dll")
  add_custom_command(TARGET skp2glb POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${SDK_BIN}/SketchUpAPI.dll"
      "${SDK_BIN}/SketchUpCommonPreferences.dll"
      "$<TARGET_FILE_DIR:skp2glb>"
  )
endif()
