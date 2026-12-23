project(slip)

add_library(${PROJECT_NAME} STATIC)

target_sources(${PROJECT_NAME} PRIVATE src/slip.c)
target_include_directories(${PROJECT_NAME} PUBLIC include)

target_link_libraries(${PROJECT_NAME} serial)
target_link_libraries(${PROJECT_NAME} log)
target_link_libraries(${PROJECT_NAME} portable)

if($ENV{TRACE_SLIP})
    target_compile_options(${PROJECT_NAME} PRIVATE -DTRACE_SLIP=$ENV{TRACE_SLIP})
endif()

if(BUILD_TESTING)
    add_executable(slip_test tests/test_slip.c src/slip.c)
    target_include_directories(slip_test PRIVATE include ${CMAKE_SOURCE_DIR}/libserial/include)
    target_link_libraries(slip_test log portable)
    if(MSVC)
        target_compile_options(slip_test PRIVATE /UNDEBUG)
    else()
        target_compile_options(slip_test PRIVATE -UNDEBUG)
    endif()
    add_test(NAME slip COMMAND slip_test)
endif()
