cmake_minimum_required(VERSION 3.16)
project(pvui VERSION 1.0.0 LANGUAGES C CXX)

option(PVU_BUILD_SHARED "Build libpvui as a shared library" OFF)
option(PVU_ENABLE_ADAPTERS "Build built-in transfer and watch adapters" ON)
option(PVU_ENABLE_NDJSON "Build NDJSON output sink" ON)
option(PVU_BUILD_TESTS "Build unit and integration tests" ON)
option(PVU_BUILD_EXAMPLES "Build example programs" ON)
option(PVU_BUILD_CLI "Build standalone pvui-cli tool" ON)
option(PVU_BUILD_QT_DEMO "Build Qt GUI demo if Qt5/Qt6 Widgets is available" ON)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

find_package(Threads REQUIRED)

set(PVU_SOURCES
    src/core/clock.c
    src/core/wakeup.c
    src/core/calc.c
    src/core/format.c
    src/core/session.c
)

if(PVU_ENABLE_ADAPTERS)
    list(APPEND PVU_SOURCES src/adapters/transfer.c)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND PVU_SOURCES src/adapters/watch_linux.c)
    else()
        list(APPEND PVU_SOURCES src/adapters/watch_stub.c)
    endif()
endif()

if(PVU_ENABLE_NDJSON)
    list(APPEND PVU_SOURCES src/sinks/ndjson_sink.c)
endif()

if(PVU_BUILD_SHARED)
    add_library(pvui SHARED ${PVU_SOURCES})
    target_compile_definitions(pvui
        PUBLIC PVU_SHARED
        PRIVATE PVU_BUILDING
    )
else()
    add_library(pvui STATIC ${PVU_SOURCES})
endif()

add_library(pvui::pvui ALIAS pvui)

set_target_properties(pvui PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    C_VISIBILITY_PRESET hidden
    POSITION_INDEPENDENT_CODE ON
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
)

target_include_directories(pvui
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core
)

target_compile_definitions(pvui PRIVATE _GNU_SOURCE)

if(PVU_ENABLE_ADAPTERS)
    target_compile_definitions(pvui PRIVATE PVU_HAS_ADAPTERS=1)
else()
    target_compile_definitions(pvui PRIVATE PVU_HAS_ADAPTERS=0)
endif()

if(PVU_ENABLE_NDJSON)
    target_compile_definitions(pvui PRIVATE PVU_HAS_NDJSON=1)
else()
    target_compile_definitions(pvui PRIVATE PVU_HAS_NDJSON=0)
endif()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(pvui PRIVATE -Wall -Wextra -Wpedantic)
endif()

target_link_libraries(pvui PUBLIC Threads::Threads)
if(NOT WIN32)
    target_link_libraries(pvui PRIVATE m)
    set(PVU_PC_LIBS "-lpthread -lm")
else()
    set(PVU_PC_LIBS "")
endif()

# C++17 Header-Only wrapper target
add_library(pvui_cpp INTERFACE)
add_library(pvui::pvui_cpp ALIAS pvui_cpp)
target_compile_features(pvui_cpp INTERFACE cxx_std_17)
target_link_libraries(pvui_cpp INTERFACE pvui)

# Install & package config
install(TARGETS pvui pvui_cpp
    EXPORT pvuiTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/pvu
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(EXPORT pvuiTargets
    FILE pvuiTargets.cmake
    NAMESPACE pvui::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/pvui
)

configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/pvuiConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/pvuiConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/pvui
)

write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/pvuiConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/pvuiConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/pvuiConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/pvui
)

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/pkgconfig/pvui.pc.in
    ${CMAKE_CURRENT_BINARY_DIR}/pvui.pc
    @ONLY
)

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/pvui.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)

