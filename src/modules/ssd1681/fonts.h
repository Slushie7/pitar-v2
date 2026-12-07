#pragma once
#include <array>
#include <cstdint>

namespace ssd1681
{
    namespace fonts
    {
        struct CharGlyph
        {
            std::uint8_t width;
            std::uint8_t height;
            std::int8_t x_offset;
            std::int8_t y_offset;
            std::uint8_t advance;
            std::uint8_t extent;
            std::uint32_t blob_offset;
        };

        struct Font
        {
            const std::size_t idx;
            const int ascent;
            const unsigned int line_height;
            const std::uint8_t* pixel_blob;
            const std::array<CharGlyph, 95> glyphs;

            // Get the Glyph corresponding to the given character code. If the code is out of range,
            // returns the '?' Glyph
            const CharGlyph& get_glyph(char chr) const;

            // Gets the pixel value (1 for pixel; 0 for no pixel) for the given Glyph at (x, y)
            std::uint8_t get_pixel(const CharGlyph& glyph, unsigned int x, unsigned int y) const;

            // Gets the next smallest Font
            const Font& get_prev_size() const;

            // Gets the next largest Font
            const Font& get_next_size() const;
        };

        extern const std::array<const Font, 10> fonts;
        extern const Font& NotoSans_10; // line_height = 14
        extern const Font& NotoSans_12; // line_height = 17
        extern const Font& NotoSans_16; // line_height = 23
        extern const Font& NotoSans_18; // line_height = 26
        extern const Font& NotoSans_20; // line_height = 28
        extern const Font& NotoSans_22; // line_height = 31
        extern const Font& NotoSans_24; // line_height = 34
        extern const Font& NotoSans_28; // line_height = 39
        extern const Font& NotoSans_32; // line_height = 45
        extern const Font& NotoSans_36; // line_height = 50

        // Get the largest font with line_height <= max_line_height
        const Font& get_best(unsigned int max_line_height);
    } // namespace fonts
} // namespace ssd1681
