if(NOT DEFINED SOURCE_DIR OR NOT DEFINED OUTPUT_FILE)
    message(FATAL_ERROR "SOURCE_DIR and OUTPUT_FILE must be defined")
endif()

execute_process(COMMAND git describe --tags --abbrev=0
    WORKING_DIRECTORY "${SOURCE_DIR}"
    OUTPUT_VARIABLE GIT_TAG OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET RESULT_VARIABLE _git_tag_ret)
if(NOT _git_tag_ret EQUAL 0)
    set(GIT_TAG "unknown")
endif()

execute_process(COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY "${SOURCE_DIR}"
    OUTPUT_VARIABLE GIT_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET RESULT_VARIABLE _git_commit_ret)
if(NOT _git_commit_ret EQUAL 0)
    set(GIT_COMMIT "unknown")
endif()

execute_process(COMMAND git rev-list --count HEAD
    WORKING_DIRECTORY "${SOURCE_DIR}"
    OUTPUT_VARIABLE GIT_INCREMENT OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET RESULT_VARIABLE _git_inc_ret)
if(NOT _git_inc_ret EQUAL 0)
    set(GIT_INCREMENT 0)
endif()

set(GIT_DIRTY "")
if(NOT GIT_COMMIT STREQUAL "unknown")
    execute_process(COMMAND git status --porcelain --untracked-files=no
        WORKING_DIRECTORY "${SOURCE_DIR}"
        OUTPUT_VARIABLE _git_status OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET RESULT_VARIABLE _git_status_ret)
    if(_git_status_ret EQUAL 0 AND NOT _git_status STREQUAL "")
        set(GIT_DIRTY "-dirty")
    endif()
endif()

set(_content
"#pragma once

#define GIT_TAG \"${GIT_TAG}\"
#define GIT_COMMIT \"${GIT_COMMIT}\"
#define GIT_DIRTY \"${GIT_DIRTY}\"
#define GIT_INCREMENT ${GIT_INCREMENT}
")

set(_write_file TRUE)
if(EXISTS "${OUTPUT_FILE}")
    file(READ "${OUTPUT_FILE}" _existing)
    if(_existing STREQUAL _content)
        set(_write_file FALSE)
    endif()
endif()

if(_write_file)
    get_filename_component(_out_dir "${OUTPUT_FILE}" DIRECTORY)
    file(MAKE_DIRECTORY "${_out_dir}")
    file(WRITE "${OUTPUT_FILE}" "${_content}")
endif()
