# liblsfg4fp16.so: SPIRV-Tools half-precision conversion for the LSFG 4 shader cache (lsfg4_fp16.h).
# Built by tools/lsfg4-fp16/build.sh (not part of the app's CMake: SPIRV-Tools is large, CI caches
# the result). SPIRV_TOOLS_DIR / SPIRV_HEADERS_DIR point at checkouts of the pinned commits.
cmake_minimum_required(VERSION 3.22)
project(lsfg4fp16 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT SPIRV_TOOLS_DIR OR NOT SPIRV_HEADERS_DIR)
    message(FATAL_ERROR "set SPIRV_TOOLS_DIR and SPIRV_HEADERS_DIR")
endif()

# Same SPIRV-Tools options LSFG4-Android builds with (LSFG-Android-Application/app/src/main/cpp/CMakeLists.txt).
set(SPIRV_SKIP_TESTS ON CACHE BOOL "" FORCE)
set(SPIRV_SKIP_EXECUTABLES ON CACHE BOOL "" FORCE)
set(SPIRV_WERROR OFF CACHE BOOL "" FORCE)
set(SPIRV_CHECK_CONTEXT OFF CACHE BOOL "" FORCE)
set(SKIP_SPIRV_TOOLS_INSTALL ON CACHE BOOL "" FORCE)
set(SPIRV_TOOLS_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(SPIRV-Headers_SOURCE_DIR "${SPIRV_HEADERS_DIR}" CACHE PATH "" FORCE)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
add_subdirectory("${SPIRV_TOOLS_DIR}" "${CMAKE_BINARY_DIR}/spirv-tools" EXCLUDE_FROM_ALL)

add_library(lsfg4fp16 SHARED lsfg4_fp16.cpp)
target_include_directories(lsfg4fp16 PRIVATE "${SPIRV_HEADERS_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(lsfg4fp16 PRIVATE LSFG4_FP16_SPIRV_TOOLS_COMMIT="${SPIRV_TOOLS_COMMIT}")
target_compile_options(lsfg4fp16 PRIVATE -O2 -fvisibility=hidden -fvisibility-inlines-hidden)
target_link_libraries(lsfg4fp16 PRIVATE SPIRV-Tools-opt SPIRV-Tools-static)
target_link_options(lsfg4fp16 PRIVATE -Wl,--exclude-libs,ALL
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map")
set_property(TARGET lsfg4fp16 APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/exports.map")
if(ANDROID)
    target_link_options(lsfg4fp16 PRIVATE -Wl,-z,max-page-size=16384)
endif()
