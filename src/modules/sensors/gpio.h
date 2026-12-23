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
#include <mutex>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>

#include "common/config.h"
#include "common/events.h"
#include "common/fmt.h"
#include "common/ioConfig.h"
#include "common/lgpioWrapper/lgpioWrapper.h"
#include "common/logging.h"

namespace pitar
{
    namespace gpio
    {
        namespace detail
        {
            using clock = std::chrono::steady_clock;

            inline std::mutex gpio_mtx;
            inline std::uint16_t analog_mask = 0xFFF;
            inline lgpio::SPIDevice mcp3208;

            inline constexpr auto BTN_DEBOUNCE = std::chrono::milliseconds(20);
            inline constexpr auto ADC_READ_ATTEMPTS = 2;

            struct AnalogState
            {
                const bool enabled;

                AnalogState(bool enabled_) : enabled(enabled_)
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

                virtual constexpr std::string class_name() const = 0;

                virtual void reset_state(const std::unique_lock<std::mutex>&) noexcept
                {
                    enabled = true;
                }

            public:
                AnalogChannel(const std::string& name_, std::uint8_t mcp_ch_)
                    : name(name_), mcp_ch(mcp_ch_)
                {
                }
                virtual ~AnalogChannel() = default;

                AnalogChannel(const AnalogChannel&) = delete;
                AnalogChannel& operator=(const AnalogChannel&) = delete;
                AnalogChannel(AnalogChannel&&) = delete;
                AnalogChannel& operator=(AnalogChannel&&) = delete;

                void enable()
                {
                    std::lock_guard lock(gpio_mtx);
                    enabled = true;
                }

                void disable()
                {
                    std::lock_guard lock(gpio_mtx);
                    enabled = false;
                }

            protected:
                // Read the analog channel and fire its ISR if appropriate. Throws
                // std::runtime_error on read or ISR failure.
                virtual void update_state(const std::unique_lock<std::mutex>&,
                                          const clock::time_point) = 0;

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

                ButtonState(bool enabled_, bool pressed_,
                            std::chrono::milliseconds duration_pressed_)
                    : AnalogState(enabled_), pressed(pressed_), duration_pressed(duration_pressed_)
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
                events::EventButton event_button;
                Trigger trigger = Trigger::OnPress;
                bool pressed = false;
                // post-debouncing
                std::optional<clock::time_point> pressed_at = std::nullopt;
                // post-debouncing
                std::optional<clock::time_point> released_at = std::nullopt;
                // first high sample of a press that hasn't been debounced yet
                std::optional<clock::time_point> first_pressed = std::nullopt;
                // first low sample of a release that hasn't been debounced yet
                std::optional<clock::time_point> first_released = std::nullopt;
                bool isr_triggered = false;

            public:
                Button(const std::string& name_, std::uint8_t mcp_ch_,
                       events::EventButton event_button_, Trigger trigger_)
                    : AnalogChannel(name_, mcp_ch_), event_button(event_button_), trigger(trigger_)
                {
                }

                constexpr std::string class_name() const override
                {
                    return "Button";
                }

                bool is_pressed() const noexcept
                {
                    std::lock_guard lock(gpio_mtx);
                    return enabled && pressed_at.has_value();
                }

                ButtonState get_state() const noexcept
                {
                    std::lock_guard lock(gpio_mtx);

                    const auto duration_pressed =
                        pressed ? fmt::to_ms(clock::now() - pressed_at.value())
                                : std::chrono::milliseconds{0};

                    return ButtonState{enabled, pressed, duration_pressed};
                }

                events::EventButton get_event_button() const noexcept
                {
                    return event_button;
                }

                // True if the button is down now, and went down before `t`
                bool pressed_before(clock::time_point t) const noexcept
                {
                    std::lock_guard lock(gpio_mtx);
                    return enabled && pressed_at.has_value() && pressed_at.value() < t;
                }

                void abort_isr_event() noexcept
                {
                    std::lock_guard lock(gpio_mtx);
                    isr_triggered = true;
                }

