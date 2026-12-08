// keyboard.cpp — ASCII to the PS/2 keys the MEGA65 takes over Ethernet.
//
// The core (ps2_to_matrix.vhdl) maps PS/2 keys by position onto the C64/C65
// matrix, so a character is typed with the key at its place on a MEGA65
// keyboard: PS/2 ';' is ':', '[' is '@', '=' is '-', '-' is '+' and so on.
// Letters are typed without SHIFT whatever their case (upper case in BASIC's
// default character set; SHIFT would give graphics characters).
#include <cctype>

#include "m65display/m65display.hpp"

namespace m65display {

std::optional<std::pair<KeyCode, bool>> keyForChar(char c) {
    static const uint8_t letters[26] = {
        0x1C, 0x32, 0x21, 0x23, 0x24, 0x2B, 0x34, 0x33, 0x43, 0x3B, 0x42, 0x4B, 0x3A,
        0x31, 0x44, 0x4D, 0x15, 0x2D, 0x1B, 0x2C, 0x3C, 0x2A, 0x1D, 0x22, 0x35, 0x1A,
    };
    static const uint8_t digits[10] = {0x45, 0x16, 0x1E, 0x26, 0x25, 0x2E, 0x36, 0x3D, 0x3E, 0x46};
    auto plain = [](uint8_t s) { return std::make_pair(KeyCode{s, false}, false); };
    auto shifted = [](uint8_t s) { return std::make_pair(KeyCode{s, false}, true); };

    if (std::isalpha(static_cast<unsigned char>(c))) {
        return plain(letters[std::tolower(static_cast<unsigned char>(c)) - 'a']);
    }
    if (c >= '0' && c <= '9') {
        return plain(digits[c - '0']);
    }
    switch (c) {
    case ' ': return plain(0x29);
    case '\r':
    case '\n': return plain(0x5A);
    case '\b': return plain(0x66);  // INST/DEL
    case '+': return plain(0x4E);
    case '-': return plain(0x55);
    case '.': return plain(0x49);
    case ':': return plain(0x4C);
    case '@': return plain(0x54);
    case ',': return plain(0x41);
    case '*': return plain(0x5B);
    case ';': return plain(0x52);
    case '=': return plain(0x5D);
    case '/': return plain(0x4A);
    case '!': return shifted(digits[1]);
    case '"': return shifted(digits[2]);
    case '#': return shifted(digits[3]);
    case '$': return shifted(digits[4]);
    case '%': return shifted(digits[5]);
    case '&': return shifted(digits[6]);
    case '\'': return shifted(digits[7]);
    case '(': return shifted(digits[8]);
    case ')': return shifted(digits[9]);
    case '<': return shifted(0x41);
    case '>': return shifted(0x49);
    case '?': return shifted(0x4A);
    case '[': return shifted(0x4C);
    case ']': return shifted(0x52);
    default: return std::nullopt;
    }
}

} // namespace m65display
