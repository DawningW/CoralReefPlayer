function(add_copy_libs_command target dest)
    if("${dest}" STREQUAL ".")
        get_target_property(_crp_target_type "${target}" TYPE)
        if(_crp_target_type STREQUAL "UTILITY")
            set(_crp_copy_dest "${CMAKE_CURRENT_BINARY_DIR}")
        else()
            set(_crp_copy_dest "$<TARGET_FILE_DIR:${target}>")
        endif()
    elseif(IS_ABSOLUTE "${dest}" OR "${dest}" MATCHES "^\\$<")
        set(_crp_copy_dest "${dest}")
    else()
        set(_crp_copy_dest "${CMAKE_CURRENT_BINARY_DIR}/${dest}")
    endif()

    add_custom_command(
        TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_crp_copy_dest}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:CoralReefPlayer>" "${_crp_copy_dest}"
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    )
    if(WIN32 OR CYGWIN)
        get_target_property(CRP_DEPENDENCIES CoralReefPlayer LINK_LIBRARIES)
        foreach(DEP IN LISTS CRP_DEPENDENCIES)
            if(NOT TARGET "${DEP}")
                continue()
            endif()
            get_target_property(DEP_TYPE ${DEP} TYPE)
            if(NOT DEP_TYPE STREQUAL "SHARED_LIBRARY")
                continue()
            endif()
            add_custom_command(
                TARGET ${target} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:${DEP}>" "${_crp_copy_dest}"
                WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
            )
        endforeach()
    endif()
endfunction()