if(PVU_BUILD_CLI AND PVU_ENABLE_ADAPTERS AND PVU_ENABLE_NDJSON)
    add_executable(pvui-cli tools/pvui_cli.c)
    target_link_libraries(pvui-cli PRIVATE pvui::pvui)
    target_compile_definitions(pvui-cli PRIVATE _GNU_SOURCE)
    set_target_properties(pvui-cli PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(pvui-cli PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    install(TARGETS pvui-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

if(PVU_BUILD_EXAMPLES)
    add_executable(c_basic_progress examples/c_basic_progress.c)
    target_link_libraries(c_basic_progress PRIVATE pvui::pvui)
    set_target_properties(c_basic_progress PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(c_basic_progress PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    add_executable(cpp_ndjson_cli examples/cpp_ndjson_cli.cpp)
    target_link_libraries(cpp_ndjson_cli PRIVATE pvui::pvui_cpp)
    set_target_properties(cpp_ndjson_cli PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(cpp_ndjson_cli PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    if(PVU_BUILD_QT_DEMO AND PVU_ENABLE_ADAPTERS)
        find_package(QT NAMES Qt6 Qt5 COMPONENTS Widgets QUIET)
        if(QT_FOUND)
            find_package(Qt${QT_VERSION_MAJOR} COMPONENTS Widgets QUIET)
        endif()
        if(Qt${QT_VERSION_MAJOR}Widgets_FOUND)
            message(STATUS "Qt${QT_VERSION_MAJOR} Widgets found: building pvui_qt_demo")
            add_subdirectory(examples/qt_ops_demo)
        else()
            message(STATUS "Qt5/Qt6 Widgets not found: skipping pvui_qt_demo")
        endif()
    endif()
endif()

if(PVU_BUILD_TESTS)
    enable_testing()

    function(pvu_add_c_test name src)
        add_executable(${name} ${src})
        target_link_libraries(${name} PRIVATE pvui::pvui)
        target_compile_definitions(${name} PRIVATE _GNU_SOURCE)
        set_target_properties(${name} PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
        if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic)
        endif()
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    function(pvu_add_cpp_test name src)
        add_executable(${name} ${src})
        target_link_libraries(${name} PRIVATE pvui::pvui_cpp)
        set_target_properties(${name} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic)
        endif()
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    if(PVU_BUILD_SHARED)
        pvu_add_c_test(test_calc_welford tests/test_calc_welford.c)
        target_sources(test_calc_welford PRIVATE src/core/calc.c)
    else()
        pvu_add_c_test(test_calc_welford tests/test_calc_welford.c)
    endif()
    target_include_directories(test_calc_welford PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/core)
    if(NOT WIN32)
        target_link_libraries(test_calc_welford PRIVATE m)
    endif()
    pvu_add_c_test(test_pause_resume tests/test_pause_resume.c)
    pvu_add_cpp_test(test_concurrency_tsan tests/test_concurrency_tsan.cpp)

    if(PVU_ENABLE_ADAPTERS)
        pvu_add_c_test(test_transfer_backpressure tests/test_transfer_backpressure.c)
        pvu_add_c_test(test_cancel_latency tests/test_cancel_latency.c)
    endif()

    if(PVU_ENABLE_ADAPTERS AND PVU_ENABLE_NDJSON)
        pvu_add_c_test(test_ndjson_and_watch tests/test_ndjson_and_watch.c)
        target_compile_definitions(test_ndjson_and_watch PRIVATE PVU_HAS_ADAPTERS=1)

        pvu_add_c_test(test_duplex_control tests/test_duplex_control.c)
        if(PVU_BUILD_CLI)
            pvu_add_c_test(test_cli_e2e tests/test_cli_e2e.c)
            target_compile_definitions(test_cli_e2e PRIVATE PVU_CLI_PATH="$<TARGET_FILE:pvui-cli>")
        endif()
    elseif(PVU_ENABLE_NDJSON)
        pvu_add_c_test(test_ndjson_and_watch tests/test_ndjson_and_watch.c)
        target_compile_definitions(test_ndjson_and_watch PRIVATE PVU_HAS_ADAPTERS=0)
    endif()
endif()
