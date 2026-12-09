#pragma once
// lgpio_wrapper.h - C++20 wrapper around the lgpio C library (SPI, I2C and GPIO).
//
// ERRORS
//   - A failed lgpio call throws lgpio::Error (derived from std::runtime_error). It carries the
//     lgpio error code and the name of the lgpio function that failed.
//   - Misusing the wrapper throws a standard exception:
//       std::logic_error      using a device or pin that isn't open/configured, or calling a
//                             forbidden function from inside an ISR
//       std::length_error     a transfer is empty (where that isn't allowed) or too large
//       std::out_of_range     a GPIO number or debounce time is outside the allowed range
//       std::invalid_argument an ISR callback is empty, two buffers that have to match are
//                             different sizes, or an enum argument holds a value that isn't
//                             one of its enumerators
//   - Destructors never throw.
//
// DATA BYTES
//   - Every SPI and I2C payload is std::uint8_t, in and out: std::span<const std::uint8_t> to
//     write, std::span<std::uint8_t> or std::vector<std::uint8_t> to read. lgpio itself takes
//     char *, but char's signedness is implementation-defined, which makes comparing or
//     shifting a received byte a portability trap. The conversion happens in one place, at the
//     lgpio call.
//   - A std::vector<char>, std::string or string literal therefore won't bind. Use
//     std::as_bytes / a reinterpret_cast at the call site if you have one of those:
//         std::string cmd = "...";
//         dev.write_bytes({reinterpret_cast<const std::uint8_t *>(cmd.data()), cmd.size()});
//   - Text stays text: the info() functions and error messages are still std::string.
//
// THREADING
//   - lgpio locks each handle internally, so different threads can use different devices
//     freely, and can call transfer/read/write functions on the same device at the same time.
//   - Never open or close a device while another thread is using it. This applies to GPIOChip
//     too: open(), open_by_label(), close() and ~GPIOChip() must not overlap with any other
//     call on the same chip, including Pin functions and an ISR that is still armed. Everything
//     else may be called concurrently.
//   - GPIOChip adds its own locking for configuring pins; see the GPIOChip comments.
//   - Pin::read() and Pin::write() never overlap a config_*() or free_pin() of the same pin.
//     One that is already running finishes before the line is released; one that starts
//     while the pin is being reconfigured or freed throws std::logic_error instead.
//
// LIFETIMES
//   - Devices (SPIDevice, I2CDevice, GPIOChip) can't be copied or moved.
//   - Pin objects belong to their GPIOChip. A Pin& stays valid until that chip is closed,
//     reopened or destroyed, no matter how often the pin is reconfigured or freed.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <lgpio.h>

namespace lgpio
{
    // ============================================================================================
    // Errors
    // ============================================================================================

    // Thrown when an lgpio function returns an error code.
    // what() looks like: "lgSpiOpen failed (can not open SPI device (-28))"
    class Error : public std::runtime_error
    {
    public:
        Error(std::string_view operation, int code);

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

    // Returns `code` unchanged if it's >= 0; otherwise throws lgpio::Error naming `operation`.
    // Usage: int handle = lgpio_try(lgSpiOpen(0, 0, 1'000'000, 0), "lgSpiOpen");
    int lgpio_try(int code, std::string_view operation);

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

    // Which edges trigger an ISR.
    enum class Edge
    {
        Rising,
        Falling,
        Both
    };

    // SMBus and I2C "block" transfers (the ones that take a register number) are limited to
    // this many bytes by the protocol. lgpio enforces the same limit.
    inline constexpr std::size_t I2C_BLOCK_MAX = 32;

    // Largest plain I2C device read/write (no register number) that the kernel's i2c-dev
    // driver will do in one transaction. lgpio's own limit is higher (65536), but it issues a
    // plain read()/write() and treats a short transfer as a failure, so anything past the
    // kernel's limit can only fail. Checking it here turns that into a clear std::length_error.
    inline constexpr std::size_t I2C_DEVICE_MAX = 8192;

    // SPI transfer limit used when the kernel's real limit can't be read (see
    // SPIDevice::get_max_transfer_size()).
    inline constexpr std::size_t SPI_DEFAULT_MAX_TRANSFER = 4096;

