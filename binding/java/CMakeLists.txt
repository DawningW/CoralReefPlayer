project(coralreefplayer4j VERSION ${CoralReefPlayer_VERSION})

if(NOT ANDROID)
    include(copy_libs)

    find_package(Java 1.8 COMPONENTS Runtime Development)
    if(NOT Java_FOUND)
        message(FATAL_ERROR "Java binding needs Java >= 8 to build!")
        return()
    endif()
    find_package(JNI REQUIRED)

    file(
        COPY ${CMAKE_CURRENT_SOURCE_DIR}/
        DESTINATION ${CMAKE_CURRENT_BINARY_DIR}
    )
    if(NOT CMAKE_HOST_WIN32)
        file(CHMOD ${CMAKE_CURRENT_BINARY_DIR}/gradlew
            PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                        GROUP_READ GROUP_EXECUTE
                        WORLD_READ WORLD_EXECUTE
        )
    endif()

    configure_file(
        ${CMAKE_CURRENT_BINARY_DIR}/gradle.properties.in
        ${CMAKE_CURRENT_BINARY_DIR}/gradle.properties
        @ONLY
    )
else()
    set(JNI_INCLUDE_DIRS "")
    set(JNI_LIBRARIES "android" "mediandk")
endif()

add_library(crp_native SHARED
    src/main/jni/jni.cpp
)

target_include_directories(crp_native
    PRIVATE
        ${JNI_INCLUDE_DIRS}
        ${CMAKE_CURRENT_SOURCE_DIR}/src/main/jni
)

target_compile_definitions(crp_native
    PRIVATE
        $<$<BOOL:${ANDROID}>:ANDROID>
)

if(ANDROID)
    target_link_options(crp_native
        PRIVATE
            "-Wl,-z,max-page-size=16384"
    )
elseif(APPLE)
    set_target_properties(crp_native PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@loader_path"
    )
elseif(UNIX)
    set_target_properties(crp_native PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "$ORIGIN"
    )
endif()

target_link_libraries(crp_native
    PRIVATE
        $<$<BOOL:${ANDROID}>:${JNI_LIBRARIES}>
        CoralReefPlayer
)

add_dependencies(crp_native
    CoralReefPlayer
)

if(NOT ANDROID)
    add_custom_target(java-prepare
        COMMAND echo "Build java binding"
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
        DEPENDS crp_native
    )
    add_copy_libs_command(java-prepare src/main/resources/native/)
    add_custom_command(
        TARGET java-prepare POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:crp_native> src/main/resources/native/
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    )

    if(CMAKE_HOST_WIN32)
        set(GRADLE_EXECUTABLE gradlew.bat)
    else()
        set(GRADLE_EXECUTABLE ./gradlew)
    endif()
    add_custom_target(java-package
        COMMAND ${GRADLE_EXECUTABLE} -Dorg.gradle.daemon=false publish
        DEPENDS java-prepare
    )
endif()
