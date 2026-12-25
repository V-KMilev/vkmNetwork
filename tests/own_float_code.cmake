# Checks that the built library defines no function of glm's or the standard library's that takes a float or a double. The linker keeps one copy of such a function for the whole program, and it may be a consumer's, compiled under -ffast-math.
#
# Run it with cmake -P, with -DNM=<nm> and -DLIBRARY=<the library's archive>.

cmake_minimum_required(VERSION 3.28)

if(NOT NM)
    message(FATAL_ERROR "No NM to read the library with: CMake found none for this toolchain.")
endif()
execute_process(COMMAND "${NM}" -C "${LIBRARY}" OUTPUT_VARIABLE _symbols ERROR_VARIABLE _error RESULT_VARIABLE _result)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "${NM} could not read ${LIBRARY}: ${_error}")
endif()

# A symbol listed with an address is defined here, and one that is only called has none.
string(REGEX MATCHALL "[^\n]+" _lines "${_symbols}")
set(_defined "")
foreach(_line IN LISTS _lines)
    if(_line MATCHES "^[0-9a-fA-F]+ [A-Za-z] (.+)$")
        list(APPEND _defined "${CMAKE_MATCH_1}")
    endif()
endforeach()

# An nm without the compiler's plugin shows no address in an object of link-time optimization, so nothing can be checked.
if(NOT _defined MATCHES "Vkm::Network::")
    message(NOTICE "Skipped: ${NM} shows none of the library's own symbols at an address in ${LIBRARY}. ${_error}")
    return()
endif()

# A return type may come before the function's name.
set(_found "")
foreach(_name IN LISTS _defined)
    if(_name MATCHES "^([^(]* )?(std|glm)::[^(]*\\(.*(float|double)")
        list(APPEND _found "${_name}")
    endif()
endforeach()

if(_found)
    list(REMOVE_DUPLICATES _found)
    list(JOIN _found "\n  " _found)
    message(FATAL_ERROR "The library defines float functions of glm's or the standard library's, which the linker may take from a consumer's object instead:\n  ${_found}")
endif()
