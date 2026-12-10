# The library's float arithmetic is its own compiled code: its objects define no function of glm's or the standard library's that computes with a float, read as one that takes a float or a double. A build that does not inline one (a Debug build) defines a copy in each object that calls it, and the linker keeps one for the whole program, perhaps a consumer's, compiled under the consumer's -ffast-math (cmake -P, -DNM=<nm>, -DLIBRARY=<the library's archive>).

# Run with -P, which sets no policies.
cmake_minimum_required(VERSION 3.28)

if(NOT NM)
    message(FATAL_ERROR "No NM to read the library with: CMake found none for this toolchain.")
endif()
execute_process(COMMAND "${NM}" -C "${LIBRARY}" OUTPUT_VARIABLE _symbols ERROR_VARIABLE _error RESULT_VARIABLE _result)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "${NM} could not read ${LIBRARY}: ${_error}")
endif()

# A symbol listed at an address is defined; one the library only calls has none.
string(REGEX MATCHALL "[^\n]+" _lines "${_symbols}")
set(_defined "")
foreach(_line IN LISTS _lines)
    if(_line MATCHES "^[0-9a-fA-F]+ [A-Za-z] (.+)$")
        list(APPEND _defined "${CMAKE_MATCH_1}")
    endif()
endforeach()

# Read by an nm without GCC's plugin, a GCC link-time optimization object lists only GCC's marker at an address, and llvm-nm lists a Clang one's symbols with dashes: neither shows a symbol of the library's at an address. Nothing was checked, so the test is skipped, not passed. GNU nm with the plugin of the compiler that wrote them (GCC's, or LLVM's gold plugin) reads them, and checks them.
if(NOT _defined MATCHES "Vkm::Network::")
    message(NOTICE "Skipped: ${NM} shows none of the library's own symbols at an address in ${LIBRARY}. ${_error}")
    return()
endif()

# A function whose name, after any return type, is glm's or the standard library's, and whose parameters name a float or a double.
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
