#pragma once
#include <cstddef>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <source_location>
#include <stdexcept>
#include <string_view>
#include <sys/types.h>
#include <type_traits>
#include <utility>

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
        // Compile-time name of a function passed as a template argument:
        //   isr_name<&main_worker::commit_input_volume>()
        //     -> "pitar::main_worker::commit_input_volume"
        template <auto Fn> consteval std::string_view isr_name()
        {
            std::string_view sig = std::source_location::current().function_name();
            const size_t eq = sig.find("Fn = ");
            if (eq == std::string_view::npos)
                return "<unknown>";
            std::string_view rest = sig.substr(eq + 5);
            const size_t end = rest.find_first_of(";]");
            return end == std::string_view::npos ? rest : rest.substr(0, end);
        }

        // Returns `code` unchanged if it's >= 0; otherwise throws lgpio::Error naming the lgpio
        // function. Usage: int handle = lgpio_try2<lgSpiOpen>(0, 0, 1'000'000, 0);
        template <auto Fn, typename... Args> inline int lgpio_try2(Args&&... args)
        {
            auto code = Fn(std::forward<Args>(args)...);
            if (code < 0)
                throw lgpioError(isr_name<Fn>(), code);
            return code;
        }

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
                                         std::size_t max_size,
                                         std::source_location loc = std::source_location::current())
        {
            if (size < min_size || size > max_size)
                throw std::length_error(
                    std::format("{}: size {} is outside the allowed range {}-{}",
                                pitar::fmt::short_fn(loc), size, min_size, max_size));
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
#if __has_builtin(__builtin_bswap16)
            return __builtin_bswap16(word);
#else
            return static_cast<std::uint16_t>((word << 8) | (word >> 8));
#endif
        }

        // Common base for SPIDevice and I2CDevice: owns one lgpio handle and closes it with
        // CloseFn. Not for direct use.
        template <auto CloseFn> class BusDevice
        {
        protected:
            int handle = -1;
            std::string_view device_type; // "SPI", "I2C", or "GPIO" (for error messages)

            virtual void close_locked()
            {
                if (!is_open())
                    // already closed
                    return;

                // clear the current handle and tell lgpio to try and close the device
                int current_handle = handle;
                handle = -1;
                detail::lgpio_try2<CloseFn>(current_handle);
            }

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
            virtual void close()
            {
                std::lock_guard lock(handle_mtx);
                close_locked();
            }

        protected:
            BusDevice(std::string_view device_type_) noexcept : device_type(device_type_)
            {
            }

            // Closes the device if still open. Errors are ignored because destructors can't throw.
            ~BusDevice()
            {
                if (is_open())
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
        static void assert_transfer_size(std::size_t size,
                                         std::source_location loc = std::source_location::current())
        {
            detail::assert_size_in_range(size, 0, detail::spi_max_transfer, loc);
        }

    public:
        // Opens /dev/spidev<dev_num>.<channel> at `baud` bits per second in SPI mode `mode` (0-3).
        // Closes the device first if it's already open. Reads/caches the kernel's transfer size
        // limit.
        // If opening fails, the device is left closed.
        // Throws: lgpio::Error if lgpio can't open the device.
        void open(int dev_num, int channel, int baud, int mode = 0)
        {
            if (is_open())
                close();

            std::unique_lock lock(detail::handle_mtx);

            detail::cache_spidev_bufsiz(lock);

            handle = detail::lgpio_try2<lgSpiOpen>(dev_num, channel, baud, mode);
        }

        // Creates a closed device. Call open() before using it.
        SPIDevice() noexcept : BusDevice("SPI")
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

            detail::lgpio_try2<lgSpiWrite>(get_handle(), detail::as_chars(&byte), 1);
        }

        // Writes `payload` as one SPI transfer (chip select stays active throughout).
        // An empty payload does nothing.
        // Throws: std::logic_error if not open; std::length_error if the payload is larger
        //         than get_max_transfer_size(); lgpio::Error on failure.
        void write_bytes(std::span<const std::uint8_t> payload)
        {
            assert_open();
            assert_transfer_size(payload.size());

            // lgpio rejects a zero-length transfer, so an empty payload is a no-op here.
            if (payload.empty())
                return;

            detail::lgpio_try2<lgSpiWrite>(get_handle(), detail::as_chars(payload.data()),
                                           static_cast<int>(payload.size()));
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
                detail::lgpio_try2<lgSpiWrite>(hdl, detail::as_chars(payload.data() + offset),
                                               static_cast<int>(chunk_size));
            }
        }

        // Reads `count` bytes as one transfer (sends zeros). count == 0 returns an empty vector.
        // Throws: std::logic_error if not open; std::length_error if count is larger than
        //         get_max_transfer_size(); lgpio::Error on failure.
        std::vector<std::uint8_t> read_bytes(std::size_t count)
        {
            assert_open();
            assert_transfer_size(count);

            std::vector<std::uint8_t> buf(count);

            if (!count)
                return buf;

            detail::lgpio_try2<lgSpiRead>(get_handle(), detail::as_chars(buf.data()),
                                          static_cast<int>(buf.size()));

            return buf;
        }

        // Reads buf.size() bytes into `buf`.
        // An empty span does nothing. On success `buf` is filled completely; lgpio fails the
        // call rather than reporting a short read.
        // Throws: std::logic_error if not open; std::length_error if out is larger than
        //         get_max_transfer_size(); lgpio::Error on failure.
        void read_bytes(std::span<std::uint8_t> buf)
        {
            assert_open();
            assert_transfer_size(buf.size());

            if (buf.empty())
                return;

            detail::lgpio_try2<lgSpiRead>(get_handle(), detail::as_chars(buf.data()),
                                          static_cast<int>(buf.size()));
        }

        // Full-duplex transfer: sends `payload` and returns the same number of bytes received
        // during the transfer. An empty payload returns an empty vector.
        // Throws: std::logic_error if not open; std::length_error if the payload is larger
        //         than get_max_transfer_size(); lgpio::Error on failure.
        std::vector<std::uint8_t> xfer(std::span<const std::uint8_t> tx)
        {
            assert_open();
            assert_transfer_size(tx.size());

            std::vector<std::uint8_t> rx(tx.size());

            if (tx.empty())
                return rx;

            detail::lgpio_try2<lgSpiXfer>(get_handle(), detail::as_chars(tx.data()),
                                          detail::as_chars(rx.data()), static_cast<int>(tx.size()));

            return rx;
        }

        // Full-duplex transfer into a caller-supplied buffer, without allocating. Sends `tx`
        // and writes the bytes received during the transfer into `rx`. The two must be the
        // same size and must not overlap. Empty spans do nothing.
        // Throws: std::logic_error if not open; std::invalid_argument if tx and rx are
        //         different sizes; std::length_error if they are larger than
        //         get_max_transfer_size(); lgpio::Error on failure.
        void xfer(std::span<const std::uint8_t> tx, std::span<std::uint8_t> rx)
        {
            assert_open();
            if (tx.size() != rx.size())
                throw std::invalid_argument(
                    "SPIDevice::xfer: tx and rx must be the same size (tx " +
                    std::to_string(tx.size()) + ", rx " + std::to_string(rx.size()) + ")");
            assert_transfer_size(tx.size());

            if (tx.empty())
                return;

            detail::lgpio_try2<lgSpiXfer>(get_handle(), detail::as_chars(tx.data()),
                                          detail::as_chars(rx.data()), static_cast<int>(tx.size()));
        }
    };

    // ============================================================================================
    // I2C
    // ============================================================================================

    // One device at address `dev_addr` on I2C bus /dev/i2c-<dev_num>.
    //
    // NOTE: opening never talks to the device, so it succeeds even if nothing is connected at
    // that address. The first read or write is where a missing device shows up (as
    // lgpio::Error).
    //
    // Function naming:
    //   smb_*  SMBus transactions: the device sees a register number, then the data.
    //   raw_*  I2C transactions. raw_*_bytes(reg, ...) is the "I2C block" form (register
    //          number, then up to 32 bytes with no length byte). raw_*_bytes without a register
    //          is a plain read/write of the device with nothing added.
    //
    // Usage:
    //     lgpio::I2CDevice gauge(1, 0x36);
    //     std::uint16_t raw_soc = gauge.smb_read_word(0x04, lgpio::Endian::Big);
    class I2CDevice : public detail::BusDevice<lgI2cClose>
    {
    public:
        // Opens address `dev_addr` (0x00-0x7F) on /dev/i2c-<dev_num>. Closes the device first
        // if it's already open (errors from that close are ignored).
        // Throws: lgpio::Error if lgpio can't open the bus.
        void open(int dev_num, int dev_addr)
        {
            if (is_open())
                close();

            std::unique_lock lock(detail::handle_mtx);

            handle = detail::lgpio_try2<lgI2cOpen>(dev_num, dev_addr, 0);
        }

        // Creates a closed device. Call open() before using it.
        I2CDevice() noexcept : BusDevice("I2C")
        {
        }

        // Creates the device and opens it. See open().
        // Throws: lgpio::Error if lgpio can't open the bus.
        I2CDevice(int dev_num, int dev_addr) : I2CDevice()
        {
            open(dev_num, dev_addr);
        }

        // ---- SMBus writes ----

        // SMBus "write byte data": writes `byte` to register `reg`.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        void smb_write_byte(int reg, std::uint8_t byte)
        {
            assert_open();
            detail::lgpio_try2<lgI2cWriteByteData>(get_handle(), reg, byte);
        }

        // SMBus "send byte": writes a single byte with no register number.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        void smb_write_byte(std::uint8_t byte)
        {
            assert_open();

            detail::lgpio_try2<lgI2cWriteByte>(get_handle(), byte);
        }

        // SMBus "write word data": writes a 16-bit value to register `reg`. Pass Endian::Big if
        // the device's registers are big-endian.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        void smb_write_word(int reg, std::uint16_t word, Endian endian = Endian::Little)
        {
            assert_open();

            if (endian == Endian::Big)
                word = detail::swap_bytes(word);

            detail::lgpio_try2<lgI2cWriteWordData>(get_handle(), reg, word);
        }

#define I2C_WRITE_ASSERTIONS(BLOCK_OR_DEVICE)                                                      \
    assert_open();                                                                                 \
    detail::assert_size_in_range(payload.size(), 0, detail::I2C_##BLOCK_OR_DEVICE##_MAX);          \
    if (payload.empty())                                                                           \
        return;

        // SMBus "block write": writes 1-32 bytes to register `reg`. Note that SMBus sends a
        // length byte before the data; most devices that aren't specifically SMBus want
        // raw_write_bytes(reg, payload) instead.
        // Throws: std::logic_error if not open; std::length_error if the payload isn't
        //         1-32 bytes; lgpio::Error on failure.
        void smb_write_bytes(int reg, std::span<const std::uint8_t> payload)
        {
            I2C_WRITE_ASSERTIONS(BLOCK);

            detail::lgpio_try2<lgI2cWriteBlockData>(get_handle(), reg,
                                                    detail::as_chars(payload.data()),
                                                    static_cast<int>(payload.size()));
        }

        // ---- Raw I2C writes ----

        // I2C block write: register number `reg`, then 1-32 bytes. This is what most
        // datasheets mean by "write N bytes starting at register X".
        // Throws: std::logic_error if not open; std::length_error if the payload isn't
        //         1-32 bytes; lgpio::Error on failure.
        void raw_write_bytes(int reg, std::span<const std::uint8_t> payload)
        {
            I2C_WRITE_ASSERTIONS(BLOCK);

            detail::lgpio_try2<lgI2cWriteI2CBlockData>(get_handle(), reg,
                                                       detail::as_chars(payload.data()),
                                                       static_cast<int>(payload.size()));
        }

        // Plain I2C write of 1-8192 bytes, exactly as given (no register number added).
        // Throws: std::logic_error if not open; std::length_error if the payload isn't
        //         1-8192 bytes; lgpio::Error on failure.
        void raw_write_bytes(std::span<const std::uint8_t> payload)
        {
            I2C_WRITE_ASSERTIONS(DEVICE);

            detail::lgpio_try2<lgI2cWriteDevice>(get_handle(), detail::as_chars(payload.data()),
                                                 static_cast<int>(payload.size()));
        }

#undef I2C_WRITE_ASSERTIONS

        // ---- SMBus reads ----

        // SMBus "read byte data": reads one byte from register `reg`.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        std::uint8_t smb_read_byte(int reg)
        {
            assert_open();

            return static_cast<std::uint8_t>(
                detail::lgpio_try2<lgI2cReadByteData>(get_handle(), reg));
        }

        // SMBus "read word data": reads a 16-bit value from register `reg`. Pass Endian::Big if
        // the device's registers are big-endian.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        std::uint16_t smb_read_word(int reg, Endian endian = Endian::Little)
        {
            assert_open();

            auto word = static_cast<std::uint16_t>(
                detail::lgpio_try2<lgI2cReadWordData>(get_handle(), reg));

            return endian == Endian::Big ? detail::swap_bytes(word) : word;
        }

        // SMBus "block read": reads from register `reg`; the device decides how many bytes
        // (0-32) to return. Not every I2C controller supports this transaction.
        // Throws: std::logic_error if not open; lgpio::Error on failure (including when the
        //         controller doesn't support it).
        std::vector<std::uint8_t> smb_read_bytes(int reg)
        {
            std::vector<std::uint8_t> buf(detail::I2C_BLOCK_MAX);

            const std::size_t received = detail::lgpio_try2<lgI2cReadBlockData>(
                get_handle(), reg, detail::as_chars(buf.data()));

            // shrink the buffer to only contain the read data
            buf.resize(received);

            return buf;
        }

        // As above, into a caller-supplied buffer, without allocating. Returns the number of
        // bytes written to the front of `out`.
        // `out` must be at least I2C_BLOCK_MAX bytes long whatever the device actually sends:
        // the device chooses the length, and lgpio copies that many bytes in without being
        // told how big the buffer is.
        // Throws: std::logic_error if not open; std::length_error if out is shorter than
        //         I2C_BLOCK_MAX; lgpio::Error on failure.
        std::size_t smb_read_bytes(int reg, std::span<std::uint8_t> buf)
        {
            assert_open();

            // The device picks the length and lgpio copies that many bytes in without being told
            // the buffer size, so anything shorter than the protocol maximum could be overrun.
            if (buf.size() < detail::I2C_BLOCK_MAX)
                throw std::length_error(std::format("{}: buffer is {} bytes; needs at least {}",
                                                    pitar::fmt::short_fn(), buf.size(),
                                                    detail::I2C_BLOCK_MAX));

            const int received = detail::lgpio_try2<lgI2cReadBlockData>(
                get_handle(), reg, detail::as_chars(buf.data()));

            return static_cast<std::size_t>(received);
        }

        // ---- Raw I2C reads ----

        // I2C block read: reads 0-32 bytes from register number `reg`. The returned vector may be
        // smaller than `count`.
        // Throws: std::logic_error if not open; std::length_error if count isn't 0-32; lgpio::Error
        // on failure.
        std::vector<std::uint8_t> raw_read_bytes(int reg, std::size_t count)
        {
            assert_open();
            detail::assert_size_in_range(count, 0, detail::I2C_BLOCK_MAX);

            std::vector<std::uint8_t> buf(count);

            if (!count)
                return buf;

            const std::size_t received = detail::lgpio_try2<lgI2cReadI2CBlockData>(
                get_handle(), reg, detail::as_chars(buf.data()), static_cast<int>(buf.size()));

            buf.resize(received);

            return buf;
        }

        // I2C block read: reads 0-32 bytes from register number `reg` into the supplied buffer.
        // Returns the number of bytes read.
        // Throws: std::logic_error if not open; std::length_error if count isn't 0-32; lgpio::Error
        // on failure.
        std::size_t raw_read_bytes(int reg, std::span<std::uint8_t> buf)
        {
            assert_open();
            detail::assert_size_in_range(buf.size(), 0, detail::I2C_BLOCK_MAX);

            const int received = detail::lgpio_try2<lgI2cReadI2CBlockData>(
                get_handle(), reg, detail::as_chars(buf.data()), static_cast<int>(buf.size()));

            return static_cast<std::size_t>(received);
        }

        // Plain I2C read of 0-8192 bytes (no register number sent first). Returns the bytes
        // read; lgpio fails the call rather than returning a short read, so on success this is
        // always `count` bytes.
        // Throws: std::logic_error if not open; std::length_error if count isn't 0-8192;
        //         lgpio::Error on failure.
        std::vector<std::uint8_t> raw_read_bytes(std::size_t count)
        {
            assert_open();
            detail::assert_size_in_range(count, 1, detail::I2C_DEVICE_MAX);

            std::vector<std::uint8_t> buf(count);

            const int received = detail::lgpio_try2<lgI2cReadDevice>(
                get_handle(), detail::as_chars(buf.data()), static_cast<int>(buf.size()));

            buf.resize(static_cast<std::size_t>(received));

            return buf;
        }

        // As above, into a caller-supplied buffer, without allocating. Returns the number of
        // bytes read, which on success is always out.size().
        // Throws: std::logic_error if not open; std::length_error if out isn't 0-8192 bytes;
        //         lgpio::Error on failure.
        std::size_t raw_read_bytes(std::span<std::uint8_t> buf)
        {
            assert_open();
            detail::assert_size_in_range(buf.size(), 0, detail::I2C_DEVICE_MAX);

            const int received = detail::lgpio_try2<lgI2cReadDevice>(
                get_handle(), detail::as_chars(buf.data()), static_cast<int>(buf.size()));

            return static_cast<std::size_t>(received);
        }
    };

    // ============================================================================================
    // GPIO
    // ============================================================================================

    // What a pin is currently set up as.
    enum class PinMode
    {
        Unconfigured,
        Input,
        Output,
    };

    class GPIOChip : public detail::BusDevice<lgGpiochipClose>
    {
    public:
        class Pin
        {
            friend class GPIOChip;

            GPIOChip& chip;
            std::uint8_t bcm_number;
            bool claimed = false;

            void reset() noexcept
            {
                claimed = false;
            }

            void claim() noexcept
            {
                claimed = true;
            }

        public:
            Pin(const Pin&) = delete;
            Pin& operator=(const Pin&) = delete;
            Pin(Pin&&) = delete;
            Pin& operator=(Pin&&) = delete;

            Pin(GPIOChip& chip_, std::uint8_t bcm_number_) : chip(chip_), bcm_number(bcm_number_)
            {
            }

            ~Pin() = default;

            bool is_claimed() noexcept
            {
                return claimed;
            }

            std::uint8_t get_bcm_number() noexcept
            {
                return bcm_number;
            }

            // Read the pin's current state: returns true if HIGH; false if LOW
            bool read()
            {
                detail::lgpio_try2<lgGpioRead>(chip.get_handle(), get_bcm_number());
            }

            void write(bool value)
            {
            }
        };

    private:
        std::string name;  // e.g. "gpiochip0"
        std::string label; // e.g. "pinctrl-rp1"
        std::vector<Pin> pins;

    public:
        void close_locked() override
        {
            BusDevice::close_locked();

            for (auto& pin : pins)
                pin.reset();
        }

        void close() override
        {
            std::lock_guard lock(detail::handle_mtx);
            close_locked();
        }

        // Opens /dev/spidev<dev_num>.<channel> at `baud` bits per second in SPI mode `mode` (0-3).
        // Closes the device first if it's already open. Reads/caches the kernel's transfer size
        // limit.
        // If opening fails, the device is left closed.
        // Throws: lgpio::Error if lgpio can't open the device.
        void open(int dev_num)
        {
            std::unique_lock lock(detail::handle_mtx);

            if (is_open())
                close_locked();

            // open the gpiochip
            int new_handle = detail::lgpio_try2<lgGpiochipOpen>(dev_num);

            // query the gpiochip's info
            lgChipInfo_t chip_info{};
            try
            {
                detail::lgpio_try2<lgGpioGetChipInfo>(new_handle, &chip_info);
            }
            catch (...)
            {
                // query failed
                lgGpiochipClose(new_handle);
                throw;
            }

            std::vector<Pin> new_pins;
            new_pins.reserve(chip_info.lines);
            for (std::uint8_t bcm_number = 0; bcm_number < chip_info.lines; ++bcm_number)
                new_pins.push_back({*this, bcm_number});

            name = chip_info.name;
            label = chip_info.label;
            handle = new_handle;
        }

        // Creates a closed device. Call open() before using it.
        GPIOChip() noexcept : BusDevice("GPIO")
        {
        }

        // Creates the device and opens it. See open().
        // Throws: lgpio::Error if lgpio can't open the device.
        GPIOChip(int dev_num) : GPIOChip()
        {
            open(dev_num);
        }
    };
}; // namespace lgpio
