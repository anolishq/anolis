# Write OUT, a header with the commit of SOURCE_DIR and BUILD_ID (#577).
#
# Run at every build, not at configure time, or a build after a new commit would
# name the old one. The file is touched only when its text changes, so a build of
# the same commit compiles nothing again.
# git's own words are matched below, so it must not translate them.
set(ENV{LC_ALL} C)
set(ENV{LANGUAGE} C)
set(sha "unknown")
set(dirty "true")
find_program(GIT git)
if(GIT)
    # Only a checkout of this project: a source tarball unpacked inside another
    # repository must not take that one's commit.
    execute_process(COMMAND ${GIT} -C ${SOURCE_DIR} rev-parse --show-prefix HEAD
        OUTPUT_VARIABLE found ERROR_VARIABLE why RESULT_VARIABLE result)
    # Outside any repository is expected, for a source tarball. Anything else
    # git refuses, such as a checkout another user owns, is said.
    if(NOT result EQUAL 0 AND NOT why MATCHES "not a git repository")
        string(STRIP "${why}" why)
        message(WARNING "anolis: git could not read the commit, so this build names none: ${why}")
    endif()
    if(result EQUAL 0 AND found MATCHES "^\n([0-9a-f]+)\n$")
        set(head ${CMAKE_MATCH_1})
        execute_process(COMMAND ${GIT} -C ${SOURCE_DIR} status --porcelain --untracked-files=no
            OUTPUT_VARIABLE changes ERROR_QUIET RESULT_VARIABLE result)
        set(sha ${head})
        if(result EQUAL 0 AND changes STREQUAL "")
            set(dirty "false")
        endif()
    endif()
endif()
file(CONFIGURE OUTPUT ${OUT} CONTENT [[#pragma once

#define ANOLIS_GIT_SHA "@sha@"
#define ANOLIS_GIT_DIRTY @dirty@
#define ANOLIS_BUILD_ID "@BUILD_ID@"
]] @ONLY)
