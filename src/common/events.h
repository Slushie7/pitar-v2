#pragma once
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "fmt.h"
#include "logging.h"

namespace pitar
{
    namespace events
    {
        enum class EventButton
        {
            Left,
            Mode,
            Right
        };

        struct ButtonPressedEvent
        {
            EventButton button;
            std::chrono::milliseconds duration_pressed;
        };

        struct PotPositionEvent
        {
            double position;
        };

        struct UpdateAvailableEvent
        {
            std::string version;
        };

        struct PedalboardChangedEvent
        {
        };

        struct PedalValueChangedEvent
        {
        };

        using event_t = std::variant<ButtonPressedEvent, PotPositionEvent, UpdateAvailableEvent,
                                     PedalboardChangedEvent, PedalValueChangedEvent>;

        namespace detail
        {
            inline std::mutex events_mtx;
            inline std::vector<event_t> queue;
            inline std::condition_variable& events_cv = *new std::condition_variable;
        } // namespace detail

        inline bool events_queued()
        {
            std::lock_guard lock(detail::events_mtx);
            return detail::queue.size() ? true : false;
        }

        inline void add_event(event_t event) noexcept
        {
            try
            {
                std::lock_guard lock(detail::events_mtx);
                detail::queue.push_back(std::move(event));
                detail::events_cv.notify_one();
            }
            catch (...)
            {
                logging::error("Failed to add event ({})", fmt::ex_what());
            }
        }

        inline std::vector<event_t> drain_events()
        {
            std::vector<event_t> events;
            std::lock_guard lock(detail::events_mtx);
            events.swap(detail::queue);
            return events;
        }

        template <typename T>
        inline void remove_events_of_type(std::vector<event_t>* local_queue = nullptr,
                                          auto pred = nullptr) noexcept
        {
            try
            {
                std::lock_guard lock(detail::events_mtx);

                auto erase_pred = [&pred](const event_t& e) {
                    return std::holds_alternative<T>(e) && (!pred || pred(std::get<T>(e)));
                };

                std::erase_if(detail::queue, erase_pred);

                if (local_queue)
                    std::erase_if(*local_queue, erase_pred);
            }
            catch (...)
            {
                logging::error("Failed to remove events of given type ({})", fmt::ex_what());
            }
        }
    } // namespace events
} // namespace pitar
