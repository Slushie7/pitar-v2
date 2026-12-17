#pragma once
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/lgpioWrapper/lgpioWrapper.h"
#include "fonts.h"

namespace ssd1681
{
    enum class Color
    {
        Black,
        White
    };

    enum class Rotation
    {
        Rotate_None,
        Rotate_90,
        Rotate_180,
        Rotate_270
    };

    enum class Wrap
    {
        None,
        Char,
        Word
    };

    enum class Align
    {
        Left,
        Center,
        Right
    };

    enum class VAlign
    {
        Top,
        Center,
        Bottom
    };

    enum class Brush
    {
        Round,
        Square
    };

    enum class Dither
    {
        None,   // Solid color - no dithering
        Light,  // 25% dither - slightly lighter (for black) / darker (for white)
        Medium, // 50% dither - midway between black and white
        Heavy   // 75% dither - much lighter (for black) / much darker (for white)
    };

    struct Point
    {
        int x;
        int y;

        Point(int x_, int y_);
        Point(double x_, double y_);
        Point operator+(const Point& other) const;
        Point operator-(const Point& other) const;
    };

    struct Bounds
    {
        int left = 0;
        int right = std::numeric_limits<int>::min(); // exclusive
        int top = 0;
        int bottom = std::numeric_limits<int>::min(); // exclusive

        int width() const
        {
            return right - left;
        }

        int height() const
        {
            return bottom - top;
        }

        Bounds(int left_, int right_, int top_, int bottom_)
            : left(left_), right(right_), top(top_), bottom(bottom_)
        {
        }

        Bounds(int top_, int bottom_) : top(top_), bottom(bottom_)
        {
        }

        inline int last_x() const
        {
            return right - 1;
        }

        inline int last_y() const
        {
            return bottom - 1;
        }
    };

    struct Padding
    {
        int left = 0;
        int right = 0;
        int top = 0;
        int bottom = 0;

        Padding(int left_, int right_, int top_, int bottom_)
            : left(left_), right(right_), top(top_), bottom(bottom_)
        {
        }

        Padding(int x, int y) : left(x), right(x), top(y), bottom(y)
        {
        }

        Padding(int padding) : left(padding), right(padding), top(padding), bottom(padding)
        {
        }

        Padding()
        {
        }
    };

    enum class TextSizing
    {
        None,
        AutoShrink,
        AutoLargest,
        AutoBoth
    };

    struct DrawStringArgs
    {
        int x;
        int y;
        const fonts::Font& font;
        std::string_view text;
        const Color color = Color::Black;
        Wrap wrap = Wrap::None;
        Align align = Align::Left;
        VAlign v_align = VAlign::Top;
        TextSizing sizing = TextSizing::None;
        std::optional<Bounds> bounds = std::nullopt;
        bool fill_bg = false;
        Padding fill_bg_padding = {};
    };

    class EPDDriver
    {
    private:
        int width_px = 0;
        int height_px = 0;
        bool sleeping = false;

        static constexpr std::chrono::milliseconds BUSY_POLL_PERIOD{10};
        static constexpr std::chrono::milliseconds CMD_TIMEOUT{1000};
        static constexpr std::chrono::milliseconds DISPLAY_TIMEOUT{5000};

        Rotation rotation = Rotation::Rotate_None;
        std::vector<std::vector<std::uint8_t>> display_buffer;
        bool is_configured = false;

        lgpio::GPIOChip gpio_chip;
        lgpio::GPIOChip::Pin* pin_busy = nullptr;
        lgpio::GPIOChip::Pin* pin_dc = nullptr;
        lgpio::GPIOChip::Pin* pin_res = nullptr;

        lgpio::SPIDevice spi_dev;

        struct TextRow
        {
            size_t glyphs_offset;
            size_t num_glyphs;
            int width_px;
            int draw_x = std::numeric_limits<int>::min();
        };

        struct DrawStringData
        {
            int x;
            int y;
            const fonts::Font* font;
            Color color;
            Align align;
            std::vector<fonts::CharGlyph> glyphs;
            std::vector<TextRow> rows;
            Bounds metrics;
            bool metrics_only;
        };

