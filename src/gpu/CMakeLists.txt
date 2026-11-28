find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(Vulkan REQUIRED)
pkg_check_modules(PLACEBO REQUIRED IMPORTED_TARGET "libplacebo>=7.349")

set(avir_dir "${PROJECT_SOURCE_DIR}/third_party/avir/vulkan")
if(BUILD_TESTING)
    add_subdirectory("${avir_dir}" "${PROJECT_BINARY_DIR}/avir")
else()
    add_subdirectory("${avir_dir}" "${PROJECT_BINARY_DIR}/avir" EXCLUDE_FROM_ALL)
endif()

set(shaders "${CMAKE_CURRENT_BINARY_DIR}/Shaders.h")
add_custom_command(OUTPUT "${shaders}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/embed.py"
        "${shaders}" "${avir_dir}/shaders/resize.comp" "${CMAKE_CURRENT_SOURCE_DIR}/finish.comp"
    DEPENDS embed.py finish.comp "${avir_dir}/shaders/resize.comp" VERBATIM)
add_library(mistercast_gpu GpuVideo.cpp "${shaders}")
target_link_libraries(mistercast_gpu PUBLIC mistercast_core PRIVATE avir_compute PkgConfig::PLACEBO
    Vulkan::Vulkan)
target_include_directories(mistercast_gpu PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_include_directories(mistercast_gpu SYSTEM PRIVATE "${avir_dir}/src")
target_compile_definitions(mistercast_gpu PUBLIC MISTERCAST_VULKAN_VIDEO)
target_compile_options(mistercast_gpu PRIVATE -Wall -Wextra -Wpedantic)
if(BUILD_TESTING)
    add_executable(gpu_video_test "${PROJECT_SOURCE_DIR}/tests/GpuVideoTest.cpp")
    target_link_libraries(gpu_video_test PRIVATE mistercast_gpu PkgConfig::LCMS2)
    add_test(NAME gpu_video COMMAND gpu_video_test)
    set_tests_properties(gpu_video PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120
        FAIL_REGULAR_EXPRESSION "Validation Error;VUID-")
endif()

if(MISTERCAST_BUILD_BENCHMARKS)
    add_executable(gpu_video_benchmark "${PROJECT_SOURCE_DIR}/tests/GpuVideoBenchmark.cpp")
    target_link_libraries(gpu_video_benchmark PRIVATE mistercast_gpu)
endif()
