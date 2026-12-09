# Checks that no public header names what the bytes mean, such as a scene or a snapshot, which is the consumer's matter. Run it with cmake -P and -DSOURCE_DIR=<the library's root>.

cmake_minimum_required(VERSION 3.28)

file(GLOB_RECURSE _public "${SOURCE_DIR}/vkm_network/*.h")
list(FILTER _public EXCLUDE REGEX "/vkm_network/detail/")
set(_problems "")
foreach(_file IN LISTS _public)
    file(STRINGS "${_file}" _named REGEX "Vkm::Engine|(^|[^A-Za-z])([Ss]cene|[Ee]ntit|[Ss]chema|[Ss]napshot)")
    foreach(_line IN LISTS _named)
        string(APPEND _problems "  ${_file}: ${_line}\n")
    endforeach()
endforeach()

if(_problems)
    message(FATAL_ERROR "Public headers that name what a consumer's bytes mean:\n${_problems}")
endif()
