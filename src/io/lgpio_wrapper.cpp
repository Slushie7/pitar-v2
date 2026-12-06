// lgpio_wrapper.cpp - implementation of lgpio_wrapper.h. See the header for documentation.

#include <algorithm>
#include <array>
#include <cstdio>
#include <exception>
#include <format>
#include <fstream>
#include <lgpio.h>
#include <stdexcept>
#include <string>
#include <type_traits>

#include <fcntl.h>
#include <linux/gpio.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "lgpio_wrapper.h"

namespace lgpio
{
    namespace
    {
        // True while the current thread is running an ISR callback (set by the trampoline).
        // Used to refuse calls that would deadlock if made from inside an ISR.
        thread_local bool tl_in_isr = false;

        // Sets tl_in_isr for the lifetime of the object, restoring the old value afterwards.
        class InIsrScope
        {
        public:
            InIsrScope() noexcept : previous(tl_in_isr)
            {
                tl_in_isr = true;
            }
            ~InIsrScope()
            {
                tl_in_isr = previous;
            }
            InIsrScope(const InIsrScope&) = delete;
            InIsrScope& operator=(const InIsrScope&) = delete;

        private:
            bool previous;
        };

        // Lets std::visit take one lambda per variant alternative.
        template <typename... Fs> struct Overloaded : Fs...
        {
            using Fs::operator()...;
        };

        // Builds a std::string from a fixed-size char array that may not be null-terminated
        // (lgpio fills these with strncpy).
        template <std::size_t N> std::string from_fixed(const char (&buffer)[N])
        {
            return std::string(buffer, std::find(buffer, buffer + N, '\0'));
        }

        // lgpio's buffers are char *; the wrapper's are std::uint8_t *. These convert at that
        // boundary and nowhere else. Accessing an object's bytes through a char lvalue is
        // explicitly allowed by the standard, and char and std::uint8_t are both narrow
        // character types of the same size and alignment, so this reinterprets nothing the C
        // API wasn't already going to.
        const char* as_chars(const std::uint8_t* bytes) noexcept
        {
            return reinterpret_cast<const char*>(bytes);
        }

        char* as_chars(std::uint8_t* bytes) noexcept
        {
            return reinterpret_cast<char*>(bytes);
        }

        std::uint16_t swap_bytes(std::uint16_t word) noexcept
        {
            return static_cast<std::uint16_t>((word << 8) | (word >> 8));
        }

        int pud_to_flags(PullUpDown pud)
        {
            switch (pud)
            {
            case PullUpDown::Pullup:
                return LG_SET_PULL_UP;
            case PullUpDown::Pulldown:
                return LG_SET_PULL_DOWN;
            case PullUpDown::None:
                return LG_SET_PULL_NONE;
            }
            throw std::invalid_argument("invalid PullUpDown value");
        }

        int edge_to_flags(Edge edge)
        {
            switch (edge)
            {
            case Edge::Rising:
                return LG_RISING_EDGE;
            case Edge::Falling:
                return LG_FALLING_EDGE;
            case Edge::Both:
                return LG_BOTH_EDGES;
            }
            throw std::invalid_argument("invalid Edge value");
        }

        const char* mode_name(PinMode mode) noexcept
        {
            switch (mode)
            {
            case PinMode::Unconfigured:
                return "Unconfigured";
            case PinMode::Input:
                return "Input";
            case PinMode::Output:
                return "Output";
            case PinMode::ISR:
                return "ISR";
            case PinMode::Claiming:
                return "Claiming";
            }
            return "?";
        }

        // Throws std::length_error unless min_size <= size <= max_size.
        void assert_size_in_range(std::size_t size, std::size_t min_size, std::size_t max_size,
                                  const char* function)
        {
            if (size < min_size || size > max_size)
                throw std::length_error(std::string(function) + ": size " + std::to_string(size) +
                                        " is outside the allowed range " +
                                        std::to_string(min_size) + "-" + std::to_string(max_size));
        }

        // spidev's per-transfer buffer size, capped at lgpio's own limit. Falls back to
        // SPI_DEFAULT_MAX_TRANSFER if the parameter can't be read.
        //
        // LG_MAX_SPI_DEVICE_COUNT is named as if it counted devices, but lgpio uses it as the
        // byte-count limit in lgSpiRead/lgSpiWrite/lgSpiXfer, where it is (1<<16).
        std::size_t read_spidev_bufsiz() noexcept
        {
            constexpr std::size_t lgpio_limit = LG_MAX_SPI_DEVICE_COUNT;
            try
            {
                std::ifstream file("/sys/module/spidev/parameters/bufsiz");
                unsigned long value = 0;
                if (file >> value && value > 0)
                    return std::min<std::size_t>(value, lgpio_limit);
            }
            catch (...)
            {
            }
            return SPI_DEFAULT_MAX_TRANSFER;
        }

