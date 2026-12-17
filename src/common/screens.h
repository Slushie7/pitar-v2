#pragma once
#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <string>
#include <typeinfo>

#include "common/events.h"
#include "common/pitarVersion.h"
#include "modules/ssd1681/ssd1681.h"

namespace pitar
{
    namespace screen
    {
        using namespace ssd1681;

        struct Screen
        {
            std::string text;
            bool allow_partial_refresh;

            virtual ~Screen() = default;

            virtual std::string class_name() const
            {
                return "Screen";
            }

            virtual std::string to_string() const
            {
                return std::format("{}: text=\"{}\", allow_partial_refresh={}", class_name(), text,
                                   allow_partial_refresh);
            }

            virtual int paint_screen(EPDDriver& display) const
            {
                display.fill(Color::White);
                return 0;
            }

            friend bool operator==(const Screen& lhs, const Screen& rhs)
            {
                if (typeid(lhs) != typeid(rhs))
                    return false;
                return lhs.equals(rhs);
            }

        protected:
            Screen(const Screen&) = default;
            Screen(Screen&&) = default;
            Screen& operator=(const Screen&) = default;
            Screen& operator=(Screen&&) = default;

            explicit Screen(std::string text_, bool allow_partial_refresh_)
                : text(text_), allow_partial_refresh(allow_partial_refresh_)
            {
            }

            virtual bool equals(const Screen& other) const
            {
                return text == other.text;
            }
        };

        namespace detail
        {
            inline const fonts::Font& TOPBAR_FONT = fonts::NotoSans_16;
            inline const fonts::Font& TEXT_FONT = fonts::NotoSans_24;

            inline const fonts::Font& ALERT_HEADER_FONT = fonts::NotoSans_24;
            inline const fonts::Font& ALERT_TEXT_FONT = fonts::NotoSans_20;
            inline const fonts::Font& ALERT_FOOTER_FONT = fonts::NotoSans_18;

            static constexpr int BASE_PADDING = 3;

            // Sets len and width such that the ratio of len to width is len_to_width, but neither
            // len nor width will be larger than their original values
            inline void enforce_aspect_ratio(int& len, int& width, const int len_to_width)
            {
                if (len > width * len_to_width)
                    len = width * len_to_width;
                else if (width > len / len_to_width)
                    width = len / len_to_width;
            }

            struct WithBatteryState : public Screen
            {
                std::optional<events::BatteryState> battery_state;

                explicit WithBatteryState(std::string text_, bool allow_partial_refresh_,
                                          std::optional<events::BatteryState> battery_state_)
                    : Screen(text_, allow_partial_refresh_), battery_state(battery_state_)
                {
                }

            public:
                virtual std::string class_name() const override
                {
                    return "WithBatteryState";
                }

                virtual std::string to_string() const override
                {
                    std::string battery_state_str;
                    if (!battery_state.has_value())
                        battery_state_str = "unknown";
                    else
                    {
                        auto bat_state = battery_state.value();
                        battery_state_str =
                            std::format("{{charge_level={}%, is_charging={}, time_rem={}}}",
                                        bat_state.charge_level, bat_state.is_charging,
                                        bat_state.time_rem.has_value()
                                            ? std::format("{}h {}m", bat_state.time_rem->hours,
                                                          bat_state.time_rem->minutes)
                                            : "unknown");
                    }

                    return Screen::to_string() +
                           std::format(", battery_state={}", battery_state_str);
                }

            protected:
                WithBatteryState(const WithBatteryState&) = default;
                WithBatteryState(WithBatteryState&&) = default;
                WithBatteryState& operator=(const WithBatteryState&) = default;
                WithBatteryState& operator=(WithBatteryState&&) = default;

                bool equals(const Screen& other) const override
                {
                    if (!Screen::equals(other))
                        return false;

                    const auto& o = static_cast<const WithBatteryState&>(other);

                    if (!battery_state.has_value() && !o.battery_state.has_value())
                        return true;

                    // compare BatteryStates without considering their time_rem - most
                    // Screens deriving from WithBatteryState simply draw the battery icon
                    // without displaying the estimated charge time remaining. The one screen
                    // that needs it (TelemetryScreen) does its own comparison
                    return battery_state.has_value() && o.battery_state.has_value() &&
                           battery_state->eq_without_time_rem(o.battery_state.value());
                }

