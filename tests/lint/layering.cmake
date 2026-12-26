# tests/lint/layering.cmake — xibe → maya → jaal, strictly.
#
# xibe depends on maya and never on jaal: every runtime piece it uses
# reaches it as a maya:: name from <maya/runtime.hpp>. docs/LAYERING.md.
#
# Fails on, in xibe's src/ include/ tests/:
#   * #include <jaal/...>
#   * the word jaal anywhere in code: jaal::x, `jaal :: x`, `using namespace
#     jaal;`, `namespace j = jaal;`
#   * a JAAL_ macro
# maya and jaal check their own direction with their own layering.cmake;
# xibe runs those too (layering_maya, layering_jaal).
#
# Comments and string literals may say anything. They are stripped per file,
# block comments included, so prose that wraps onto a line by itself is not
# mistaken for code.
#
# cmake/ is scanned for LINKS and include paths only (below): the build has to
# name jaal's tree to run jaal's own lints over xibe, and that is all.
#
# Run with: cmake -DROOT=<xibe source dir> -P layering.cmake

if(NOT DEFINED ROOT)
    message(FATAL_ERROR "ROOT is required")
endif()

# The code of one C++ file with comments and string/char literals blanked,
# newlines kept so line numbers still match. Regex passes, not a char loop:
# a CMake loop over every character took most of a minute on jaal's tree.
function(code_of path out)
    file(READ "${path}" s)
    # Literals first, so a // or /* inside one isn't taken for a comment.
    #
    # Raw strings one at a time, each to ITS delimiter, newlines kept. The
    # single regex this replaces took any `R"` for a raw string, and the end
    # of an ordinary literal is one: after getenv("EDITOR") it blanked code
    # up to the next `(...)..."`, lines later, and dropped those newlines, so
    # a jaal name in between was never seen.
    #
    # An opener is `R"` that starts a token (after an encoding prefix or
    # nothing), not the R that ends an identifier or the `"R"` of a literal
    # seen from its closing quote. One with no closer is not a raw string
    # (this runs before comments are stripped, and a comment may mention
    # one): it is marked and left in place, where it used to blank the rest
    # of the file and pass it unread.
    string(ASCII 1 not_raw)
    while(s MATCHES "(^|[^A-Za-z0-9_])(u8|u|U|L)?R\"([^ ()\\\\\n\"]*)\\(")
        set(open "${CMAKE_MATCH_0}")
        set(close ")${CMAKE_MATCH_3}\"")
        string(LENGTH "${CMAKE_MATCH_1}" lead_len)
        string(FIND "${s}" "${open}" a)
        math(EXPR a "${a} + ${lead_len}")
        string(SUBSTRING "${s}" 0 ${a} head)
        string(SUBSTRING "${s}" ${a} -1 tail)
        string(FIND "${tail}" "${close}" b)
        if(b EQUAL -1)
            string(FIND "${tail}" "R\"" r)
            math(EXPR r "${r} + 1")
            string(SUBSTRING "${tail}" 0 ${r} kept)
            string(SUBSTRING "${tail}" ${r} -1 rest)
            set(s "${head}${kept}${not_raw}${rest}")
            continue()
        endif()
        string(LENGTH "${close}" close_len)
        math(EXPR b_len "${b} + ${close_len}")
        string(SUBSTRING "${tail}" 0 ${b_len} body)
        string(SUBSTRING "${tail}" ${b_len} -1 rest)
        string(REGEX REPLACE "[^\n]" "" nl "${body}")
        set(s "${head}\"\"${nl}${rest}")
    endwhile()
    string(REGEX REPLACE "\"([^\"\\\\\n]|\\\\.)*\"" "\"\"" s "${s}")
    # 86'400 is a number: without this its ' opened a char literal that ran
    # to the next quote on the line and blanked the code between. Only inside
    # a token that starts with a digit: u8'a' and case'a' have a hex digit on
    # both sides of the quote too. Once per separator.
    while(s MATCHES "[^A-Za-z0-9_'][0-9][0-9a-fA-FxXbB.]*'[0-9a-fA-F]")
        string(REGEX REPLACE "([^A-Za-z0-9_'][0-9][0-9a-fA-FxXbB.]*)'([0-9a-fA-F])" "\\1\\2" s "${s}")
    endwhile()
    string(REGEX REPLACE "'([^'\\\\\n]|\\\\.)*'" "''" s "${s}")
    string(REGEX REPLACE "//[^\n]*" "" s "${s}")
    # /* ... */ may span lines: replace each block with as many newlines.
    while(s MATCHES "/\\*")
        string(FIND "${s}" "/*" a)
        string(SUBSTRING "${s}" ${a} -1 tail)
        string(FIND "${tail}" "*/" b)
        if(b EQUAL -1)
            set(b_len -1)
            set(body "${tail}")
        else()
            math(EXPR b_len "${b} + 2")
            string(SUBSTRING "${tail}" 0 ${b_len} body)
        endif()
        string(REGEX REPLACE "[^\n]" "" nl "${body}")
        string(SUBSTRING "${s}" 0 ${a} head)
        if(b_len EQUAL -1)
            set(s "${head}${nl}")
        else()
            string(SUBSTRING "${tail}" ${b_len} -1 rest)
            set(s "${head}${nl}${rest}")
        endif()
    endwhile()
    set(${out} "${s}" PARENT_SCOPE)
