import sys
from collections.abc import Iterable
from dataclasses import dataclass
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

INDENT = '    '
BLOB_OFFSET_SIZE = 32


def px_to_bw(pixel: float | tuple[int, ...]) -> int:
    return 1 if pixel else 0


H_HEADER = f"""#pragma once
#include <array>
#include <cstdint>

namespace ssd1681
{{
    namespace fonts
    {{
        struct CharGlyph
        {{
            std::uint8_t width;
            std::uint8_t height;
            std::int8_t x_offset;
            std::int8_t y_offset;
            std::uint8_t advance;
            std::uint8_t extent;
            std::uint{BLOB_OFFSET_SIZE}_t blob_offset;
        }};

        struct Font
        {{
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
        }};

"""


def _get_cpp_header(get_pixel_body: str) -> str:
    return f"""#include "fonts.h"

namespace ssd1681
{{
    namespace fonts
    {{
        const CharGlyph& Font::get_glyph(char chr) const
        {{
            if (chr < 32 || chr > 126) chr = '?';
            return glyphs[static_cast<std::size_t>(chr - 32)];
        }}

        std::uint8_t Font::get_pixel(const CharGlyph& glyph, unsigned int x, unsigned int y) const
        {{
            #pragma clang unsafe_buffer_usage begin
            {get_pixel_body}
            #pragma clang unsafe_buffer_usage end
        }}

        const Font& Font::get_prev_size() const
        {{
            if (idx == 0)
                // no smaller font available
                return *this;
            return fonts[idx - 1];
        }}

        const Font& Font::get_next_size() const
        {{
            if (idx >= fonts.size() - 1)
                // no larger font is available
                return *this;
            return fonts[idx + 1];
        }}

        namespace blobs
        {{
"""


CPP_HEADER = _get_cpp_header('return pixel_blob[glyph.blob_offset + y * glyph.width + x];')
CPP_HEADER_PACKED = _get_cpp_header("""const unsigned int stride = (glyph.width + 7) / 8;
                return (pixel_blob[glyph.blob_offset + y * stride + x / 8] >> (x % 8)) & 1;""")

MIDDLE = """
        }

"""

H_FOOTER = """

        // Get the largest font with line_height <= max_line_height
        const Font& get_best(unsigned int max_line_height);
    }
}
"""

CPP_FOOTER = """

        const Font& get_best(unsigned int max_line_height)
        {
            const Font* current = &fonts[0];
            if (fonts.size() > 1)
            {
                for (std::size_t i = 1; i < fonts.size(); ++i)
                {
                    const Font& font = fonts[i];
                    if (font.line_height > current->line_height && font.line_height <= max_line_height)
                        current = &font;
                }
            }
            return *current;
        }
    }
}
"""


@dataclass(frozen=True)
class CharGlyph:
    width: int
    height: int
    x_offset: int  # pen x -> left edge of bitmap
    y_offset: int  # baseline y -> top edge of bitmap, positive = down
    advance: int  # pen movement to the next glyph
    extent: int  # how much horizontal space the glyph needs: max(advance, x_offset + width)
    blob_offset: int


@dataclass(frozen=True)
class Font:
    ascent: int
    line_height: int
    pixel_blob: list[int]
    glyphs: list[CharGlyph]
    memory_usage: int
    size: int
    name: str
    font_var: str
    blob_var: str


