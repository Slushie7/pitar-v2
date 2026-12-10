#pragma once
#include <array>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>

#include "common/config.h"
#include "common/fmt.h"
#include "common/ioConfig.h"
#include "common/logging.h"
#include "lgpioWrapper/lgpioWrapper.h"

namespace pitar
{
    namespace gpio
    {
        namespace detail
        {
            inline std::uint16_t analog_mask = 0xFFF;
            inline lgpio::SPIDevice mcp3208;

            inline constexpr auto GPIO_LOOP_PERIOD = std::chrono::milliseconds(25);
            inline constexpr auto BTN_DEBOUNCE = std::chrono::milliseconds(25);
            inline constexpr auto ADC_READ_ATTEMPTS = 2;

            inline void recompute_analog_mask() noexcept
            {
                const int ignore_bits = config::get_analog_ignore_low_bits();
                analog_mask = static_cast<std::uint16_t>((0xFFF >> ignore_bits) << ignore_bits);
            }

            struct AnalogState
            {
                const bool enabled;
                const bool triggered;

                AnalogState(bool enabled_, bool triggered_)
                    : enabled(enabled_), triggered(triggered_)
                {
                }

                ~AnalogState() = default;
            };

            class AnalogChannel
            {
                friend struct GPIOHandler;

            public:
                const std::string name;

            protected:
                const std::uint8_t mcp_ch;
                bool enabled = true;
                bool isr_is_ready = false;

                virtual std::string class_name() const = 0;

                virtual void reset_state() noexcept
                {
                    enabled = true;
                    isr_is_ready = false;
                }

            public:
                AnalogChannel(const std::string& name_, std::uint8_t mcp_ch_)
                    : name(name_), mcp_ch(mcp_ch_)
                {
                }
                virtual ~AnalogChannel() = default;

                bool isr_ready() const noexcept
                {
                    return enabled && isr_is_ready;
                }

                void clear_isr() noexcept
                {
                    isr_is_ready = false;
                }

                void enable() noexcept
                {
                    enabled = true;
                }
                void disable() noexcept
                {
                    enabled = false;
                }

            protected:
                // Read the analog channel and fire its ISR if appropriate. Throws
                // std::runtime_error on read or ISR failure.
                virtual void update_state() = 0;

                // Reads the ADC channel for the AnalogChannel and returns the result, normalized to
                // the range [0.0, 1.0]
                double read_adc_channel()
                {
                    auto analog_read = [this] {
                        if (mcp_ch > 7)
                            throw std::logic_error(std::format(
                                "invalid MCP3208 channel {} (channel must be < 8)", mcp_ch));

                        std::array<std::uint8_t, 3> tx{
                            static_cast<std::uint8_t>(
                                0b110 | ((mcp_ch & 0b100) >>
                                         2)), // start bit (1) + single-ended (1) + MSB of channel
                            static_cast<std::uint8_t>(
                                (mcp_ch & 0b011)
                                << 6), // lower 2 bits of channel, receives MSB from MCP3208
                            0          // dummy byte
                        };

                        std::array<std::uint8_t, 3> rx{};

                        mcp3208.xfer(tx, rx);

                        constexpr std::uint8_t NULL_BIT = 0b0001'0000;
                        if (rx[1] & NULL_BIT)
                            throw std::runtime_error(std::format(
                                "positive null bit in MCP3208 response (channel={})", mcp_ch));

                        // Extract the 12-bit result from buffer
                        const int raw = ((rx[1] & 0b1111) << 8) | rx[2];
                        // normalize value to the range [0.0, 1.0]
                        return static_cast<double>(raw & analog_mask) /
                               static_cast<double>(analog_mask);
                    };

                    std::string last_err;

                    for (int attempt = 0; attempt < ADC_READ_ATTEMPTS; ++attempt)
                    {
                        try
                        {
                            return analog_read();
                        }
                        catch (...)
                        {
                            last_err = fmt::ex_what();
                        }
                    }

                    throw std::runtime_error(
                        std::format("failed to read MCP3208 channel {} ({})", mcp_ch, last_err));
                }
            };

            // Button

            struct ButtonState : public AnalogState
            {
                const bool pressed;
                const std::chrono::milliseconds duration_pressed;

                ButtonState(bool enabled_, bool triggered_, bool pressed_,
                            std::chrono::milliseconds duration_pressed_)
                    : AnalogState(enabled_, triggered_), pressed(pressed_),
                      duration_pressed(duration_pressed_)
                {
                }

                ~ButtonState() = default;
            };

            class Button : public AnalogChannel
            {
                friend struct GPIOHandler;

            public:
                enum class Trigger
                {
                    OnPress,
                    OnRelease
                };

