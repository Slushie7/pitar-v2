#pragma once
#include <cstddef>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <type_traits>

#include "lgpio.h"

#include "common/logging.h"

namespace lgpio
{
    class lgpioError : public std::runtime_error
    {
    public:
        lgpioError(std::string_view operation, int code)
            : std::runtime_error(
                  std::format("{} failed ({} ({}))", operation, lguErrorText(code), code)),
              error_code(code), failed_operation(std::make_shared<const std::string>(operation))
        {
        }

        // The negative lgpio error code (one of the LG_* error constants in lgpio.h).
        int get_code() const noexcept
        {
            return error_code;
        }

        // Name of the lgpio function that failed, e.g. "lgI2cReadWordData".
        const std::string& get_operation() const noexcept
        {
            return *failed_operation;
        }

    private:
        int error_code;
        // shared, so copying an Error (as exception handling may) can't throw
        std::shared_ptr<const std::string> failed_operation;
    };

    static_assert(std::is_nothrow_copy_constructible_v<lgpioError>,
                  "copying an lgpioError must never throw");

    // Returns `code` unchanged if it's >= 0; otherwise throws lgpio::Error naming `operation`.
    // Usage: int handle = lgpio_try(lgSpiOpen(0, 0, 1'000'000, 0), "lgSpiOpen");
    inline int lgpio_try(int code, std::string_view operation)
    {
        if (code < 0)
            throw lgpioError(operation, code);
        return code;
    }

    // ============================================================================================
    // Shared enums and limits
    // ============================================================================================

    // Byte order of a 16-bit register on an I2C device. SMBus transfers words little-endian, so
    // pass Endian::Big for devices whose registers are big-endian (e.g. the MAX17048) and the
    // wrapper will swap the bytes for you.
    enum class Endian
    {
        Little,
        Big
    };

    // Internal pull resistor setting for an input pin.
    enum class PullUpDown
    {
        Pullup,
        Pulldown,
        None // Explicitly disables the internal pull resistor.
    };

    namespace detail
    {

        // SMBus and I2C "block" transfers (the ones that take a register number) are limited to
        // this many bytes by the protocol. lgpio enforces the same limit.
        inline constexpr std::size_t I2C_BLOCK_MAX = 32;

        // Largest plain I2C device read/write (no register number) that the kernel's i2c-dev
        // driver will do in one transaction. lgpio's own limit is higher (65536), but it issues a
        // plain read()/write() and treats a short transfer as a failure, so anything past the
        // kernel's limit can only fail. Checking it here turns that into a clear std::length_error.
        inline constexpr std::size_t I2C_DEVICE_MAX = 8192;

        // SPI transfer limit. lgpioWrapper tries to read and cache the kernel's true value the
        // first time an SPIDevice is constructed.
        inline std::size_t spi_max_transfer = 4096;
        inline bool spidev_bufsiz_was_read = false;

        inline void cache_spidev_bufsiz(const std::unique_lock<std::mutex>&) noexcept
        {
            if (spidev_bufsiz_was_read)
                return;

            constexpr std::size_t lgpio_limit = LG_MAX_SPI_DEVICE_COUNT;
            try
            {
                std::ifstream file("/sys/module/spidev/parameters/bufsiz");
                std::size_t value = 0;
                if (file >> value && value > 0)
                    spi_max_transfer = std::min(value, lgpio_limit);
            }
            catch (...)
            {
            }

            spidev_bufsiz_was_read = true;
        }

        // for opening/closing lgpio handles
        inline std::mutex handle_mtx;

        // Common base for SPIDevice and I2CDevice: owns one lgpio handle and closes it with
        // CloseFn. Not for direct use.
        template <auto CloseFn> class BusDevice
        {
        protected:
            int handle = -1;
            std::string_view device_type;   // "SPI" or "I2C" (for error messages)
            std::string_view close_fn_name; // lgpio close function's name (for error messages)

        public:
            BusDevice(const BusDevice&) = delete;
            BusDevice& operator=(const BusDevice&) = delete;
            BusDevice(BusDevice&&) = delete;
            BusDevice& operator=(BusDevice&&) = delete;

            // True if the device is currently open.
            bool is_open() const noexcept
            {
                return handle >= 0;
            }

            // The raw lgpio handle, or -1 if closed. Use it only for lgpio calls the wrapper
            // doesn't cover, and never close it yourself.
            int get_handle() const noexcept
            {
                return handle;
            }

            // Closes the device. Does nothing if it's already closed. The device always ends up
            // closed, even if lgpio reports an error.
            // Throws: lgpio::Error if lgpio reports a failure while closing.
            void close()
            {
                std::lock_guard lock(handle_mtx);

                if (handle < 0)
                    // already closed
                    return;

                int current_handle = handle;
                handle = 0;
                lgpio_try(CloseFn(current_handle), close_fn_name);
            }

        protected:
            BusDevice(std::string_view device_type_, std::string_view close_fn_name_) noexcept
                : device_type(device_type_), close_fn_name(close_fn_name_)
            {
            }

            // Closes the device if still open. Errors are ignored because destructors can't throw.
            ~BusDevice()
            {
                if (handle >= 0)
                {
                    std::unique_lock lock(handle_mtx, std::defer_lock);

                    try
                    {
                        lock.lock();
                    }
                    catch (...)
                    {
                    }
                    CloseFn(handle);
                }
            }

            // Throws: std::logic_error if the device isn't open.
            void assert_open() const
            {
                if (handle < 0)
                    throw std::logic_error(std::string(device_type) + " device is not open");
            }
        };
    } // namespace detail

    // ============================================================================================
    // SPI
    // ============================================================================================

    // One SPI device (/dev/spidev<dev_num>.<channel>).
    //
    // Usage:
    //     lgpio::SPIDevice adc(1, 0, 1'000'000);     // /dev/spidev1.0, 1 MHz, mode 0
    //     std::array<std::uint8_t, 3> tx{0x06, 0x00, 0x00};
    //     std::vector<std::uint8_t> rx = adc.xfer(tx);
    class SPIDevice : public detail::BusDevice<lgSpiClose>
    {
    public:
        void open(int dev_num, int channel, int baud, int mode = 0)
        {
            if (get_handle() < 0)
                close();

            std::unique_lock lock(detail::handle_mtx);

            detail::cache_spidev_bufsiz(lock);

            handle = lgpio_try(lgSpiOpen(dev_num, channel, baud, mode), "lgSpiOpen");
        }

        // Creates a closed device. Call open() before using it.
        SPIDevice() noexcept : BusDevice("SPI", "lgSpiClose")
        {
        }

        // Creates the device and opens it. See open().
        // Throws: lgpio::Error if lgpio can't open the device.
        SPIDevice(int dev_num, int channel, int baud, int mode = 0) : SPIDevice()
        {
            open(dev_num, channel, baud, mode);
        }
    };
}; // namespace lgpio
