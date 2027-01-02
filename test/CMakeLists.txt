set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 23)

include(copy_libs)

enable_testing()

add_executable(pull_test pull_test.cpp)
if(EMSCRIPTEN)
    target_link_options(${PROJECT_NAME} PRIVATE
        $<$<BOOL:${USE_PTHREAD}>:-sPTHREAD_POOL_SIZE=3>
        -sASYNCIFY=1
    )
endif()
target_link_libraries(pull_test PRIVATE ${PROJECT_NAME})
if(MINGW)
    target_link_libraries(pull_test PRIVATE stdc++exp)
endif()
add_dependencies(pull_test ${PROJECT_NAME})
add_copy_libs_command(pull_test .)

add_test(
    NAME pull_test
    COMMAND $<TARGET_FILE:pull_test>
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)

if(NOT EMSCRIPTEN)
    set(UNIT_TEST_SOURCES unit_test.cpp unit_c_abi.c)
    if(BUILD_SHARED_LIBS AND (WIN32 OR CYGWIN))
        # Internal C++ classes are not dllexport'd from CoralReefPlayer.dll on Windows.
        list(APPEND UNIT_TEST_SOURCES
            ${CoralReefPlayer_SOURCE_DIR}/src/VideoDecoder.cpp
            ${CoralReefPlayer_SOURCE_DIR}/src/AudioDecoder.cpp
            ${CoralReefPlayer_SOURCE_DIR}/src/StreamSink.cpp
        )
    endif()
    add_executable(unit_test ${UNIT_TEST_SOURCES})
    target_link_libraries(unit_test PRIVATE ${PROJECT_NAME})
    if(BUILD_SHARED_LIBS AND (WIN32 OR CYGWIN))
        # live555 is an OBJECT library whose object files do not propagate through CoralReefPlayer.dll.
        target_link_libraries(unit_test PRIVATE live555)
    endif()
    if(MINGW)
        target_link_libraries(unit_test PRIVATE stdc++exp)
    endif()
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
        set_source_files_properties(unit_c_abi.c PROPERTIES
            COMPILE_OPTIONS "-Wall;-Wextra;-Wstrict-prototypes"
        )
    endif()
    add_dependencies(unit_test ${PROJECT_NAME})
    add_copy_libs_command(unit_test .)

    add_test(
        NAME unit_test
        COMMAND $<TARGET_FILE:unit_test>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
endif()
