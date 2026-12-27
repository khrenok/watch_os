# SWOS OS module: ordered module registry, lifecycle, reboot, task stats.
#
# Header-only on top of the RAII layer (interface component). Buildable
# on a host PC against the swos_rtos fake kernel — see test/Makefile.

idf_component_register(
    INCLUDE_DIRS "include"
    REQUIRES swos_rtos
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
