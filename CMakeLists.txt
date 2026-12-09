cmake_minimum_required(VERSION 3.28.0)

project(vkm_network VERSION 0.0.0 LANGUAGES CXX)

# Not an MSVC-style driver either: clang-cl is Clang, and ignores the -ffp-contract=off the library is built with.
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

# The repository's root, above vkm_network/, so an include names the library: "vkm_network/host.h".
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

# Its warning set. Clang reads the doc blocks: a @param naming no parameter is an error.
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

# The library's own float rules, on its sources, which CMake gives after every other flag: the consumer's CMAKE_CXX_FLAGS and the options of the targets the library links reach them too. No fused multiply-add unless the source writes one, as a fused result rounds once where the written one rounds twice, and no fast-math, which would reorder its sums and take a NaN or an infinity for a number. The coders must give the same code on every machine, and a check for NaN must see one. In this order: -fno-fast-math undoes the consumer's -ffast-math whole, and then the contraction is the library's; Clang warns on the other, as overriding -ffast-math.
set_source_files_properties(${_vkm_network_sources} PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off")

target_compile_definitions(${PROJECT_NAME} PRIVATE
    VKM_LOG_SUFFIX="VKM-NETWORK"
)

option(VKM_NETWORK_BUILD_TESTS "Build the vkm_network test suite" OFF)
if(VKM_NETWORK_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
