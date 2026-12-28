# SWOS demo application entry point: the stage-4 Lua-runtime demo.
#
# Requires the pinned Lua 5.4.8 sources (bash tools/fetch_lua.sh once)
# before the first `idf.py build`.

idf_component_register(
    SRCS "main.cpp"
    INCLUDE_DIRS "."
    PRIV_REQUIRES swos_rtos swos_os swos_com swos_mem swos_io swos_wdg \
                  swos_syscall swos_lua
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
