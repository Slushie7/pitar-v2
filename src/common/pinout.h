#pragma once
#include <cstdint>
#include <cstdlib>
#include <filesystem>

#include "epd/ssd1681/ssd1681.h"

// Pitar Wiring

namespace pitar
{
    namespace io_config
    {
#ifndef PITAR_CONFIG_PATH
#define PITAR_CONFIG_PATH "/etc/pitar/config.txt"
#endif
        inline const std::filesystem::path CONFIG_PATH{PITAR_CONFIG_PATH};
#undef PITAR_CONFIG_PATH

        inline const auto CONFIG_FILENAME = CONFIG_PATH.filename();

        inline constexpr const char* GPIO_DEV_LABEL = "pinctrl-rp1";

        // ===================================================
        // MCP3208 ADC (For Buttons and Potentiometers) (SPI)
        // ===================================================

        // SCK/SCL pin  -> Physical pin 40
        // MOSI/SDA pin -> Physical pin 38
        // MISO/SDO pin -> Physical pin 35
        // CS pin       -> Physical pin 12
        inline constexpr int MCP_SPI_BUS = 1;       // SPI bus (SPI0, SPI1, etc)
        inline constexpr int MCP_SPI_CH = 0;        // SPI channel
        inline constexpr int MCP_SPI_SPD = 1000000; // 1 MHz
        inline constexpr int MCP_SPI_MODE = 0;      // CPOL=0, CPHA=0

        inline constexpr std::uint8_t POT_INPUT_CH = 0;
        inline constexpr std::uint8_t BTN_LEFT_CH = 1;
        inline constexpr std::uint8_t BTN_MODE_CH = 5;
        inline constexpr std::uint8_t BTN_RIGHT_CH = 6;

        // ============================================
        // WeAct Studio 1.54" B/W Epaper Module (SPI)
        // ============================================

        inline constexpr ssd1681::Rotation EPD_ROTATION = ssd1681::Rotation::Rotate_90;
        inline constexpr int EPD_WIDTH_PX = 200;
        inline constexpr int EPD_HEIGHT_PX = 200;

        // SCK/SCL pin  -> Physical pin 23
        // MOSI/SDA pin -> Physical pin 19
        // CS pin       -> Physical pin 24
        inline constexpr int EPD_BUSY = 24; // Physical pin 18
        inline constexpr int EPD_RES = 23;  // Physical pin 16
        inline constexpr int EPD_DC = 25;   // Physical pin 22
        // SPI Configuration
        inline constexpr int EPD_SPI_BUS = 0;        // SPI bus (SPI0, SPI1, etc)
        inline constexpr int EPD_SPI_CH = 0;         // SPI channel
        inline constexpr int EPD_SPI_BAUD = 4000000; // 4 MHz

        // ======================================
        // Adafruit MAX17048 Fuel Gauge (I2C)
        // ======================================

        // MAX17048 3v3 (Red) -> Physical pin 1
        // I2C Data (Blue) -> Physical pin 3
        // I2C Clock (Yellow) -> Physical pin 5
        // MAX17048 GND (Black) -> Physical pin 9
        inline constexpr int MAX17048_I2C_DEV = 1;
    } // namespace io_config
} // namespace pitar
