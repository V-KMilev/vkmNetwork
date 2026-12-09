# The transport carries bytes, and what they mean is its consumer's: no public header in vkm_network/ names Vkm::Engine, a scene, an entity, a schema or a snapshot (cmake -P, -DSOURCE_DIR=<the library's root>).

# Run with -P, which sets no policies.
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
