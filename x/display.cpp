// display.cpp — tiles, slots and packets of the innards X display.
#include "display.hpp"

#include <algorithm>
#include <cstring>

#include "xdisplay_gen.hpp"

namespace innards::x {

namespace {

constexpr uint32_t SCREEN = 0xE000;       // screen RAM (resident.s45)
constexpr uint32_t COLOUR_RAM = 0xFF80000;
constexpr uint8_t CMD_COPY = 1, CMD_FILL = 2;
constexpr int FIRST_COLOUR = 16, LAST_COLOUR = 254;  // 0-15: the system's; 255: colour RAM's

/** Tile memory: character numbers whose 64 bytes are free RAM. */
std::vector<uint16_t> tileIndexes() {
    std::vector<uint16_t> out;
    auto add = [&](uint32_t from, uint32_t to) {  // [from, to) byte addresses
        for (uint32_t a = from; a < to; a += 64) {
            out.push_back(static_cast<uint16_t>(a / 64));
        }
    };
    add(0x00800, 0x0C000);  // bank 0 below the resident code
    add(0x0C800, 0x0E000);  // bank 0 between it and the screen RAM
    add(0x10000, 0x20000);  // bank 1
    add(0x40000, 0x60000);  // banks 4 and 5 (2 and 3 hold the ROM)
    return out;
}

uint8_t swapNybbles(uint8_t v) { return static_cast<uint8_t>((v << 4) | (v >> 4)); }

const int BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};

} // namespace

// ---------------------------------------------------------------- Batch

uint8_t* Display::Batch::room(size_t len) {
    // A packet's commands end with a 0 byte, inside the data area.
    if (used_ + len + 1 > static_cast<size_t>(xdisp::PAYLOAD_LEN - xdisp::DATA)) {
        packets_.push_back(current_);
        used_ = 0;
    }
    if (used_ == 0) {
        current_ = Packet::from(xdisp::xdisplay);
    }
    uint8_t* p = current_.data() + used_;
    used_ += len;
    return p;
}

static void header(uint8_t* p, uint8_t cmd, uint32_t addr, size_t len) {
    p[0] = cmd;
    p[1] = addr & 0xFF;
    p[2] = (addr >> 8) & 0xFF;
    p[3] = ((addr >> 16) & 0x0F) | (((addr >> 16) == 0xFFD) ? 0x80 : 0);
    p[4] = static_cast<uint8_t>(addr >> 20);
    p[5] = len & 0xFF;
    p[6] = static_cast<uint8_t>(len >> 8);
}

void Display::Batch::copy(uint32_t addr, const uint8_t* bytes, size_t len) {
    const size_t most = xdisp::PAYLOAD_LEN - xdisp::DATA - 1 - 7;
    while (len > 0) {
        size_t n = std::min(len, most);
        uint8_t* p = room(7 + n);
        header(p, CMD_COPY, addr, n);
        std::memcpy(p + 7, bytes, n);
        addr += static_cast<uint32_t>(n);
        bytes += n;
        len -= n;
    }
}

void Display::Batch::fill(uint32_t addr, uint8_t value, size_t len) {
    while (len > 0) {
        size_t n = std::min<size_t>(len, 0xFFFF);
        uint8_t* p = room(8);
        header(p, CMD_FILL, addr, n);
        p[7] = value;
        addr += static_cast<uint32_t>(n);
        len -= n;
    }
}

std::vector<Packet> Display::Batch::take() {
    if (used_ > 0) {
        packets_.push_back(current_);
        used_ = 0;
    }
    std::vector<Packet> out;
    out.swap(packets_);
    return out;
}

// ---------------------------------------------------------------- Display

Display::Display(Mega65& m65, int mousePort) : m65_(m65), mousePort_(mousePort) {
    buildPalette();
    for (uint16_t i : tileIndexes()) {
        Slot s;
        s.index = i;
        slots_.push_back(s);
    }
    cells_.assign(COLS * ROWS, -1);
    frame_.assign(WIDTH * HEIGHT, 0);
    stats_.slotsTotal = slots_.size();
}

