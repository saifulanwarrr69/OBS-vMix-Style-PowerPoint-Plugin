cmake_minimum_required(VERSION 3.16...3.28)

project(obs-vmix-ppt VERSION 1.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

# Cari Qt6 (Core, Gui, Widgets)
find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)

# Path SDK OBS manual sesuai setup GitHub Actions
set(OBS_BIN_DIR "C:/obs-sdk/obs-bin/bin/64bit" CACHE PATH "Path to obs.lib and obs-frontend-api.lib")
set(OBS_SRC_DIR "C:/obs-sdk/obs-studio" CACHE PATH "Path to OBS Studio source directory")

# Otomatis arahkan ke subfolder bin/64bit jika workflow mengirim C:/obs-sdk/obs-bin
if(NOT EXISTS "${OBS_BIN_DIR}/obs.lib" AND EXISTS "${OBS_BIN_DIR}/bin/64bit/obs.lib")
    set(OBS_BIN_DIR "${OBS_BIN_DIR}/bin/64bit")
endif()

set(OBS_INCLUDE_DIRS
    "${OBS_SRC_DIR}/libobs"
    "${OBS_SRC_DIR}/UI/obs-frontend-api"
    "${OBS_SRC_DIR}/frontend/api"
)

add_library(${CMAKE_PROJECT_NAME} MODULE
    src/plugin-main.cpp
)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${OBS_INCLUDE_DIRS}
)

target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE
    "${OBS_BIN_DIR}/obs.lib"
    "${OBS_BIN_DIR}/obs-frontend-api.lib"
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
)

if(WIN32)
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )

    target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE
        ole32
        oleaut32
        user32
        gdi32
        shell32
    )

    if(MSVC)
        target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE /W3 /EHsc /utf-8)
    endif()
endif()

set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES
    PREFIX ""
    FOLDER "plugins"
    OUTPUT_NAME "obs-vmix-ppt"
)

install(TARGETS ${CMAKE_PROJECT_NAME}
    RUNTIME DESTINATION "obs-plugins/64bit"
    LIBRARY DESTINATION "obs-plugins/64bit"
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/data")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/"
        DESTINATION "data/obs-plugins/${CMAKE_PROJECT_NAME}"
    )
endif()
