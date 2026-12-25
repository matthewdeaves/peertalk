# cmake -DPAGE=docs/details.md -DOUT=file -P extract.cmake
# The C code under "Keep only the newest", for guide.c to compile.  It may
# not send a struct as it lies in memory: 68k and PPC pad them differently.
file(READ "${PAGE}" page)
string(FIND "${page}" "### Keep only the newest" at)
if(at EQUAL -1)
    message(FATAL_ERROR "no 'Keep only the newest' in ${PAGE}")
endif()
string(SUBSTRING "${page}" ${at} -1 page)
string(FIND "${page}" "```c\n" at)
math(EXPR at "${at} + 5")
string(SUBSTRING "${page}" ${at} -1 page)
string(FIND "${page}" "\n```" at)
string(SUBSTRING "${page}" 0 ${at} code)
if(code MATCHES "struct ")
    message(FATAL_ERROR "the guide sends a struct: its size differs")
endif()
file(WRITE "${OUT}" "${code}\n")