            private:
                Trigger trigger = Trigger::OnPress;
                bool pressed = false;
                std::chrono::steady_clock::time_point first_pressed;
                // first low sample of a release that hasn't been debounced yet
                std::optional<std::chrono::steady_clock::time_point> first_released;

                std::chrono::milliseconds ms_since_first_pressed(
                    std::chrono::steady_clock::time_point time_pt =
                        std::chrono::steady_clock::now()) const
                {
                    return fmt::to_ms(time_pt - first_pressed);
                }

            public:
                Button(const std::string& name_, std::uint8_t mcp_ch_, Trigger trigger_)
                    : AnalogChannel(name_, mcp_ch_), trigger(trigger_)
                {
                }

                std::string class_name() const override
                {
                    return "Button";
                }

                bool is_pressed() const noexcept
                {
                    return enabled && pressed;
                }

                ButtonState get_state() const noexcept
                {
                    const auto duration_pressed =
                        pressed ? ms_since_first_pressed() : std::chrono::milliseconds{0};
                    return ButtonState{enabled, isr_is_ready, pressed, duration_pressed};
                }

            protected:
                virtual void update_state() override
                {
                    if (!enabled)
                        return;

                    double current_value = AnalogChannel::read_adc_channel();

                    if (current_value > 0.25 &&
                        current_value < 0.75) // indeterminate button state - skip
                        throw std::runtime_error("indeterminate button state");

                    const auto now = std::chrono::steady_clock::now();
                    std::chrono::milliseconds duration_pressed{};

                    if (current_value >= 0.5) // currently pressed
                    {
                        // a high sample cancels a pending release
                        first_released.reset();

                        if (!pressed) // unpressed -> pressed
                        {
                            // reset the debounce and ISR conditions
                            first_pressed = now;
                            isr_is_ready = false;
                            pressed = true;
                        }
                        else // continued press - check conditions for ISR
                        {
                            auto ms_since_pressed = ms_since_first_pressed(now);

                            if (trigger == Trigger::OnPress && !isr_is_ready &&
                                ms_since_pressed >= BTN_DEBOUNCE)
                            {
                                isr_is_ready = true;
                                duration_pressed = ms_since_pressed;
                            }
                        }
                    }
                    else if (pressed) // note: pressed still holds state from last read: button was
                                      // pressed, but has been released (pressed -> unpressed)
                    {
                        // the release counts once the button has read low for BTN_DEBOUNCE
                        if (!first_released.has_value())
                            first_released = now;
                        else if (now - first_released.value() >= BTN_DEBOUNCE) // debounce complete
                        {
                            // time between first_pressed and first_released
                            auto ms_pressed = ms_since_first_pressed(first_released.value());

                            if (trigger == Trigger::OnRelease && !isr_is_ready &&
                                ms_pressed >= BTN_DEBOUNCE)
                            {
                                // Trigger::OnRelease
                                isr_is_ready = true;
                                duration_pressed = ms_pressed;
                            }

                            pressed = false;
                            first_released.reset();
                        }
                    }
                }

                virtual void reset_state() noexcept override
                {
                    AnalogChannel::reset_state();
                    pressed = false;
                    first_pressed = {};
                    first_released.reset();
                    isr_is_ready = false;
                }
            };

            // Potentiometer

            struct PotState : public AnalogState
            {
                const std::optional<double> position;

                PotState(bool enabled_, bool triggered_, std::optional<double> position_)
                    : AnalogState(enabled_, triggered_), position(position_)
                {
                }

                ~PotState() = default;
            };

            class Potentiometer : public AnalogChannel
            {
                friend struct GPIOHandler;

            public:
                enum class Trigger
                {
                    OnRead,
                    OnChange
                };

            private:
                Trigger trigger = Trigger::OnChange;
                std::optional<double> position;  // range [0.0, 1.0]
                std::optional<double> last_read; // range [0.0, 1.0]
                int consec_same_reads = 0;

            public:
                Potentiometer(const std::string& name_, std::uint8_t mcp_ch_, Trigger trigger_)
                    : AnalogChannel(name_, mcp_ch_), trigger(trigger_)
                {
                }

                std::string class_name() const override
                {
                    return "Potentiometer";
                }

                std::optional<double> get_position() const noexcept
                {
                    return enabled ? position : std::nullopt;
                }

                PotState get_state() const noexcept
                {
                    return PotState{enabled, isr_is_ready, position};
                }