def _get_font(font_ttf: str, size: int, bit_packing: bool, font_cpp_name: str, font_var: str, blob_var: str) -> Font:
    font = ImageFont.truetype(font_ttf, size)
    ascent, descent = font.getmetrics()
    line_height = ascent + descent

    blob_offset: int = 0
    pixel_blob: list[int] = []
    glyphs: list[CharGlyph] = []
    for c in range(32, 127):
        char = chr(c)
        left, top, right, bottom = font.getbbox(char)
        advance = round(font.getlength(char))
        width = int(right - left)
        height = int(bottom - top)
        x_offset = int(left)
        y_offset = int(top - ascent)  # distance from baseline to the top row of the bitmap
        extent = max(advance, x_offset + width)

        if (
            not (0 <= width <= 255)
            or not (0 <= height <= 255)
            or not (-128 <= x_offset <= 127)
            or not (-128 <= y_offset <= 127)
            or not (0 <= advance <= 255)
            or not (0 <= extent <= 255)
            or blob_offset > 2**BLOB_OFFSET_SIZE - 1
        ):
            raise ValueError(
                f'Glyph "{chr(c)}" has one or more dimensions that would overflow/underflow a C++ data type'
            )

        glyph_pixels: list[int] = []
        if width > 0 and height > 0:
            img = Image.new('1', (width, height))
            draw = ImageDraw.Draw(img)
            draw.fontmode = '1'
            draw.text((-left, -top), char, fill=1, font=font)

            px = img.load()
            assert px is not None

            if bit_packing:
                for y in range(height):
                    val: int = 0
                    bit: int = 0
                    for x in range(width):
                        # pack pixels into val (LSb first)
                        color = px_to_bw(px[x, y])
                        val = val | (color << bit)
                        bit += 1
                        if bit > 7:
                            # pack the byte
                            glyph_pixels.append(val)
                            val = 0
                            bit = 0
                    if bit:
                        # pack any remaining unpacked byte
                        glyph_pixels.append(val)
            else:
                for y in range(height):
                    row = [px_to_bw(px[x, y]) for x in range(width)]
                    glyph_pixels.extend(row)

        # store the glyph data
        pixel_blob.extend(glyph_pixels)  # add glyph pixels to the blob
        glyphs.append(CharGlyph(width, height, x_offset, y_offset, advance, extent, blob_offset))
        blob_offset += len(glyph_pixels)  # next glyph will reference the next blob position

    # calculate memory usage
    memory_usage = 0
    memory_usage += len(pixel_blob)
    # font definition
    memory_usage += 4  # ascent
    memory_usage += 4  # line_height
    memory_usage += 8  # pointer to pixel_data
    # glyph definitions
    for glyph in glyphs:
        memory_usage += 1  # width
        memory_usage += 1  # height
        memory_usage += 1  # x_offset
        memory_usage += 1  # y_offset
        memory_usage += 1  # advance
        memory_usage += 1  # padding (byte alignment)
        memory_usage += BLOB_OFFSET_SIZE // 8  # blob_offset

    return Font(ascent, line_height, pixel_blob, glyphs, memory_usage, size, font_cpp_name, font_var, blob_var)


def get_font_h_and_cpp(
    font_path: str | Path, sizes: Iterable[int], bit_packing: bool, font_cpp_name: str = ''
) -> tuple[str, str, tuple[Font, ...]]:
    font_path = Path(font_path)

    INDENT_ADJ = 1

    font_vars: list[str] = []
    blob_vars: list[str] = []
    h_font_defs: list[str] = []
    cpp_blob_defs: list[str] = []
    cpp_font_arr_parts: list[str] = []
    cpp_font_defs: list[str] = []
    total_memory_usage: int = 0

    fonts: list[Font] = []

    font_cpp_name = font_cpp_name or font_path.stem.replace('-', '_')
    for font_idx, size in enumerate(sorted(sizes)):
        font_var = f'{font_cpp_name}_{size}'
        blob_var = f'{font_var}_blob'

        font_vars.append(font_var)
        blob_vars.append(blob_var)

        font = _get_font(str(font_path), size, bit_packing, font_cpp_name, font_var, blob_var)
        fonts.append(font)

        h_font_def = f'{INDENT * (1 + INDENT_ADJ)}extern const Font& {font_var}; // line_height = {font.line_height}'
        h_font_defs.append(h_font_def)

        if bit_packing:
            COLS = 20
            vals = [f'0x{i:02X}' for i in font.pixel_blob]
        else:
            COLS = 48
            vals = [str(i) for i in font.pixel_blob]
        rows = [f'{INDENT * (3 + INDENT_ADJ)}{",".join(vals[i : i + COLS])},' for i in range(0, len(vals), COLS)]

        cpp_blob_def = (
            f'{INDENT * (2 + INDENT_ADJ)}const std::uint8_t {blob_var}[{len(font.pixel_blob)}] = {{\n'
            + '\n'.join(rows)
            + f'\n{INDENT * (2 + INDENT_ADJ)}}};'
        )
        cpp_blob_defs.append(cpp_blob_def)

        glyph_defs: list[str] = []
        max_width: int = 0  # for padding before the trailing comment
        for glyph in font.glyphs:
            width = glyph.width
            height = glyph.height
            x_offset = glyph.x_offset
            y_offset = glyph.y_offset
            advance = glyph.advance
            extent = glyph.extent
            blob_offset = glyph.blob_offset
            glyph_def = (
                f'{INDENT * (2 + INDENT_ADJ)}CharGlyph{{{width:3}, {height:3}, {x_offset:3}, '
                + f'{y_offset:3}, {advance:3}, {extent:3}, 0x{blob_offset:04X}}},'
            )
            max_width = max(max_width, len(glyph_def))
            glyph_defs.append(glyph_def)

        # add a padded comment to each glyph definition, showing the character
        for i, glyph_def in enumerate(glyph_defs):
            padding = max_width - len(glyph_def)
            glyph_defs[i] += f'{" " * padding} // "{chr(i + 32)}"'

        ascent = font.ascent
        line_height = font.line_height
        cpp_font_arr_part = (
            f'{INDENT * (2 + INDENT_ADJ)}Font{{{font_idx}, {ascent}, {line_height}, blobs::{blob_var}, {{\n'
            + '\n'.join(glyph_defs)
            + f'\n{INDENT * (2 + INDENT_ADJ)}}}}},'
        )
        cpp_font_arr_parts.append(cpp_font_arr_part)

        cpp_font_def = f'{INDENT * (1 + INDENT_ADJ)}const Font& {font_var} = fonts[{font_idx}];'
        cpp_font_defs.append(cpp_font_def)
        print(f'Font "{font_var}": {font.memory_usage / 1000:.2f} kB')
        total_memory_usage += font.memory_usage

    print(f'Total memory usage: {total_memory_usage / 1000:.2f} kB')

    h_fonts_arr = f'{INDENT * (1 + INDENT_ADJ)}extern const std::array<const Font, {len(h_font_defs)}> fonts;'
    # h = f'{H_HEADER}{"\n".join(h_blob_defs)}{MIDDLE}{h_fonts_arr}\n{"\n".join(h_font_defs)}{H_FOOTER}'
    h = f'{H_HEADER}{h_fonts_arr}\n{"\n".join(h_font_defs)}{H_FOOTER}'

    cpp_header = CPP_HEADER_PACKED if bit_packing else CPP_HEADER
    cpp_font_arr = (
        f'{INDENT * (1 + INDENT_ADJ)}constexpr std::array<const Font, {len(cpp_font_defs)}> fonts = {{\n'
        + '\n\n'.join(cpp_font_arr_parts)
        + f'\n{INDENT * (1 + INDENT_ADJ)}}};'
    )
    cpp = f'{cpp_header}{"\n".join(cpp_blob_defs)}{MIDDLE}{cpp_font_arr}\n\n{"\n".join(cpp_font_defs)}{CPP_FOOTER}'

    return h, cpp, tuple(fonts)