    namespace detail
    {
        // Common base for SPIDevice and I2CDevice: owns one lgpio handle and closes it with
        // CloseFn. Not for direct use.
        template <auto CloseFn> class BusDevice
        {
        public:
            BusDevice(const BusDevice&) = delete;
            BusDevice& operator=(const BusDevice&) = delete;
            BusDevice(BusDevice&&) = delete;
            BusDevice& operator=(BusDevice&&) = delete;

            // True if the device is currently open.
            bool is_open() const noexcept
            {
                return handle.load() >= 0;
            }

            // The raw lgpio handle, or -1 if closed. Use it only for lgpio calls the wrapper
            // doesn't cover, and never close it yourself.
            int get_handle() const noexcept
            {
                return handle.load();
            }

            // Closes the device. Does nothing if it's already closed. The device always ends up
            // closed, even if lgpio reports an error.
            // Throws: lgpio::Error if lgpio reports a failure while closing.
            void close()
            {
                const int old = handle.exchange(-1);
                if (old < 0)
                    return;
                lgpio_try(CloseFn(old), close_name);
            }

        protected:
            BusDevice(const char* device_type_, const char* close_name_) noexcept
                : device_type(device_type_), close_name(close_name_)
            {
            }

            // Closes the device if open. Errors are ignored because destructors can't throw.
            ~BusDevice()
            {
                const int old = handle.load();
                if (old >= 0)
                    CloseFn(old);
            }

            // Throws: std::logic_error if the device isn't open.
            void assert_open() const
            {
                if (handle.load() < 0)
                    throw std::logic_error(std::string(device_type) + " device is not open");
            }

            // Atomic so that is_open(), get_handle() and close() are safe to call from another
            // thread. That is not a licence to close a device another thread is transferring on
            // (see THREADING above); it only keeps the handle itself free of a data race.
            std::atomic<int> handle{-1};
            const char* device_type; // "SPI" or "I2C", for error messages
            const char* close_name;  // lgpio close function's name, for error messages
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
        // Creates a closed device. Call open() before using it.
        SPIDevice() noexcept;

        // Creates the device and opens it. See open().
        // Throws: lgpio::Error if lgpio can't open the device.
        SPIDevice(int dev_num, int channel, int baud, int mode = 0);

        // Opens /dev/spidev<dev_num>.<channel> at `baud` bits per second in SPI mode `mode`
        // (0-3). Closes the device first if it's already open (errors from that close are
        // ignored). Also reads the kernel's transfer size limit; see get_max_transfer_size().
        // If opening fails the device is left closed and get_max_transfer_size() goes back to
        // SPI_DEFAULT_MAX_TRANSFER.
        // Throws: lgpio::Error if lgpio can't open the device.
        void open(int dev_num, int channel, int baud, int mode = 0);

        // Largest number of bytes write_bytes(), read_bytes() and xfer() can send or receive
        // in one call. This is spidev's buffer size, read from
        // /sys/module/spidev/parameters/bufsiz when the device is opened (4096 unless raised,
        // e.g. with spidev.bufsiz=65536 in cmdline.txt). It's capped at 65536, lgpio's own
        // limit. Falls back to SPI_DEFAULT_MAX_TRANSFER if the file can't be read.
        std::size_t get_max_transfer_size() const noexcept
        {
            return max_transfer;
        }

        // Writes a single byte. Not subject to get_max_transfer_size(), which is never below 1.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        void write_byte(std::uint8_t byte);

        // Writes `payload` as one SPI transfer (chip select stays active throughout).
        // An empty payload does nothing.
        // Throws: std::logic_error if not open; std::length_error if the payload is larger
        //         than get_max_transfer_size(); lgpio::Error on failure.
        void write_bytes(std::span<const std::uint8_t> payload);

        // Writes `payload` of any size, split into transfers of at most
        // get_max_transfer_size() bytes. Chip select is released and re-asserted between
        // chunks, so only use this with devices that tolerate that (most displays do).
        // An empty payload does nothing. If a chunk fails, the chunks before it have already
        // been sent.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        void write_bytes_chunked(std::span<const std::uint8_t> payload);

        // Reads `count` bytes as one transfer (sends zeros). count == 0 returns an empty vector.
        // Throws: std::logic_error if not open; std::length_error if count is larger than
        //         get_max_transfer_size(); lgpio::Error on failure.
        std::vector<std::uint8_t> read_bytes(std::size_t count);

        // Reads out.size() bytes into `out` as one transfer (sends zeros), without allocating.
        // An empty span does nothing. On success `out` is filled completely; lgpio fails the
        // call rather than reporting a short read.
        // Throws: std::logic_error if not open; std::length_error if out is larger than
        //         get_max_transfer_size(); lgpio::Error on failure.
        void read_bytes(std::span<std::uint8_t> out);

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

    private:
        // Throws std::length_error if `size` exceeds max_transfer.
        void assert_transfer_size(std::size_t size, const char* function) const;

        std::size_t max_transfer = SPI_DEFAULT_MAX_TRANSFER;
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
        // Creates a closed device. Call open() before using it.
        I2CDevice() noexcept;

        // Creates the device and opens it. See open().
        // Throws: lgpio::Error if lgpio can't open the bus.
        I2CDevice(int dev_num, int dev_addr);

        // Opens address `dev_addr` (0x00-0x7F) on /dev/i2c-<dev_num>. Closes the device first
        // if it's already open (errors from that close are ignored).
        // Throws: lgpio::Error if lgpio can't open the bus.
        void open(int dev_num, int dev_addr);

        // ---- SMBus writes ----

        // SMBus "write byte data": writes `byte` to register `reg`.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        void smb_write_byte(int reg, std::uint8_t byte);

        // SMBus "send byte": writes a single byte with no register number.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        void smb_write_byte(std::uint8_t byte);

        // SMBus "write word data": writes a 16-bit value to register `reg`. Pass Endian::Big if
        // the device's registers are big-endian.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        void smb_write_word(int reg, std::uint16_t word, Endian endian = Endian::Little);

        // SMBus "block write": writes 1-32 bytes to register `reg`. Note that SMBus sends a
        // length byte before the data; most devices that aren't specifically SMBus want
        // raw_write_bytes(reg, payload) instead.
        // Throws: std::logic_error if not open; std::length_error if the payload isn't
        //         1-32 bytes; lgpio::Error on failure.
        void smb_write_bytes(int reg, std::span<const std::uint8_t> payload);

        // ---- Raw I2C writes ----

        // I2C block write: register number `reg`, then 1-32 bytes. This is what most
        // datasheets mean by "write N bytes starting at register X".
        // Throws: std::logic_error if not open; std::length_error if the payload isn't
        //         1-32 bytes; lgpio::Error on failure.
        void raw_write_bytes(int reg, std::span<const std::uint8_t> payload);

        // Plain I2C write of 1-8192 bytes, exactly as given (no register number added).
        // Throws: std::logic_error if not open; std::length_error if the payload isn't
        //         1-8192 bytes; lgpio::Error on failure.
        void raw_write_bytes(std::span<const std::uint8_t> payload);

        // ---- SMBus reads ----

        // SMBus "read byte data": reads one byte from register `reg`.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        std::uint8_t smb_read_byte(int reg);

        // SMBus "read word data": reads a 16-bit value from register `reg`. Pass Endian::Big if
        // the device's registers are big-endian.
        // Throws: std::logic_error if not open; lgpio::Error on failure.
        std::uint16_t smb_read_word(int reg, Endian endian = Endian::Little);

        // SMBus "block read": reads from register `reg`; the device decides how many bytes
        // (0-32) to return. Not every I2C controller supports this transaction.
        // Throws: std::logic_error if not open; lgpio::Error on failure (including when the
        //         controller doesn't support it).
        std::vector<std::uint8_t> smb_read_bytes(int reg);

        // As above, into a caller-supplied buffer, without allocating. Returns the number of
        // bytes written to the front of `out`.
        // `out` must be at least I2C_BLOCK_MAX bytes long whatever the device actually sends:
        // the device chooses the length, and lgpio copies that many bytes in without being
        // told how big the buffer is.
        // Throws: std::logic_error if not open; std::length_error if out is shorter than
        //         I2C_BLOCK_MAX; lgpio::Error on failure.
        std::size_t smb_read_bytes(int reg, std::span<std::uint8_t> out);

        // ---- Raw I2C reads ----

        // I2C block read: register number `reg`, then reads 1-32 bytes. Returns the bytes
        // actually read, which may be fewer than `count`.
        // Throws: std::logic_error if not open; std::length_error if count isn't 1-32;
        //         lgpio::Error on failure.
        std::vector<std::uint8_t> raw_read_bytes(int reg, std::size_t count);

        // As above, into a caller-supplied buffer, without allocating. Reads out.size() bytes
        // and returns how many were actually written to the front of `out`.
        // Throws: std::logic_error if not open; std::length_error if out isn't 1-32 bytes;
        //         lgpio::Error on failure.
        std::size_t raw_read_bytes(int reg, std::span<std::uint8_t> out);

        // Plain I2C read of 1-8192 bytes (no register number sent first). Returns the bytes
        // read; lgpio fails the call rather than returning a short read, so on success this is
        // always `count` bytes.
        // Throws: std::logic_error if not open; std::length_error if count isn't 1-8192;
        //         lgpio::Error on failure.
        std::vector<std::uint8_t> raw_read_bytes(std::size_t count);

        // As above, into a caller-supplied buffer, without allocating. Returns the number of
        // bytes read, which on success is always out.size().
        // Throws: std::logic_error if not open; std::length_error if out isn't 1-8192 bytes;
        //         lgpio::Error on failure.
        std::size_t raw_read_bytes(std::span<std::uint8_t> out);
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
        ISR,

        // Transient: config_isr() has installed the callback but hasn't finished claiming the
        // line yet. Only another thread can ever observe it, and only for the few microseconds
        // the claim takes. Alerts are already delivered in this state, but Pin::read() and
        // Pin::write() reject the pin until the claim completes, and is_configured() is false.
        Claiming
    };

