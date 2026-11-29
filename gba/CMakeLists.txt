cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/components/gpsp" "${CMAKE_CURRENT_LIST_DIR}/components/gpsp_font")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(gba_ota)
