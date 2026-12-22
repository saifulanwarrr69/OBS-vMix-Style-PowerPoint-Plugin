cmake_minimum_required(VERSION 3.16...3.28)

project(obs-vmix-ppt VERSION 1.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

# Cari paket OBS Studio (libobs & obs-frontend-api)
find_package(libobs REQUIRED)
find_package(obs-frontend-api REQUIRED)

# Cari Qt6 (OBS Studio 30+ / 33.x menggunakan Qt6)
find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)

add_library(${CMAKE_PROJECT_NAME} MODULE
    src/plugin-main.cpp
)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE
    OBS::libobs
    OBS::obs-frontend-api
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

# Aturan instalasi standar OBS Plugin (Windows)
install(TARGETS ${CMAKE_PROJECT_NAME}
    RUNTIME DESTINATION "obs-plugins/64bit"
    LIBRARY DESTINATION "obs-plugins/64bit"
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/data")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/"
        DESTINATION "data/obs-plugins/${CMAKE_PROJECT_NAME}"
    )
endif()
