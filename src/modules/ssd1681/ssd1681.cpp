#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <format>
#include <stdexcept>
#include <thread>
#include <utility>

#include "common/fmt.h"
#include "common/lgpioWrapper/lgpioWrapper.h"
#include "common/logging.h"
#include "fonts.h"
#include "ssd1681.h"

namespace ssd1681
{
    static constexpr double PI = 3.14159265358979323846;

    // Smallest multiple of `step` that is >= v (step > 0)
    static constexpr int next_multiple(int v, int step)
    {
        // integer division truncates toward zero, so negative values need their own case
        return v >= 0 ? (v + step - 1) / step * step : -((-v) / step * step);
    }

    static constexpr int DITHER_WEAK_STEP = 2;

    // the only panel size the driver supports: the RAM window and gate count sent by init are
    // fixed at 200x200, and the 90/270 rotations need a square panel
    static constexpr int PANEL_PX = 200;

    static int truncate(double v)
    {
        return static_cast<int>(std::round(v * 1000.0) / 1000.0);
    }

    //======================================
    // CONSTRUCTOR/DESTRUCTOR
    //======================================

    EPDDriver::EPDDriver() = default;
    EPDDriver::~EPDDriver() = default;

    void EPDDriver::init(int spi_bus, int spi_ch, int spi_baud, std::string_view gpio_dev_label,
                         int busy_pin, int data_command_pin, int reset_pin, int width_px_,
                         int height_px_, Rotation rotation_)
    {
        if (is_configured)
            throw std::logic_error("EPD already configured");

        if (width_px_ != PANEL_PX || height_px_ != PANEL_PX)
            throw std::invalid_argument(std::format("unsupported panel size {}x{} (only {}x{})",
                                                    width_px_, height_px_, PANEL_PX, PANEL_PX));

        width_px = width_px_;
        height_px = height_px_;
        rotation = rotation_;
        sleeping = false;
        display_buffer =
            std::vector<std::vector<std::uint8_t>>(height_px, std::vector<std::uint8_t>(width_px));
        fill(Color::White);

        // initialize GPIO
        try
        {
            spi_dev.open(spi_bus, spi_ch, spi_baud);
        }
        catch (...)
        {
            throw std::runtime_error(std::format("failed to configure SPI{}.{} ({})", spi_bus,
                                                 spi_ch, pitar::fmt::ex_what()));
        }

        try
        {
            gpio_chip.open_by_label(gpio_dev_label);
        }
        catch (...)
        {
            std::string err = std::format("failed to open GPIO chip {} ({})", gpio_dev_label,
                                          pitar::fmt::ex_what());
            pitar::fmt::str_join(err, teardown_io());
            throw std::runtime_error(err);
        }

        try
        {
            pin_busy = &gpio_chip.config_input(busy_pin, lgpio::PullUpDown::Pulldown);
            // set control pins' output latches HIGH (SSD1681 responds to logic LOW)
            pin_dc = &gpio_chip.config_output(data_command_pin, true);
            pin_res = &gpio_chip.config_output(reset_pin, true);
        }
        catch (...)
        {
            std::string err =
                std::format("failed to configure GPIO pin ({})", pitar::fmt::ex_what());
            pitar::fmt::str_join(err, teardown_io());
            throw std::runtime_error(err);
        }

        delay_one_ms(); // wait for SSD1681 to initialize

        try
        {
            full_reset();
        }
        catch (...)
        {
            std::string err =
                std::format("full_reset() failed ({}) - aborting", pitar::fmt::ex_what());
            pitar::fmt::str_join(err, teardown_io());
            throw std::runtime_error(err);
        }

        is_configured = true;
    }

    std::string EPDDriver::teardown_io() noexcept
    {
        try
        {
            std::string err;

            try
            {
                spi_dev.close();
            }
            catch (...)
            {
                err = std::format("failed to close SPI device ({})", pitar::fmt::ex_what());
            }

            auto try_close_pin = [&err](lgpio::GPIOChip::Pin*& pin) {
                if (pin)
                {
                    try
                    {
                        pin->free();
                    }
                    catch (...)
                    {
                        pitar::fmt::str_join(err, std::format("failed to free pin {} ({})",
                                                              pin->get_bcm_number(),
                                                              pitar::fmt::ex_what()));
                    }
                    // the chip is closed below either way, so the pin can't be used again
                    pin = nullptr;
                }
            };

            try_close_pin(pin_res);
            try_close_pin(pin_dc);
            try_close_pin(pin_busy);

            try
            {
                gpio_chip.close();
            }
            catch (...)
            {
                pitar::fmt::str_join(
                    err, std::format("failed to close GPIO chip ({})", pitar::fmt::ex_what()));
            }

            return err;
        }
        catch (...)
        {
            return std::format("teardown_io failed ({})", pitar::fmt::ex_what());
        }
    }

    void EPDDriver::teardown(bool clear_display)
    {
        if (!is_configured)
            return;

        std::string err;
        if (clear_display)
        {
            fill(Color::White);
            try
            {
                display();
            }
            catch (...)
            {
                err = std::format("failed to clear display ({})", pitar::fmt::ex_what());
            }
        }

        if (!sleeping)
        {
            try
            {
                deepsleep();
            }
            catch (...)
            {
                pitar::fmt::str_join(err, pitar::fmt::ex_what());
            }
        }

        is_configured = false;

        // call teardown_io() and save any error
        pitar::fmt::str_join(err, teardown_io());

        if (!err.empty())
            throw std::runtime_error(err);
    }

    //======================================
    // LOW-LEVEL GPIO/SPI/TIMERS
    //======================================