    // ISR callbacks. GPIOChip::config_isr() takes any of four shapes.
    //
    // Two std::function forms, for lambdas (captures welcome):
    //   ISRCallbackBasic  void()                                   just "something happened"
    //   ISRCallbackFull   void(std::span<const lgGpioAlert_t>)     every alert in the batch
    //
    // Two plain-function forms, passed as (function, userdata) - see the config_isr()
    // overloads. The pointer you hand in comes back as the `userdata` argument:
    //   ISRFuncBasic      void(void *userdata)
    //   ISRFuncFull       void(std::span<const lgGpioAlert_t>, void *userdata)
    // These store nothing but the two pointers, so they never allocate and the call reaches
    // your function directly instead of through std::function. Use them for a hot ISR, or
    // when you already have a function and a `this` to pass it. A capturing lambda does the
    // same job more safely, so prefer one unless you have a reason not to.
    //
    // The wrapper does nothing with `userdata` but hand it back - keeping whatever it points
    // at alive at least as long as the ISR is armed is up to you.
    //
    // Each alert has .report.timestamp (kernel time, ns), .report.chip, .report.gpio, and
    // .report.level (0 = low, 1 = high, 2 = watchdog timeout); ignore any alert whose
    // .report.flags is non-zero.
    //
    // lgpio delivers alerts in batches, so a Basic callback runs once per batch, not once
    // per edge.
    using ISRCallbackBasic = std::function<void()>;
    using ISRCallbackFull = std::function<void(std::span<const lgGpioAlert_t>)>;
    using ISRFuncBasic = void (*)(void* userdata);
    using ISRFuncFull = void (*)(std::span<const lgGpioAlert_t> alerts, void* userdata);