            protected:
                // Read the current ADC value for this potentiometer. If the value has changed since
                // the last read, trigger the ISR handler
                virtual void update_state() override
                {
                    double current_value;

                    if (!enabled)
                        return;

                    // try to read current value (throws on failure)
                    try
                    {
                        current_value = AnalogChannel::read_adc_channel();
                    }
                    catch (...)
                    {
                        last_read.reset();
                        consec_same_reads = 0;
                        throw;
                    }

                    // good read

                    // consecutive identical ADC reads needed for a reading
                    int consec_readings_needed = config::get_analog_consec_readings();

                    if (consec_readings_needed <= 1 || (current_value == last_read) ||
                        !last_read.has_value())
                    {
                        consec_same_reads++;
                        if (consec_same_reads >= consec_readings_needed)
                        {
                            if (trigger == Trigger::OnRead ||
                                (trigger == Trigger::OnChange && position != current_value))
                            {
                                isr_is_ready = true;
                            }
                            position = current_value;
                            consec_same_reads = consec_readings_needed; // clamp to prevent overflow
                        }
                    }
                    else
                        // current_value != last_read && last_read.has_value()
                        consec_same_reads = 1;

                    last_read = current_value;
                }

                virtual void reset_state() noexcept override
                {
                    AnalogChannel::reset_state();
                    position.reset();
                    last_read.reset();
                    consec_same_reads = 0;
                }
            };

            struct GPIOHandler
            {
                std::array<Button, 3> buttons;
                std::array<Potentiometer, 1> potentiometers;

                GPIOHandler(std::array<Button, 3> buttons_,
                            std::array<Potentiometer, 1> potentiometers_)
                    : buttons(buttons_), potentiometers(potentiometers_) {};
                ~GPIOHandler() = default;

                GPIOHandler(const GPIOHandler&) = delete;
                GPIOHandler& operator=(const GPIOHandler&) = delete;
                GPIOHandler(GPIOHandler&&) = delete;
                GPIOHandler& operator=(GPIOHandler&&) = delete;

                void update_channels()
                {
                    auto do_update_channels = []<typename R>(R& channels)
                        requires std::derived_from<std::ranges::range_value_t<R>, AnalogChannel>
                    {
                        for (auto& ch : channels)
                        {
                            try
                            {
                                ch.update_state();
                            }
                            catch (...)
                            {
                                logging::error("Failed to update state for {} {} ({})",
                                               ch.class_name(), ch.name, fmt::ex_what());
                            }
                        }
                    };

                    do_update_channels(buttons);
                    do_update_channels(potentiometers);
                }

                void reset_channels()
                {
                    auto do_reset_channels = []<typename R>(R& channels)
                        requires std::derived_from<std::ranges::range_value_t<R>, AnalogChannel>
                    {
                        for (auto& ch : channels)
                            ch.reset_state();
                    };

                    do_reset_channels(buttons);
                    do_reset_channels(potentiometers);
                }
            };

            // GPIO handler for Pitar's GPIO (needed to call protected AnalogChannel::update_state)
            inline GPIOHandler gpio_handler{
                std::to_array<Button>({
                    {"button_left", io_config::BTN_LEFT_CH, Button::Trigger::OnRelease},
                    {"button_mode", io_config::BTN_MODE_CH, Button::Trigger::OnRelease},
                    {"button_right", io_config::BTN_RIGHT_CH, Button::Trigger::OnRelease},
                }),
                std::to_array<Potentiometer>({
                    {"pot_input", io_config::POT_INPUT_CH, Potentiometer::Trigger::OnChange},
                })};
        } // namespace detail

        inline detail::Button& btn_left = detail::gpio_handler.buttons[0];
        inline detail::Button& btn_mode = detail::gpio_handler.buttons[1];
        inline detail::Button& btn_right = detail::gpio_handler.buttons[2];
        inline detail::Potentiometer& pot_input = detail::gpio_handler.potentiometers[0];

        inline void update_channels()
        {
            detail::gpio_handler.update_channels();
        }

        inline void reset_channels()
        {
            detail::gpio_handler.reset_channels();
        }

        inline void init() noexcept
        {
            // use the current config option values to compute analog_mask
            detail::recompute_analog_mask();

            detail::gpio_handler.reset_channels();

            try
            {
                detail::mcp3208.open(io_config::MCP_SPI_BUS, io_config::MCP_SPI_CH,
                                     io_config::MCP_SPI_SPD);
            }
            catch (...)
            {
                logging::error("failed to initialize SPI for MCP3208 ({})", fmt::ex_what());
            }
        }

        inline void teardown() noexcept
        {
            try
            {
                detail::mcp3208.close();
            }
            catch (...)
            {
                logging::error("failed to close SPI{}.{} ({})", io_config::MCP_SPI_BUS,
                               io_config::MCP_SPI_CH, fmt::ex_what());
            }
        }
    } // namespace gpio
} // namespace pitar
