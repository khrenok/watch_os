# SWOS kernel RAII wrapper component.
#
# This component is header-only except for the panic handler.
# It is also buildable on a host PC against the fake FreeRTOS kernel
# (components/swos_rtos/host) for unit tests — see test/Makefile.

idf_component_register(
    SRCS "src/panic.cpp"
    INCLUDE_DIRS "include"
    REQUIRES freertos
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
