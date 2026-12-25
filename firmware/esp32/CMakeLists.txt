cmake_minimum_required(VERSION 3.16)

# ../usbip holds the protocol component, shared with the dongle project.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(farplug_esp32)
