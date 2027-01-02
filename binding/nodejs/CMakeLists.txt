project(coralreefplayer-js VERSION ${CoralReefPlayer_VERSION})

if(DEFINED PROJECT_VERSION_PATCH AND NOT "${PROJECT_VERSION_PATCH}" STREQUAL "")
    set(CRP_SEMVER "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}")
else()
    set(CRP_SEMVER "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.0")
endif()

if(NOT OHOS)
    include(copy_libs)

    find_program(NodeJS_EXECUTABLE NAMES node)
    if(NOT NodeJS_EXECUTABLE)
        message(FATAL_ERROR "JavaScript binding needs Node.js >= 12 to build!")
        return()
    endif()

    get_target_property(CRP_INCLUDE_DIR CoralReefPlayer INTERFACE_INCLUDE_DIRECTORIES)
    string(REPLACE ";" "\\;" CRP_INCLUDE_DIR "${CRP_INCLUDE_DIR}")

    file(
        COPY ${CMAKE_CURRENT_SOURCE_DIR}/
        DESTINATION ${CMAKE_CURRENT_BINARY_DIR}
    )

    configure_file(
        ${CMAKE_CURRENT_BINARY_DIR}/package.json.in
        ${CMAKE_CURRENT_BINARY_DIR}/package.json
        @ONLY
    )

    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generate.cmake "
        string(REPLACE \";\" \"',\\n'\" CRP_INCLUDE_DIR \"\${CRP_INCLUDE_DIR}\")
        configure_file(
            ${CMAKE_CURRENT_BINARY_DIR}/binding.gyp.in
            ${CMAKE_CURRENT_BINARY_DIR}/binding.gyp
            @ONLY
        )
    ")

    add_custom_target(node-prepare
        COMMAND ${CMAKE_COMMAND}
                -DCRP_INCLUDE_DIR="${CRP_INCLUDE_DIR}"
                -DCRP_LIBRARY_DIR="$<TARGET_FILE_DIR:CoralReefPlayer>"
                -DCRP_LIBRARY=CoralReefPlayer
                -P ${CMAKE_CURRENT_BINARY_DIR}/generate.cmake
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
        DEPENDS CoralReefPlayer
    )
    add_copy_libs_command(node-prepare prebuilds/)

    add_custom_target(node-package
        COMMAND npm install
        COMMAND npm run prebuild
        COMMAND npm run package -- --pack-destination ${CMAKE_INSTALL_PREFIX}
        DEPENDS node-prepare
    )
else()
    add_library(crp_ohos SHARED
        src/main.cc
        src/bionic_adapt.cc
    )

    target_link_libraries(crp_ohos
        PUBLIC
            libace_napi.z.so
            libnative_window.so
            node_addon_api_ohos
            CoralReefPlayer
    )

    add_dependencies(crp_ohos
        CoralReefPlayer
    )
endif()
