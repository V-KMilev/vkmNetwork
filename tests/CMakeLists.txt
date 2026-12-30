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
# Windows looks for a program's DLLs beside it.
set_target_properties(vkm_network_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:vkm_log>)
target_compile_definitions(vkm_network_tests PRIVATE
    VKM_TEST_SUITE="vkm_network"
)
target_compile_options(vkm_network_tests PRIVATE ${_vkm_network_warnings})
# Under a consumer's -ffast-math the compiler would assume that no value is NaN or infinite and that the sign of a zero does not matter, and the suite checks for both. GCC keeps that sign only where it may not reorder sums.
set_source_files_properties(${_vkm_network_test_sources} PROPERTIES COMPILE_OPTIONS "-fno-finite-math-only;-fsigned-zeros;-fno-associative-math")

vkm_discover_tests(vkm_network_tests vkm_network)

# These check the library as a consumer builds it.
vkm_test_includes("vkm_network: every file includes only headers that it is allowed to" ${PROJECT_NAME}
    ALLOW
        "glm/.*"
        "vkm_log/.*"
        "winsock2.h|ws2tcpip.h|mswsock.h in winsock_api.h"
        "arpa/inet.h|errno.h|fcntl.h|netinet/in.h|sys/socket.h|unistd.h in udp_socket.cpp"
        "arpa/inet.h|netdb.h|netinet/in.h|sys/socket.h in address.cpp"
)
add_test(NAME "vkm_network: no public header names what the bytes mean, such as a scene or a snapshot"
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${PROJECT_SOURCE_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/public_names.cmake
)
set_tests_properties("vkm_network: no public header names what the bytes mean, such as a scene or a snapshot"
    PROPERTIES LABELS vkm_network
)
add_test(NAME "vkm_network: the built library holds no float function of glm or the standard library"
    COMMAND ${CMAKE_COMMAND} "-DNM=${CMAKE_NM}" -DLIBRARY=$<TARGET_FILE:${PROJECT_NAME}> -P ${CMAKE_CURRENT_SOURCE_DIR}/own_float_code.cmake
)
set_tests_properties("vkm_network: the built library holds no float function of glm or the standard library"
    PROPERTIES LABELS vkm_network SKIP_REGULAR_EXPRESSION "Skipped: "
)
vkm_test_consumer("vkm_network: a project can add the library, and is told when glm or vkm_log is missing" ${PROJECT_NAME}
    REQUIRES glm vkm_log
)
