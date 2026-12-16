// Stub to allow testing Pitar without linking to PiPedal

#pragma once
#include <iostream>

namespace pipedal
{
    namespace Lv2Log
    {
        inline void info(const std::string& msg)
        {
            std::cout << "INF: " << msg << std::endl;
        }
        inline void warning(const std::string& msg)
        {
            std::cout << "WRN: " << msg << std::endl;
        }
        inline void error(const std::string& msg)
        {
            std::cout << "ERR: " << msg << std::endl;
        }
    } // namespace Lv2Log
} // namespace pipedal