        //======================================
        // LOW-LEVEL GPIO/SPI/TIMERS
        //======================================

        void delay_one_ms();

        // Wait for the SSD1681's BUSY flag to clear. Throws std::runtime_error if the operation
        // times out
        void wait_busy(std::chrono::milliseconds timeout);

        // Send a command to the SSD1681
        void cmd(const std::uint8_t command);
        void cmd(const std::uint8_t command, const std::uint8_t payload);
        void cmd(const std::uint8_t command, std::span<const std::uint8_t> payload);
        void cmd(const std::uint8_t command, std::initializer_list<std::uint8_t> payload);

        // Send data to the SSD1681
        void data(const std::uint8_t payload);
        void data(std::span<const std::uint8_t> payload);

        //======================================
        // SSD1681 INITIALIZATION
        //======================================

        // Send HWRESET by toggling the SSD1681's RES pin
        void hw_reset();

        // Perform the SSD1681's full initialization routine (doesn't take long)
        void full_reset();

        // Set the SSD1681's RAM X/Y addresses to 0
        void reset_ram_pos();

        // Close SPI, free the GPIO pins and close the GPIO chip
        std::string teardown_io() noexcept;

        //======================================
        // (PRIVATE) PAINTING TO DISPLAY
        // BUFFER AND WRITING IMAGE TO SSD1681
        //======================================

        // Returns a bit-packed copy of the display buffer, accounting for current rotation
        // setting
        std::vector<std::uint8_t> get_packed_buffer();

        // Push the display buffer to the EPD and display the image (partial refresh)
        void display_partial(bool sleep_after = true,
                             std::optional<std::chrono::milliseconds> timeout = std::nullopt);

        int clamp_x(const int x);
        int clamp_y(const int y);
        void clamp_coords(int& x, int& y);
        void clamp_point(Point& point);
        // true if the box from (x0, y0) to (x1, y1) (inclusive, ordered) lies wholly off the panel
        bool misses_panel(int x0, int y0, int x1, int y1) const;

        // Fill a disc with an even diameter, centred on the corner above-left of (x, y): it covers
        // x - diameter / 2 to x + diameter / 2 - 1 like the even square brush
        void fill_disc_even(int x, int y, int diameter, Color color, bool skip_bounds_checks);
        // Orders the corners and clamps them to the panel (unless skip_bounds_checks). Returns
        // false if the rect lies wholly off the panel, so there's nothing to draw
        bool fix_rect_coords(int& x0, int& y0, int& x1, int& y1, bool skip_bounds_checks = false);

        void do_fill_circle(int cx, int cy, int xnr, int xpr, int ynr, int ypr, int r2, Color color,
                            Dither dither);

        void do_fill_annulus(int cx, int cy, int xnr, int xpr, int ynr, int ypr, int inner_r2,
                             int outer_r2, Color color, Dither dither);

        void do_fill_sector(int cx, int cy, int xnr, int xpr, int ynr, int ypr, bool reflex,
                            float start_dir_x, float start_dir_y, float stop_dir_x,
                            float stop_dir_y, int r2, Color color, Dither dither);

        Bounds do_draw_string(int x, int y, const fonts::Font& font, std::string_view text,
                              const Color color, Wrap wrap, Align align, VAlign v_align,
                              TextSizing sizing, std::optional<Bounds> bounds, bool fill_bg,
                              Padding fill_bg_padding, bool metrics_only);

    public:
        //======================================
        // CONSTRUCTOR/DESTRUCTOR
        //======================================

        // Use "init" when ready to actually initialize the EPD
        EPDDriver();

        ~EPDDriver();

        EPDDriver(const EPDDriver&) = delete;            // Delete the copy constructor
        EPDDriver& operator=(const EPDDriver&) = delete; // Delete the copy assignment operator
        EPDDriver(EPDDriver&&) = delete;                 // Delete move constructor
        EPDDriver& operator=(EPDDriver&&) = delete;      // Delete move assignment operator