void Display::buildPalette() {
    // 16-231: a 6x6x6 colour cube; 232-254: 23 greys between its steps.
    palette_.assign(256, 0);
    int i = FIRST_COLOUR;
    for (int r = 0; r < 6; ++r) {
        for (int g = 0; g < 6; ++g) {
            for (int b = 0; b < 6; ++b) {
                palette_[i++] = (r * 51 << 16) | (g * 51 << 8) | (b * 51);
            }
        }
    }
    for (int k = 0; i <= LAST_COLOUR; ++k) {
        int v = 10 + k * 236 / 22;
        palette_[i++] = (v << 16) | (v << 8) | v;
    }
    lut_.assign(32768, 0);
    for (int c = 0; c < 32768; ++c) {
        int r = ((c >> 10) & 31) * 255 / 31, g = ((c >> 5) & 31) * 255 / 31, b = (c & 31) * 255 / 31;
        int best = FIRST_COLOUR;
        long bestD = 1L << 40;
        for (int p = FIRST_COLOUR; p <= LAST_COLOUR; ++p) {
            int dr = r - int(palette_[p] >> 16), dg = g - int((palette_[p] >> 8) & 0xFF), db = b - int(palette_[p] & 0xFF);
            long d = 3L * dr * dr + 4L * dg * dg + 2L * db * db;
            if (d < bestD) {
                bestD = d;
                best = p;
            }
        }
        lut_[c] = static_cast<uint8_t>(best);
    }
}

void Display::init() {
    m65_.attach();
    // The resident code with the palette in its table, then its init.
    std::vector<uint8_t> code(xdisp::resident, xdisp::resident + sizeof xdisp::resident);
    const size_t table = 0xC400 - xdisp::resident_org;
    for (int i = 0; i < 256; ++i) {
        code[table + i] = swapNybbles(palette_[i] >> 16);
        code[table + 256 + i] = swapNybbles((palette_[i] >> 8) & 0xFF);
        code[table + 512 + i] = swapNybbles(palette_[i] & 0xFF);
    }
    m65_.write(xdisp::resident_org, code);
    Registers in;
    in.a = mousePort_ == 2 ? 0x80 : 0x40;
    m65_.call(static_cast<uint16_t>(xdisp::resident_init), in);

    // Clear: every cell shows one black tile; colour RAM attributes 0.
    for (auto& s : slots_) {
        s.refs = 0;
        s.key.clear();
    }
    byKey_.clear();
    Batch b;
    b.fill(COLOUR_RAM, 0, COLS * ROWS * 2);
    std::string black(64, static_cast<char>(nearest(0)));
    int s = slotFor(black, 0);
    b.copy(slots_[s].index * 64u, reinterpret_cast<const uint8_t*>(black.data()), 64);
    std::vector<uint8_t> map(COLS * ROWS * 2);
    for (int c = 0; c < COLS * ROWS; ++c) {
        map[2 * c] = slots_[s].index & 0xFF;
        map[2 * c + 1] = slots_[s].index >> 8;
        cells_[c] = s;
    }
    slots_[s].refs = COLS * ROWS;
    b.copy(SCREEN, map.data(), map.size());
    send(b);
    std::fill(frame_.begin(), frame_.end(), nearest(0));
}

int Display::slotFor(const std::string& key, uint64_t frame) {
    auto it = byKey_.find(key);
    if (it != byKey_.end()) {
        slots_[it->second].lastUsed = frame;
        return it->second;
    }
    // A free slot: never used, or shown nowhere (least recently used first).
    int best = -1;
    for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
        const Slot& s = slots_[i];
        if (s.refs == 0 && (best < 0 || s.key.empty() || s.lastUsed < slots_[best].lastUsed)) {
            best = i;
            if (s.key.empty()) {
                break;
            }
        }
    }
    if (best < 0) {
        return -1;
    }
    if (!slots_[best].key.empty()) {
        byKey_.erase(slots_[best].key);
    }
    slots_[best].key = key;
    slots_[best].lastUsed = frame;
    byKey_[key] = best;
    return best;
}

