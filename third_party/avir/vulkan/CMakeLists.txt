cmake_minimum_required(VERSION 3.18)
project(avir_compute LANGUAGES CXX)
find_package(Vulkan REQUIRED)
find_program(GLSLANG glslangValidator REQUIRED)
find_program(SPIRV_VAL spirv-val REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
function(avir_shader name)
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${name}_spv.hpp"
        COMMAND "${GLSLANG}" -V --target-env vulkan1.1 ${ARGN} -o "${name}.spv" "${PROJECT_SOURCE_DIR}/shaders/resize.comp"
        COMMAND "${SPIRV_VAL}" --target-env vulkan1.1 "${name}.spv"
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/shaders/embed.py" "${name}.spv" "${name}_spv.hpp" "${name}"
        DEPENDS shaders/resize.comp shaders/embed.py VERBATIM)
endfunction()
avir_shader(resize)
avir_shader(image -DAVIR_STORAGE_IMAGE=1)
add_library(avir_compute src/plan.cpp src/vulkan.cpp "${CMAKE_CURRENT_BINARY_DIR}/resize_spv.hpp"
    "${CMAKE_CURRENT_BINARY_DIR}/image_spv.hpp")
target_compile_features(avir_compute PUBLIC cxx_std_17)
target_include_directories(avir_compute PUBLIC src PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(avir_compute PRIVATE Vulkan::Vulkan)
add_executable(avir_vulkan src/main.cpp)
target_link_libraries(avir_vulkan PRIVATE avir_compute)
include(CTest)
string(TOUPPER "${CMAKE_BUILD_TYPE}" build_type)
target_compile_definitions(avir_vulkan PRIVATE AVIR_BUILD_FLAGS="${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${build_type}}")

if(BUILD_TESTING)
    set(AVIR_TEST_DEVICE 0 CACHE STRING "Vulkan device index for reference tests")
    option(AVIR_TEST_VALIDATION "Enable Khronos validation during CTest" OFF)
    if(AVIR_TEST_VALIDATION)
        set(validation_arg --validation)
    endif()
    add_test(NAME accuracy COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/accuracy.py"
        "$<TARGET_FILE:avir_vulkan>" --output "${CMAKE_CURRENT_BINARY_DIR}/accuracy"
        --device ${AVIR_TEST_DEVICE} ${validation_arg})
    add_executable(avir_lifetime_test tests/lifetime.cpp)
    target_link_libraries(avir_lifetime_test PRIVATE avir_compute)
    add_test(NAME resource_lifetime COMMAND avir_lifetime_test ${AVIR_TEST_DEVICE} ${validation_arg})
    set_tests_properties(resource_lifetime PROPERTIES FAIL_REGULAR_EXPRESSION "Validation Error;VUID-")
endif()
if(BUILD_TESTING AND EXISTS "${PROJECT_SOURCE_DIR}/.git")
    find_package(Git QUIET)
    if(Git_FOUND)
        execute_process(COMMAND "${GIT_EXECUTABLE}" cat-file -e f29c2e2783d6aeb276c413f45784660f00c13be5:avir.h
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" RESULT_VARIABLE have_reference ERROR_QUIET)
        if(have_reference EQUAL 0)
            add_test(NAME upstream_cpu_parity COMMAND "${Python3_EXECUTABLE}"
                "${PROJECT_SOURCE_DIR}/tests/header_parity.py" --cxx "${CMAKE_CXX_COMPILER}")
        endif()
    endif()
endif()
