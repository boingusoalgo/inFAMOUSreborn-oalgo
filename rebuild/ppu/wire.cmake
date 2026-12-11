# Wires the rebuild's PPU translation into the game build. Included from
# infamous-recomp/CMakeLists.txt when PORT_PPU2 is HOT or ALL; see README.md ("Wiring in").
#
#   HOT   only the functions in PORT_PPU2_LIST (default: the port's hot-function list)
#   ALL   every function the translator handles
#
# What happens:
#   1. ppu_layout.py runs the old lifter on the game's executable to get the old function boundaries.
#   2. build.py translates and compiles the chosen functions. Each is defined under the old function's
#      own symbol, so every caller (old code, the function table, the runtime) reaches the new code
#      with no thunk in between.
#   3. ppu_strip.py removes those functions from copies of the lifted sources; the copies are what
#      the rest of the build (register cache, lean accessors, compile) goes on with.
# In: RECOMP_SOURCES, RECOMP_DIR, PS3RECOMP_DIR.  Out: RECOMP_SOURCES (replaced), PPU2_OBJECTS.

find_package(Python3 COMPONENTS Interpreter REQUIRED)
get_filename_component(_p2_src "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
get_filename_component(_p2_root "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "PORT_PPU2 needs clang or clang-cl: the translation is LLVM IR.")
endif()

# the game's executable and the lifter's two inputs; the defaults are where the installer leaves them
if(NOT PORT_PPU2_ELF)
    file(GLOB _p2_elfs "${_p2_root}/*/PS3_GAME/USRDIR/EBOOT.elf")
    if(_p2_elfs)
        list(GET _p2_elfs 0 _p2_elf)
    endif()
    set(PORT_PPU2_ELF "${_p2_elf}" CACHE FILEPATH "Decrypted EBOOT.elf (PORT_PPU2)" FORCE)
endif()
set(PORT_PPU2_FUNCTIONS "${_p2_root}/.installer/work/ppu/EBOOT.functions.json" CACHE FILEPATH "Function list the lift was made with (PORT_PPU2)")
set(PORT_PPU2_IMPORTS "${_p2_root}/.installer/work/ppu/EBOOT.imports.json" CACHE FILEPATH "Import stub list the lift was made with (PORT_PPU2)")
set(PORT_PPU2_LIST "${CMAKE_CURRENT_SOURCE_DIR}/tools/v243A_mem_hot.txt" CACHE FILEPATH "Functions translated with PORT_PPU2=HOT")
foreach(_v PORT_PPU2_ELF PORT_PPU2_FUNCTIONS PORT_PPU2_IMPORTS PORT_PPU2_LIST)
    if(NOT EXISTS "${${_v}}")
        message(FATAL_ERROR "PORT_PPU2: ${_v} is '${${_v}}', which does not exist. Pass -D${_v}=<path>.")
    endif()
endforeach()

set(_p2_dir "${CMAKE_CURRENT_BINARY_DIR}/ppu2")
file(MAKE_DIRECTORY "${_p2_dir}/src")
set(_p2_scripts "${_p2_src}/ppu_layout.py" "${_p2_src}/ppu_xlate.py" "${_p2_src}/ppu_cfg.py" "${_p2_src}/ppu_ops.py"
    "${_p2_src}/build.py" "${_p2_src}/rt/ppu2_sem.h" "${_p2_src}/rt/ppu2.h" "${_p2_src}/rt/ppu2_sem_bc.c")

set(_p2_lifted "")
foreach(_s IN LISTS RECOMP_SOURCES)
    get_filename_component(_n "${_s}" NAME)
    if(_n MATCHES "^ppu_recomp_[0-9]+\\.(c|cpp)$")
        list(APPEND _p2_lifted "${_s}")
    endif()
endforeach()

add_custom_command(
    OUTPUT "${_p2_dir}/layout.json"
    COMMAND "${Python3_EXECUTABLE}" "${_p2_src}/ppu_layout.py" "${PORT_PPU2_ELF}"
            --functions "${PORT_PPU2_FUNCTIONS}" --hle-stubs "${PORT_PPU2_IMPORTS}"
            --installed "${RECOMP_DIR}" -o "${_p2_dir}/layout.json"
    DEPENDS "${_p2_src}/ppu_layout.py" "${PS3RECOMP_DIR}/tools/ppu_lifter.py" "${PORT_PPU2_ELF}"
            "${PORT_PPU2_FUNCTIONS}" "${PORT_PPU2_IMPORTS}" ${_p2_lifted}
    COMMENT "PPU2: old function layout"
    VERBATIM)

# The old code's functions are C++ functions, so their symbols follow the C++ ABI of the target.
if(MSVC)
    set(_p2_abi msvc)
    set(_p2_obj .obj)
else()
    set(_p2_abi itanium)
    set(_p2_obj .o)
endif()
set(_p2_args --name ppu2 --abi ${_p2_abi} --as-old --exact-chunks --obj-suffix ${_p2_obj} --any-compiler)
if(PORT_PPU2 STREQUAL "HOT")
    set(_p2_chunks 1)
    list(APPEND _p2_args --only "${PORT_PPU2_LIST}")
else()
    set(_p2_chunks 16)
endif()
list(APPEND _p2_args --chunks ${_p2_chunks})
set(PORT_PPU2_SUMMARIES ON CACHE BOOL "PORT_PPU2: per-callee register summaries (OFF: write back and reload every register around every call)")
if(NOT PORT_PPU2_SUMMARIES)
    list(APPEND _p2_args --no-summaries)
endif()
# v250: the translated objects get the same PGO as the rest of the build (they are compiled by build.py, not by
# CMake, so add_compile_options does not reach them). _pgo_used is set by the PORT_PGO=USE probe in CMakeLists.txt.
if(PORT_PGO STREQUAL "GEN")
    list(APPEND _p2_args --cflag=-fprofile-generate --cflag=-mllvm --cflag=-disable-vp=true
                         --cflag=-mllvm --cflag=-static-func-full-module-prefix=false)
elseif(PORT_PGO STREQUAL "USE" AND _pgo_used)
    list(APPEND _p2_args "--cflag=-fprofile-use=${_pgo_used}" --cflag=-Wno-profile-instr-unprofiled
                         --cflag=-Wno-profile-instr-out-of-date --cflag=-Wno-profile-instr-missing
                         --cflag=-Wno-backend-plugin --cflag=-mllvm --cflag=-static-func-full-module-prefix=false)
endif()
set(_p2_deps "")
if(PORT_PGO STREQUAL "USE" AND _pgo_used)
    list(APPEND _p2_deps "${_pgo_used}")   # a new profile recompiles the translated objects
endif()
# The lean memory accessors go where the old port puts them: its own list, and only in the mode that
# makes the runtime check at start-up that they are valid.
if(PORT_PPU_MEMLEAN STREQUAL "ALL")
    list(APPEND _p2_args --lean-list "${PORT_PPU_MEMLEAN_LIST}")
    list(APPEND _p2_deps "${PORT_PPU_MEMLEAN_LIST}")
    set(_p2_lean ON)
else()
    set(_p2_lean OFF)
endif()

set(PPU2_OBJECTS "")
math(EXPR _p2_last "${_p2_chunks} - 1")
foreach(_i RANGE ${_p2_last})
    string(LENGTH "${_i}" _len)
    if(_len EQUAL 1)
        set(_i "00${_i}")
    else()
        set(_i "0${_i}")
    endif()
    list(APPEND PPU2_OBJECTS "${_p2_dir}/ppu2_${_i}${_p2_obj}")
endforeach()
if(_p2_lean)
    list(APPEND PPU2_OBJECTS "${_p2_dir}/ppu2_lean_000${_p2_obj}")
endif()

add_custom_command(
    OUTPUT ${PPU2_OBJECTS} "${_p2_dir}/ppu2.json"
    COMMAND "${Python3_EXECUTABLE}" "${_p2_src}/build.py" "${PORT_PPU2_ELF}" --layout "${_p2_dir}/layout.json"
            --out "${_p2_dir}" --cc "${CMAKE_C_COMPILER}" ${_p2_args}
    DEPENDS "${_p2_dir}/layout.json" ${_p2_scripts} ${_p2_deps}
    COMMENT "PPU2: translating and compiling (PORT_PPU2=${PORT_PPU2}; a few minutes)"
    VERBATIM)
set_source_files_properties(${PPU2_OBJECTS} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)

set(_p2_sources "")
foreach(_src IN LISTS RECOMP_SOURCES)
    get_filename_component(_name "${_src}" NAME)
    if(_name MATCHES "^ppu_recomp_[0-9]+\\.(c|cpp)$")
        set(_out "${_p2_dir}/src/${_name}")
        add_custom_command(
            OUTPUT "${_out}"
            COMMAND "${Python3_EXECUTABLE}" "${_p2_src}/ppu_strip.py" "${_src}" "${_out}" --translated "${_p2_dir}/ppu2.json"
            DEPENDS "${_src}" "${_p2_src}/ppu_strip.py" "${_p2_dir}/ppu2.json"
            COMMENT "PPU2: removing translated functions from ${_name}"
            VERBATIM)
        list(APPEND _p2_sources "${_out}")
    else()
        list(APPEND _p2_sources "${_src}")
    endif()
endforeach()
set(RECOMP_SOURCES ${_p2_sources})
message(STATUS "Lifted PPU:      new translation for ${PORT_PPU2} functions (PORT_PPU2, rebuild/ppu); lean accessors ${_p2_lean}")
