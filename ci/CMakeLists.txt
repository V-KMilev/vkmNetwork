# vkm_network built alone, as CI builds it (.github/workflows/ci.yml): a consumer that adds what the README asks for first, glm and vkm_log, and vkmTest, which the suite runs on, then the library with its suite.
#
#   cmake -S ci -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build
#   ctest --test-dir build --output-on-failure
cmake_minimum_required(VERSION 3.28)
project(vkm_network_ci LANGUAGES CXX)
# Standard C++17 for everything it adds, the standard the README states and the engine builds in; not GNU's dialect, which CMake asks for by default: an extension the library leaned on would fail here first.
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(vkmTest
    GIT_REPOSITORY https://github.com/V-KMilev/vkmTest.git
    GIT_TAG        cf76658ea27d3cd85d32411721e3487b35807ec0 # v1.0.0
)
FetchContent_Declare(glm
    GIT_REPOSITORY https://github.com/g-truc/glm.git
    GIT_TAG        4962d27b37628027b7d641762e3d6a9b50778fe0
    SYSTEM
)
FetchContent_Declare(vkmLog
    GIT_REPOSITORY https://github.com/V-KMilev/vkmLog.git
    GIT_TAG        b4be41a85a20b0a567787d7674d05bb60688da6d # v1.0.0
)
# Header-only, as the engine has it: glm's library holds instantiations nothing calls.
set(GLM_BUILD_LIBRARY OFF CACHE BOOL "" FORCE)
# Read as vkmLog is added.
set(VKM_LOG_ASSERTS ON CACHE BOOL "Every VKM_ASSERT on, unless a run asks for a build without them")
FetchContent_MakeAvailable(vkmTest glm vkmLog)
# glm as the engine builds it, so code that leans on what its defines change (its constants are not constexpr under GLM_FORCE_INTRINSICS) fails here, not first in the engine.
target_compile_definitions(glm INTERFACE
    GLM_ENABLE_EXPERIMENTAL
    GLM_FORCE_INTRINSICS
)
# A run with -ffast-math gives it by the second way a consumer's flags reach the library too: on a target it links, whose options CMake gives after the library's target options and before its sources' own.
if(CMAKE_CXX_FLAGS MATCHES "-ffast-math")
    target_compile_options(glm INTERFACE -ffast-math)
endif()

enable_testing()
set(VKM_NETWORK_BUILD_TESTS ON)
add_subdirectory(.. vkm_network)

# A warning in the library or its suite fails the build, as CONTRIBUTING.md asks; one in what it fetches does not.
foreach(_dir .. ../tests)
    get_property(_targets DIRECTORY ${_dir} PROPERTY BUILDSYSTEM_TARGETS)
    set_property(TARGET ${_targets} PROPERTY COMPILE_WARNING_AS_ERROR ON)
endforeach()
