#pragma once

#include <string>

// Removes the last character of a UTF-8 string, i.e. its trailing continuation
// bytes (10xxxxxx) along with the lead byte they belong to.
// std::string::pop_back() only removes one byte, which leaves an invalid
// sequence behind when the last character is a multi-byte one.
inline void pkgi_utf8_pop_back(std::string& text)
{
    while (!text.empty())
    {
        const auto byte = static_cast<unsigned char>(text.back());
        text.pop_back();
        if ((byte & 0xC0) != 0x80)
            break;
    }
}