endfunction()

# scan(<dirs> <word-regex> <include-regex> <label>): appends to `hits`.
# `word` is matched as a whole identifier.
function(scan dirs word inc label)
    set(out "")
    foreach(dir IN LISTS dirs)
        file(GLOB_RECURSE files ${ROOT}/${dir}/*.cpp ${ROOT}/${dir}/*.hpp ${ROOT}/${dir}/*.h
                                ${ROOT}/${dir}/*.cc ${ROOT}/${dir}/*.ipp ${ROOT}/${dir}/*.inl
                                ${ROOT}/${dir}/*.tpp ${ROOT}/${dir}/*.mm)
        foreach(f IN LISTS files)
            if(f MATCHES "/tests/lint/" OR f MATCHES "/_deps/" OR f MATCHES "/build[^/]*/")
                continue()
            endif()
            # Cheap pre-filter: most files never mention the name at all.
            file(STRINGS ${f} any REGEX "${word}|${inc}")
            if(NOT any)
                continue()
            endif()
            file(READ ${f} raw_text)                  # for include lines
            string(REPLACE ";" "\\;" raw_text "${raw_text}")
            string(REPLACE "\n" ";" raw "${raw_text}")
            code_of(${f} code)
            string(REPLACE ";" "\\;" code "${code}")
            string(REPLACE "\n" ";" lines "${code}")
            file(RELATIVE_PATH rel ${ROOT} ${f})
            set(ln 0)
            foreach(l IN LISTS lines)
                math(EXPR ln "${ln} + 1")
                # An include path is a "string", already blanked: check the
                # directive against the raw line instead.
                set(hit FALSE)
                if(l MATCHES "^[ \t]*#[ \t]*include")
                    math(EXPR k "${ln} - 1")
                    list(LENGTH raw rn)
                    if(k LESS rn)
                        list(GET raw ${k} r)
                        if(r MATCHES "${inc}")
                            set(hit TRUE)
                        endif()
                    endif()
                endif()
                if(hit OR l MATCHES "(^|[^A-Za-z0-9_])(${word})([^A-Za-z0-9_]|$)")
                    string(STRIP "${l}" s)
                    list(APPEND out "${label}: ${rel}:${ln}: ${s}")
                endif()
            endforeach()
        endforeach()
    endforeach()
    set(hits ${hits} ${out} PARENT_SCOPE)
endfunction()

set(hits "")
scan("src;include;tests" "jaal|JAAL_[A-Za-z0-9_]+"
     "#[ \t]*include[ \t]*[<\"]([^>\"]*/)?jaal/" "xibe->jaal")

# The build, too: xibe links maya::app / maya::runtime and nothing of jaal.
# A target_link_libraries(... jaal ...) or an include path into jaal's tree
# would let code reach past maya without naming jaal in C++ at all. The one
# allowed mention is running jaal's own lints over the tree (a -P script path
# or ROOT=), which links nothing.
file(GLOB cmake_files ${ROOT}/CMakeLists.txt ${ROOT}/cmake/*.cmake)
foreach(f IN LISTS cmake_files)
    file(STRINGS ${f} lines REGEX "jaal")
    file(RELATIVE_PATH rel ${ROOT} ${f})
    foreach(l IN LISTS lines)
        string(REGEX REPLACE "#.*$" "" code "${l}")
        if(code MATCHES "jaal::jaal"
           OR code MATCHES "target_link_libraries[^)]*[ \t(]jaal([ \t)]|$)"
           OR code MATCHES "jaal/include")
            string(STRIP "${l}" s)
            list(APPEND hits "${rel}: ${s}")
        endif()
    endforeach()
endforeach()

if(hits)
    list(JOIN hits "\n  " msg)
    message(FATAL_ERROR
        "xibe reaches past maya into jaal:\n  ${msg}\n\n"
        "Use the maya:: name from <maya/runtime.hpp>. If maya doesn't expose "
        "it yet, add it there (docs/LAYERING.md).")
endif()
message(STATUS "layering ok: xibe uses the runtime only through maya")
