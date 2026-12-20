# Copies a freshly built plugin or app over the installed copy, so a local build is what hosts load.
# Run after each build by the POST_BUILD steps in CMakeLists.txt (SCC_INSTALL_AFTER_BUILD).
# Usage: cmake -DCONFIG=<config> -DDEST=<dir> -DFILES=<file;file...> -P InstallLocal.cmake
# A file a running host keeps open cannot be overwritten on Windows, but it can be renamed: the old
# copy moves aside to <name>.old (hosts skip it) and is deleted by a later install once it is free.
# A failure only warns, so a build never fails for want of an install, and leaves the installed copy
# as it was.
if(NOT CONFIG STREQUAL "Release")
    return()
endif()
file(MAKE_DIRECTORY "${DEST}")
foreach(src IN LISTS FILES)
    if(NOT EXISTS "${src}")
        continue()
    endif()
    get_filename_component(name "${src}" NAME)
    set(dst "${DEST}/${name}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E rm -f "${dst}.old" RESULT_VARIABLE ignored ERROR_QUIET)
    file(COPY_FILE "${src}" "${dst}" RESULT failed ONLY_IF_DIFFERENT)
    if(failed)
        file(RENAME "${dst}" "${dst}.old" RESULT failed)
        if(NOT failed)
            file(COPY_FILE "${src}" "${dst}" RESULT failed)
            if(failed)
                # no new copy (no right to write there): the installed one goes back in place
                file(RENAME "${dst}.old" "${dst}" RESULT ignored)
            endif()
        endif()
    endif()
    if(failed)
        message(WARNING "Not installed: ${dst} (${failed})")
    else()
        message(STATUS "Installed ${dst}")
    endif()
endforeach()
