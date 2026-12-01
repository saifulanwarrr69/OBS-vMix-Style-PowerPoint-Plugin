cmake_minimum_required(VERSION 3.24)
project(obs-vmix-ppt VERSION 1.0.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Widgets Core Gui)

set(OBS_INCLUDE_DIRS
    "${OBS_SRC_DIR}/libobs"
    "${OBS_SRC_DIR}/UI/obs-frontend-api"
)

add_library(${PROJECT_NAME} MODULE
    src/plugin-main.cpp
)

target_include_directories(${PROJECT_NAME} PRIVATE ${OBS_INCLUDE_DIRS})

target_link_directories(${PROJECT_NAME} PRIVATE
    "${OBS_BIN_DIR}/bin/64bit"
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    obs
    obs-frontend-api
    Qt6::Widgets
    Qt6::Core
    Qt6::Gui
    ole32
    oleaut32
)

set_target_properties(${PROJECT_NAME} PROPERTIES
    PREFIX ""
    OUTPUT_NAME "obs-vmix-ppt"
)
