# SWOS — Smart Watch Operating System (workbench name)
# Top-level ESP-IDF project file.
#
# Build on a machine with ESP-IDF v5.x installed:
#   idf.py set-target esp32
#   idf.py build
#   idf.py -p /dev/ttyUSB0 flash monitor

cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(swos)