            protected:
                virtual void update_state(const std::unique_lock<std::mutex>&,
                                          const clock::time_point now) override
                {
                    if (!enabled)
                        return;

                    double current_value = AnalogChannel::read_adc_channel();

                    if (current_value > 0.25 && current_value < 0.75)
                    {
                        // indeterminate button state - skip this read
                        logging::debug("Indeterminate button state for {}", name);
                        return;
                    }

                    if (current_value >= 0.5) // currently pressed
                    {
                        if (!first_pressed.has_value())
                        {
                            // first press (start waiting for debounce period to finish)
                            first_pressed = now;
                            pressed_at.reset();
                            isr_triggered = false;
                        }
                        else if (!pressed_at.has_value() &&
                                 now - first_pressed.value() >= BTN_DEBOUNCE)
                        {
                            // debounce period completed - consider button pressed
                            pressed_at = now;
                            pressed = true;
                            if (trigger == Trigger::OnPress && !isr_triggered)
                            {
                                isr_triggered = true;
                                events::add_event(events::ButtonPressedEvent{
                                    event_button, std::chrono::milliseconds{0}, now, std::nullopt});
                            }
                        }
                        // cancel any pending release
                        first_released.reset();
                        released_at.reset();
                    }
                    else // currently unpressed
                    {
                        if (pressed_at.has_value())
                        {
                            if (!first_released.has_value())
                                first_released = now;
                            else if (now - first_released.value() >= BTN_DEBOUNCE)
                            {
                                released_at = now;
                                if (trigger == Trigger::OnRelease && !isr_triggered)
                                {
                                    isr_triggered = true;
                                    events::add_event(events::ButtonPressedEvent{
                                        event_button, fmt::to_ms(now - pressed_at.value()),
                                        pressed_at.value(), now});
                                }
                                pressed_at.reset(); // the press is over
                            }
                        }

                        // only once there's no press, or its release is confirmed
                        if (!pressed_at.has_value())
                        {
                            first_pressed.reset();
                            pressed = false;
                        }
                    }
                }

                virtual void reset_state(const std::unique_lock<std::mutex>& lock) noexcept override
                {
                    AnalogChannel::reset_state(lock);

                    pressed = false;
                    pressed_at.reset();
                    released_at.reset();
                    first_pressed.reset();
                    first_released.reset();
                    isr_triggered = false;
                }
            };

            // Potentiometer

            struct PotState : public AnalogState
            {
                const std::optional<double> position;

                PotState(bool enabled_, std::optional<double> position_)
                    : AnalogState(enabled_), position(position_)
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
                events::EventPot event_pot;
                Trigger trigger = Trigger::OnChange;
                std::optional<double> position;  // range [0.0, 1.0]
                std::optional<double> last_read; // range [0.0, 1.0]
                int consec_same_reads = 0;

            public:
                Potentiometer(const std::string& name_, std::uint8_t mcp_ch_,
                              events::EventPot event_pot_, Trigger trigger_)
                    : AnalogChannel(name_, mcp_ch_), event_pot(event_pot_), trigger(trigger_)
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
                    return PotState{enabled, position};
                }

                events::EventPot get_event_pot() const noexcept
                {
                    return event_pot;
                }

            protected:
                // Read the current ADC value for this potentiometer. If the value has changed since
                // the last read, trigger the ISR handler
                virtual void update_state(const std::unique_lock<std::mutex>&,
                                          const clock::time_point) override
                {
                    if (!enabled)
                        return;

                    try
                    {
                        // try to read current value (throws on failure)
                        double current_value = AnalogChannel::read_adc_channel();

                        // consecutive identical ADC reads needed for a reading
                        int consec_readings_needed = pitar_config.get_analog_consec_readings();

                        if (consec_readings_needed <= 1 || current_value == last_read ||
                            !last_read.has_value())
                        {
                            consec_same_reads++;
                            if (consec_same_reads >= consec_readings_needed)
                            {
                                if (trigger == Trigger::OnRead ||
                                    (trigger == Trigger::OnChange && position != current_value))
                                {
                                    events::add_event(
                                        events::PotPositionEvent(event_pot, current_value));
                                }
                                position = current_value;
                                // clamp to prevent overflow
                                consec_same_reads = consec_readings_needed;
                            }
                        }
                        else
                            // current_value != last_read && last_read.has_value()
                            consec_same_reads = 1;

                        last_read = current_value;
                    }
                    catch (...)
                    {
                        last_read.reset();
                        consec_same_reads = 0;
                        throw;
                    }
                }

