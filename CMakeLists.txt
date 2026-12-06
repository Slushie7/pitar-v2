cmake_minimum_required(VERSION 3.16)
project(pitar_test
    VERSION 2.0.111
)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    add_compile_options(-mcpu=cortex-a76)
endif()

configure_file(common/pitarVersion.h.in common/pitarVersion.h @ONLY)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

add_compile_definitions("PITAR_DEBUG")

find_library(LGPIO_LIB
    NAMES lgpio
    PATHS /usr/local/lib
    NO_DEFAULT_PATH)
find_path(LGPIO_INCLUDE_DIR
    NAMES lgpio.h
    PATHS /usr/local/include
    NO_DEFAULT_PATH)

if(NOT LGPIO_LIB OR NOT LGPIO_INCLUDE_DIR)
    message(FATAL_ERROR "lgpio not found in /usr/local - build it from source first")
endif()
message(STATUS "Using lgpio: ${LGPIO_LIB}")

add_executable(pitar_test
    src/audio/pitarAudio.cpp audio/pitarAudio.h
    src/io/lgpio_wrapper.h
    src/io/lgpio_wrapper.cpp
    src/epd/ssd1681/ssd1681.cpp src/epd/ssd1681/ssd1681.h src/epd/ssd1681/fonts.cpp src/epd/ssd1681/fonts.h
    src/config.h
    src/hardware.h
    src/core.h
    src/epd.h
    src/screens.h
    src/main.cpp
    src/logging.h
    src/logging.cpp
)

# stub/ FIRST so PiPedalModel.hpp and Lv2Log.hpp resolve to the fakes
target_include_directories(pitar_test PRIVATE
    ${LGPIO_INCLUDE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)
target_compile_options(pitar_test PRIVATE -Wall -Wextra -Wmissing-declarations -Wshadow -Werror=switch)
target_link_libraries(pitar_test PRIVATE ${LGPIO_LIB} pthread)

install(
    FILES pitar.tmpfiles.conf
    DESTINATION /usr/lib/tmpfiles.d
    RENAME pitar.conf
)