    namespace detail
    {
        // A plain function plus its userdata. Built for you by the config_isr() overloads
        // that take (function, userdata); not meant to be named directly.
        struct ISRRawBasic
        {
            ISRFuncBasic fn;
            void* userdata;
        };

        struct ISRRawFull
        {
            ISRFuncFull fn;
            void* userdata;
        };
    } // namespace detail

    using ISRCallback =
        std::variant<ISRCallbackBasic, ISRCallbackFull, detail::ISRRawBasic, detail::ISRRawFull>;

    // Called (on lgpio's alert thread) when an ISR callback throws. `message` is the
    // exception's what(), or "unknown exception" for non-std exceptions.
    using ISRErrorHandler = std::function<void(int bcm_pin, const std::string& message)>;

    class GPIOChip;

    // One GPIO line on a GPIOChip. You never create a Pin yourself: GPIOChip::config_*()
    // returns a reference to the chip's Pin for that line.
    //
    // A Pin& stays valid until its chip is closed, reopened or destroyed, even across
    // reconfiguration and free(). Using a freed pin throws until it's configured again.
    class Pin
    {
    public:
        Pin(const Pin&) = delete;
        Pin& operator=(const Pin&) = delete;
        Pin(Pin&&) = delete;
        Pin& operator=(Pin&&) = delete;