                virtual void reset_state(const std::unique_lock<std::mutex>& lock) noexcept override
                {
                    AnalogChannel::reset_state(lock);
                    position.reset();
                    last_read.reset();
                    consec_same_reads = 0;
                }
            };

            struct GPIOHandler
            {
                std::array<Button, 3> buttons;
                std::array<Potentiometer, 1> potentiometers;

                GPIOHandler()
                    : buttons({
                          {"btn_left", io_config::BTN_LEFT_CH, events::EventButton::Left,
                           Button::Trigger::OnRelease},
                          {"btn_mode", io_config::BTN_MODE_CH, events::EventButton::Mode,
                           Button::Trigger::OnRelease},
                          {"btn_right", io_config::BTN_RIGHT_CH, events::EventButton::Right,
                           Button::Trigger::OnRelease},
                      }),
                      potentiometers({
                          {"pot_input", io_config::POT_INPUT_CH, events::EventPot::Input,
                           Potentiometer::Trigger::OnChange},
                      }) {};
                ~GPIOHandler() = default;

                GPIOHandler(const GPIOHandler&) = delete;
                GPIOHandler& operator=(const GPIOHandler&) = delete;
                GPIOHandler(GPIOHandler&&) = delete;
                GPIOHandler& operator=(GPIOHandler&&) = delete;

                void poll_channels() noexcept
                {
                    try
                    {
                        std::unique_lock lock(gpio_mtx);

                        auto now = std::chrono::steady_clock::now();

                        auto do_update_channels = [&lock, &now]<typename R>(R& channels)
                            requires std::derived_from<std::ranges::range_value_t<R>, AnalogChannel>
                        {
                            for (auto& ch : channels)
                            {
                                try
                                {
                                    ch.update_state(lock, now);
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
                    catch (...)
                    {
                        logging::error("Failed to poll GPIO channels ({})", fmt::ex_what());
                    }
                }

                void reset_channels() noexcept
                {
                    try
                    {
                        std::unique_lock lock(gpio_mtx);

                        auto do_reset_channels = [&lock]<typename R>(R& channels)
                            requires std::derived_from<std::ranges::range_value_t<R>, AnalogChannel>
                        {
                            for (auto& ch : channels)
                                ch.reset_state(lock);
                        };

                        do_reset_channels(buttons);
                        do_reset_channels(potentiometers);
                    }
                    catch (...)
                    {
                        logging::error("Failed to reset GPIO channels ({})", fmt::ex_what());
                    }
                }
            };

            // GPIO handler for Pitar's GPIO (needed to call protected AnalogChannel::update_state)
            inline GPIOHandler gpio_handler;
        } // namespace detail

        inline detail::Button& btn_left = detail::gpio_handler.buttons[0];
        inline detail::Button& btn_mode = detail::gpio_handler.buttons[1];
        inline detail::Button& btn_right = detail::gpio_handler.buttons[2];
        inline detail::Potentiometer& pot_input = detail::gpio_handler.potentiometers[0];

        inline void poll_channels() noexcept
        {
            detail::gpio_handler.poll_channels();
        }

        inline void reset_channels()
        {
            detail::gpio_handler.reset_channels();
        }

        inline void recompute_analog_mask() noexcept
        {
            const int ignore_bits = pitar_config.get_analog_ignore_low_bits();
            detail::analog_mask = static_cast<std::uint16_t>((0xFFF >> ignore_bits) << ignore_bits);
        }

        inline void init() noexcept
        {
            // use the current config option values to compute analog_mask
            recompute_analog_mask();

            reset_channels();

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
