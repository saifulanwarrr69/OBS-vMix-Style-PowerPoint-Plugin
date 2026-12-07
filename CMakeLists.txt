cmake_minimum_required(VERSION 3.16)
project(obs-vmix-ppt VERSION 1.1.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Widgets Core Gui)

add_library(obs-vmix-ppt MODULE
    src/plugin-main.cpp
)

target_include_directories(obs-vmix-ppt PRIVATE
    "${OBS_SRC_DIR}/libobs"
    "${OBS_SRC_DIR}/frontend/api"
    "${OBS_SRC_DIR}/UI/obs-frontend-api"
)

target_link_libraries(obs-vmix-ppt PRIVATE
    "${OBS_BIN_DIR}/bin/64bit/obs.lib"
    "${OBS_BIN_DIR}/bin/64bit/obs-frontend-api.lib"
    Qt6::Widgets
    Qt6::Core
    Qt6::Gui
    ole32
    oleaut32
    user32
    gdi32
)

set_target_properties(obs-vmix-ppt PROPERTIES PREFIX "")
