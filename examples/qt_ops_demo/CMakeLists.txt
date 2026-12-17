cmake_minimum_required(VERSION 3.16)
project(pvui_qt_demo LANGUAGES CXX)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    find_package(pvui CONFIG REQUIRED)
endif()

find_package(QT NAMES Qt6 Qt5 COMPONENTS Widgets REQUIRED)
find_package(Qt${QT_VERSION_MAJOR} COMPONENTS Widgets REQUIRED)

add_executable(pvui_qt_demo
    main.cpp
    main_window.hpp
    main_window.cpp
    task_runner.hpp
    task_runner.cpp
    rate_sparkline.hpp
    rate_sparkline.cpp
)

set_target_properties(pvui_qt_demo PROPERTIES
    AUTOMOC ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(pvui_qt_demo PRIVATE -Wall -Wextra -Wpedantic)
endif()

target_link_libraries(pvui_qt_demo PRIVATE
    Qt${QT_VERSION_MAJOR}::Widgets
    pvui::pvui_cpp
)
