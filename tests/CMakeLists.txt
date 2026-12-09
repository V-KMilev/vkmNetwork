# vkm_network's own tests, on vkmTest; README.md's "Tests" says how they are named, labeled and run.

if(NOT TARGET vkm_test)
    message(FATAL_ERROR
        "vkm_network's suite requires the target 'vkm_test', which the consuming project must add before "
        "add_subdirectory(vkmNetwork) with VKM_NETWORK_BUILD_TESTS on; see README.md.")
endif()

file(GLOB _vkm_network_test_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)
add_executable(vkm_network_tests ${_vkm_network_test_sources})
target_link_libraries(vkm_network_tests PRIVATE
    ${PROJECT_NAME}
    vkm_test
)
# Beside vkm_log, where Windows looks for the DLL a program needs.
set_target_properties(vkm_network_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:vkm_log>)
target_compile_definitions(vkm_network_tests PRIVATE
    VKM_TEST_SUITE="vkm_network"
)
target_compile_options(vkm_network_tests PRIVATE ${_vkm_network_warnings})
# Its checks of NaN and the infinities hold under a consumer's -ffast-math, which would take them for numbers: on its sources, after every other flag, as the library's own rules are.
set_source_files_properties(${_vkm_network_test_sources} PROPERTIES COMPILE_OPTIONS -fno-finite-math-only)

# Every test the binary lists becomes a ctest when ctest runs: a test added is a test run, with no list to keep.
vkm_discover_tests(vkm_network_tests vkm_network)

# The library as a consumer builds it.
vkm_test_includes("vkm_network: every include is its own, the standard library's, glm's, vkmLog's or the sockets' where they are reached, and no public header includes a private one" ${PROJECT_NAME}
    ALLOW
        "glm/.*"
        "vkm_log/.*"
        "winsock2.h|ws2tcpip.h|mswsock.h in winsock_api.h"
        "arpa/inet.h|errno.h|fcntl.h|netinet/in.h|sys/socket.h|unistd.h in udp_socket.cpp"
        "arpa/inet.h|netdb.h|netinet/in.h|sys/socket.h in address.cpp"
)
add_test(NAME "vkm_network: no public header names Vkm::Engine, a scene, an entity, a schema or a snapshot"
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${PROJECT_SOURCE_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/public_names.cmake
)
set_tests_properties("vkm_network: no public header names Vkm::Engine, a scene, an entity, a schema or a snapshot"
    PROPERTIES LABELS vkm_network
)
add_test(NAME "vkm_network: the built library defines no function of glm's or the standard library's that computes with a float, of which the linker could take a consumer's copy"
    COMMAND ${CMAKE_COMMAND} "-DNM=${CMAKE_NM}" -DLIBRARY=$<TARGET_FILE:${PROJECT_NAME}> -P ${CMAKE_CURRENT_SOURCE_DIR}/own_float_code.cmake
)
set_tests_properties("vkm_network: the built library defines no function of glm's or the standard library's that computes with a float, of which the linker could take a consumer's copy"
    PROPERTIES LABELS vkm_network SKIP_REGULAR_EXPRESSION "Skipped: "
)
vkm_test_consumer("vkm_network: a consumer adds it after glm and vkm_log, and without either it stops and says which" ${PROJECT_NAME}
    REQUIRES glm vkm_log
)
