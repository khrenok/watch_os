# SWOS demo application entry point: the stage-3 syscall-boundary demo.

idf_component_register(
    SRCS "main.cpp"
    INCLUDE_DIRS "."
    PRIV_REQUIRES swos_rtos swos_os swos_com swos_mem swos_io swos_wdg swos_syscall
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