                Bounds draw_battery(EPDDriver& display, int cx, int cy, int length, int width,
                                    int padding, int thickness) const
                {
                    if (length <= 0 || width <= 0)
                        return Bounds(0, 0, 0, 0);

                    const int charge = battery_state.has_value()
                                           ? std::clamp(battery_state->charge_level, 0, 100)
                                           : 0;

                    // the outline's brush extends (thickness / 2) past each edge: factor that
                    // into the total len and width
                    length = std::max(0, length - 2 * (thickness / 2));
                    width = std::max(0, width - 2 * (thickness / 2));

                    // body (rect outline and nub) coords
                    const int nl = length / 9;          // nub len
                    const int bl = length * 8 / 9;      // battery body len
                    const int ix0 = cx - (bl + nl) / 2; // main reference point: point on the
                    const int iy0 = cy - width / 2;     // battery's outline closest to (0, 0)
                    const int ix1 = ix0 + bl;           // bottom-right corner of
                    const int iy1 = iy0 + width;        // the battery's body
                    const int nx0 = ix1;                // nub x0
                    const int nx1 = ix1 + nl;           // nub x1
                    const int ny0 = iy0 + width / 4;    // nub y0
                    const int ny1 = iy1 - width / 4;    // nub y1
                    const int bcx = (ix0 + nx1) / 2;    // battery icon (with nub) center x

                    // charge level (filled area) coords
                    const int cx0 = ix0 + 1 + padding + thickness / 2;   // charge fill area x0
                    const int cx1 = nx1 - (1 + padding + thickness / 2); // charge fill area x1
                    const int cy0 = iy0 + 1 + padding + thickness / 2;   // charge fill area y0
                    const int cy1 = iy1 - (1 + padding + thickness / 2); // charge fill area y1
                    const int tcw = cy1 - cy0;                           // charge area width
                    const int tcl = cx1 - cx0; // total charge len (full + empty)

                    if (tcw <= 0 || tcl <= 0)
                        return Bounds(0, 0, 0, 0);

                    const int cfl = tcl * charge / 100; // charge: filled len
                    const int cel = tcl - cfl;          // charge: empty len

                    // fill the charge area
                    display.fill_rect(cx0, cy0, cx0 + cfl, cy1); // full part
                    display.fill_rect(cx0 + cfl, cy0, cx0 + cfl + cel, cy1, Color::White,
                                      Dither::Light); // empty part

                    // apply the cutouts around the nub
                    display.fill_rect(nx0 - (padding + thickness / 2), iy0, nx1,
                                      ny0 + (padding + thickness / 2), Color::White);
                    display.fill_rect(nx0 - (padding + thickness / 2),
                                      ny1 - (padding + thickness / 2), nx1, iy1, Color::White);

                    // draw the battery outline
                    Point points[] = {// body
                                      {ix0, iy0},
                                      {ix1, iy0},
                                      // nub
                                      {nx0, ny0},
                                      {nx1, ny0},
                                      {nx1, ny1},
                                      {nx0, ny1},
                                      // body
                                      {ix1, iy1},
                                      {ix0, iy1}};
                    display.draw_polygon(points, thickness, Color::Black, Brush::Square);

                    if (!battery_state.has_value())
                    {
                        // draw a big question mark
                        const fonts::Font& bat_unknown_font = fonts::get_best(tcw);
                        display.draw_string({
                            .x = bcx,
                            .y = cy,
                            .font = bat_unknown_font,
                            .text = "?",
                            .align = Align::Center,
                            .v_align = VAlign::Center,
                            .fill_bg = true,
                            .fill_bg_padding = Padding{2},
                        });
                    }
                    else if (battery_state->is_charging)
                    {
                        // draw a lightning bolt
                        const double z = static_cast<double>(cy1 - cy0) * 0.2; // overall size
                        const int small_z = static_cast<int>(z / 2.8);
                        const int big_z = static_cast<int>(z * 2.2);
                        const auto p1 = Point{bcx, cy + small_z};
                        const auto p2 = Point{bcx - static_cast<int>(z), cy + small_z};
                        const auto p3 = Point{bcx + small_z, cy - big_z};
                        const auto p4 = Point{bcx, cy - small_z};
                        const auto p5 = Point{bcx + static_cast<int>(z), cy - small_z};
                        const auto p6 = Point{bcx - small_z, cy + big_z};
                        display.fill_triangle(p1, p2, p3);
                        display.fill_triangle(p4, p5, p6);
                        Point pts[]{p1, p2, p3, p4, p5, p6};
                        display.draw_polygon(pts, 1, Color::White);
                    }
                    else if (charge <= 25)
                    {
                        // draw a big exclamation point
                        const fonts::Font& bat_unknown_font = fonts::get_best(tcw);
                        display.draw_string({
                            .x = bcx,
                            .y = cy,
                            .font = bat_unknown_font,
                            .text = "!",
                            .align = Align::Center,
                            .v_align = VAlign::Center,
                            .fill_bg = true,
                            .fill_bg_padding = Padding{2},
                        });
                    }

                    const int brush_ext = thickness / 2;
                    return Bounds(ix0 - brush_ext, nx1 + brush_ext + 1, iy0 - brush_ext,
                                  iy1 + brush_ext + 1);
                }
            };

