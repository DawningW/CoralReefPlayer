project(coralreefplayer-rs VERSION ${CoralReefPlayer_VERSION})

if(DEFINED PROJECT_VERSION_PATCH AND NOT "${PROJECT_VERSION_PATCH}" STREQUAL "")
    set(CRP_SEMVER "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}")
else()
    set(CRP_SEMVER "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.0")
endif()

include(copy_libs)

find_program(CARGO_EXECUTABLE NAMES cargo)
if(NOT CARGO_EXECUTABLE)
    message(FATAL_ERROR "cargo not found")
endif()

file(
    COPY ${CMAKE_CURRENT_SOURCE_DIR}/
    DESTINATION ${CMAKE_CURRENT_BINARY_DIR}
)

configure_file(
    ${CMAKE_CURRENT_BINARY_DIR}/Cargo.toml.in
    ${CMAKE_CURRENT_BINARY_DIR}/Cargo.toml
    @ONLY
)

file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generate.cmake "
    configure_file(
        ${CMAKE_CURRENT_BINARY_DIR}/build.rs.in
        ${CMAKE_CURRENT_BINARY_DIR}/build.rs
        @ONLY
    )
")

add_custom_target(rust-prepare
    COMMAND ${CMAKE_COMMAND}
            -DCRP_LIBRARY_DIR="$<TARGET_FILE_DIR:CoralReefPlayer>"
            -DCRP_LIBRARY=CoralReefPlayer
            -P ${CMAKE_CURRENT_BINARY_DIR}/generate.cmake
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    DEPENDS CoralReefPlayer
)
add_copy_libs_command(rust-prepare lib/)

add_custom_target(rust-package
    COMMAND cargo build
    # COMMAND cargo publish
    DEPENDS rust-prepare
)
