# Fails when Kiln's code names a program built on it: it is an engine for any game or demo (AGENTS.md, "Kiln stays agnostic").
# A ctest test (kiln-neutral), and a `cmake -P` script so it is the same on every OS:
#
#   cmake -P tools/check_neutral.cmake
#
# Looks for Taw, the first game on Kiln, and its words (marbles, courses; "of course" is fine), and for PLAN, in names and
# contents. Only in the code: the documents and CI may say where things come from.

cmake_minimum_required(VERSION 4.0)

cmake_path(GET CMAKE_CURRENT_LIST_DIR PARENT_PATH root)
set(files "")
foreach(dir IN ITEMS cmake examples include shaders src tests)
    file(GLOB_RECURSE found_files RELATIVE "${root}" "${root}/${dir}/*")
    list(APPEND files ${found_files})
endforeach()
list(LENGTH files count)
if(count LESS 100)
    message(FATAL_ERROR "check_neutral: only ${count} files found in ${root}")
endif()

# Matched in lower case, except PLAN: "plan" is an ordinary word.
set(game_words "marble|(^|[^a-z])(taw|courses?)([^a-z]|$)|(^|[^a-z])game/(src|shaders|levels|assets)")
set(plan_word "(^|[^A-Za-z_])PLAN([^A-Za-z_]|$)")

function(names_the_game text result)
    # Split at capitals first, so that TawRenderer and CourseData are seen as words too.
    string(REGEX REPLACE "([a-z0-9])([A-Z])" "\\1 \\2" lower "${text}")
    string(REGEX REPLACE "([A-Z])([A-Z][a-z])" "\\1 \\2" lower "${lower}")
    string(TOLOWER "${lower}" lower)
    string(REGEX REPLACE "(^|[^a-z])of course([^a-z]|$)" "\\1\\2" lower "${lower}")
    if(lower MATCHES "${game_words}" OR text MATCHES "${plan_word}")
        set(${result} TRUE PARENT_SCOPE)
    else()
        set(${result} FALSE PARENT_SCOPE)
    endif()
endfunction()

set(found "")
foreach(file IN LISTS files)
    names_the_game("${file}" hit)
    if(hit)
        string(APPEND found "\n  ${file}: its name")
    endif()
    if(file MATCHES "\\.(jpg|png)$")
        continue() # an image's bytes could spell anything
    endif()
    cmake_path(APPEND root "${file}" OUTPUT_VARIABLE path)
    file(READ "${path}" text)
    names_the_game("${text}" hit)
    if(NOT hit)
        continue()
    endif()
    # Line by line only for the message. Brackets and semicolons would break CMake's list of lines; a comma rather than a
    # space, which could make "of;course" the harmless "of course".
    string(REGEX REPLACE "[][;]" "," text "${text}")
    string(REPLACE "\n" ";" lines "${text}")
    set(number 0)
    foreach(line IN LISTS lines)
        math(EXPR number "${number} + 1")
        names_the_game("${line}" hit)
        if(hit)
            string(STRIP "${line}" line)
            string(APPEND found "\n  ${file}:${number}: ${line}")
        endif()
    endforeach()
endforeach()

if(found)
    message(FATAL_ERROR "check_neutral: the engine names a game. Say what the code does instead, or move it out:${found}")
endif()
message(STATUS "check_neutral: ${count} files, no game words")