            struct WithHeader : public WithBatteryState
            {
                explicit WithHeader(std::string text_, bool allow_partial_refresh_,
                                    std::optional<events::BatteryState> battery_state_)
                    : WithBatteryState(text_, allow_partial_refresh_, battery_state_)
                {
                }

                virtual std::string class_name() const override
                {
                    return "WithHeader";
                }

                virtual int paint_screen(EPDDriver& display) const override
                {
                    int y = Screen::paint_screen(display);

                    y += BASE_PADDING;
                    auto header_metrics = display.draw_string({
                        .x = BASE_PADDING,
                        .y = y,
                        .font = TOPBAR_FONT,
                        .text = pitar::PIPEDAL_VERSION,
                    });

                    int bat_cy = y + header_metrics.height() / 2;
                    int bat_w = header_metrics.height();
                    int bat_l = bat_w * 2;
                    int bat_cx = display.width() - 1 - BASE_PADDING - bat_l / 2;
                    draw_battery(display, bat_cx, bat_cy, bat_l, bat_w, 1, 1);

                    y += header_metrics.height() + BASE_PADDING;
                    display.draw_line_horiz(y);
                    y += 1;

                    return y;
                }

            protected:
                WithHeader(const WithHeader&) = default;
                WithHeader(WithHeader&&) = default;
                WithHeader& operator=(const WithHeader&) = default;
                WithHeader& operator=(WithHeader&&) = default;
            };

            struct WithChargeAlert : public WithBatteryState
            {
                std::string header;
                std::string footer;

                explicit WithChargeAlert(std::string header_, std::string message,
                                         std::string footer_,
                                         std::optional<events::BatteryState> battery_state_)
                    : WithBatteryState(message, false, battery_state_), header(header_),
                      footer(footer_)
                {
                }

                virtual std::string class_name() const override
                {
                    return "WithChargeAlert";
                }

                virtual std::string to_string() const override
                {
                    return WithBatteryState::to_string() +
                           std::format(", header=\"{}\", footer=\"{}\"", header, footer);
                }

