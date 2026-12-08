// prg.cpp — Commodore program files.
#include <fstream>
#include <iterator>

#include "m65display/m65display.hpp"

namespace m65display {

Prg Prg::fromBytes(const std::vector<uint8_t>& file) {
    if (file.size() < 3) {
        throw Error("a program file needs a load address and at least one byte");
    }
    Prg p;
    p.loadAddress = static_cast<uint16_t>(file[0] | (file[1] << 8));
    p.body.assign(file.begin() + 2, file.end());
    if (p.loadAddress + p.body.size() > 0x10000) {
        throw Error("the program runs past $FFFF");
    }
    return p;
}

Prg Prg::fromFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw Error("cannot open " + path);
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return fromBytes(bytes);
}

std::optional<uint16_t> Prg::sysAddress() const {
    // A BASIC line: link (2), line number (2), tokens. SYS is token $9E.
    if (body.size() < 6 || (loadAddress != 0x2001 && loadAddress != 0x0801)) {
        return std::nullopt;
    }
    size_t i = 4;
    if (body[i++] != 0x9E) {
        return std::nullopt;
    }
    while (i < body.size() && body[i] == ' ') {
        ++i;
    }
    unsigned value = 0;
    int digits = 0;
    if (i < body.size() && body[i] == '$') {
        for (++i; i < body.size(); ++i, ++digits) {
            char c = static_cast<char>(body[i]);
            int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (d < 0) {
                break;
            }
            value = value * 16 + d;
        }
    } else {
        for (; i < body.size() && body[i] >= '0' && body[i] <= '9'; ++i, ++digits) {
            value = value * 10 + (body[i] - '0');
        }
    }
    if (digits == 0 || value > 0xFFFF) {
        return std::nullopt;
    }
    return static_cast<uint16_t>(value);
}

} // namespace m65display
