cmake_minimum_required(VERSION 3.22)

# Vendored PocketJS ESP-IDF components (see components/POCKETJS_VENDOR.md).
list(APPEND EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/components/pocket_runtime"
    "${CMAKE_CURRENT_LIST_DIR}/components/pocket_guest_quickjs"
    "${CMAKE_CURRENT_LIST_DIR}/components/pocket_display_esp_lcd"
    "${CMAKE_CURRENT_LIST_DIR}/components/pocket_runner")
set(POCKETJS_RUST_FROM_SOURCE OFF CACHE BOOL "")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(holocubic_fx)