        // Initialize the attached WeAct 1.54" B/W E-Paper Display
        // GPIO pin numbers must use the Pi's BCM pin numbering system. Only a 200x200 panel is
        // supported: any other size throws std::invalid_argument
        void init(int spi_bus, int spi_ch, int spi_baud, std::string_view gpio_dev_label,
                  int busy_pin, int data_command_pin, int reset_pin, int width_px, int height_px,
                  Rotation rotation = Rotation::Rotate_None);

        // Deconfigure GPIO pins and release SPI
        void teardown(bool clear_display = true);

        bool is_initialized() const;

        int width() const;
        int height() const;
        int center_x() const;
        int center_y() const;

        // Activate the EPD's deep sleep mode 1
        void deepsleep();

        //======================================
        // (PUBLIC) PAINTING TO DISPLAY BUFFER
        // AND WRITING IMAGE TO SSD1681
        //======================================

        // Push the display buffer to the EPD and display the image
        void display(bool partial = false, bool sleep_after = true,
                     std::optional<std::chrono::milliseconds> timeout = std::nullopt);

        // Fill the display buffer with the given color
        void fill(Color color);

        // Copy an image from a buffer into the display buffer at (x, y)
        void draw_image(int x, int y, std::span<const std::span<const std::uint8_t>> image);

        // Fill a single pixel in the display buffer
        void draw_pixel(int x, int y, Color color, bool skip_bounds_checks = false);

        // Fill a square in the display buffer (where inradius is half the width of the square)
        void draw_pixel_thick(int x0, int y0, int inradius, Color color,
                              bool skip_bounds_checks = false);

        // Fill a circle in the display buffer with the given color
        void fill_circle(int cx, int cy, int radius, Color color = Color::Black,
                         Dither dither = Dither::None, bool skip_bounds_checks = false);

        void fill_annulus(int cx, int cy, int inner_radius, int outer_radius,
                          Color color = Color::Black, Dither dither = Dither::None,
                          bool skip_bounds_checks = false);

        void fill_sector_rad(int cx, int cy, int radius, double start_angle_rad,
                             double stop_angle_rad, Color color = Color::Black,
                             Dither dither = Dither::None, bool skip_bounds_checks = false);

        void fill_sector(int cx, int cy, int radius, double start_angle, double stop_angle,
                         Color color = Color::Black, Dither dither = Dither::None,
                         bool skip_bounds_checks = false);

        // Draw a line in the display buffer
        void draw_line(int x0, int y0, int x1, int y1, int thickness = 1,
                       Color color = Color::Black, Brush brush = Brush::Round,
                       bool skip_bounds_checks = false);

        // Draw a horizontal line in the display buffer
        void draw_line_horiz(int x0, int x1, int y, int thickness = 1, Color color = Color::Black,
                             Brush brush = Brush::Round, bool skip_bounds_checks = false);

        // Draw a horizontal line spanning the width of the display buffer
        void draw_line_horiz(int y, int thickness = 1, Color color = Color::Black,
                             Brush brush = Brush::Round, bool skip_bounds_checks = false);

        // Draw a vertical line in the display buffer
        void draw_line_vert(int x, int y0, int y1, int thickness = 1, Color color = Color::Black,
                            Brush brush = Brush::Round, bool skip_bounds_checks = false);

        // Draw a vertical line spanning the height of the display buffer
        void draw_line_vert(int x, int thickness = 1, Color color = Color::Black,
                            Brush brush = Brush::Round, bool skip_bounds_checks = false);

        // Draw an arc, centered at (x, y), with angles in radians. If steps is 0, step count
        // will be automatically calculated
        void draw_arc_rad(int x, int y, int radius, double start_angle_rad, double stop_angle_rad,
                          int thickness = 1, int steps = 0, Color color = Color::Black,
                          Brush brush = Brush::Round, bool skip_bounds_checks = false);