std::vector<InputReport> Display::present(const uint32_t* rgb, int stride, bool dither) {
    uint64_t frameNo = ++stats_.frames;
    for (int y = 0; y < HEIGHT; ++y) {
        const uint32_t* row = rgb + static_cast<size_t>(y) * stride;
        uint8_t* out = &frame_[static_cast<size_t>(y) * WIDTH];
        for (int x = 0; x < WIDTH; ++x) {
            uint32_t p = row[x];
            if (dither) {
                int d = BAYER[y & 3][x & 3] - 8;  // about a quarter of a cube step
                auto ch = [d](int v) { return std::clamp(v + d * 3, 0, 255); };
                p = (ch((p >> 16) & 0xFF) << 16) | (ch((p >> 8) & 0xFF) << 8) | ch(p & 0xFF);
            }
            out[x] = nearest(p);
        }
    }

    // Which cells changed, and the tiles they need.
    Batch tiles, map;
    std::vector<int> want(cells_.size());
    std::string key(64, '\0');
    for (int cy = 0; cy < ROWS; ++cy) {
        for (int cx = 0; cx < COLS; ++cx) {
            for (int r = 0; r < 8; ++r) {
                std::memcpy(&key[r * 8], &frame_[(cy * 8 + r) * WIDTH + cx * 8], 8);
            }
            int c = cy * COLS + cx;
            int cur = cells_[c];
            if (cur >= 0 && slots_[cur].key == key) {
                want[c] = cur;
                slots_[cur].lastUsed = frameNo;
                continue;
            }
            bool fresh = byKey_.find(key) == byKey_.end();
            int s = slotFor(key, frameNo);
            if (s < 0) {
                want[c] = cur;  // out of tile memory: keep the old picture
                continue;
            }
            if (fresh) {
                tiles.copy(slots_[s].index * 64u, reinterpret_cast<const uint8_t*>(key.data()), 64);
                ++stats_.tilesSent;
            }
            // Counted now, so this frame's next new tile cannot take it.
            ++slots_[s].refs;
            if (cur >= 0) {
                --slots_[cur].refs;
            }
            cells_[c] = s;
            want[c] = -2 - s;  // changed
        }
    }

    // The screen map: runs of changed cells in each row.
    for (int cy = 0; cy < ROWS; ++cy) {
        for (int cx = 0; cx < COLS;) {
            if (want[cy * COLS + cx] > -2) {
                ++cx;
                continue;
            }
            int end = cx;
            std::vector<uint8_t> run;
            while (end < COLS && want[cy * COLS + end] <= -2) {
                uint16_t idx = slots_[-2 - want[cy * COLS + end]].index;
                run.push_back(idx & 0xFF);
                run.push_back(idx >> 8);
                ++end;
            }
            map.copy(SCREEN + 2u * (cy * COLS + cx), run.data(), run.size());
            stats_.cellsSent += end - cx;
            cx = end;
        }
    }

    size_t used = 0;
    for (auto& s : slots_) {
        used += !s.key.empty();
    }
    stats_.slotsUsed = used;

    // Tiles first, so that no cell shows a slot before its pixels arrive.
    std::vector<InputReport> input = send(tiles);
    std::vector<InputReport> more = send(map);
    input.insert(input.end(), more.begin(), more.end());
    if (input.empty()) {
        return poll();
    }
    return input;
}

static InputReport parseReply(const Packet& r) {
    InputReport in;
    for (int k = 0; k < 4; ++k) {
        in.keys[k] = r.get8(xdisp::HDR_RES + k);
    }
    in.modifiers = r.get8(xdisp::HDR_RES + 4);
    in.potX = r.get8(xdisp::HDR_RES + 5);
    in.potY = r.get8(xdisp::HDR_RES + 6);
    in.cia1B = r.get8(xdisp::HDR_RES + 7);
    in.cia1A = r.get8(xdisp::HDR_STATUS);
    return in;
}

std::vector<InputReport> Display::poll() {
    std::vector<Packet> one{Packet::from(xdisp::xdisplay)};  // no commands
    ++stats_.packets;
    return {parseReply(m65_.transact(one).at(0))};
}

std::vector<InputReport> Display::send(Batch& batch) {
    std::vector<Packet> packets = batch.take();
    std::vector<InputReport> out;
    stats_.packets += packets.size();
    if (!packets.empty()) {
        for (auto& r : m65_.transact(std::move(packets))) {
            out.push_back(parseReply(r));
        }
    }
    return out;
}

} // namespace innards::x
