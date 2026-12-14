cmake_minimum_required(VERSION 3.16)
# The project path plus every component include directory can push a single
# compiler command line past the Windows limit; ninja response files avoid it.
set(CMAKE_NINJA_FORCE_RESPONSE_FILE ON)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/firmware/main")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(amoled_media VERSION 0.9.22)