    void EPDDriver::delay_one_ms()
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }

    void EPDDriver::wait_busy(std::chrono::milliseconds timeout)
    {
        auto start = std::chrono::steady_clock::now();

        for (;;)
        {
            if (!pin_busy->read())
                return;

            if (std::chrono::steady_clock::now() - start >= timeout)
                throw std::runtime_error("EPD timed out");

            std::this_thread::sleep_for(BUSY_POLL_PERIOD);
        }
    }

    void EPDDriver::cmd(const std::uint8_t command)
    {
        pin_dc->write(false); // DC LOW = command mode

        try
        {
            spi_dev.write_byte(command);
        }
        catch (...)
        {
            std::string err =
                std::format("failed to send command 0x{:X} ({})", command, pitar::fmt::ex_what());
            // leave DC in data mode, as a successful command would
            try
            {
                pin_dc->write(true);
            }
            catch (...)
            {
                pitar::fmt::str_join(
                    err, std::format("failed to restore DC ({})", pitar::fmt::ex_what()));
            }
            throw std::runtime_error(err);
        }

        pin_dc->write(true);
    }

    void EPDDriver::data(const std::uint8_t payload)
    {
        try
        {
            spi_dev.write_byte(payload);
        }
        catch (...)
        {
            throw std::runtime_error(std::format("failed to send data byte 0x{:X} ({})", payload,
                                                 pitar::fmt::ex_what()));
        }
    }

    void EPDDriver::data(std::span<const std::uint8_t> payload)
    {
        try
        {
            spi_dev.write_bytes_chunked(payload);
        }
        catch (...)
        {
            throw std::runtime_error(std::format("failed to send {} bytes of data ({})",
                                                 payload.size(), pitar::fmt::ex_what()));
        }
    }

    void EPDDriver::cmd(const std::uint8_t command, const std::uint8_t payload)
    {
        cmd(command);
        data(payload);
    }

    void EPDDriver::cmd(const std::uint8_t command, std::span<const std::uint8_t> payload)
    {
        cmd(command);
        data(payload);
    }

    void EPDDriver::cmd(const std::uint8_t command, std::initializer_list<std::uint8_t> payload)
    {
        cmd(command);
        data(payload);
    }

    //======================================
    // SSD1681 INITIALIZATION
    //======================================

    void EPDDriver::hw_reset()
    {
        pin_res->write(false);
        delay_one_ms();
        pin_res->write(true);
        delay_one_ms();

        wait_busy(CMD_TIMEOUT);
    }

    void EPDDriver::full_reset()
    {
        sleeping = false;

        try
        {
            // Set Initial Configuration
            hw_reset(); // send hardware reset (toggle RES)
            cmd(0x12);
            wait_busy(CMD_TIMEOUT);              // SW reset
            cmd(0x01, {0xC7, 0x00, 0x01});       // Driver Output Control
            cmd(0x11, 0x01);                     // Data Entry mode –Y decrement, X increment
            cmd(0x44, {0x00, 0x18});             // Set RAM X - address Start / End position
            cmd(0x45, {0xC7, 0x00, 0x00, 0x00}); // Set RAM Y - address Start / End position
            cmd(0x3C, 0x05);                     // Border Waveform Control
            cmd(0x18, 0x80);                     // Temperature Sensor Control
            reset_ram_pos();                     // Set RAM X/Y addresses to 0
            cmd(0x22, 0xF8);                     // Display Update Control 2
            cmd(0x20);
            wait_busy(CMD_TIMEOUT); // Activate Display Update Sequence
        }
        catch (...)
        {
            throw std::runtime_error(std::format("full_reset failed ({})", pitar::fmt::ex_what()));
        }
    }

    void EPDDriver::reset_ram_pos()
    {
        try
        {
            cmd(0x4E, 0x00);         // Set RAM X-Addr Counter to 0
            cmd(0x4F, {0xC7, 0x00}); // Set RAM Y-Addr Counter to 0
        }
        catch (...)
        {
            throw std::runtime_error(
                std::format("reset_ram_pos failed ({})", pitar::fmt::ex_what()));
        }
    }

    void EPDDriver::deepsleep()
    {
        try
        {
            std::string err;

            cmd(0x22, 0x83); // Display Update Control 2
            cmd(0x20);
            try
            {
                wait_busy(CMD_TIMEOUT); // Activate Display Update Sequence
            }
            catch (...)
            {
                err = pitar::fmt::ex_what();
                std::this_thread::sleep_for(CMD_TIMEOUT); // wait a little longer
            }
            cmd(0x10, 0x01); // deep sleep

            sleeping = true;

            if (!err.empty())
                throw std::runtime_error(err);
        }
        catch (...)
        {
            throw std::runtime_error(std::format("deepsleep failed ({})", pitar::fmt::ex_what()));
        }
    }

    bool EPDDriver::is_initialized() const
    {
        return is_configured;
    }

    int EPDDriver::width() const
    {
        return width_px;
    }

    int EPDDriver::height() const
    {
        return height_px;
    }

    int EPDDriver::center_x() const
    {
        return width_px / 2;
    }

    int EPDDriver::center_y() const
    {
        return height_px / 2;
    }

    //======================================
    // PAINTING TO DISPLAY BUFFER AND
    // WRITING IMAGE TO SSD1681
    //======================================

    std::vector<std::uint8_t> EPDDriver::get_packed_buffer()
    {
        std::vector<std::uint8_t> packed(width_px * height_px / 8);

        // Bit-pack the buffer, using get_translated_pixel to get a pixel from the
        // display buffer (accounting for rotation)
        auto pack_buffer = [this, &packed](auto get_translated_pixel) {
            int packed_idx = 0;
            for (int y = 0; y < height_px; ++y)
            {
                int val = 0;
                int bit_idx = 0;
                for (int x = 0; x < width_px; ++x)
                {
                    const int pixel = get_translated_pixel(x, y);
                    val |= pixel << (7 - bit_idx);
                    bit_idx++;
                    if (bit_idx > 7)
                    {
                        // pack the byte
                        packed[packed_idx] = val;
                        packed_idx++;
                        val = 0;
                        bit_idx = 0;
                    }
                }
                if (bit_idx)
                {
                    packed[packed_idx] = val;
                    packed_idx++;
                }
            }
        };

        // pass a lambda to pack_buffer that can translate raw (x, y) -> rotated (x,
        // y)
        switch (rotation)
        {
        case Rotation::Rotate_90:
            pack_buffer([&](int x, int y) { return display_buffer[x][height_px - y - 1]; });
            break;
        case Rotation::Rotate_180:
            pack_buffer(
                [&](int x, int y) { return display_buffer[height_px - y - 1][width_px - x - 1]; });
            break;
        case Rotation::Rotate_270:
            pack_buffer([&](int x, int y) { return display_buffer[width_px - x - 1][y]; });
            break;
        case Rotation::Rotate_None:
            pack_buffer([&](int x, int y) { return display_buffer[y][x]; });
            break;
        }

        return packed;
    }

    void EPDDriver::display_partial(bool sleep_after,
                                    std::optional<std::chrono::milliseconds> timeout)
    {
        pitar::logging::DebugTimer dbg_timer;

        // create a bit-packed buffer to send to the SSD1681
        auto packed = get_packed_buffer();

        full_reset();    // come out of deep sleep
        cmd(0x3C, 0x80); // Border Waveform Control - hold at VCOM
        reset_ram_pos();
        cmd(0x24, packed); // fill black RAM
        cmd(0x22, 0xFC);   // Display Update Control 2
        cmd(0x20);
        wait_busy(timeout.value_or(DISPLAY_TIMEOUT)); // Activate Display Update Sequence
        reset_ram_pos();
        cmd(0x26, packed); // fill red RAM

        if (sleep_after)
            deepsleep();

        dbg_timer.stop();
    }

    void EPDDriver::display(bool partial, bool sleep_after,
                            std::optional<std::chrono::milliseconds> timeout)
    {
        if (!is_configured)
            throw std::runtime_error("EPD is not configured");

        auto display_timeout = timeout.value_or(DISPLAY_TIMEOUT);

        if (partial)
            return display_partial(sleep_after, display_timeout);

        pitar::logging::DebugTimer dbg_timer;

        // create a bit-packed buffer to send to the SSD1681
        auto packed = get_packed_buffer();

        full_reset(); // come out of deep sleep
        reset_ram_pos();
        cmd(0x26, packed); // fill red RAM
        reset_ram_pos();
        cmd(0x24, packed); // fill black RAM
        cmd(0x22, 0xF4);   // Display Update Control 2
        cmd(0x20);
        wait_busy(display_timeout); // Activate Display Update Sequence

        if (sleep_after)
            deepsleep();

        dbg_timer.stop();
    }

    int EPDDriver::clamp_x(const int x)
    {
        return std::clamp(x, 0, width_px - 1);
    }

    int EPDDriver::clamp_y(const int y)
    {
        return std::clamp(y, 0, height_px - 1);
    }

    void EPDDriver::clamp_coords(int& x, int& y)
    {
        x = clamp_x(x);
        y = clamp_y(y);
    }

    void EPDDriver::clamp_point(Point& point)
    {
        point.x = clamp_x(point.x);
        point.y = clamp_y(point.y);
    }

    bool EPDDriver::misses_panel(int x0, int y0, int x1, int y1) const
    {
        return x1 < 0 || x0 >= width_px || y1 < 0 || y0 >= height_px;
    }

    bool EPDDriver::fix_rect_coords(int& x0, int& y0, int& x1, int& y1, bool skip_bounds_checks)
    {
        // re-arrange the coordinates so the rect is drawn from top-left to
        // bottom-right
        if (x1 < x0)
            std::swap(x0, x1);
        if (y1 < y0)
            std::swap(y0, y1);

        if (!skip_bounds_checks)
        {
            // clamping a rect that lies wholly off the panel would draw it along the panel's edge
            if (misses_panel(x0, y0, x1, y1))
                return false;

            // clamp the coordinates to the display buffer's bounds
            clamp_coords(x0, y0);
            clamp_coords(x1, y1);
        }
        return true;
    }

    Point::Point(int x_, int y_) : x(x_), y(y_)
    {
    }

    Point::Point(double x_, double y_) : x(truncate(x_)), y(truncate(y_))
    {
    }

    Point Point::operator+(const Point& other) const
    {
        return Point{x + other.x, y + other.y};
    }
    Point Point::operator-(const Point& other) const
    {
        return Point{x - other.x, y - other.y};
    }

    void EPDDriver::fill(Color color)
    {
        for (auto& row : display_buffer)
            std::fill(row.begin(), row.end(), static_cast<std::uint8_t>(color));
    }

    void EPDDriver::draw_image(int x, int y, std::span<const std::span<const std::uint8_t>> image)
    {
        if (image.empty() || image[0].empty())
            return;

        const int img_w = static_cast<int>(image[0].size());
        const int img_h = static_cast<int>(image.size());

        const int img_x_off = std::max(0, -x);
        const int img_y_off = std::max(0, -y);
        const int buf_x_off = std::max(0, x);
        const int buf_y_off = std::max(0, y);

        const int copy_w = std::min(img_w - img_x_off, width_px - buf_x_off);
        const int copy_h = std::min(img_h - img_y_off, height_px - buf_y_off);
        if (copy_w <= 0 || copy_h <= 0)
            return;

        for (int i = 0; i < copy_h; ++i)
        {
            const auto src = image[i + img_y_off].begin() + img_x_off;
            std::copy(src, src + copy_w, display_buffer[i + buf_y_off].begin() + buf_x_off);
        }
    }

    void EPDDriver::draw_pixel(int x, int y, Color color, bool skip_bounds_checks)
    {
        if (skip_bounds_checks || (x >= 0 && x < width_px && y >= 0 && y < height_px))
            display_buffer[y][x] = static_cast<std::uint8_t>(color);
    }

    void EPDDriver::draw_pixel_thick(int x, int y, int inradius, Color color,
                                     bool skip_bounds_checks)
    {
        int y_min = y - inradius;
        int y_max = y + inradius;
        int x_min = x - inradius;
        int x_max = x + inradius;

        if (!skip_bounds_checks)
        {
            if (misses_panel(x_min, y_min, x_max, y_max))
                return;
            clamp_coords(x_min, y_min);
            clamp_coords(x_max, y_max);
        }

        for (int py = y_min; py <= y_max; ++py)
            for (int px = x_min; px <= x_max; ++px)
                display_buffer[py][px] = static_cast<std::uint8_t>(color);
    }

    void EPDDriver::fill_disc_even(int x, int y, int diameter, Color color, bool skip_bounds_checks)
    {
        // the four discs of diameter - 1 (fill_circle's shape) centred on the pixels around the
        // corner, merged: each pixel is tested against the nearest of the four centres
        const int half = diameter / 2;
        const int r2 = (half - 1) * (half - 1);
        for (int dy = -half; dy < half; ++dy)
            for (int dx = -half; dx < half; ++dx)
            {
                const int ax = dx < 0 ? -dx - 1 : dx;
                const int ay = dy < 0 ? -dy - 1 : dy;
                if (ax * ax + ay * ay <= r2)
                    draw_pixel(x + dx, y + dy, color, skip_bounds_checks);
            }
    }

    void EPDDriver::do_fill_circle(int cx, int cy, int xnr, int xpr, int ynr, int ypr, int r2,
                                   Color color, Dither dither)
    {
        auto fill_circle_fn = [&](const int x_start, const int y_start, auto&& color_fn,
                                  const int step = 1) {
            for (int y = y_start; y <= ypr; y += step)
                for (int x = x_start; x <= xpr; x += step)
                    if (x * x + y * y <= r2)
                        color_fn(cx + x, cy + y);
        };

        auto fill_basic_circle = [&](Color fill_color) {
            fill_circle_fn(xnr, ynr, [this, &fill_color](int buf_x, int buf_y) {
                display_buffer[buf_y][buf_x] = static_cast<std::uint8_t>(fill_color);
            });
        };

        // Fill 1 pixel in every DITHER_WEAK_STEP x DITHER_WEAK_STEP square with
        // dither color
        auto weak_dither = [&](Color bg_color, Color dither_color) {
            // start with a filled circle of the bg color
            fill_basic_circle(bg_color);

            // add dither_color spots
            fill_circle_fn(
                next_multiple(xnr, DITHER_WEAK_STEP), next_multiple(ynr, DITHER_WEAK_STEP),
                [this, &dither_color](int buf_x, int buf_y) {
                    display_buffer[buf_y][buf_x] = static_cast<std::uint8_t>(dither_color);
                },
                DITHER_WEAK_STEP);
        };

        if (dither == Dither::None)
            fill_basic_circle(color);
        else
        {
            const Color erase = color == Color::Black ? Color::White : Color::Black;

            if (dither == Dither::Light)
                weak_dither(color, erase);
            else if (dither == Dither::Medium)
                // simple checkerboard pattern
                fill_circle_fn(xnr, ynr, [this, &color, &erase](int buf_x, int buf_y) {
                    const bool x_even = buf_x % 2 == 0;
                    const bool y_even = buf_y % 2 == 0;
                    display_buffer[buf_y][buf_x] =
                        static_cast<std::uint8_t>(x_even == y_even ? color : erase);
                });
            else if (dither == Dither::Heavy)
                weak_dither(erase, color);
        }
    }

    struct RadiusBBox
    {
        int ynr;
        int ypr;
        int xnr;
        int xpr;

        RadiusBBox(int max_width, int max_height, int cx, int cy, int r, bool skip_bounds_checks)
        {
            if (!skip_bounds_checks)
            {
                ynr = std::max(-r, -cy);
                ypr = std::min(r, max_height - 1 - cy);
                xnr = std::max(-r, -cx);
                xpr = std::min(r, max_width - 1 - cx);
            }
            else
            {
                ynr = -r;
                ypr = r;
                xnr = -r;
                xpr = r;
            }
        }

        bool empty() const
        {
            return xnr > xpr || ynr > ypr;
        }
    };

    void EPDDriver::fill_circle(int cx, int cy, int r, Color color, Dither dither,
                                bool skip_bounds_checks)
    {
        auto r_bbox = RadiusBBox(width_px, height_px, cx, cy, r, skip_bounds_checks);
        if (!skip_bounds_checks && (r <= 0 || r_bbox.empty()))
            return;

        do_fill_circle(cx, cy, r_bbox.xnr, r_bbox.xpr, r_bbox.ynr, r_bbox.ypr, r * r, color,
                       dither);
    }

    void EPDDriver::do_fill_annulus(int cx, int cy, int xnr, int xpr, int ynr, int ypr,
                                    int inner_r2, int outer_r2, Color color, Dither dither)
    {
        auto fill_annulus_fn = [&](const int x_start, const int y_start, auto&& color_fn,
                                   const int step = 1) {
            for (int y = y_start; y <= ypr; y += step)
                for (int x = x_start; x <= xpr; x += step)
                {
                    const int x2y2 = x * x + y * y;
                    if (x2y2 >= inner_r2 && x2y2 <= outer_r2)
                        color_fn(cx + x, cy + y);
                }
        };

        auto fill_basic_annulus = [&](Color fill_color) {
            fill_annulus_fn(xnr, ynr, [this, &fill_color](int buf_x, int buf_y) {
                display_buffer[buf_y][buf_x] = static_cast<std::uint8_t>(fill_color);
            });
        };

        // Fill 1 pixel in every DITHER_WEAK_STEP x DITHER_WEAK_STEP square with
        // dither color
        auto weak_dither = [&](Color bg_color, Color dither_color) {
            // start with a filled circle of the bg color
            fill_basic_annulus(bg_color);

            // add dither_color spots
            fill_annulus_fn(
                next_multiple(xnr, DITHER_WEAK_STEP), next_multiple(ynr, DITHER_WEAK_STEP),
                [this, &dither_color](int buf_x, int buf_y) {
                    display_buffer[buf_y][buf_x] = static_cast<std::uint8_t>(dither_color);
                },
                DITHER_WEAK_STEP);
        };

        if (dither == Dither::None)
            fill_basic_annulus(color);
        else
        {
            const Color erase = color == Color::Black ? Color::White : Color::Black;

            if (dither == Dither::Light)
                weak_dither(color, erase);
            else if (dither == Dither::Medium)
                // simple checkerboard pattern
                fill_annulus_fn(xnr, ynr, [this, &color, &erase](int buf_x, int buf_y) {
                    const bool x_even = buf_x % 2 == 0;
                    const bool y_even = buf_y % 2 == 0;
                    display_buffer[buf_y][buf_x] =
                        static_cast<std::uint8_t>(x_even == y_even ? color : erase);
                });
            else if (dither == Dither::Heavy)
                weak_dither(erase, color);
        }
    }

    void EPDDriver::fill_annulus(int cx, int cy, int inner_radius, int outer_radius, Color color,
                                 Dither dither, bool skip_bounds_checks)
    {
        auto r_bbox = RadiusBBox(width_px, height_px, cx, cy, outer_radius, skip_bounds_checks);
        if (!skip_bounds_checks && (outer_radius <= 0 || r_bbox.empty()))
            return;

        do_fill_annulus(cx, cy, r_bbox.xnr, r_bbox.xpr, r_bbox.ynr, r_bbox.ypr,
                        inner_radius * inner_radius, outer_radius * outer_radius, color, dither);
    }

    void EPDDriver::do_fill_sector(int cx, int cy, int xnr, int xpr, int ynr, int ypr, bool reflex,
                                   float start_dir_x, float start_dir_y, float stop_dir_x,
                                   float stop_dir_y, int r2, Color color, Dither dither)
    {
        auto fill_sector_fn = [&](const int x_start, const int y_start, auto&& color_fn,
                                  const int step = 1) {
            constexpr float EDGE_EPS = -1e-3f; // pixels of slack on each bounding ray

            for (int y = y_start; y <= ypr; y += step)
            {
                // Largest hw with hw*hw + y*y <= r2
                const int t = r2 - y * y;
                if (t < 0)
                    continue;

                int hw = static_cast<int>(std::sqrt(static_cast<double>(t)));
                while (static_cast<int64_t>(hw + 1) * (hw + 1) <= t)
                    ++hw;
                while (hw > 0 && static_cast<int64_t>(hw) * hw > t)
                    --hw;

                const int x_lo = std::max(x_start, -hw);
                const int x_hi = std::min(xpr, hw);

                const float dy =
                    static_cast<float>(-y); // buffer's offsets are y-down; math's are y-up
                for (int x = x_lo; x <= x_hi; x += step)
                {
                    const float dx = static_cast<float>(x);
                    const float c0 = start_dir_x * dy - start_dir_y * dx;
                    const float c1 = dx * stop_dir_y - dy * stop_dir_x;
                    if ((reflex && (c0 >= EDGE_EPS || c1 >= EDGE_EPS)) ||
                        (c0 >= EDGE_EPS && c1 >= EDGE_EPS))
                        color_fn(cx + x, cy + y);
                }
            }
        };

        auto fill_basic_sector = [&](Color fill_color) {
            fill_sector_fn(xnr, ynr, [this, &fill_color](int buf_x, int buf_y) {
                display_buffer[buf_y][buf_x] = static_cast<std::uint8_t>(fill_color);
            });
        };

        // Fill 1 pixel in every DITHER_WEAK_STEP x DITHER_WEAK_STEP square with
        // dither color
        auto weak_dither = [&](Color bg_color, Color dither_color) {
            // start with a filled circle of the bg color
            fill_basic_sector(bg_color);

            // add dither_color spots
            fill_sector_fn(
                next_multiple(xnr, DITHER_WEAK_STEP), next_multiple(ynr, DITHER_WEAK_STEP),
                [this, &dither_color](int buf_x, int buf_y) {
                    display_buffer[buf_y][buf_x] = static_cast<std::uint8_t>(dither_color);
                },
                DITHER_WEAK_STEP);
        };

        if (dither == Dither::None)
            fill_basic_sector(color);
        else
        {
            const Color erase = color == Color::Black ? Color::White : Color::Black;

            if (dither == Dither::Light)
                weak_dither(color, erase);
            else if (dither == Dither::Medium)
                // simple checkerboard pattern
                fill_sector_fn(xnr, ynr, [this, &color, &erase](int buf_x, int buf_y) {
                    const bool x_even = buf_x % 2 == 0;
                    const bool y_even = buf_y % 2 == 0;
                    display_buffer[buf_y][buf_x] =
                        static_cast<std::uint8_t>(x_even == y_even ? color : erase);
                });
            else if (dither == Dither::Heavy)
                weak_dither(erase, color);
        }
    }

    void EPDDriver::fill_sector_rad(int cx, int cy, int r, double start_angle_rad,
                                    double stop_angle_rad, Color color, Dither dither,
                                    bool skip_bounds_checks)
    {
        auto r_bbox = RadiusBBox(width_px, height_px, cx, cy, r, skip_bounds_checks);
        if (!skip_bounds_checks && (r <= 0 || r_bbox.empty()))
            return;

        constexpr double TAU = PI * 2.0;

        const double raw_sweep = stop_angle_rad - start_angle_rad;
        if (raw_sweep >= TAU || raw_sweep <= -TAU)
            return fill_circle(cx, cy, r, color, dither, skip_bounds_checks);

        double sweep = std::fmod(raw_sweep, TAU);
        if (sweep < 0.0)
            sweep += TAU;
        if (sweep == 0.0)
            return;

        const bool reflex = sweep > PI;
        const float start_dir_x = static_cast<float>(std::cos(start_angle_rad));
        const float start_dir_y = static_cast<float>(std::sin(start_angle_rad));
        const float stop_dir_x = static_cast<float>(std::cos(start_angle_rad + sweep));
        const float stop_dir_y = static_cast<float>(std::sin(start_angle_rad + sweep));
        const int r2 = r * r;

        do_fill_sector(cx, cy, r_bbox.xnr, r_bbox.xpr, r_bbox.ynr, r_bbox.ypr, reflex, start_dir_x,
                       start_dir_y, stop_dir_x, stop_dir_y, r2, color, dither);
    }

    void EPDDriver::fill_sector(int cx, int cy, int radius, double start_angle, double stop_angle,
                                Color color, Dither dither, bool skip_bounds_checks)
    {
        // convert degrees to radians and call fill_sector_rad
        fill_sector_rad(cx, cy, radius, start_angle * PI / 180.0, stop_angle * PI / 180.0, color,
                        dither, skip_bounds_checks);
    }

    void EPDDriver::draw_line(int x0, int y0, int x1, int y1, int thickness, Color color,
                              Brush brush, bool skip_bounds_checks)
    {
        // Draw a line using Bresenham's algorithm

        // Calculate the absolute distances
        const int dx = std::abs(x1 - x0);
        const int dy = std::abs(y1 - y0);

        // Determine the direction step (+1 or -1) for each axis
        const int sx = (x0 < x1) ? 1 : -1;
        const int sy = (y0 < y1) ? 1 : -1;

        // Initial error term definition
        int err = dx - dy;

        const int half_thickness = thickness / 2;

        if (!skip_bounds_checks)
        {
            skip_bounds_checks = (x0 - half_thickness >= 0 && x0 + half_thickness < width_px &&
                                  x1 - half_thickness >= 0 && x1 + half_thickness < width_px &&
                                  y0 - half_thickness >= 0 && y0 + half_thickness < height_px &&
                                  y1 - half_thickness >= 0 && y1 + half_thickness < height_px);
        }

        while (true)
        {
            // Plot the current pixel step
            if (thickness <= 1)
                draw_pixel(x0, y0, color, skip_bounds_checks);
            else if (brush == Brush::Round && thickness % 2 == 1)
                fill_circle(x0, y0, half_thickness, color, Dither::None, skip_bounds_checks);
            else if (brush == Brush::Round)
                fill_disc_even(x0, y0, thickness, color, skip_bounds_checks);
            else if (thickness % 2 == 1)
                draw_pixel_thick(x0, y0, half_thickness, color, skip_bounds_checks);
            else
                // an even thickness can't be centred on the pixel: one pixel less on the
                // bottom-right side keeps the line exactly `thickness` wide
                fill_rect(x0 - half_thickness, y0 - half_thickness, x0 + half_thickness - 1,
                          y0 + half_thickness - 1, color, Dither::None, skip_bounds_checks);

            // Break conditions when the destination coordinates are reached
            if (x0 == x1 && y0 == y1)
                break;

            // Multiply by 2 to evaluate fractional changes
            int e2 = 2 * err;

            // Determine whether to move horizontally
            if (e2 > -dy)
            {
                err -= dy;
                x0 += sx;
            }

            // Determine whether to move vertically
            if (e2 < dx)
            {
                err += dx;
                y0 += sy;
            }
        }
    }

    void EPDDriver::draw_line_horiz(int x0, int x1, int y, int thickness, Color color, Brush brush,
                                    bool skip_bounds_checks)
    {
        if (x1 < x0)
            std::swap(x0, x1);

        const int half_thickness = thickness / 2;

        if (!skip_bounds_checks)
        {
            // a round brush's end caps reach half_thickness past the ends
            const int cap = brush == Brush::Round ? half_thickness : 0;
            if (misses_panel(x0 - cap, y - half_thickness, x1 + cap, y + half_thickness))
                return;

            x0 = clamp_x(x0);
            x1 = clamp_x(x1);
            y = clamp_y(y);
        }

        if (brush == Brush::Round)
        {
            fill_circle(x0, y, half_thickness, color, Dither::None, skip_bounds_checks);
            fill_circle(x1, y, half_thickness, color, Dither::None, skip_bounds_checks);
            draw_line_horiz(x0, x1, y, thickness, color, Brush::Square, skip_bounds_checks);
        }
        else
        {
            int y_start = y - half_thickness;
            int y_stop = y + half_thickness;
            if (!skip_bounds_checks)
            {
                y_start = clamp_y(y_start);
                y_stop = clamp_y(y_stop);
            }

            for (int py = y_start; py <= y_stop; ++py)
                for (int px = x0; px <= x1; ++px)
                    display_buffer[py][px] = static_cast<std::uint8_t>(color);
        }
    }

    void EPDDriver::draw_line_horiz(int y, int thickness, Color color, Brush brush,
                                    bool skip_bounds_checks)
    {
        int x0 = 0;
        int x1 = width_px - 1;
        draw_line_horiz(x0, x1, y, thickness, color, brush, skip_bounds_checks);
    }

    void EPDDriver::draw_line_vert(int x, int y0, int y1, int thickness, Color color, Brush brush,
                                   bool skip_bounds_checks)
    {
        if (y1 < y0)
            std::swap(y0, y1);

        const int half_thickness = thickness / 2;

        if (!skip_bounds_checks)
        {
            // a round brush's end caps reach half_thickness past the ends
            const int cap = brush == Brush::Round ? half_thickness : 0;
            if (misses_panel(x - half_thickness, y0 - cap, x + half_thickness, y1 + cap))
                return;

            x = clamp_x(x);
            y0 = clamp_y(y0);
            y1 = clamp_y(y1);
        }

        if (brush == Brush::Round)
        {
            fill_circle(x, y0, half_thickness, color, Dither::None, skip_bounds_checks);
            fill_circle(x, y1, half_thickness, color, Dither::None, skip_bounds_checks);
            draw_line_vert(x, y0, y1, thickness, color, Brush::Square, skip_bounds_checks);
        }
        else
        {
            int x_start = x - half_thickness;
            int x_stop = x + half_thickness;
            if (!skip_bounds_checks)
            {
                x_start = clamp_x(x_start);
                x_stop = clamp_x(x_stop);
            }

            for (int py = y0; py <= y1; ++py)
                for (int px = x_start; px <= x_stop; ++px)
                    display_buffer[py][px] = static_cast<std::uint8_t>(color);
        }
    }

    void EPDDriver::draw_line_vert(int x, int thickness, Color color, Brush brush,
                                   bool skip_bounds_checks)
    {
        int y0 = 0;
        int y1 = height_px - 1;
        draw_line_vert(x, y0, y1, thickness, color, brush, skip_bounds_checks);
    }

    void EPDDriver::draw_arc_rad(int x, int y, int radius, double start_angle_rad,
                                 double stop_angle_rad, int thickness, int steps, Color color,
                                 Brush brush, bool skip_bounds_checks)
    {
        // make sure start_angle_rad <= stop_angle_rad
        if (stop_angle_rad < start_angle_rad)
            std::swap(start_angle_rad, stop_angle_rad);

        const int half_thickness = thickness / 2;

        if (steps <= 0)
        {
            // automatically calculate step count
            constexpr double QUALITY = 1.0; // coarseness of auto-step-count (should be >= 1.0)
            steps = std::max(4, static_cast<int>(std::lround(QUALITY * (radius + half_thickness) *
                                                             (stop_angle_rad - start_angle_rad))));
        }

        // determine whether bounds checks are necessary
        if (!skip_bounds_checks)
        {
            skip_bounds_checks =
                (x - radius - half_thickness >= 0 && x + radius + half_thickness < width_px &&
                 y - radius - half_thickness >= 0 && y + radius + half_thickness < height_px);
        }

        const double step_size_rad = (stop_angle_rad - start_angle_rad) / steps;
        for (int i = 0; i <= steps; ++i)
        {
            const double theta = start_angle_rad + i * step_size_rad;
            const int x2 = x + truncate(std::cos(theta) * radius);
            const int y2 = y + truncate(std::sin(theta) * radius);

            if (thickness <= 1)
                draw_pixel(x2, y2, color, skip_bounds_checks);
            else if (brush == Brush::Round)
                fill_circle(x2, y2, half_thickness, color, Dither::None, skip_bounds_checks);
            else
                draw_pixel_thick(x2, y2, half_thickness, color, skip_bounds_checks);
        }
    }

    void EPDDriver::draw_arc(int x, int y, int radius, double start_angle, double stop_angle,
                             int thickness, int steps, Color color, Brush brush,
                             bool skip_bounds_checks)
    {
        // convert degrees to radians and call draw_arc_rad
        draw_arc_rad(x, y, radius, start_angle * PI / 180.0, stop_angle * PI / 180.0, thickness,
                     steps, color, brush, skip_bounds_checks);
    }

    void EPDDriver::draw_circle(int x, int y, int radius, int thickness, int steps, Color color,
                                Brush brush, bool skip_bounds_checks)
    {
        // draw an arc between [0, 2pi]
        draw_arc_rad(x, y, radius, 0, 2 * PI, thickness, steps, color, brush, skip_bounds_checks);
    }

    void EPDDriver::draw_rect(int x0, int y0, int x1, int y1, int thickness, Color color,
                              Brush brush, bool skip_bounds_checks)
    {
        // order the corners, but don't clamp them: each side clips itself, so a side that lies off
        // the panel isn't drawn along its edge
        if (x1 < x0)
            std::swap(x0, x1);
        if (y1 < y0)
            std::swap(y0, y1);

        const int half_thickness = thickness / 2;
        if (!skip_bounds_checks && misses_panel(x0 - half_thickness, y0 - half_thickness,
                                                x1 + half_thickness, y1 + half_thickness))
            return;

        // horizontal lines with square brush need to extend slightly past their
        // x-endpoints or else there will be gaps in the rectangle's four corners
        const int overhang = (brush == Brush::Square) ? thickness / 2 : 0;

        draw_line_horiz(x0 - overhang, x1 + overhang, y0, thickness, color, brush,
                        skip_bounds_checks);
        draw_line_horiz(x0 - overhang, x1 + overhang, y1, thickness, color, brush,
                        skip_bounds_checks);
        draw_line_vert(x0, y0, y1, thickness, color, brush, skip_bounds_checks);
        draw_line_vert(x1, y0, y1, thickness, color, brush, skip_bounds_checks);
    }

    void EPDDriver::fill_rect(int x0, int y0, int x1, int y1, Color color, Dither dither,
                              bool skip_bounds_checks)
    {
        if (!fix_rect_coords(x0, y0, x1, y1, skip_bounds_checks))
            return;

        // Fill 1 pixel in every DITHER_WEAK_STEP x DITHER_WEAK_STEP square with
        // dither color
        auto weak_dither = [&](Color bg_color, Color dither_color) {
            // start with a filled rectangle of the bg color
            fill_rect(x0, y0, x1, y1, bg_color, Dither::None, true);

            // add dither_color spots
            const int x_start = next_multiple(x0, DITHER_WEAK_STEP);
            const int y_start = next_multiple(y0, DITHER_WEAK_STEP);
            for (int y = y_start; y <= y1; y += DITHER_WEAK_STEP)
                for (int x = x_start; x <= x1; x += DITHER_WEAK_STEP)
                    display_buffer[y][x] = static_cast<std::uint8_t>(dither_color);
        };

        if (dither == Dither::None)
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x)
                    display_buffer[y][x] = static_cast<std::uint8_t>(color);
        else
        {
            const Color erase = color == Color::Black ? Color::White : Color::Black;

            if (dither == Dither::Light)
                weak_dither(color, erase);
            else if (dither == Dither::Medium)
            { // simple checkerboard pattern
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const bool x_even = x % 2 == 0;
                        const bool y_even = y % 2 == 0;
                        if (x_even == y_even)
                            display_buffer[y][x] = static_cast<std::uint8_t>(color);
                        else
                            display_buffer[y][x] = static_cast<std::uint8_t>(erase);
                    }
                }
            }
            else if (dither == Dither::Heavy)
                weak_dither(erase, color);
        }
    }

    void EPDDriver::fill_triangle(Point p1, Point p2, Point p3, Color color)
    {
        // sort the vertices by y-coord, ascending
        std::array<Point, 3> v = {p1, p2, p3};
        std::sort(v.begin(), v.end(), [](const Point& a, const Point& b) { return a.y < b.y; });

        // the three edges, each from its lower-y end to its higher-y end
        const std::array<std::pair<Point, Point>, 3> edges = {
            {{v[0], v[1]}, {v[1], v[2]}, {v[0], v[2]}}};

        // Fill every pixel whose centre lies inside the triangle or on one of its edges. Each
        // scanline's span is worked out directly from the integer vertices (no slope accumulated
        // from one scanline to the next), so the edges can't drift.
        // EPS absorbs rounding error when an edge passes exactly through a pixel centre
        constexpr double EPS = 1e-9;
        const int y_first = std::max(v[0].y, 0);
        const int y_last = std::min(v[2].y, height_px - 1);
        for (int y = y_first; y <= y_last; ++y)
        {
            // the span's ends (no infinities as start values: -ffast-math assumes there are none)
            bool any = false;
            double lo = 0.0, hi = 0.0;
            auto add = [&](double x) {
                lo = any ? std::min(lo, x) : x;
                hi = any ? std::max(hi, x) : x;
                any = true;
            };

            for (const auto& [a, b] : edges)
            {
                if (y < a.y || y > b.y)
                    continue; // edge doesn't cross this scanline

                if (a.y == b.y)
                {
                    // horizontal edge: it covers its whole length on this scanline
                    add(a.x);
                    add(b.x);
                    continue;
                }

                add(a.x + static_cast<double>(b.x - a.x) * (y - a.y) / (b.y - a.y));
            }

            if (!any)
                continue; // nothing on this scanline

            int x0 = static_cast<int>(std::ceil(lo - EPS));
            int x1 = static_cast<int>(std::floor(hi + EPS));
            if (x0 > x1)
            {
                // a sliver narrower than a pixel with no pixel centre inside it: draw the nearest
                // pixel, so thin shapes (like the tip of the dial pointer) don't vanish
                x0 = x1 = static_cast<int>(std::lround((lo + hi) / 2.0));
            }

            x0 = std::max(x0, 0);
            x1 = std::min(x1, width_px - 1);
            if (x0 > x1)
                continue; // span is entirely off the panel

            draw_line(x0, y, x1, y, 1, color, Brush::Square, true);
        }
    }

    void EPDDriver::fill_quadrilateral(Point p1, Point p2, Point p3, Point p4, Color color)
    {
        fill_triangle(p1, p2, p3, color);
        fill_triangle(p1, p3, p4, color);
    }

    void EPDDriver::draw_polygon(std::span<const Point> points, int thickness, Color color,
                                 Brush brush, bool skip_bounds_checks)
    {
        if (points.size() < 2)
            return;

        Point prev = points.front();
        for (const auto pt : points.subspan(1))
        {
            draw_line(prev.x, prev.y, pt.x, pt.y, thickness, color, brush, skip_bounds_checks);
            prev = pt;
        }
        // complete the polygon by connecting back to the first point
        draw_line(prev.x, prev.y, points.front().x, points.front().y, thickness, color, brush,
                  skip_bounds_checks);
    }

    void EPDDriver::draw_polygon2(Point initial, std::span<const Point> offsets, int thickness,
                                  Color color, Brush brush, bool skip_bounds_checks)
    {
        if (offsets.size() < 1)
            return;

        Point current = initial;
        for (const auto offset : offsets)
        {
            auto next = Point{current.x + offset.x, current.y + offset.y};
            draw_line(current.x, current.y, next.x, next.y, thickness, color, brush,
                      skip_bounds_checks);
            current = next;
        }
        // complete the polygon by connecting back to the first point
        draw_line(current.x, current.y, initial.x, initial.y, thickness, color, brush,
                  skip_bounds_checks);
    }

    Bounds EPDDriver::do_draw_string(int x, int y, const fonts::Font& font, std::string_view text,
                                     const Color color, Wrap wrap, Align align, VAlign v_align,
                                     TextSizing sizing, std::optional<Bounds> bounds, bool fill_bg,
                                     Padding fill_bg_padding, bool metrics_only)
    {
        clamp_coords(x, y); // clamp (x, y) to the display buffer's bounds

        int min_x;
        int min_y;
        int end_x;
        int end_y;

        if (bounds)
        {
            min_x = std::clamp(bounds->left, 0, width_px);
            min_y = std::clamp(bounds->top, 0, height_px);
            end_x = bounds->right == std::numeric_limits<int>::min()
                        ? width_px
                        : std::clamp(bounds->right, min_x, width_px);
            end_y = bounds->bottom == std::numeric_limits<int>::min()
                        ? height_px
                        : std::clamp(bounds->bottom, min_y, height_px);
        }
        else
        {
            min_x = 0;
            min_y = 0;
            end_x = width_px;
            end_y = height_px;
        }

        const fonts::Font* font_p = &font;

        auto translate_align_x = [](Align align_, int x_, int text_width_) {
            switch (align_)
            {
            case Align::Left:
                return x_;
            case Align::Center:
                return x_ - text_width_ / 2;
            case Align::Right:
                return x_ - text_width_;
            }
            throw std::invalid_argument("unhandled Align enum value");
        };

        auto translate_align_y = [](VAlign align_, int y_, int text_height_) {
            switch (align_)
            {
            case VAlign::Top:
                return y_;
            case VAlign::Center:
                return y_ - text_height_ / 2;
            case VAlign::Bottom:
                return y_ - text_height_;
            }
            throw std::invalid_argument("unhandled VAlign enum value");
        };

        auto process_text = [x, y, &text, color, wrap, align, v_align, metrics_only, min_x, min_y,
                             end_x, end_y, &translate_align_x,
                             &translate_align_y](const fonts::Font& font_) {
            int text_width = 0;

            const int available_width =
                std::max(0, align == Align::Left    ? end_x - x
                            : align == Align::Right ? x - min_x
                                                    : 2 * std::min(x - min_x, end_x - x));
            constexpr std::size_t NO_SPACE = static_cast<std::size_t>(-1); // sentinel value
            std::vector<fonts::CharGlyph> glyphs; // all the glyphs to render
            std::vector<TextRow> rows;            // rows to render on the display
            TextRow current_row{0, 0, 0};
            std::size_t last_space = NO_SPACE;

            // Push current_row onto rows and start a new TextRow. Offset defaults to
            // glyphs.size()
            auto push_row = [&](std::optional<std::size_t> init_offset = std::nullopt,
                                std::size_t init_num_glyphs = 0, int init_width_px = 0) {
                if (current_row.num_glyphs > 0)
                {
                    auto& last_glyph =
                        glyphs[current_row.glyphs_offset + current_row.num_glyphs - 1];
                    current_row.width_px =
                        current_row.width_px - last_glyph.advance + last_glyph.extent;
                }
                text_width = std::max(text_width, current_row.width_px);
                rows.push_back(current_row);
                current_row =
                    TextRow{init_offset.value_or(glyphs.size()), init_num_glyphs, init_width_px};
                last_space = NO_SPACE;
            };

            // pre-process the text into rows of glyphs
            glyphs.reserve(text.size());
            rows.reserve(static_cast<std::size_t>((end_y - min_y) / font_.line_height) + 2);

            for (const char c : text)
            {
                if (c == '\r')
                    continue; // just ignore '\r' if in the text
                if (c == '\n')
                { // start a new row
                    push_row();
                    continue;
                }

                // handle the current character
                const fonts::CharGlyph glyph = font_.get_glyph(c);
                if (current_row.width_px + glyph.extent > available_width)
                { // horizontal overflow
                    if ((wrap == Wrap::Word || wrap == Wrap::Char) && c == ' ')
                    { // break happened on a space - start a new row and skip
                      // the space
                        push_row();
                        continue; // don't add the space
                    }
                    else if (wrap == Wrap::Word && last_space != NO_SPACE)
                    { // break right before the last space (move
                      // any remaining partial word to a new line)
                        const std::size_t rem_begin = last_space + 1;
                        int rem_width_px = 0; // width of the row from just after the space to here
                        for (std::size_t k = rem_begin; k < glyphs.size(); ++k)
                            rem_width_px += glyphs[k].advance;

                        // truncate current_row to be from its start up to the space
                        current_row.num_glyphs = last_space - current_row.glyphs_offset;
                        current_row.width_px -=
                            (rem_width_px +
                             glyphs[last_space].advance); // width of the row from start to space

                        // start a new row containing the text after the space
                        push_row(rem_begin, glyphs.size() - rem_begin, rem_width_px);
                    }
                    else if (wrap == Wrap::Char || wrap == Wrap::Word)
                    { // word wrap not handled previously or
                      // char wrap - just break mid-word
                        if (current_row.num_glyphs > 0)
                            push_row();
                    }
                }
                if (c == ' ') // track the glyphs location of the space
                    last_space = glyphs.size();
                current_row.num_glyphs++;
                current_row.width_px += glyph.advance;
                glyphs.push_back(glyph);
            }
            if (current_row.num_glyphs > 0)
                push_row();

            const int text_height = static_cast<int>(rows.size()) * font_.line_height;

            int draw_y = translate_align_y(v_align, y, text_height);

            // left/right must match what the later loop computes for the widest row
            const int left = translate_align_x(align, x, text_width);
            const int right = left + text_width;

            const int top = draw_y;
            const int bottom = draw_y + text_height;
            Bounds metrics{left, right, top, bottom};

            return DrawStringData{x,      draw_y, &font_,  color,       align,
                                  glyphs, rows,   metrics, metrics_only};
        };

        // Does this layout sit entirely inside the bounds?
        auto fits = [min_x, min_y, end_x, end_y](const Bounds& b) {
            return b.left >= min_x && b.right <= end_x && b.top >= min_y && b.bottom <= end_y;
        };

        DrawStringData data = process_text(*font_p);

        if (sizing == TextSizing::AutoShrink || sizing == TextSizing::AutoBoth)
        {
            while (!fits(data.metrics))
            {
                // text would overflow the bounds - try using the next-smallest font
                const fonts::Font& smaller = font_p->get_prev_size();

                if (&smaller == font_p)
                    break; // no smaller font is available - continue with what we have

                font_p = &smaller;
                data = process_text(*font_p);
            }
        }
        if (sizing == TextSizing::AutoLargest || sizing == TextSizing::AutoBoth)
        {
            // find the largest font that will still fit
            for (;;)
            {
                const fonts::Font& larger = font_p->get_next_size();

                if (&larger == font_p)
                    break; // no larger font is available - continue with what we have

                DrawStringData larger_data = process_text(larger);
                if (!fits(larger_data.metrics))
                    break; // larger font wouldn't fit - continue with what we have

                font_p = &larger;
                data = std::move(larger_data);
            }
        }

        // calculate draw_x coord and metrics for each row

        data.metrics.left = data.x;
        data.metrics.right = data.x;

        for (auto& row : data.rows)
        {
            row.draw_x = translate_align_x(data.align, data.x, row.width_px);
            data.metrics.left = std::min(data.metrics.left, row.draw_x);
            data.metrics.right = std::max(data.metrics.right, row.draw_x + row.width_px);
        }

        if (data.metrics_only)
            return data.metrics;

        // draw the processed glyphs in the display buffer

        const fonts::Font& draw_font = *data.font;
        int draw_y = data.y;

        auto is_glyph_in_bounds = [&draw_font, &draw_y, &min_x, &min_y, &end_x,
                                   &end_y](const fonts::CharGlyph& glyph_, int draw_x_) {
            return draw_y + draw_font.ascent + glyph_.y_offset >= min_y &&
                   draw_y + draw_font.ascent + glyph_.y_offset + glyph_.height <= end_y &&
                   draw_x_ + glyph_.x_offset >= min_x &&
                   draw_x_ + glyph_.x_offset + glyph_.width <= end_x;
        };

        auto do_draw_pixels = [this, &draw_font, &draw_y](const fonts::CharGlyph& glyph_,
                                                          int draw_x_, bool get_pixel_val,
                                                          Color color_) {
            for (int py = 0; py < glyph_.height; ++py)
            {
                for (int px = 0; px < glyph_.width; ++px)
                {
                    const int cy = draw_y + draw_font.ascent + glyph_.y_offset + py;
                    const int cx = draw_x_ + glyph_.x_offset + px;
                    if (draw_font.get_pixel(glyph_, px, py) == get_pixel_val)
                        draw_pixel(cx, cy, color_, true);
                }
            }
        };

        // draw glyphs with bg pixels filled in
        Color bg_color = color == Color::Black ? Color::White : Color::Black;

        // make two passes over each row - draw all glyph bg pixels and then draw all glyph pixels

        if (fill_bg)
        {
            // draw padding and fill glyph rects

            auto& pad = fill_bg_padding;

            draw_y = data.y;
            for (const auto& row : data.rows)
            {
                // draw each glyph's bg pixels and padding
                int draw_x = row.draw_x;
                for (std::size_t i = row.glyphs_offset; i < row.glyphs_offset + row.num_glyphs; ++i)
                {
                    const auto glyph = data.glyphs[i];

                    if (is_glyph_in_bounds(glyph, draw_x))
                    {
                        const int gx = draw_x + glyph.x_offset;
                        const int gy = draw_y + draw_font.ascent + glyph.y_offset;
                        fill_rect(gx - pad.left, gy - pad.top, gx + glyph.width - 1 + pad.right,
                                  gy + glyph.height - 1 + pad.bottom, bg_color);
                    }

                    draw_x += glyph.advance; // advance to the next glyph position
                }

                draw_y += draw_font.line_height;
            }
        }

        // fill glyph pixels
        draw_y = data.y;
        for (const auto& row : data.rows)
        {
            int draw_x = row.draw_x;
            for (std::size_t i = row.glyphs_offset; i < row.glyphs_offset + row.num_glyphs; ++i)
            {
                const auto glyph = data.glyphs[i];

                if (is_glyph_in_bounds(glyph, draw_x))
                    do_draw_pixels(glyph, draw_x, true, color);

                draw_x += glyph.advance; // advance to the next glyph position
            }

            draw_y += draw_font.line_height;
        }

        return data.metrics;
    }

    Bounds EPDDriver::draw_string(int x, int y, const fonts::Font& font, std::string_view text,
                                  const Color color, Wrap wrap, Align align, VAlign v_align,
                                  TextSizing sizing, std::optional<Bounds> bounds, bool fill_bg,
                                  Padding fill_bg_padding)
    {
        return do_draw_string(x, y, font, text, color, wrap, align, v_align, sizing, bounds,
                              fill_bg, fill_bg_padding, false);
    }

    Bounds EPDDriver::draw_string(DrawStringArgs args)
    {
        return do_draw_string(args.x, args.y, args.font, args.text, args.color, args.wrap,
                              args.align, args.v_align, args.sizing, args.bounds, args.fill_bg,
                              args.fill_bg_padding, false);
    }

    Bounds EPDDriver::text_metrics(int x, int y, const fonts::Font& font, std::string_view text,
                                   Wrap wrap, Align align, VAlign v_align, TextSizing sizing,
                                   std::optional<Bounds> bounds)
    {
        return do_draw_string(x, y, font, text, Color::Black, wrap, align, v_align, sizing, bounds,
                              false, {0, 0}, true);
    }

    Bounds EPDDriver::text_metrics(DrawStringArgs args)
    {
        return text_metrics(args.x, args.y, args.font, args.text, args.wrap, args.align,
                            args.v_align, args.sizing, args.bounds);
    }

    Bounds EPDDriver::margin_bounds(int padx, int pady)
    {
        return Bounds(padx, width_px - padx, pady, height_px - pady);
    }

    Bounds EPDDriver::margin_bounds(int padding)
    {
        return margin_bounds(padding, padding);
    }
} // namespace ssd1681
