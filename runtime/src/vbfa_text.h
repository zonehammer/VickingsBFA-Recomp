// The game's text without the console's own names (vbfa_text.cpp).
#pragma once
#include <string>

namespace vbfa::text
{
    bool IsGameText(const std::string& lowerName);
    // Replaces the messages in a whole text file, keeping its size; returns how many.
    int Patch(std::string& file);
}