                virtual int paint_screen(EPDDriver& display) const override
                {
                    int upper_bottom = WithBatteryState::paint_screen(display);
                    int content_bottom = upper_bottom;

                    // draw the upper text (header + text)

                    upper_bottom += BASE_PADDING;

                    auto margin_bounds = display.margin_bounds(BASE_PADDING);

                    if (!header.empty())
                    {
                        auto header_metrics = display.draw_string({
                            .x = display.center_x(),
                            .y = upper_bottom,
                            .font = ALERT_HEADER_FONT,
                            .text = header,
                            .align = Align::Center,
                            .sizing = TextSizing::AutoShrink,
                            .bounds = margin_bounds,
                        });

                        upper_bottom = header_metrics.bottom + BASE_PADDING;
                        content_bottom = header_metrics.bottom;
                    }

                    if (!text.empty())
                    {
                        auto text_metrics = display.draw_string({
                            .x = display.center_x(),
                            .y = upper_bottom,
                            .font = ALERT_TEXT_FONT,
                            .text = text,
                            .align = Align::Center,
                            .sizing = TextSizing::AutoShrink,
                            .bounds = margin_bounds,
                        });

                        upper_bottom = text_metrics.bottom + BASE_PADDING;
                        content_bottom = text_metrics.bottom;
                    }

                    // draw the lower text (footer)

                    int lower_top = display.height() - 1 - BASE_PADDING;

                    if (!footer.empty())
                    {
                        auto footer_metrics = display.draw_string({
                            .x = display.center_x(),
                            .y = lower_top - 1,
                            .font = detail::ALERT_FOOTER_FONT,
                            .text = footer,
                            .align = Align::Center,
                            .v_align = VAlign::Bottom,
                            .sizing = TextSizing::AutoShrink,
                            .bounds = margin_bounds,
                        });

                        lower_top = footer_metrics.top - BASE_PADDING;
                        content_bottom = footer_metrics.bottom;
                    }

                    // draw the battery icon

                    int bat_len = display.width() - 2 * BASE_PADDING;
                    int bat_width = (lower_top + 1) - upper_bottom;
                    enforce_aspect_ratio(bat_len, bat_width, 2);
                    const int cy = (upper_bottom + (lower_top + 1)) / 2;
                    auto bat_bounds =
                        draw_battery(display, display.center_x(), cy, bat_len, bat_width, 5, 5);

                    return std::max(bat_bounds.bottom, content_bottom);
                }

            protected:
                WithChargeAlert(const WithChargeAlert&) = default;
                WithChargeAlert(WithChargeAlert&&) = default;
                WithChargeAlert& operator=(const WithChargeAlert&) = default;
                WithChargeAlert& operator=(WithChargeAlert&&) = default;

                bool equals(const Screen& other) const override
                {
                    const auto& o = static_cast<const WithChargeAlert&>(other);
                    return detail::WithBatteryState::equals(other) && header == o.header &&
                           footer == o.footer;
                }
            };

            struct TextNoticeBase : public Screen
            {
                explicit TextNoticeBase(std::string message) : Screen(message, false)
                {
                }

                virtual std::string class_name() const override
                {
                    return "TextNoticeBase";
                }

                virtual int paint_screen(EPDDriver& display) const override
                {
                    int y = Screen::paint_screen(display);

                    y = (y + display.height()) / 2; // centered vertically

                    auto text_metrics = display.draw_string({
                        .x = display.center_x(),
                        .y = y,
                        .font = detail::ALERT_TEXT_FONT,
                        .text = text,
                        .wrap = Wrap::Word,
                        .align = Align::Center,
                        .v_align = VAlign::Center,
                        .sizing = TextSizing::AutoBoth,
                        .bounds = display.margin_bounds(BASE_PADDING),
                    });

                    return text_metrics.bottom;
                }

            protected:
                TextNoticeBase(const TextNoticeBase&) = default;
                TextNoticeBase(TextNoticeBase&&) = default;
                TextNoticeBase& operator=(const TextNoticeBase&) = default;
                TextNoticeBase& operator=(TextNoticeBase&&) = default;
            };

            struct TextScreenBase : public WithHeader
            {
                explicit TextScreenBase(std::string text_,
                                        std::optional<events::BatteryState> battery_state_)
                    : detail::WithHeader(text_, false, battery_state_)
                {
                }

                virtual std::string class_name() const override
                {
                    return "TextScreenBase";
                }

                virtual int paint_screen(EPDDriver& display) const override
                {
                    int y = WithHeader::paint_screen(display);

                    y += BASE_PADDING;

                    auto text_metrics = display.draw_string({
                        .x = detail::BASE_PADDING,
                        .y = y,
                        .font = detail::TEXT_FONT,
                        .text = text,
                        .wrap = Wrap::Word,
                        .bounds = display.margin_bounds(detail::BASE_PADDING),
                    });

                    y = text_metrics.bottom;

                    return y;
                }

