#pragma once

#include <cstdint>
#include <string_view>

namespace rv::kb {

struct CharacterStroke {
    uint16_t vk = 0;
    bool shift = false;
    bool layoutDependent = false;
};

// Use the same keys on every virtual layout. For punctuation whose key differs
// between US and JIS, send the label so the host can use the focused layout.
constexpr CharacterStroke CharacterKey(std::string_view text) {
    if (text.size() != 1) return {};
    const char c = text[0];
    if (c >= 'a' && c <= 'z') return {uint16_t(c - 'a' + 'A')};
    if (c >= 'A' && c <= 'Z') return {uint16_t(c), true};
    if (c >= '0' && c <= '9') return {uint16_t(c)};
    switch (c) {
        case ' ': return {0x20};
        case ',': case '<': return {0xBC, c == '<'};
        case '-': return {0xBD};
        case '.': case '>': return {0xBE, c == '>'};
        case '/': case '?': return {0xBF, c == '?'};
        case '!': return {'1', true};
        default: return {0, false, c >= '!' && c <= '~'};
    }
}

}  // namespace rv::kb
