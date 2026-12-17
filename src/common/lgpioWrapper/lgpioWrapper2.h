#pragma once
#include <cstddef>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <sys/types.h>
#include <type_traits>

#include "common/fmt.h"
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
        // this many bytes by the protocol. lgpio enforces the same limit
        inline constexpr std::size_t I2C_BLOCK_MAX = 32;

        // Largest plain I2C device read/write (no register number) that the kernel's i2c-dev
        // driver will do in one transaction
        inline constexpr std::size_t I2C_DEVICE_MAX = 8192;

        // SPI transfer limit (in bytes). lgpioWrapper tries to read and cache the kernel's true
        // value the first time an SPIDevice is constructed
        inline std::size_t spi_max_transfer = 4096;
        inline bool spidev_bufsiz_was_read = false;

        inline void cache_spidev_bufsiz(const std::unique_lock<std::mutex>&) noexcept
        {
            if (spidev_bufsiz_was_read)
                return;

            // lgpio's built-in transfer limit
            constexpr std::size_t lgpio_limit = LG_MAX_SPI_DEVICE_COUNT;
            // RPi's kernel file for SPI transfer limit (user-configurable)
            constexpr const char* path = "/sys/module/spidev/parameters/bufsiz";

            try
            {
                std::ifstream file(path);
                ssize_t value = 0;
                if (file >> value && value > 0)
                    spi_max_transfer = std::min(static_cast<std::size_t>(value), lgpio_limit);
            }
            catch (...)
            {
                pitar::logging::error("Failed to read SPI transfer limit from {} ({})", path,
                                      pitar::fmt::ex_what());
            }

            spidev_bufsiz_was_read = true;
        }

        // for thread-safe opening and closing of lgpio handles
        inline std::mutex handle_mtx;

        // Throws std::length_error unless min_size <= size <= max_size.
        inline void assert_size_in_range(std::size_t size, std::size_t min_size,
                                         std::size_t max_size, std::string_view fn_name)
        {
            if (size < min_size || size > max_size)
                throw std::length_error(
                    std::format("{}: size {} is outside the allowed range {}-{}", fn_name, size,
                                min_size, max_size));
        }

        // Reinterprets lgpioWrapper's std::uint8_t* buffers as the char* lgpio expects
        inline const char* as_chars(const std::uint8_t* bytes) noexcept
        {
            return reinterpret_cast<const char*>(bytes);
        }

        // Reinterprets lgpioWrapper's std::uint8_t* buffers as the char* lgpio expects
        inline char* as_chars(std::uint8_t* bytes) noexcept
        {
            return reinterpret_cast<char*>(bytes);
        }

        inline std::uint16_t swap_bytes(std::uint16_t word) noexcept
        {
            return static_cast<std::uint16_t>((word << 8) | (word >> 8));
        }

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
    // Example usage:
    //     lgpio::SPIDevice adc(1, 0, 1'000'000);     // /dev/spidev1.0, 1 MHz, mode 0
    //     std::array<std::uint8_t, 3> tx{0x06, 0x00, 0x00};
    //     std::vector<std::uint8_t> rx = adc.xfer(tx);
    class SPIDevice : public detail::BusDevice<lgSpiClose>
    {
        // Throws std::length_error if `size` exceeds max_transfer.
        static void assert_transfer_size(std::size_t size, std::string_view fn_name)
        {
            detail::assert_size_in_range(size, 0, detail::spi_max_transfer, fn_name);
        }

    public:
        // Opens /dev/spidev<dev_num>.<channel> at `baud` bits per second in SPI mode `mode` (0-3).
        // Closes the device first if it's already open. Reads/caches the kernel's transfer size
        // limit.
        // If opening fails, the device is left closed.
        // Throws: lgpio::Error if lgpio can't open the device.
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

        // Returns the largest allowed non-chunked transfer size in bytes
        std::size_t get_max_transfer_size() const noexcept
        {
            return detail::spi_max_transfer;
        }

        // Writes a single byte. Not subject to get_max_transfer_size(), which is never below 1.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        void write_byte(std::uint8_t byte)
        {
            assert_open();
            lgpio_try(lgSpiWrite(get_handle(), detail::as_chars(&byte), 1), "lgSpiWrite");
        }

        // Writes `payload` as one SPI transfer (chip select stays active throughout).
        // An empty payload does nothing.
        // Throws: std::logic_error if not open; std::length_error if the payload is larger
        //         than get_max_transfer_size(); lgpio::Error on failure.
        void write_bytes(std::span<const std::uint8_t> payload)
        {
            assert_open();
            assert_transfer_size(payload.size(), "SPIDevice::write_bytes");

            // lgpio rejects a zero-length transfer, so an empty payload is a no-op here.
            if (payload.empty())
                return;

            lgpio_try(lgSpiWrite(get_handle(), detail::as_chars(payload.data()),
                                 static_cast<int>(payload.size())),
                      "lgSpiWrite");
        }

        // Writes `payload` of any size, split into transfers of at most
        // get_max_transfer_size() bytes. Chip select is released and re-asserted between
        // chunks, so only use this with devices that tolerate that (most displays do).
        // An empty payload does nothing. If a chunk fails, the chunks before it have already
        // been sent.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        void write_bytes_chunked(std::span<const std::uint8_t> payload)
        {
            assert_open();

            if (payload.empty())
                return;

            const int hdl = get_handle();
            const std::size_t max_size = get_max_transfer_size();

            for (std::size_t offset = 0; offset < payload.size(); offset += max_size)
            {
                const std::size_t chunk_size = std::min(max_size, payload.size() - offset);
                lgpio_try(lgSpiWrite(hdl, detail::as_chars(payload.data() + offset),
                                     static_cast<int>(chunk_size)),
                          "lgSpiWrite");
            }
        }

        // Reads out.size() bytes into `out` as one transfer (sends zeros), without allocating.
        // An empty span does nothing. On success `out` is filled completely; lgpio fails the
        // call rather than reporting a short read.
        // Throws: std::logic_error if not open; std::length_error if out is larger than
        //         get_max_transfer_size(); lgpio::Error on failure.
        void read_bytes(std::span<std::uint8_t> buf)
        {
            assert_open();
            assert_transfer_size(buf.size(), "SPIDevice::read_bytes");
            lgpio_try(
                lgSpiRead(get_handle(), detail::as_chars(buf.data()), static_cast<int>(buf.size())),
                "lgSpiRead");
        }

        // Reads `count` bytes as one transfer (sends zeros). count == 0 returns an empty vector.
        // Throws: std::logic_error if not open; std::length_error if count is larger than
        //         get_max_transfer_size(); lgpio::Error on failure.
        std::vector<std::uint8_t> read_bytes(std::size_t count)
        {
            assert_open();
            assert_transfer_size(count, "SPIDevice::read_bytes");

            std::vector<std::uint8_t> buf(count);
            lgpio_try(
                lgSpiRead(get_handle(), detail::as_chars(buf.data()), static_cast<int>(buf.size())),
                "lgSpiRead");

            return buf;
        }

        // Full-duplex transfer: sends `payload` and returns the same number of bytes received
        // during the transfer. An empty payload returns an empty vector.
        // Throws: std::logic_error if not open; std::length_error if the payload is larger
        //         than get_max_transfer_size(); lgpio::Error on failure.
        std::vector<std::uint8_t> xfer(std::span<const std::uint8_t> payload);

        // Full-duplex transfer into a caller-supplied buffer, without allocating. Sends `tx`
        // and writes the bytes received during the transfer into `rx`. The two must be the
        // same size and must not overlap. Empty spans do nothing.
        // Throws: std::logic_error if not open; std::invalid_argument if tx and rx are
        //         different sizes; std::length_error if they are larger than
        //         get_max_transfer_size(); lgpio::Error on failure.
        void xfer(std::span<const std::uint8_t> tx, std::span<std::uint8_t> rx);
    };
}; // namespace lgpio