            protected:
                TextScreenBase(const TextScreenBase&) = default;
                TextScreenBase(TextScreenBase&&) = default;
                TextScreenBase& operator=(const TextScreenBase&) = default;
                TextScreenBase& operator=(TextScreenBase&&) = default;
            };
        } // namespace detail

        struct TelemetryScreen final : public detail::TextScreenBase
        {
            explicit TelemetryScreen(std::string preset_name,
                                     std::optional<events::BatteryState> battery_state_)
                : detail::TextScreenBase(preset_name, battery_state_)
            {
            }

            virtual std::string class_name() const override
            {
                return "TelemetryScreen";
            }

        private:
            std::string battery_telemetry_text() const
            {
                if (!battery_state.has_value())
                    // failed to read MAX17048
                    return "Battery: ?";

                if (battery_state->is_charging)
                    return "Charging";

                if (!battery_state->time_rem.has_value())
                    // no charge or discharge
                    return "Battery: > 99h";

                std::string time_str;

                const auto [hrs_rem, mins_rem] = battery_state->time_rem.value();

                if (hrs_rem > 99)
                    time_str = "> 99h";
                else if (hrs_rem >= 1)
                    time_str = std::format("{}h {}m", hrs_rem, mins_rem);
                else
                    time_str = std::format("{}m", mins_rem);

                return std::format("Battery: {}", time_str);
            }

        public:
            virtual int paint_screen(EPDDriver& display) const override
            {
                int y = detail::TextScreenBase::paint_screen(display);

                y += detail::BASE_PADDING;

                auto text_metrics = display.draw_string({
                    .x = detail::BASE_PADDING,
                    .y = y,
                    .font = detail::TEXT_FONT,
                    .text = battery_telemetry_text(),
                    .wrap = Wrap::Word,
                    .bounds = display.margin_bounds(detail::BASE_PADDING),
                });

                return text_metrics.bottom;
            }

        protected:
            bool equals(const Screen& other) const override
            {
                const auto& o = static_cast<const TelemetryScreen&>(other);
                return detail::TextScreenBase::equals(other) &&
                       battery_telemetry_text() == o.battery_telemetry_text();
            }
        };

        struct AnalogScreen final : public detail::WithHeader
        {
            double value;
            double value_min;
            double value_max;

            explicit AnalogScreen(std::string param, double value_, double value_min_,
                                  double value_max_, bool allow_partial_refresh_,
                                  std::optional<events::BatteryState> battery_state_)
                : detail::WithHeader(param, allow_partial_refresh_, battery_state_),
                  value(std::round(value_ * 10.0) / 10.0), // round value to one decimal place
                  value_min(value_min_), value_max(value_max_)
            {
            }

            virtual std::string class_name() const override
            {
                return "AnalogScreen";
            }

            virtual std::string to_string() const override
            {
                return detail::WithHeader::to_string() +
                       std::format(", value={}, value_min={}, value_max={}", value, value_min,
                                   value_max);
            }

