project(cskburn)

add_executable(
    ${PROJECT_NAME}
    src/main.c
    src/verify.c
    src/utils.c
    src/read_parts_bin.c
    src/read_parts_hex.c
    src/intelhex/intelhex.c
)

target_link_libraries(${PROJECT_NAME} log)
target_link_libraries(${PROJECT_NAME} portable)
target_link_libraries(${PROJECT_NAME} io)

target_link_libraries(${PROJECT_NAME} cskburn_usb)
target_link_libraries(${PROJECT_NAME} cskburn_serial)

target_link_libraries(${PROJECT_NAME} mbedtls)

set(VERSION_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/version.h")

execute_process(COMMAND ${CMAKE_COMMAND}
    -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
    -DOUTPUT_FILE=${VERSION_HEADER}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_version.cmake)

add_custom_target(cskburn_version ALL
    COMMAND ${CMAKE_COMMAND}
        -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
        -DOUTPUT_FILE=${VERSION_HEADER}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_version.cmake
    BYPRODUCTS "${VERSION_HEADER}")

add_dependencies(${PROJECT_NAME} cskburn_version)

target_include_directories(${PROJECT_NAME} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")

install(TARGETS ${PROJECT_NAME} DESTINATION bin)

if(BUILD_TESTING)
    add_executable(
        cskburn_utils_test
        tests/test_utils.c
        src/utils.c
    )
    target_include_directories(cskburn_utils_test PRIVATE src)
    add_test(NAME cskburn_utils COMMAND cskburn_utils_test)
endif()