        // The pin's line number on its chip (the BCM GPIO number for the Pi's header pins).
        int get_number() const noexcept
        {
            return number;
        }

        // What the pin is currently set up as.
        PinMode get_mode() const noexcept
        {
            return mode.load();
        }

        // True if the pin is set up and usable, i.e. Input, Output or ISR.
        bool is_configured() const noexcept
        {
            const PinMode current = get_mode();
            return current != PinMode::Unconfigured && current != PinMode::Claiming;
        }

        // The pin's debounce time. Always zero unless the pin is configured as an ISR.
        std::chrono::microseconds get_debounce() const noexcept;

        // The chip this pin belongs to.
        GPIOChip& get_chip() const noexcept
        {
            return chip;
        }

        // Reads the pin's current level (true = high). Works in every configured mode,
        // including Output (returns the level being driven) and ISR. Safe to call from an ISR.
        // Never overlaps a reconfiguration or free of this pin (see GPIOChip).
        // Throws: std::logic_error if the pin isn't configured, is being configured or freed
        //         on another thread, or the chip isn't open; lgpio::Error on failure.
        bool read() const;

        // Drives the pin high (true) or low (false). Safe to call from an ISR.
        // Never overlaps a reconfiguration or free of this pin (see GPIOChip).
        // Throws: std::logic_error if the pin isn't configured as an Output, is being
        //         configured or freed on another thread, or the chip isn't open;
        //         lgpio::Error on failure.
        void write(bool high);

        // Releases the pin; same as get_chip().free_pin(get_number()). The Pin& stays valid.
        // Throws: see GPIOChip::free_pin().
        void free();

        // A one-line, human-readable description of the line as the kernel reports it, plus
        // the wrapper's mode and debounce. Works on unconfigured pins too. Safe to call from
        // an ISR. Example:
        //   GPIO24 ("GPIO24"): mode ISR, debounce 1000 us | kernel: in use by "lg", input,
        //   edges falling, bias pull-up, active-high
        // Throws: std::logic_error if the chip isn't open; lgpio::Error on failure.
        std::string info() const;

    private:
        friend class GPIOChip;

        Pin(GPIOChip& chip_, int number_) noexcept : chip(chip_), number(number_)
        {
        }

        // Throws std::logic_error unless the chip is open and the pin is configured (and is in
        // `required` mode, if one is given). `action` is used in the error message.
        void assert_usable(const char* action, PinMode required = PinMode::Unconfigured) const;

        GPIOChip& chip;
        const int number;

        // Written only while holding the chip's mutex; ISR transitions also hold isr_mtx.
        std::atomic<PinMode> mode{PinMode::Unconfigured};
        std::atomic<std::int64_t> debounce_us{0};

        // Held by the ISR trampoline while it runs this pin's callback, and by the chip while
        // it replaces or clears `isr`. This is what guarantees a callback is never destroyed
        // or replaced while it's running.
        std::mutex isr_mtx;
        ISRCallback isr{};

        // Held shared by read() and write() across their mode check and lgpio call. The chip
        // takes it exclusively, briefly, after marking the pin Unconfigured and before
        // releasing the line, to wait for any read or write already past its check (see
        // GPIOChip::wait_for_io()). Never held while waiting for anything else, so an ISR may
        // read or write any pin.
        mutable std::shared_mutex io_mtx;
    };

