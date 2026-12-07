// Stub to allow testing Pitar without linking to PiPedal

#pragma once
#include <iostream>

namespace pipedal
{
    namespace Lv2Log
    {
        inline void info(const std::string& msg)
        {
            std::cout << "Info: " << msg << std::endl;
        }
        inline void warning(const std::string& msg)
        {
            std::cout << "Warning: " << msg << std::endl;
        }
        inline void error(const std::string& msg)
        {
            std::cout << "Error: " << msg << std::endl;
        }
    } // namespace Lv2Log
} // namespace pipedal