            virtual int paint_screen(EPDDriver& display) const override
            {
                static constexpr double PI = 3.14159265358979323846;

                int y = detail::WithHeader::paint_screen(display);

                y += detail::BASE_PADDING;

                auto margin_bounds = display.margin_bounds(detail::BASE_PADDING);

                // draw the text centered below the header
                auto msg_metrics = display.draw_string({
                    .x = display.center_x(),
                    .y = y,
                    .font = detail::TEXT_FONT,
                    .text = text,
                    .wrap = Wrap::Word,
                    .align = Align::Center,
                    .bounds = margin_bounds,
                });
                y += msg_metrics.height() + detail::BASE_PADDING;

                // draw the value string centered at the bottom of the screen
                std::string value_str = std::format("{:.1f} dB", value);
                auto val_metrics = display.draw_string({
                    .x = display.center_x(),
                    .y = display.height() - detail::BASE_PADDING - 1,
                    .font = detail::TEXT_FONT,
                    .text = std::move(value_str),
                    .wrap = Wrap::Word,
                    .align = Align::Center,
                    .v_align = VAlign::Bottom,
                    .bounds = margin_bounds,
                });

                // constants affecting the dial's appearance
                constexpr double THICKNESS_FRAC =
                    3.0 / 10.0; // how thick the dial outline is compared to given radius
                constexpr double DIAL_LEN_RAD =
                    PI * 3.0 / 2.0; // radians from the dial's minimum to its maximum
                constexpr double MIN_ANGLE_RAD =
                    DIAL_LEN_RAD / 2.0 + // direction of the indicator's minimum position
                    (PI / 2.0);          // in radians
                constexpr double CIRCLE_CUTOUT_LEN_RAD = 2.0 * PI - DIAL_LEN_RAD;

                // draw the outer circle part
                const int dial_size =
                    val_metrics.top - y - detail::BASE_PADDING; // dial width/height (in pixels)
                const int dial_r = dial_size / 2;               // radius (in pixels)
                const int dial_cx = display.center_x();         // center x-coord
                const int dial_cy = y + dial_r;                 // center y-coord
                const double inner_radius = dial_r * (1.0 - THICKNESS_FRAC);

                // draw the dial annulus
                display.fill_annulus(dial_cx, dial_cy, static_cast<int>(inner_radius), dial_r,
                                     Color::Black, Dither::Medium);
                // erase a radial cutout at the bottom of the annulus
                display.fill_sector_rad(dial_cx, dial_cy, dial_r, MIN_ANGLE_RAD,
                                        MIN_ANGLE_RAD + CIRCLE_CUTOUT_LEN_RAD, Color::White);

                // drawing the value indicator
                const double clamped_value =
                    std::clamp(value, value_min,
                               value_max); // clamp the visual value to the limits of the dial
                const double value_frac =
                    (clamped_value - value_min) / // how far into the dial our value's position is
                    (value_max - value_min);      // range [0.0, 1.0]
                const double angle =
                    MIN_ANGLE_RAD -
                    value_frac * DIAL_LEN_RAD;              // angle the value indicator is pointing
                const double perp_angle = angle + PI / 2.0; // angle rotated 90 degrees CCW

                const double ind_dir_x = std::cos(angle);
                const double ind_dir_y = -std::sin(angle);
                const double ind_perp_dir_x = std::cos(perp_angle);
                const double ind_perp_dir_y = -std::sin(perp_angle);

                const double value_x =
                    dial_cx + ind_dir_x * dial_r; // point on the circle where value_angle points
                const double value_y =
                    dial_cy + ind_dir_y * dial_r; // point on the circle where value_angle points
                const double ind_half_width = static_cast<double>(dial_r) * THICKNESS_FRAC / 2.0;

                const double ind_top_left_x = value_x + ind_perp_dir_x * ind_half_width;
                const double ind_top_left_y = value_y + ind_perp_dir_y * ind_half_width;
                const double ind_top_right_x = value_x - ind_perp_dir_x * ind_half_width;
                const double ind_top_right_y = value_y - ind_perp_dir_y * ind_half_width;
                const double ind_bottom_left_x = dial_cx + ind_perp_dir_x * ind_half_width;
                const double ind_bottom_left_y = dial_cy + ind_perp_dir_y * ind_half_width;
                const double ind_bottom_right_x = dial_cx - ind_perp_dir_x * ind_half_width;
                const double ind_bottom_right_y = dial_cy - ind_perp_dir_y * ind_half_width;

                // the indicator's corners
                const Point ind_top_left{ind_top_left_x, ind_top_left_y};
                const Point ind_top_right{ind_top_right_x, ind_top_right_y};
                const Point ind_bottom_left{ind_bottom_left_x, ind_bottom_left_y};
                const Point ind_bottom_right{ind_bottom_right_x, ind_bottom_right_y};

                // clear the indicator and the gap on both sides of it in one white quad.
                // Drawn before the indicator, so the white fill can't erase any of its edge
                // pixels, and it reaches right under the indicator's edges, so no dithered
                // fringe from the annulus is left between the indicator and the gap.
                const double ind_padding = 1.0; // space between value indicator and dial annulus
                // const double ind_padding =
                //     ind_half_width /
                //     2.0;
                const double gap_half_width = ind_half_width + ind_padding;

                const Point gap_top_left{value_x + ind_perp_dir_x * gap_half_width,
                                         value_y + ind_perp_dir_y * gap_half_width};
                const Point gap_top_right{value_x - ind_perp_dir_x * gap_half_width,
                                          value_y - ind_perp_dir_y * gap_half_width};
                const Point gap_bottom_right{dial_cx - ind_perp_dir_x * gap_half_width,
                                             dial_cy - ind_perp_dir_y * gap_half_width};
                const Point gap_bottom_left{dial_cx + ind_perp_dir_x * gap_half_width,
                                            dial_cy + ind_perp_dir_y * gap_half_width};
                display.fill_quadrilateral(gap_top_left, gap_top_right, gap_bottom_right,
                                           gap_bottom_left, Color::White);

                // draw the value indicator on top
                display.fill_quadrilateral(ind_top_left, ind_top_right, ind_bottom_right,
                                           ind_bottom_left);

                return val_metrics.bottom;
            }