def test_mode(fonts: tuple[Font, ...]) -> None:
    sizes = [str(font.size) for font in fonts]
    sizes_str = ', '.join(sizes[:-1])
    sizes_str += f', and {sizes[-1]}'

    def font_prompt() -> None:
        print('No font is currently selected')
        print(f'Available sizes are {sizes_str}')
        print('Enter "size xx" to select a font size')

    print()
    font_prompt()

    current_font: Font | None = None

    while True:
        user_input = input('> ')

        if user_input.startswith('size '):
            try:
                size = int(user_input[5:])
                found = False
                for font in fonts:
                    if font.size == size:
                        current_font = font
                        found = True
                        print(f'Selected size {size}')
                        break
                if not found:
                    raise ValueError(f'Failed to find size {size} font')
            except Exception as e:
                print(f'Error: {e}')
            continue

        if not current_font:
            font_prompt()
            continue

        width = 0
        parsed_chars: list[str] = []
        for c in user_input:
            code = ord(c)
            if code < 32 or code > 126:
                c = '?'
                code = ord(c)
            parsed_chars.append(c)
            glyph = current_font.glyphs[code - 32]
            width += glyph.advance
        parsed_str = ''.join(parsed_chars)
        print(f'String "{parsed_str}" is {width} px wide')


def main() -> None:
    # generate the fonts
    font_h, font_cpp, fonts = get_font_h_and_cpp(
        'NotoSans-Regular.ttf',
        (
            10,
            12,
            16,
            18,
            20,
            22,
            24,
            28,
            32,
            36,
        ),
        False,
        'NotoSans',
    )

    # parse args
    args = sys.argv[1:]

    # extract the -dry flag from args
    dry_run: bool = False
    if '-dry' in args:
        dry_run = True
        args = [arg for arg in args if arg != '-dry']

    if dry_run:
        return

    if '-test' in args:
        test_mode(fonts)
        return

    if not args:
        PITAR_SRC_DIR = Path('~/pitar-v2/src').expanduser()
    elif len(args) == 1:
        PITAR_SRC_DIR = Path(args[0]).expanduser()
    else:
        raise ValueError('Invalid argument count')

    if not PITAR_SRC_DIR.exists():
        raise ValueError(f'"{PITAR_SRC_DIR}" does not exist')
    if not PITAR_SRC_DIR.is_dir():
        raise ValueError(f'"{PITAR_SRC_DIR}" is not a dir')

    ssd1681_dir = PITAR_SRC_DIR / 'epd/ssd1681/'

    with open(ssd1681_dir / 'fonts.h', 'w', encoding='utf-8') as f:
        f.write(font_h)
    with open(ssd1681_dir / 'fonts.cpp', 'w', encoding='utf-8') as f:
        f.write(font_cpp)

    print(f'Wrote fonts.h and fonts.cpp to {ssd1681_dir.resolve()}')


if __name__ == '__main__':
    main()
