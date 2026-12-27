# SWOS IO module: GPIO abstraction + debounced button.
#
# Header-only on top of the RAII layer (interface component). On the
# target it uses the classic driver/gpio.h; on a host PC it compiles
# against the fake pin bank — see test/Makefile.

idf_component_register(
    INCLUDE_DIRS "include"
    REQUIRES swos_rtos driver
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