        // Draw an arc, centered at (x, y), with angles in degrees. If steps is 0, step count
        // will be automatically calculated
        void draw_arc(int x, int y, int radius, double start_angle, double stop_angle,
                      int thickness = 1, int steps = 0, Color color = Color::Black,
                      Brush brush = Brush::Round, bool skip_bounds_checks = false);

        // Draw a circle centered at (x, y). If steps is 0, step count will be automatically
        // calculated
        void draw_circle(int x, int y, int radius, int thickness = 1, int steps = 0,
                         Color color = Color::Black, Brush brush = Brush::Round,
                         bool skip_bounds_checks = false);

        // Draw an empty rectangle in the display buffer with the two points as opposing corners
        void draw_rect(int x0, int y0, int x1, int y1, int thickness = 1,
                       Color color = Color::Black, Brush brush = Brush::Round,
                       bool skip_bounds_checks = false);

        // Draw a filled rectangle in the display buffer with the two points as opposing corners
        void fill_rect(int x0, int y0, int x1, int y1, Color color = Color::Black,
                       Dither dither = Dither::None, bool skip_bounds_checks = false);

        void fill_triangle(Point p1, Point p2, Point p3, Color color = Color::Black);

        void fill_quadrilateral(Point p1, Point p2, Point p3, Point p4, Color color = Color::Black);

        // Draw an empty polygon connecting the points provided
        void draw_polygon(std::span<const Point> points, int thickness = 1,
                          Color color = Color::Black, Brush brush = Brush::Round,
                          bool skip_bounds_checks = false);

        // Draw an empty polygon starting from an initial point; sequentially applying offsets
        // to the current point to draw lines
        void draw_polygon2(Point initial, std::span<const Point> offsets, int thickness = 1,
                           Color color = Color::Black, Brush brush = Brush::Round,
                           bool skip_bounds_checks = false);

        // Draw a string in the display buffer
        Bounds draw_string(int x, int y, const fonts::Font& font, std::string_view text,
                           const Color color = Color::Black, Wrap wrap = Wrap::None,
                           Align align = Align::Left, VAlign v_align = VAlign::Top,
                           TextSizing sizing = TextSizing::None,
                           std::optional<Bounds> bounds = std::nullopt, bool fill_bg = false,
                           Padding fill_bg_padding = {});

        /*
        Draw a string in the display buffer.

        Takes a DrawStringArgs to allow use of designated initializers:
        {
            int x;
            int y;
            const fonts::Font& font;
            std::string_view text;
            const Color color = Color::Black;
            Wrap wrap = Wrap::None;
            Align align = Align::Left;
            VAlign v_align = VAlign::Top;
            TextSizing sizing = TextSizing::None;
            std::optional<Bounds> bounds = std::nullopt;
            bool fill_bg = false;
            Padding fill_bg_padding = {}
        }
        */
        Bounds draw_string(DrawStringArgs args);

        // Get the width and height of the text as it would have been drawn on the EPD using
        // draw_string
        Bounds text_metrics(int x, int y, const fonts::Font& font, std::string_view text,
                            Wrap wrap = Wrap::None, Align align = Align::Left,
                            VAlign v_align = VAlign::Top, TextSizing sizing = TextSizing::None,
                            std::optional<Bounds> bounds = std::nullopt);

        /*
        Get the width and height of the text as it would have been drawn on the EPD using
        draw_string.

        Takes a DrawStringArgs to allow use of designated initializers:
        {
            int x;
            int y;
            const fonts::Font& font;
            std::string_view text;
            const Color color = Color::Black;
            Wrap wrap = Wrap::None;
            Align align = Align::Left;
            VAlign v_align = VAlign::Top;
            TextSizing sizing = TextSizing::None;
            std::optional<Bounds> bounds = std::nullopt;
            bool fill_bg = false;
        }
        */
        Bounds text_metrics(DrawStringArgs args);

        // Returns a Bounds object covering the entire EPD minus some amount of padding on each edge
        Bounds margin_bounds(int padx, int pady);
        // Returns a Bounds object covering the entire EPD minus some amount of padding on each edge
        Bounds margin_bounds(int padding);
    };
} // namespace ssd1681