        protected:
            bool equals(const Screen& other) const override
            {
                const auto& o = static_cast<const AnalogScreen&>(other);
                return detail::WithHeader::equals(other) && value == o.value &&
                       value_min == o.value_min && value_max == o.value_max;
            }
        };

        struct ShutdownPending final : public detail::WithChargeAlert
        {
            int seconds_remaining;

            explicit ShutdownPending(int seconds_remaining_,
                                     std::optional<events::BatteryState> battery_state_)
                : detail::WithChargeAlert(
                      "LOW BATTERY",
                      seconds_remaining_ > 0 ? std::format("Shutdown in {}s", seconds_remaining_)
                                             : "Shutdown Imminent",
                      seconds_remaining_ > 0 ? "Left+Right to Cancel" : "", battery_state_),
                  seconds_remaining(seconds_remaining_)
            {
            }

            virtual std::string class_name() const override
            {
                return "ShutdownPending";
            }

            virtual std::string to_string() const override
            {
                return detail::WithChargeAlert::to_string() +
                       std::format(", seconds_remaining={}", seconds_remaining);
            }

        protected:
            bool equals(const Screen& other) const override
            {
                const auto& o = static_cast<const ShutdownPending&>(other);
                return detail::WithChargeAlert::equals(other) &&
                       seconds_remaining == o.seconds_remaining;
            }
        };

        struct PleaseRecharge final : public detail::WithChargeAlert
        {
            explicit PleaseRecharge(std::optional<events::BatteryState> battery_state_)
                : detail::WithChargeAlert("", "Please Recharge", "", battery_state_)
            {
            }

            virtual std::string class_name() const override
            {
                return "PleaseRecharge";
            }
        };

        struct TextScreen final : public detail::TextScreenBase
        {
            explicit TextScreen(std::string text_,
                                std::optional<events::BatteryState> battery_state_)
                : detail::TextScreenBase(text_, battery_state_)
            {
            }

            virtual std::string class_name() const override
            {
                return "TextScreen";
            }
        };

        struct TextNotice final : public detail::TextNoticeBase
        {
            explicit TextNotice(std::string message) : TextNoticeBase(message)
            {
            }

            virtual std::string class_name() const override
            {
                return "TextNotice";
            }
        };

        struct TextAlert final : public detail::TextNoticeBase
        {
            std::chrono::milliseconds display_for;

            explicit TextAlert(std::string message, std::chrono::milliseconds display_for_)
                : TextNoticeBase(message), display_for(display_for_)
            {
            }

            virtual std::string class_name() const override
            {
                return "TextAlert";
            }

            virtual std::string to_string() const override
            {
                return TextNoticeBase::to_string() + std::format(", display_for={}", display_for);
            }

        protected:
            bool equals(const Screen& other) const override
            {
                const auto& o = static_cast<const TextAlert&>(other);
                return TextNoticeBase::equals(other) && display_for == o.display_for;
            }
        };

        struct Blank final : public Screen
        {
            explicit Blank() : Screen("", false)
            {
            }

            virtual std::string class_name() const override
            {
                return "Blank";
            }
        };
    } // namespace screen
} // namespace pitar
