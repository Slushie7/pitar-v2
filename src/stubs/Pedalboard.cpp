#include "Pedalboard.hpp"

namespace pipedal
{
    // Pedalboard stub
    Pedalboard::Pedalboard(std::string Name) : name_(Name)
    {
    }

    std::vector<PedalboardItem*> Pedalboard::GetAllPlugins()
    {
        std::vector<PedalboardItem*> result;
        for (auto& item : items_)
            result.push_back(&item);
        return result;
    }
} // namespace pipedal