    // One GPIO chip (/dev/gpiochipN). Owns a Pin object for every line on the chip.
    //
    // CONFIGURING PINS
    //   config_input(), config_output() and config_isr() set a pin up and return its Pin&.
    //   Calling one on a pin that's already configured releases the old setup first, so pins
    //   can be reconfigured at any time. If the new setup fails, the pin is left Unconfigured
    //   (the old setup is already gone). Arguments are checked before anything is released, so
    //   a bad argument leaves the pin untouched.
    //
    //   The release is not just bookkeeping: lgpio's claim functions return success without
    //   doing anything when the line is already in the mode being asked for, so without the
    //   release a new pull resistor setting would be silently ignored.
    //
    //   While a config_*() call is in progress the pin is Unconfigured, or PinMode::Claiming
    //   for the part of config_isr() that claims the line. Either way Pin::read() and
    //   Pin::write() throw, so another thread can't catch the pin half-configured. A read() or
    //   write() that had already started when the call began finishes before the line is
    //   released, so lgpio never sees a read or write of a line that's being reconfigured.
    //   That matters because lgpio's read and write quietly claim a line that isn't claimed
    //   (as an input for a read, as an output for a write), and the reconfiguration's own
    //   claim would then do nothing. free_pin() works the same way.
    //
    // THREADING
    //   - config_*(), free_pin(), info() and close() are serialized by an internal mutex, so
    //     any thread may call them. open() and open_by_label() take the same mutex but must
    //     not overlap with any other use of the chip (see THREADING at the top of this file).
    //   - None of those may be called from inside an ISR (they throw std::logic_error there),
    //     because they may have to wait for an ISR to finish. Pin::read(), Pin::write(),
    //     Pin::info(), get_line_count() and set_isr_error_handler() are fine inside an ISR.
    //     GPIOChip::info() is NOT: it takes the chip mutex.
    //   - Reconfiguring or freeing a pin waits for that pin's ISR to return if it's running,
    //     and for any read() or write() of that pin that's in progress (one lgpio call each).
    //     So don't reconfigure a pin while holding a lock that its ISR needs.
    //   - Freeing or reconfiguring an ISR pin can block for a couple of milliseconds: lgpio
    //     polls for its alert thread to let go of the line before releasing it.
    //
    // ISR RULES
    //   - ISRs run on lgpio's single alert thread, one at a time, for every pin and chip in the
    //     process. Keep them short (set a flag, notify a condition variable) and do the real
    //     work on your own thread.
    //   - In particular, an ISR must finish well within 100 ms: closing the chip relies on
    //     lgpio's 100 ms shutdown wait, which is a plain sleep rather than a join.
    //   - Exceptions thrown by an ISR are caught and passed to the ISR error handler (see
    //     set_isr_error_handler()). The handler runs as part of the ISR and counts towards
    //     the same time budget.
    //   - Rarely, if a pin is reconfigured as an ISR while lgpio is in the middle of
    //     delivering an alert for it, that alert can reach the new callback instead of being
    //     dropped.
    //
    // Usage:
    //     lgpio::GPIOChip chip{"pinctrl-rp1"};
    //     lgpio::Pin &rst = chip.config_output(17, true);
    //     lgpio::Pin &busy = chip.config_isr(24, [&] { busy_cv.notify_one(); },
    //                                        lgpio::Edge::Falling, lgpio::PullUpDown::None,
    //                                        std::chrono::microseconds(500));
    //     rst.write(false);
    class GPIOChip
    {
    public:
        // Creates a closed chip. Call open() or open_by_label() before using it.
        GPIOChip() = default;

        // Creates the chip and opens /dev/gpiochip<dev_num>. See open().
        // Throws: lgpio::Error if lgpio can't open the chip.
        explicit GPIOChip(int dev_num);

        // Creates the chip and opens the gpiochip whose label is `label`. See open_by_label().
        // Throws: std::runtime_error if no chip has that label; lgpio::Error if lgpio can't
        //         open it.
        explicit GPIOChip(std::string_view label);

        // Closes the chip (see close()). Never throws. Must not run inside an ISR: if it does,
        // the program is terminated, because the ISR's own callback would be destroyed while
        // it's still running.
        ~GPIOChip();

        GPIOChip(const GPIOChip&) = delete;
        GPIOChip& operator=(const GPIOChip&) = delete;
        GPIOChip(GPIOChip&&) = delete;
        GPIOChip& operator=(GPIOChip&&) = delete;

