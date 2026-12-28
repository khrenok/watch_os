# SWOS LUA module: the stage-4 application runtime.
#
# Header-only SWOS layer over the pinned Lua 5.4.8 sources (fetched by
# tools/fetch_lua.sh into third_party/ — deliberately not vendored in
# the repository: the tarball is sha256-pinned by the script, and the
# host tests build the exact same files this component compiles).
#
# On a machine with ESP-IDF v5.x:
#   bash tools/fetch_lua.sh
#   idf.py build

file(GLOB SWOS_LUA_SRC "${CMAKE_CURRENT_LIST_DIR}/../../third_party/lua-5.4.8/src/l*.c")
list(FILTER SWOS_LUA_SRC EXCLUDE REGEX "src/(lua|luac)\\.c$")

if(NOT SWOS_LUA_SRC)
    message(FATAL_ERROR
        "Lua 5.4.8 sources not found under third_party/ — run tools/fetch_lua.sh first")
endif()

idf_component_register(
    SRCS ${SWOS_LUA_SRC}
    INCLUDE_DIRS "include"
    REQUIRES swos_rtos swos_syscall
)

target_include_directories(${COMPONENT_LIB} SYSTEM PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}/../../third_party/lua-5.4.8/src")

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)

# The Lua core is upstream C, not SWOS code: keep the component's own
# warning policy away from it and let it build as plain C.
set_source_files_properties(${SWOS_LUA_SRC} PROPERTIES
    COMPILE_OPTIONS "-O2;-fno-strict-aliasing")
