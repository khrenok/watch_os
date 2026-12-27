# SWOS SYSCALL module: the trust boundary (stage 3).
#
# Header-only on top of the stage-1/2 components: constexpr registry,
# capability object tables, admission gate with call budgets, the
# built-in call set and guest-side stubs. Buildable on a host PC
# against the swos_rtos fake kernel — see test/Makefile.

idf_component_register(
    INCLUDE_DIRS "include"
    REQUIRES swos_rtos swos_os swos_com swos_mem swos_io swos_wdg
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