        // Opens /dev/gpiochip<dev_num>. If the chip is already open, it's closed first (errors
        // from that close are ignored), which invalidates every Pin& from it.
        // Throws: std::logic_error inside an ISR; lgpio::Error if lgpio can't open the chip.
        void open(int dev_num = 0);

        // Opens the gpiochip whose label matches `label` exactly. On a Pi 5 the 40-pin
        // header is "pinctrl-rp1". Use this instead of a fixed number: the RP1's chip number
        // changed between kernel versions. Otherwise behaves like open().
        // Throws: std::logic_error inside an ISR; std::runtime_error if no chip has that
        //         label; lgpio::Error if lgpio can't open it.
        void open_by_label(std::string_view label);

        // Releases every pin and closes the chip. Does nothing if already closed. Every Pin&
        // from this chip becomes invalid. Takes about 100 ms (lgpio waits for its alert thread).
        // The chip always ends up closed, even if lgpio reports an error.
        // Throws: std::logic_error inside an ISR; lgpio::Error if lgpio reports a failure.
        void close();

        // True if the chip is open.
        bool is_open() const noexcept
        {
            return handle.load() >= 0;
        }

        // The raw lgpio handle, or -1 if closed. Use it only for lgpio calls the wrapper
        // doesn't cover, and never close it or claim/free pins through it yourself.
        int get_handle() const noexcept
        {
            return handle.load();
        }

        // The N in /dev/gpiochipN, or -1 if closed.
        int get_chip_number() const noexcept
        {
            return chip_number.load();
        }

        // Number of lines (pins) on the chip, or 0 if closed.
        int get_line_count() const noexcept
        {
            return line_count.load();
        }

        // A one-line, human-readable description of the chip. Example:
        //   gpiochip0: label "pinctrl-rp1", name "gpiochip0", 54 lines, 3 configured here
        // Throws: std::logic_error inside an ISR or if the chip isn't open; lgpio::Error on
        //         failure.
        std::string info() const;

        // Configures `bcm_pin` as an input with the given pull resistor setting.
        // Throws: std::logic_error inside an ISR or if the chip isn't open;
        //         std::out_of_range if bcm_pin isn't a line on this chip; lgpio::Error on failure.
        Pin& config_input(int bcm_pin, PullUpDown pud = PullUpDown::None);

        // Configures `bcm_pin` as an output, starting at `initial_high` (true = high). If the
        // pin is Unconfigured or already an Output, it switches straight to that level with no
        // glitch to the other one (an Output just has its level set; the line isn't released).
        // From Input or ISR the line has to be released first, so it is briefly unclaimed
        // before it starts driving.
        // Throws: as config_input().
        Pin& config_output(int bcm_pin, bool initial_high = false);

        // Configures `bcm_pin` as an input whose `edge` transitions call `isr` on lgpio's alert
        // thread. See "ISR RULES" above.
        //
        // `isr` can be a lambda with no parameters, or one taking
        // std::span<const lgGpioAlert_t>; see ISRCallback.
        //
        // `debounce`: an edge is only reported once the level has been stable this long, and
        // its timestamp is delayed by the same amount. Accepts any integer std::chrono
        // duration (e.g. std::chrono::milliseconds(5) or 500us with chrono literals). It's
        // rounded up to whole microseconds, so you never get less debounce than you asked for.
        // Floating-point durations need a std::chrono::duration_cast first.
        //
        // Throws: as config_input(); also std::invalid_argument if `isr` is empty, and
        //         std::out_of_range if `debounce` is negative or longer than 5 seconds
        //         (lgpio's limit).
        Pin& config_isr(int bcm_pin, ISRCallback isr, Edge edge = Edge::Rising,
                        PullUpDown pud = PullUpDown::None,
                        std::chrono::nanoseconds debounce = std::chrono::nanoseconds::zero());

