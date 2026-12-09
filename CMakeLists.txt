cmake_minimum_required(VERSION 3.28.0)

project(vkm_network VERSION 1.0.0 LANGUAGES CXX)

# clang-cl is refused too: it is Clang, but it ignores the -ffp-contract=off that the library is built with.
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang)$" OR NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU")
    message(FATAL_ERROR
        "vkm_network builds with GCC or Clang through a GNU-style driver, not ${CMAKE_CXX_COMPILER} "
        "(${CMAKE_CXX_COMPILER_ID}): set CMAKE_CXX_COMPILER to g++ or clang++; see README.md."
    )
endif()

message("[VKM_NETWORK] Building vkm_network v${PROJECT_VERSION}")

foreach(_vkm_network_required glm vkm_log)
    if(NOT TARGET ${_vkm_network_required})
        message(FATAL_ERROR
            "vkm_network requires the target '${_vkm_network_required}', which the consuming project "
            "must add before add_subdirectory(vkmNetwork); see README.md.")
    endif()
endforeach()

file(GLOB_RECURSE _vkm_network_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/vkm_network/*.cpp)

add_library(${PROJECT_NAME} STATIC ${_vkm_network_sources})
set_target_properties(${PROJECT_NAME} PROPERTIES POSITION_INDEPENDENT_CODE ON)

# An include names the library: "vkm_network/host.h".
target_include_directories(${PROJECT_NAME} PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:include>
)

target_compile_features(${PROJECT_NAME} PUBLIC cxx_std_17)

target_link_libraries(${PROJECT_NAME} PUBLIC
    glm
    vkm_log
)

if(WIN32)
    target_link_libraries(${PROJECT_NAME} PRIVATE ws2_32)
endif()

# Clang also checks the doc blocks, so a @param that names no parameter is an error.
set(_vkm_network_warnings
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wformat=2
    -Wnon-virtual-dtor
    -Woverloaded-virtual
)
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    list(APPEND _vkm_network_warnings -Werror=documentation)
endif()
target_compile_options(${PROJECT_NAME} PRIVATE ${_vkm_network_warnings})

# The coders must give the same code on every machine, and a check for NaN must see one. A fused multiply-add rounds once where the source rounds twice, and -ffast-math reorders sums and assumes no NaN. These are options of the sources, which CMake puts after all others, also the consumer's. -fno-fast-math comes first, because Clang warns about the other order.
set_source_files_properties(${_vkm_network_sources} PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off")

target_compile_definitions(${PROJECT_NAME} PRIVATE
    VKM_LOG_SUFFIX="VKM-NETWORK"
)

option(VKM_NETWORK_BUILD_TESTS "Build the vkm_network test suite" OFF)
if(VKM_NETWORK_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
