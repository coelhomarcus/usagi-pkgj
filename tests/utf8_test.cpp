#include "utf8.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace
{
int failures = 0;

void expect_eq(
        const char* what, const std::string& actual, const std::string& expected)
{
    if (actual == expected)
        return;
    std::printf(
            "FAIL %s: got \"%s\", expected \"%s\"\n",
            what,
            actual.c_str(),
            expected.c_str());
    ++failures;
}

// Pops one character at a time and checks every intermediate string, since
// the grid can stop shortening a title at any of them.
void check_pop_all(const char* what, const std::vector<std::string>& characters)
{
    std::string text;
    for (const auto& character : characters)
        text += character;

    std::string expected = text;
    for (auto it = characters.rbegin(); it != characters.rend(); ++it)
    {
        expected.resize(expected.size() - it->size());
        pkgi_utf8_pop_back(text);
        expect_eq(what, text, expected);
    }
}

std::string pop(std::string text)
{
    pkgi_utf8_pop_back(text);
    return text;
}
}

int main()
{
    check_pop_all("ascii", {"P", "K", "G", " ", "j"});
    check_pop_all("japanese", {"ク", "ロ", "ガ", "ネ", "回", "姫", "譚"});
    check_pop_all("symbols", {"う", "た", "の", "☆", "♪"});
    check_pop_all("korean", {"한", "국", "어"});
    check_pop_all("mixed widths", {"a", "é", "ж", "日", "😀", "z"});

    // First and last code point of each encoded length.
    check_pop_all("1 byte", {"\x01", "\x7F"});
    check_pop_all("2 bytes", {"\xC2\x80", "\xDF\xBF"});
    check_pop_all("3 bytes", {"\xE0\xA0\x80", "\xEF\xBF\xBF"});
    check_pop_all("4 bytes", {"\xF0\x90\x80\x80", "\xF4\x8F\xBF\xBF"});

    expect_eq("empty", pop(""), "");

    // Malformed input must still shrink so that callers' loops terminate.
    expect_eq("lone lead byte", pop("a\xE3"), "a");
    expect_eq("truncated character", pop("a\xE3\x82"), "a");
    expect_eq("only continuation bytes", pop("\x80\x80\x80\x80\x80"), "");

    if (failures == 0)
        std::printf("All UTF-8 tests passed\n");
    return failures == 0 ? 0 : 1;
}
