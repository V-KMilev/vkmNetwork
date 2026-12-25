# Builds vkm_network and its suite alone, as CI does, with the targets that a consumer adds first.
#
#   cmake -S ci -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build
#   ctest --test-dir build --output-on-failure
cmake_minimum_required(VERSION 3.28)
project(vkm_network_ci LANGUAGES CXX)
# CMake would use GNU's dialect by default, and an extension used by mistake would not show.
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(vkmTest
    GIT_REPOSITORY https://github.com/V-KMilev/vkmTest.git
    GIT_TAG        ad2898c8d4b6a7ad89dc439b289ff1b17edf0ad0 # v1.0.0
)
FetchContent_Declare(glm
    GIT_REPOSITORY https://github.com/g-truc/glm.git
    GIT_TAG        4962d27b37628027b7d641762e3d6a9b50778fe0
    SYSTEM
)
FetchContent_Declare(vkmLog
    GIT_REPOSITORY https://github.com/V-KMilev/vkmLog.git
    GIT_TAG        498c33212e4efc1ed52b638fc8c8fa4fc5205411 # v1.0.0
)
# glm's library holds only instantiations that nothing calls.
set(GLM_BUILD_LIBRARY OFF CACHE BOOL "" FORCE)
# vkmLog reads this when it is added.
set(VKM_LOG_ASSERTS ON CACHE BOOL "Every VKM_ASSERT on, unless a run asks for a build without them")
FetchContent_MakeAvailable(vkmTest glm vkmLog)
# Some consumers set these, and they change what glm offers: under GLM_FORCE_XYZW_ONLY a vector names its parts x, y, z and w alone.
target_compile_definitions(glm INTERFACE
    GLM_ENABLE_EXPERIMENTAL
    GLM_FORCE_XYZW_ONLY
)
# A consumer's flags reach the library from CMAKE_CXX_FLAGS and from a target it links. A run with -ffast-math tries both.
if(CMAKE_CXX_FLAGS MATCHES "-ffast-math")
    target_compile_options(glm INTERFACE -ffast-math)
endif()

enable_testing()
set(VKM_NETWORK_BUILD_TESTS ON)
add_subdirectory(.. vkm_network)

# A warning in the library or its suite fails the build. A warning in code it fetches does not.
foreach(_dir .. ../tests)
    get_property(_targets DIRECTORY ${_dir} PROPERTY BUILDSYSTEM_TARGETS)
    set_property(TARGET ${_targets} PROPERTY COMPILE_WARNING_AS_ERROR ON)
endforeach()