        // As above, but with a plain function and a `userdata` pointer that is handed back to
        // it on every call - typically the `this` of the object the ISR belongs to. Nothing is
        // allocated and the call is not routed through std::function. `userdata` may be null
        // if the function doesn't need it; the wrapper never dereferences it, and keeping
        // whatever it points at alive while the ISR is armed is the caller's job.
        //
        // Pick the overload by your function's shape: void(void *) or
        // void(std::span<const lgGpioAlert_t>, void *).
        //
        //     static void on_busy(void *userdata)
        //     {
        //         static_cast<EPD *>(userdata)->busy_fired();
        //     }
        //     chip.config_isr(24, &on_busy, this, lgpio::Edge::Falling);
        //
        // Throws: as the std::function overload above; std::invalid_argument if `isr` is null.
        Pin& config_isr(int bcm_pin, ISRFuncBasic isr, void* userdata, Edge edge = Edge::Rising,
                        PullUpDown pud = PullUpDown::None,
                        std::chrono::nanoseconds debounce = std::chrono::nanoseconds::zero());

        Pin& config_isr(int bcm_pin, ISRFuncFull isr, void* userdata, Edge edge = Edge::Rising,
                        PullUpDown pud = PullUpDown::None,
                        std::chrono::nanoseconds debounce = std::chrono::nanoseconds::zero());

        // Releases `bcm_pin` back to the kernel. Does nothing if it isn't configured. If it was
        // an ISR, this waits for a running callback to return before releasing the callback.
        // The pin is always marked Unconfigured, even if lgpio reports an error.
        // Throws: std::logic_error inside an ISR or if the chip isn't open;
        //         std::out_of_range if bcm_pin isn't a line on this chip; lgpio::Error on failure.
        void free_pin(int bcm_pin);

        // Sets what happens when an ISR callback throws. Pass an empty handler ({} or nullptr)
        // to restore the default, which prints the message to stderr. The handler runs on
        // lgpio's alert thread as part of the failed ISR, so the ISR rules above apply to it
        // as well; anything it throws is swallowed. Safe to call from an ISR.
        void set_isr_error_handler(ISRErrorHandler handler);

    private:
        friend class Pin;

        // Called by lgpio's alert thread for every ISR pin; userdata is the Pin*.
        static void isr_trampoline(int num_alerts, lgGpioAlert_p alerts, void* userdata) noexcept;

        // Throws std::logic_error if called from inside an ISR. `action` is for the message.
        static void assert_not_in_isr(const char* action);

        // Throws std::logic_error if the chip isn't open.
        void assert_open() const;

        // Checks bcm_pin and returns its Pin. Caller holds chip_mtx.
        // Throws std::logic_error if not open, std::out_of_range if bcm_pin is invalid.
        Pin& pin_at_locked(int bcm_pin);

        // Releases the pin if configured and marks it Unconfigured. Caller holds chip_mtx.
        // Throws lgpio::Error if lgGpioFree fails (the pin is still marked Unconfigured).
        void release_locked(Pin& pin);

        // Waits for every Pin::read()/write() of `pin` that is already past its mode check.
        // Call it after marking the pin Unconfigured: reads and writes that start later see
        // that mode and throw without touching lgpio. Takes pin.io_mtx exclusively for the
        // wait only, so it must not be called while holding pin.isr_mtx.
        static void wait_for_io(Pin& pin);

        // Opens chip `dev_num`, replacing any open chip. Caller holds chip_mtx.
        void open_locked(int dev_num);

        // Releases every pin, closes the chip and destroys the Pins. Caller holds chip_mtx.
        // Returns lgGpiochipClose's result (0 if already closed). Never throws.
        int close_locked() noexcept;

        // Passes an ISR's exception message to the error handler. Never throws.
        void report_isr_error(int bcm_pin, const std::string& message) noexcept;

        // Serializes open/close/config/free/info. Never taken on the alert thread.
        mutable std::mutex chip_mtx;

        // Atomic because Pin::read(), Pin::write(), Pin::info() and the accessors above read
        // them without chip_mtx, including from the alert thread.
        std::atomic<int> handle{-1};
        std::atomic<int> chip_number{-1};
        std::atomic<int> line_count{0};

        // One Pin per line, created when the chip opens and destroyed when it closes. Only
        // ever touched while holding chip_mtx.
        std::vector<std::unique_ptr<Pin>> pins;

        // Guards isr_error_handler. Never held while calling the handler.
        mutable std::mutex handler_mtx;
        ISRErrorHandler isr_error_handler;
    };
} // namespace lgpio