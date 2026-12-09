cmake_minimum_required(VERSION 3.16)
project(pitar_test
    VERSION 2.0.111
)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    add_compile_options(-mcpu=cortex-a76)
endif()

configure_file(src/common/pitarVersion.h.in src/common/pitarVersion.h @ONLY)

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
    # audio patch
    src/audio/pitarAudio.cpp src/audio/pitarAudio.h

    # common
    src/common/config.h src/common/config.cpp src/common/fmt.h src/modules/lgpioWrapper/lgpioWrapper.h src/modules/lgpioWrapper/lgpioWrapper.cpp
    src/common/logging.h src/common/logging.cpp src/common/ioConfig.h src/common/pitarVersion.h.in src/common/screens.h

    # modules/ssd1681
    src/modules/ssd1681/fonts.h src/modules/ssd1681/fonts.cpp src/modules/ssd1681/ssd1681.h src/modules/ssd1681/ssd1681.cpp

    # modules
    src/modules/blink.h src/modules/epd.h src/modules/gpio.h src/modules/power.h

    # stubs
    src/stubs/PiPedalModel.hpp src/stubs/PiPedalModel.cpp src/stubs/Lv2Log.hpp
    src/stubs/Pedalboard.hpp src/stubs/Pedalboard.cpp src/stubs/Updater.hpp

    src/pitar.h src/pitar.cpp
)

# stub/ FIRST so PiPedal stubs resolve to the fakes
target_include_directories(pitar_test PRIVATE
    ${LGPIO_INCLUDE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src/stubs
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR}
)
target_compile_options(pitar_test PRIVATE -Wall -Wextra -Wmissing-declarations -Wshadow -Werror=switch)
target_link_libraries(pitar_test PRIVATE ${LGPIO_LIB} pthread)

install(
    FILES pitar.tmpfiles.conf
    DESTINATION /usr/lib/tmpfiles.d
    RENAME pitar.conf
)