        // Reads a gpiochip's label straight from the kernel. lgpio isn't used here because
        // lgGpiochipClose() always sleeps for 100 ms, which would add up when scanning chips.
        // Returns false if the chip can't be opened or queried.
        bool read_chip_label(int dev_num, std::string& label)
        {
            const std::string path = "/dev/gpiochip" + std::to_string(dev_num);
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0)
                return false;

            gpiochip_info info{};
            const bool ok = ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info) == 0;
            ::close(fd);

            if (ok)
                label = from_fixed(info.label);
            return ok;
        }
    } // namespace

    // ============================================================================================
    // Errors
    // ============================================================================================

    Error::Error(std::string_view operation, int code)
        : std::runtime_error(
              std::format("{} failed ({} ({}))", operation, lguErrorText(code), code)),
          error_code(code), failed_operation(std::make_shared<const std::string>(operation))
    {
    }

    static_assert(std::is_nothrow_copy_constructible_v<Error>, "copying an Error must not throw");

    int lgpio_try(int code, std::string_view operation)
    {
        if (code < 0)
            throw Error(operation, code);
        return code;
    }

    // ============================================================================================
    // SPI
    // ============================================================================================

    SPIDevice::SPIDevice() noexcept : BusDevice("SPI", "lgSpiClose")
    {
    }

    SPIDevice::SPIDevice(int dev_num, int channel, int baud, int mode) : SPIDevice()
    {
        open(dev_num, channel, baud, mode);
    }

    void SPIDevice::open(int dev_num, int channel, int baud, int mode)
    {
        if (const int old = handle.exchange(-1); old >= 0)
            lgSpiClose(old);

        // Reset first so a failed open doesn't leave the previous device's limit in place.
        max_transfer = SPI_DEFAULT_MAX_TRANSFER;

        handle.store(lgpio_try(lgSpiOpen(dev_num, channel, baud, mode), "lgSpiOpen"));
        max_transfer = read_spidev_bufsiz();
    }

    void SPIDevice::assert_transfer_size(std::size_t size, const char* function) const
    {
        assert_size_in_range(size, 0, max_transfer, function);
    }

    void SPIDevice::write_byte(std::uint8_t byte)
    {
        assert_open();
        lgpio_try(lgSpiWrite(get_handle(), as_chars(&byte), 1), "lgSpiWrite");
    }

    void SPIDevice::write_bytes(std::span<const std::uint8_t> payload)
    {
        assert_open();
        assert_transfer_size(payload.size(), "SPIDevice::write_bytes");

        // lgpio rejects a zero-length transfer, so an empty payload is a no-op here.
        if (payload.empty())
            return;

        lgpio_try(
            lgSpiWrite(get_handle(), as_chars(payload.data()), static_cast<int>(payload.size())),
            "lgSpiWrite");
    }

    void SPIDevice::write_bytes_chunked(std::span<const std::uint8_t> payload)
    {
        assert_open();

        const int fd = get_handle();
        for (std::size_t offset = 0; offset < payload.size(); offset += max_transfer)
        {
            const std::size_t chunk_size = std::min(max_transfer, payload.size() - offset);
            lgpio_try(
                lgSpiWrite(fd, as_chars(payload.data() + offset), static_cast<int>(chunk_size)),
                "lgSpiWrite");
        }
    }

    void SPIDevice::read_bytes(std::span<std::uint8_t> out)
    {
        assert_open();
        assert_transfer_size(out.size(), "SPIDevice::read_bytes");

        // lgpio rejects a zero-length transfer, so an empty span is a no-op here.
        if (out.empty())
            return;

        lgpio_try(lgSpiRead(get_handle(), as_chars(out.data()), static_cast<int>(out.size())),
                  "lgSpiRead");
    }

    std::vector<std::uint8_t> SPIDevice::read_bytes(std::size_t count)
    {
        // Checked before allocating, so an absurd count throws instead of trying to reserve.
        assert_open();
        assert_transfer_size(count, "SPIDevice::read_bytes");

        std::vector<std::uint8_t> data(count);
        read_bytes(std::span<std::uint8_t>(data));
        return data;
    }

    void SPIDevice::xfer(std::span<const std::uint8_t> tx, std::span<std::uint8_t> rx)
    {
        assert_open();
        if (tx.size() != rx.size())
            throw std::invalid_argument("SPIDevice::xfer: tx and rx must be the same size (tx " +
                                        std::to_string(tx.size()) + ", rx " +
                                        std::to_string(rx.size()) + ")");

        assert_transfer_size(tx.size(), "SPIDevice::xfer");
        if (tx.empty())
            return;

        lgpio_try(lgSpiXfer(get_handle(), as_chars(tx.data()), as_chars(rx.data()),
                            static_cast<int>(tx.size())),
                  "lgSpiXfer");
    }

    std::vector<std::uint8_t> SPIDevice::xfer(std::span<const std::uint8_t> payload)
    {
        assert_open();
        assert_transfer_size(payload.size(), "SPIDevice::xfer");

        std::vector<std::uint8_t> data(payload.size());
        xfer(payload, std::span<std::uint8_t>(data));
        return data;
    }

    // ============================================================================================
    // I2C
    // ============================================================================================

    I2CDevice::I2CDevice() noexcept : BusDevice("I2C", "lgI2cClose")
    {
    }

    I2CDevice::I2CDevice(int dev_num, int dev_addr) : I2CDevice()
    {
        open(dev_num, dev_addr);
    }

    void I2CDevice::open(int dev_num, int dev_addr)
    {
        if (const int old = handle.exchange(-1); old >= 0)
            lgI2cClose(old);

        handle.store(lgpio_try(lgI2cOpen(dev_num, dev_addr, 0), "lgI2cOpen"));
    }

    void I2CDevice::smb_write_byte(int reg, std::uint8_t byte)
    {
        assert_open();
        lgpio_try(lgI2cWriteByteData(get_handle(), reg, byte), "lgI2cWriteByteData");
    }

    void I2CDevice::smb_write_byte(std::uint8_t byte)
    {
        assert_open();
        lgpio_try(lgI2cWriteByte(get_handle(), byte), "lgI2cWriteByte");
    }

    void I2CDevice::smb_write_word(int reg, std::uint16_t word, Endian endian)
    {
        assert_open();
        if (endian == Endian::Big)
            word = swap_bytes(word);

        lgpio_try(lgI2cWriteWordData(get_handle(), reg, word), "lgI2cWriteWordData");
    }

    void I2CDevice::smb_write_bytes(int reg, std::span<const std::uint8_t> payload)
    {
        assert_open();
        assert_size_in_range(payload.size(), 1, I2C_BLOCK_MAX, "I2CDevice::smb_write_bytes");

        lgpio_try(lgI2cWriteBlockData(get_handle(), reg, as_chars(payload.data()),
                                      static_cast<int>(payload.size())),
                  "lgI2cWriteBlockData");
    }

    void I2CDevice::raw_write_bytes(int reg, std::span<const std::uint8_t> payload)
    {
        assert_open();
        assert_size_in_range(payload.size(), 1, I2C_BLOCK_MAX, "I2CDevice::raw_write_bytes");

        lgpio_try(lgI2cWriteI2CBlockData(get_handle(), reg, as_chars(payload.data()),
                                         static_cast<int>(payload.size())),
                  "lgI2cWriteI2CBlockData");
    }

    void I2CDevice::raw_write_bytes(std::span<const std::uint8_t> payload)
    {
        assert_open();
        assert_size_in_range(payload.size(), 1, I2C_DEVICE_MAX, "I2CDevice::raw_write_bytes");

        lgpio_try(lgI2cWriteDevice(get_handle(), as_chars(payload.data()),
                                   static_cast<int>(payload.size())),
                  "lgI2cWriteDevice");
    }

    std::uint8_t I2CDevice::smb_read_byte(int reg)
    {
        assert_open();
        return static_cast<std::uint8_t>(
            lgpio_try(lgI2cReadByteData(get_handle(), reg), "lgI2cReadByteData"));
    }

    std::uint16_t I2CDevice::smb_read_word(int reg, Endian endian)
    {
        assert_open();
        auto word = static_cast<std::uint16_t>(
            lgpio_try(lgI2cReadWordData(get_handle(), reg), "lgI2cReadWordData"));

        return endian == Endian::Big ? swap_bytes(word) : word;
    }

    std::size_t I2CDevice::smb_read_bytes(int reg, std::span<std::uint8_t> out)
    {
        assert_open();

        // The device picks the length and lgpio copies that many bytes in without being told
        // the buffer size, so anything shorter than the protocol maximum could be overrun.
        if (out.size() < I2C_BLOCK_MAX)
            throw std::length_error("I2CDevice::smb_read_bytes: buffer is " +
                                    std::to_string(out.size()) + " bytes, needs at least " +
                                    std::to_string(I2C_BLOCK_MAX));

        const int count = lgpio_try(lgI2cReadBlockData(get_handle(), reg, as_chars(out.data())),
                                    "lgI2cReadBlockData");

        return std::min<std::size_t>(static_cast<std::size_t>(count), I2C_BLOCK_MAX);
    }

    std::vector<std::uint8_t> I2CDevice::smb_read_bytes(int reg)
    {
        std::array<std::uint8_t, I2C_BLOCK_MAX> buffer{};
        const std::size_t count = smb_read_bytes(reg, buffer);

        return std::vector<std::uint8_t>(buffer.begin(),
                                         buffer.begin() + static_cast<std::ptrdiff_t>(count));
    }

    std::size_t I2CDevice::raw_read_bytes(int reg, std::span<std::uint8_t> out)
    {
        assert_open();
        assert_size_in_range(out.size(), 1, I2C_BLOCK_MAX, "I2CDevice::raw_read_bytes");

        const int received =
            lgpio_try(lgI2cReadI2CBlockData(get_handle(), reg, as_chars(out.data()),
                                            static_cast<int>(out.size())),
                      "lgI2cReadI2CBlockData");

        return std::min<std::size_t>(static_cast<std::size_t>(received), out.size());
    }

    std::vector<std::uint8_t> I2CDevice::raw_read_bytes(int reg, std::size_t count)
    {
        assert_open();
        assert_size_in_range(count, 1, I2C_BLOCK_MAX, "I2CDevice::raw_read_bytes");

        std::vector<std::uint8_t> data(count);
        const std::size_t received = raw_read_bytes(reg, std::span<std::uint8_t>(data));
        data.resize(received);
        return data;
    }

    std::size_t I2CDevice::raw_read_bytes(std::span<std::uint8_t> out)
    {
        assert_open();
        assert_size_in_range(out.size(), 1, I2C_DEVICE_MAX, "I2CDevice::raw_read_bytes");

        const int received = lgpio_try(
            lgI2cReadDevice(get_handle(), as_chars(out.data()), static_cast<int>(out.size())),
            "lgI2cReadDevice");

        return std::min<std::size_t>(static_cast<std::size_t>(received), out.size());
    }

    std::vector<std::uint8_t> I2CDevice::raw_read_bytes(std::size_t count)
    {
        assert_open();
        assert_size_in_range(count, 1, I2C_DEVICE_MAX, "I2CDevice::raw_read_bytes");

        std::vector<std::uint8_t> data(count);
        const std::size_t received = raw_read_bytes(std::span<std::uint8_t>(data));
        data.resize(received);
        return data;
    }

    // ============================================================================================
    // Pin
    // ============================================================================================

    std::chrono::microseconds Pin::get_debounce() const noexcept
    {
        return std::chrono::microseconds(debounce_us.load());
    }

    void Pin::assert_usable(const char* action, PinMode required) const
    {
        chip.assert_open();

        const PinMode current = mode.load();
        if (current == PinMode::Unconfigured)
            throw std::logic_error(std::string("can't ") + action + " GPIO" +
                                   std::to_string(number) + ": pin is not configured");

        // config_isr() installs the callback before it claims the line. Touching the pin in
        // that window would make lgpio claim it as a plain input (lgGpioRead does that for any
        // unclaimed line), fighting the claim that is in progress.
        if (current == PinMode::Claiming)
            throw std::logic_error(std::string("can't ") + action + " GPIO" +
                                   std::to_string(number) +
                                   ": pin is being configured on another thread");

        if (required != PinMode::Unconfigured && current != required)
            throw std::logic_error(std::string("can't ") + action + " GPIO" +
                                   std::to_string(number) + ": pin is configured as " +
                                   mode_name(current) + ", not " + mode_name(required));
    }

    // Both hold io_mtx shared from the mode check to the end of the lgpio call. A
    // reconfiguration marks the pin Unconfigured and then waits for io_mtx exclusively before
    // it frees the line, so a call that passed its check finishes first, and a call that
    // starts afterwards sees Unconfigured (or Claiming) and throws.
    //
    // The first assert_usable() is only a fast way out: it keeps calls that are going to be
    // refused from taking io_mtx at all. libstdc++'s shared_mutex lets new shared lockers in
    // ahead of a waiting exclusive one, so a busy loop of refused calls could otherwise hold
    // a reconfiguration up. The check under the lock is the one that counts.
    bool Pin::read() const
    {
        assert_usable("read");
        std::shared_lock io_lock(io_mtx);
        assert_usable("read");
        return lgpio_try(lgGpioRead(chip.get_handle(), number), "lgGpioRead") != 0;
    }

    void Pin::write(bool high)
    {
        assert_usable("write", PinMode::Output);
        std::shared_lock io_lock(io_mtx);
        assert_usable("write", PinMode::Output);
        lgpio_try(lgGpioWrite(chip.get_handle(), number, high ? LG_HIGH : LG_LOW), "lgGpioWrite");
    }

    void Pin::free()
    {
        chip.free_pin(number);
    }

    std::string Pin::info() const
    {
        chip.assert_open();

        lgLineInfo_t line{};
        lgpio_try(lgGpioGetLineInfo(chip.get_handle(), number, &line), "lgGpioGetLineInfo");

        const std::uint32_t flags = line.lFlags;
        const auto has = [flags](std::uint32_t flag) { return (flags & flag) != 0; };

        const PinMode current = mode.load();
        std::string text;
        text.reserve(200);

        text += "GPIO" + std::to_string(number) + " (\"" + from_fixed(line.name) + "\"): mode " +
                mode_name(current);
        if (current == PinMode::ISR)
            text += ", debounce " + std::to_string(debounce_us.load()) + " us";

        text += " | kernel: ";
        if (has(LG_GPIO_IS_KERNEL))
        {
            const std::string user = from_fixed(line.user);
            text += user.empty() ? "in use" : "in use by \"" + user + "\"";
        }
        else
        {
            text += "free";
        }

        if (has(LG_GPIO_IS_OUTPUT))
        {
            text += ", output";
            if (has(LG_GPIO_IS_OPEN_DRAIN))
                text += ", open-drain";
            else if (has(LG_GPIO_IS_OPEN_SOURCE))
                text += ", open-source";
            else
                text += ", push-pull";
        }
        else if (has(LG_GPIO_IS_INPUT))
        {
            text += ", input";
            const bool rising = has(LG_GPIO_IS_RISING_EDGE);
            const bool falling = has(LG_GPIO_IS_FALLING_EDGE);
            if (rising && falling)
                text += ", edges both";
            else if (rising)
                text += ", edges rising";
            else if (falling)
                text += ", edges falling";
        }
        else
        {
            text += ", direction not reported";
        }

        if (has(LG_GPIO_IS_PULL_UP))
            text += ", bias pull-up";
        else if (has(LG_GPIO_IS_PULL_DOWN))
            text += ", bias pull-down";
        else if (has(LG_GPIO_IS_PULL_NONE))
            text += ", bias disabled";
        else
            text += ", bias not reported";

        text += has(LG_GPIO_IS_ACTIVE_LOW) ? ", active-low" : ", active-high";

        if (has(LG_GPIO_IS_REALTIME_CLOCK))
            text += ", realtime timestamps";

        return text;
    }

    // ============================================================================================
    // GPIOChip
    // ============================================================================================

    GPIOChip::GPIOChip(int dev_num)
    {
        open(dev_num);
    }

    GPIOChip::GPIOChip(std::string_view label)
    {
        open_by_label(label);
    }

    GPIOChip::~GPIOChip()
    {
        if (tl_in_isr)
        {
            std::fputs("lgpio: GPIOChip destroyed from inside an ISR; terminating\n", stderr);
            std::terminate();
        }

        std::lock_guard lock(chip_mtx);
        close_locked();
    }

    void GPIOChip::assert_not_in_isr(const char* action)
    {
        if (tl_in_isr)
            throw std::logic_error(std::string("GPIOChip::") + action +
                                   " can't be called from inside an ISR");
    }

    void GPIOChip::assert_open() const
    {
        if (handle.load() < 0)
            throw std::logic_error("GPIO chip is not open");
    }

    void GPIOChip::open(int dev_num)
    {
        assert_not_in_isr("open");
        std::lock_guard lock(chip_mtx);
        open_locked(dev_num);
    }

    void GPIOChip::open_by_label(std::string_view label)
    {
        assert_not_in_isr("open_by_label");

        // gpiochip numbers are small; 64 is far more than any Pi has.
        for (int dev_num = 0; dev_num < 64; ++dev_num)
        {
            std::string chip_label;
            if (read_chip_label(dev_num, chip_label) && chip_label == label)
            {
                std::lock_guard lock(chip_mtx);
                open_locked(dev_num);
                return;
            }
        }

        throw std::runtime_error("no gpiochip has the label \"" + std::string(label) + "\"");
    }

    void GPIOChip::open_locked(int dev_num)
    {
        close_locked();

        const int new_handle = lgpio_try(lgGpiochipOpen(dev_num), "lgGpiochipOpen");

        lgChipInfo_t chip_info{};
        if (const int rc = lgGpioGetChipInfo(new_handle, &chip_info); rc < 0)
        {
            lgGpiochipClose(new_handle);
            lgpio_try(rc, "lgGpioGetChipInfo");
        }

        // Build every Pin before committing, so a bad_alloc leaves the chip closed rather than
        // half-open.
        std::vector<std::unique_ptr<Pin>> new_pins;
        try
        {
            new_pins.reserve(chip_info.lines);
            for (std::uint32_t line = 0; line < chip_info.lines; ++line)
                new_pins.push_back(std::unique_ptr<Pin>(new Pin(*this, static_cast<int>(line))));
        }
        catch (...)
        {
            lgGpiochipClose(new_handle);
            throw;
        }

        pins = std::move(new_pins);
        line_count.store(static_cast<int>(pins.size()));
        chip_number.store(dev_num);
        handle.store(new_handle);
    }

    void GPIOChip::close()
    {
        assert_not_in_isr("close");
        std::lock_guard lock(chip_mtx);
        lgpio_try(close_locked(), "lgGpiochipClose");
    }

    int GPIOChip::close_locked() noexcept
    {
        const int old_handle = handle.load();
        if (old_handle < 0)
            return 0;

        // 1. Disarm every pin. Locking isr_mtx waits for any callback that's running right
        //    now; once a pin is Unconfigured, later trampoline calls for it return immediately
        //    without touching the callback.
        for (auto& pin : pins)
        {
            std::lock_guard isr_lock(pin->isr_mtx);
            pin->mode = PinMode::Unconfigured;
        }

        // 2. Close the chip. lgpio stops this chip's alerts, sleeps 100 ms to let its alert
        //    thread finish with them, and releases every line.
        handle.store(-1);
        const int rc = lgGpiochipClose(old_handle);
        chip_number.store(-1);
        line_count.store(0);

        // 3. Only now is it safe to destroy the Pins (and their callbacks): lgpio no longer
        //    calls the trampoline with pointers to them.
        pins.clear();

        return rc;
    }

    std::string GPIOChip::info() const
    {
        // Takes chip_mtx because it walks `pins`, so it can't run on the alert thread.
        assert_not_in_isr("info");
        std::lock_guard lock(chip_mtx);
        assert_open();

        lgChipInfo_t chip_info{};
        lgpio_try(lgGpioGetChipInfo(handle.load(), &chip_info), "lgGpioGetChipInfo");

        const auto configured = std::count_if(pins.begin(), pins.end(),
                                              [](const auto& pin) { return pin->is_configured(); });

        return "gpiochip" + std::to_string(chip_number.load()) + ": label \"" +
               from_fixed(chip_info.label) + "\", name \"" + from_fixed(chip_info.name) + "\", " +
               std::to_string(chip_info.lines) + " lines, " + std::to_string(configured) +
               " configured here";
    }

    Pin& GPIOChip::pin_at_locked(int bcm_pin)
    {
        assert_open();
        if (bcm_pin < 0 || static_cast<std::size_t>(bcm_pin) >= pins.size())
            throw std::out_of_range("GPIO" + std::to_string(bcm_pin) +
                                    " is not a line on gpiochip" +
                                    std::to_string(chip_number.load()) + " (valid: 0-" +
                                    std::to_string(pins.size() - 1) + ")");

        return *pins[static_cast<std::size_t>(bcm_pin)];
    }

    void GPIOChip::wait_for_io(Pin& pin)
    {
        std::lock_guard io_lock(pin.io_mtx);
    }

    void GPIOChip::release_locked(Pin& pin)
    {
        if (pin.mode.load() == PinMode::Unconfigured)
            return;

        // 1. Disarm. From here on Pin::read()/write() throw, and a late trampoline call just
        //    returns. Locking isr_mtx waits for a callback that's still running. The
        //    trampoline stays registered with lgpio on purpose: clearing it while lgpio's alert
        //    thread might be about to call it would be a race inside lgpio.
        {
            std::lock_guard isr_lock(pin.isr_mtx);
            pin.mode = PinMode::Unconfigured;
            pin.isr = ISRCallback{};
        }
        pin.debounce_us = 0;

        // 2. Wait for a read() or write() that passed its mode check before step 1. Done
        //    after isr_mtx is released: a callback still running on this pin may itself be
        //    reading the pin.
        wait_for_io(pin);

        // 3. Free the line. For an ISR pin this stops lgpio delivering alerts, and lgpio waits
        //    briefly for its alert thread to let go of the line.
        //
        //    This is also what makes reconfiguration work at all. lgpio's claim functions
        //    return success without doing anything if the line is already in the mode being
        //    requested, so claiming an input that is already an input would silently keep the
        //    old pull resistor setting. Freeing first forces a real claim.
        lgpio_try(lgGpioFree(handle.load(), pin.number), "lgGpioFree");
    }

    Pin& GPIOChip::config_input(int bcm_pin, PullUpDown pud)
    {
        assert_not_in_isr("config_input");
        const int flags = pud_to_flags(pud);

        std::lock_guard lock(chip_mtx);
        Pin& pin = pin_at_locked(bcm_pin);
        release_locked(pin);

        lgpio_try(lgGpioClaimInput(handle.load(), flags, bcm_pin), "lgGpioClaimInput");
        pin.mode = PinMode::Input;
        return pin;
    }

    Pin& GPIOChip::config_output(int bcm_pin, bool initial_high)
    {
        assert_not_in_isr("config_output");

        const int level = initial_high ? LG_HIGH : LG_LOW;

        std::lock_guard lock(chip_mtx);
        Pin& pin = pin_at_locked(bcm_pin);

        if (pin.mode.load() == PinMode::Output)
        {
            // Already an output. lgpio would ignore a new claim (including its level), and
            // releasing first would let go of the line for a moment, so just set the level.
            // Unconfigured while we do it, so Pin::read()/write() stay out like they would
            // for any other reconfiguration.
            pin.mode = PinMode::Unconfigured;
            wait_for_io(pin);

            if (const int rc = lgGpioWrite(handle.load(), bcm_pin, level); rc < 0)
            {
                // Keep lgpio in step with the Unconfigured mark before reporting the failure.
                lgGpioFree(handle.load(), bcm_pin);
                lgpio_try(rc, "lgGpioWrite");
            }
            pin.mode = PinMode::Output;
            return pin;
        }

        release_locked(pin);

        lgpio_try(lgGpioClaimOutput(handle.load(), 0, bcm_pin, level), "lgGpioClaimOutput");
        pin.mode = PinMode::Output;
        return pin;
    }

    Pin& GPIOChip::config_isr(int bcm_pin, ISRCallback isr, Edge edge, PullUpDown pud,
                              std::chrono::nanoseconds debounce)
    {
        assert_not_in_isr("config_isr");

        // Check every argument before touching the pin, so a bad argument leaves it as it was.
        const bool has_callback =
            std::visit(Overloaded{
                           [](const ISRCallbackBasic& fn) { return static_cast<bool>(fn); },
                           [](const ISRCallbackFull& fn) { return static_cast<bool>(fn); },
                           [](const detail::ISRRawBasic& raw) { return raw.fn != nullptr; },
                           [](const detail::ISRRawFull& raw) { return raw.fn != nullptr; },
                       },
                       isr);
        if (!has_callback)
            throw std::invalid_argument("config_isr: the ISR callback is empty or null");

        const auto debounce_micros = std::chrono::ceil<std::chrono::microseconds>(debounce).count();
        if (debounce_micros < 0 || debounce_micros > LG_MAX_MICS_DEBOUNCE)
            throw std::out_of_range("config_isr: debounce must be 0-" +
                                    std::to_string(LG_MAX_MICS_DEBOUNCE) + " us, got " +
                                    std::to_string(debounce_micros) + " us");

        const int lflags = pud_to_flags(pud);
        const int eflags = edge_to_flags(edge);

        std::lock_guard lock(chip_mtx);
        Pin& pin = pin_at_locked(bcm_pin);
        release_locked(pin);

        // Install the callback before claiming the alert, so an edge that arrives the instant
        // the claim succeeds isn't dropped by the trampoline. Claiming rather than ISR: the
        // trampoline accepts alerts in this state, but Pin::read()/write() refuse the pin, so
        // another thread can't make lgpio claim the line as an input mid-claim.
        {
            std::lock_guard isr_lock(pin.isr_mtx);
            pin.isr = std::move(isr);
            pin.debounce_us = debounce_micros;
            pin.mode = PinMode::Claiming;
        }

        try
        {
            // lgpio remembers debounce per line even after it's freed, so always set it. It
            // has to be in place before the claim: claiming is what builds lgpio's alert
            // record, and the record takes its debounce from the line's current setting.
            lgpio_try(lgGpioSetDebounce(handle.load(), bcm_pin, static_cast<int>(debounce_micros)),
                      "lgGpioSetDebounce");
            lgpio_try(lgGpioSetAlertsFunc(handle.load(), bcm_pin, &isr_trampoline, &pin),
                      "lgGpioSetAlertsFunc");
            lgpio_try(lgGpioClaimAlert(handle.load(), lflags, eflags, bcm_pin, -1),
                      "lgGpioClaimAlert");
        }
        catch (...)
        {
            std::lock_guard isr_lock(pin.isr_mtx);
            pin.mode = PinMode::Unconfigured;
            pin.isr = ISRCallback{};
            pin.debounce_us = 0;
            throw;
        }

        // The line is claimed; promote it out of the transient state. A plain store is enough:
        // the trampoline treats Claiming and ISR alike, so there is no window to protect, and
        // taking isr_mtx here would block on a callback that may already be running.
        pin.mode = PinMode::ISR;
        return pin;
    }

    Pin& GPIOChip::config_isr(int bcm_pin, ISRFuncBasic isr, void* userdata, Edge edge,
                              PullUpDown pud, std::chrono::nanoseconds debounce)
    {
        // Delegates so that all the validation and the claim sequence live in one place.
        return config_isr(bcm_pin, ISRCallback{detail::ISRRawBasic{isr, userdata}}, edge, pud,
                          debounce);
    }

    Pin& GPIOChip::config_isr(int bcm_pin, ISRFuncFull isr, void* userdata, Edge edge,
                              PullUpDown pud, std::chrono::nanoseconds debounce)
    {
        return config_isr(bcm_pin, ISRCallback{detail::ISRRawFull{isr, userdata}}, edge, pud,
                          debounce);
    }

    void GPIOChip::free_pin(int bcm_pin)
    {
        assert_not_in_isr("free_pin");

        std::lock_guard lock(chip_mtx);
        release_locked(pin_at_locked(bcm_pin));
    }

    void GPIOChip::set_isr_error_handler(ISRErrorHandler handler)
    {
        std::lock_guard lock(handler_mtx);
        isr_error_handler = std::move(handler);
    }

    void GPIOChip::report_isr_error(int bcm_pin, const std::string& message) noexcept
    {
        try
        {
            // Copy the handler so it isn't called while holding handler_mtx; that lets the
            // handler itself call set_isr_error_handler() without deadlocking.
            ISRErrorHandler handler;
            {
                std::lock_guard lock(handler_mtx);
                handler = isr_error_handler;
            }

            if (handler)
                handler(bcm_pin, message);
            else
                std::fprintf(stderr, "lgpio: ISR for GPIO%d threw: %s\n", bcm_pin, message.c_str());
        }
        catch (...)
        {
            // Nothing sensible left to do; an exception must not escape into lgpio.
        }
    }

    void GPIOChip::isr_trampoline(int num_alerts, lgGpioAlert_p alerts, void* userdata) noexcept
    {
        auto* pin = static_cast<Pin*>(userdata);
        if (pin == nullptr || alerts == nullptr || num_alerts <= 0)
            return;

        const InIsrScope in_isr;

        // Held across everything below, error reporting included. free_pin(), config_*() and
        // close() all wait on this mutex before they disarm the pin, and close() only destroys
        // the Pin objects after that - so holding it here is what keeps `pin`, and the chip
        // that owns it, alive for the whole of this call. Nothing below may touch `pin` after
        // the lock is dropped.
        std::lock_guard isr_lock(pin->isr_mtx);

        // Read under the lock: release_locked() clears the callback and marks the pin
        // Unconfigured while holding it. Claiming counts as live, because config_isr()
        // installs the callback before it claims the line, so an alert can reach us before it
        // has finished promoting the pin to ISR.
        const PinMode current = pin->mode.load();
        if (current != PinMode::ISR && current != PinMode::Claiming)
            return; // the pin was freed or reconfigured; this alert is stale

        const std::span<const lgGpioAlert_t> batch(alerts, static_cast<std::size_t>(num_alerts));
        try
        {
            std::visit(Overloaded{
                           [](const ISRCallbackBasic& fn) { fn(); },
                           [&batch](const ISRCallbackFull& fn) { fn(batch); },
                           [](const detail::ISRRawBasic& raw) { raw.fn(raw.userdata); },
                           [&batch](const detail::ISRRawFull& raw) { raw.fn(batch, raw.userdata); },
                       },
                       pin->isr);
        }
        catch (const std::exception& e)
        {
            pin->chip.report_isr_error(pin->number, e.what());
        }
        catch (...)
        {
            pin->chip.report_isr_error(pin->number, "unknown exception");
        }
    }
} // namespace lgpio