project(coralreefplayer_cj VERSION ${CoralReefPlayer_VERSION})

if(DEFINED PROJECT_VERSION_PATCH AND NOT "${PROJECT_VERSION_PATCH}" STREQUAL "")
    set(CRP_SEMVER "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}")
else()
    set(CRP_SEMVER "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.0")
endif()

include(copy_libs)

find_program(CJPM_EXECUTABLE NAMES cjpm)
if(NOT CJPM_EXECUTABLE)
    message(FATAL_ERROR "cangjie not found")
endif()

file(
    COPY ${CMAKE_CURRENT_SOURCE_DIR}/
    DESTINATION ${CMAKE_CURRENT_BINARY_DIR}
)

file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generate.cmake "
    configure_file(
        ${CMAKE_CURRENT_BINARY_DIR}/cjpm.toml.in
        ${CMAKE_CURRENT_BINARY_DIR}/cjpm.toml
        @ONLY
    )
")

add_custom_target(cangjie-prepare
    COMMAND ${CMAKE_COMMAND}
            -DCRP_SEMVER="${CRP_SEMVER}"
            -DCRP_LIBRARY_DIR="$<TARGET_FILE_DIR:CoralReefPlayer>"
            -DCRP_LIBRARY=CoralReefPlayer
            -P ${CMAKE_CURRENT_BINARY_DIR}/generate.cmake
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    DEPENDS CoralReefPlayer
)
add_copy_libs_command(cangjie-prepare lib/)

add_custom_target(cangjie-package
    COMMAND cjpm build
    DEPENDS cangjie-prepare
)
