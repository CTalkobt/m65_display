// display.cpp — tiles, slots and packets of the innards X display.
#include "display.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>

#include "xdisplay_gen.hpp"

namespace innards::x {

namespace {

constexpr uint32_t SCREEN = 0xE000;       // screen RAM (resident.s45)
constexpr uint32_t COLOUR_RAM = 0xFF80000;
constexpr uint8_t CMD_COPY = 1, CMD_FILL = 2, CMD_TILE1 = 3, CMD_TILE2 = 4, CMD_TILE4 = 5, CMD_TILE8 = 6, CMD_MAP = 7;
// Command bytes in a packet: the data area less its 0 terminator and
// shorten()'s padding and word.
constexpr size_t ROOM = xdisp::PAYLOAD_LEN - xdisp::DATA - 1 - 3;

/** An empty display packet: its reply is short, so reply_prep copies less. */
Packet displayPacket() {
    Packet p = Packet::from(xdisp::xdisplay);
    p.put16(xdisp::xdisplay_f_rp_len, 14 + 40 + 8 + xdisp::DATA);
    return p;
}
constexpr int FIRST_COLOUR = 16, LAST_COLOUR = 254;  // 0-15: the system's; 255: colour RAM's

/** Tile memory: character numbers whose 64 bytes are free RAM. */
std::vector<uint16_t> tileIndexes() {
    std::vector<uint16_t> out;
    auto add = [&](uint32_t from, uint32_t to) {  // [from, to) byte addresses
        for (uint32_t a = from; a < to; a += 64) {
            out.push_back(static_cast<uint16_t>(a / 64));
        }
    };
    add(0x00800, 0x0C000);  // bank 0 below the resident code ($0800: the palette, until init)
    add(0x0CD40, 0x0E000);  // bank 0 between it and the screen RAM
    add(0x10000, 0x20000);  // bank 1
    add(0x40000, 0x60000);  // banks 4 and 5 (2 and 3 hold the ROM)
    return out;
}

uint8_t swapNybbles(uint8_t v) { return static_cast<uint8_t>((v << 4) | (v >> 4)); }

const int BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};

} // namespace

// ---------------------------------------------------------------- Writer

static void header(uint8_t* p, uint8_t cmd, uint32_t addr, size_t len) {
    p[0] = cmd;
    p[1] = addr & 0xFF;
    p[2] = (addr >> 8) & 0xFF;
    p[3] = ((addr >> 16) & 0x0F) | (((addr >> 16) == 0xFFD) ? 0x80 : 0);
    p[4] = static_cast<uint8_t>(addr >> 20);
    p[5] = len & 0xFF;
    p[6] = static_cast<uint8_t>(len >> 8);
}

void Display::Writer::finish() {
    if (open_) {
        current_.data()[used_] = 0;
        current_.shorten(xdisp::DATA + used_ + 1);
        packets_.push_back(current_);
        open_ = false;
        used_ = 0;
    }
}

void Display::Writer::ensure(size_t len) {
    if (open_ && used_ + runBytes() + len > ROOM) {
        flushRun();
        finish();
    }
    if (!open_) {
        current_ = displayPacket();
        open_ = true;
        used_ = 0;
    }
}

void Display::Writer::flushRun() {
    if (run_.empty()) {
        return;
    }
    // ensure() kept room for it.
    uint8_t* p = current_.data() + used_;
    p[0] = CMD_MAP;
    p[1] = runStart_ & 0xFF;
    p[2] = static_cast<uint8_t>(runStart_ >> 8);
    p[3] = static_cast<uint8_t>(run_.size() / 2);
    std::memcpy(p + 4, run_.data(), run_.size());
    used_ += 4 + run_.size();
    bytes += 4 + run_.size();
    run_.clear();
}

void Display::Writer::command(const uint8_t* src, size_t len) {
    ensure(len);
    std::memcpy(current_.data() + used_, src, len);
    used_ += len;
    bytes += len;
}

void Display::Writer::cell(int c, uint16_t index) {
    bool extends = !run_.empty() && c == runStart_ + static_cast<int>(run_.size() / 2) && run_.size() < 2 * 255;
    if (!extends) {
        if (open_) {
            flushRun();
        }
        ensure(4 + 2);
        runStart_ = c;
    } else if (used_ + runBytes() + 2 > ROOM) {
        flushRun();
        finish();
        ensure(4 + 2);
        runStart_ = c;
    }
    run_.push_back(index & 0xFF);
    run_.push_back(static_cast<uint8_t>(index >> 8));
}

void Display::Writer::copy(uint32_t addr, const uint8_t* src, size_t len) {
    std::vector<uint8_t> cmd;
    while (len > 0) {
        size_t n = std::min(len, ROOM - 7);
        cmd.resize(7 + n);
        header(cmd.data(), CMD_COPY, addr, n);
        std::memcpy(cmd.data() + 7, src, n);
        command(cmd.data(), cmd.size());
        addr += static_cast<uint32_t>(n);
        src += n;
        len -= n;
    }
}

void Display::Writer::fill(uint32_t addr, uint8_t value, size_t len) {
    while (len > 0) {
        size_t n = std::min<size_t>(len, 0xFFFF);
        uint8_t cmd[8];
        header(cmd, CMD_FILL, addr, n);
        cmd[7] = value;
        command(cmd, 8);
        addr += static_cast<uint32_t>(n);
        len -= n;
    }
}

std::vector<Packet> Display::Writer::take() {
    flushRun();
    finish();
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
    // The palette where init reads it, the resident code, then its init.
    std::vector<uint8_t> table(768);
    for (int i = 0; i < 256; ++i) {
        table[i] = swapNybbles(palette_[i] >> 16);
        table[256 + i] = swapNybbles((palette_[i] >> 8) & 0xFF);
        table[512 + i] = swapNybbles(palette_[i] & 0xFF);
    }
    m65_.write(0x0800, table);
    std::vector<uint8_t> code(xdisp::resident, xdisp::resident + sizeof xdisp::resident);
    m65_.write(xdisp::resident_org, code);
    Registers in;
    in.a = mousePort_ == 2 ? 0x80 : 0x40;
    m65_.call(static_cast<uint16_t>(xdisp::resident_init), in);

    // Clear: every cell shows one black tile; colour RAM attributes 0.
    for (auto& s : slots_) {
        s.refs = 0;
        s.key.clear();
        s.list = Slot::Unused;
    }
    byKey_.clear();
    idle_.clear();
    freedNow_.clear();
    unused_.clear();
    for (int i = static_cast<int>(slots_.size()) - 1; i >= 0; --i) {
        unused_.push_back(i);  // the lowest first
    }
    Writer b;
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
        Slot& sl = slots_[it->second];
        if (sl.refs > 0) {  // (an idle one keeps its lastUsed until hold() takes it out)
            sl.lastUsed = frame;
        }
        return it->second;
    }
    int best;
    if (!unused_.empty()) {
        best = unused_.back();
        unused_.pop_back();
    } else if (!idle_.empty()) {
        best = idle_.begin()->second;
        idle_.erase(idle_.begin());
    } else if (!freedNow_.empty()) {
        best = freedNow_.back();
        freedNow_.pop_back();
    } else {
        return -1;
    }
    Slot& sl = slots_[best];
    sl.list = Slot::InUse;
    if (!sl.key.empty()) {
        byKey_.erase(sl.key);
    }
    sl.key = key;
    sl.lastUsed = frame;
    byKey_[key] = best;
    return best;
}

void Display::hold(int s) {
    Slot& sl = slots_[s];
    if (sl.refs++ == 0) {
        // Shown again while its pixels were kept: out of its free list.
        if (sl.list == Slot::Idle) {
            idle_.erase({sl.lastUsed, s});
        } else if (sl.list == Slot::FreedNow) {
            freedNow_.erase(std::find(freedNow_.begin(), freedNow_.end(), s));
        }
        sl.list = Slot::InUse;
    }
    sl.lastUsed = stats_.frames;
}

void Display::release(int s) {
    if (--slots_[s].refs == 0) {
        freedNow_.push_back(s);
        slots_[s].list = Slot::FreedNow;
    }
}

void Display::settleFreed() {
    for (int s : freedNow_) {
        idle_.insert({slots_[s].lastUsed, s});
        slots_[s].list = Slot::Idle;
    }
    freedNow_.clear();
}

size_t Display::encodeTile(const std::string& key, uint16_t index, uint8_t* out) {
    const uint8_t* px = reinterpret_cast<const uint8_t*>(key.data());
    uint8_t cols[4];
    int n = 0;
    for (int i = 0; i < 64 && n <= 4; ++i) {
        int k = 0;
        while (k < n && cols[k] != px[i]) ++k;
        if (k == n) {
            if (n == 4) {
                n = 5;
                break;
            }
            cols[n++] = px[i];
        }
    }
    out[1] = index & 0xFF;
    out[2] = static_cast<uint8_t>(index >> 8);

    // Packed or raw. Measured on the MEGA65 (40 MHz): TILE1 10 us, TILE2 44,
    // TILE4 95, TILE8 8 (DMA). The MEGA65 holds only a few frames while it
    // works, so its time and the link's add up: Auto picks the smaller sum.
    bool packed = n == 1;
    if (n >= 2 && n <= 4) {
        double pCpu = n == 2 ? 44 : 95, pBytes = n == 2 ? 13 : 23;
        if (tileMode_ == TileMode::Packed) {
            packed = true;
        } else if (tileMode_ == TileMode::Auto) {
            packed = pCpu + pBytes * linkUsPerByte_ < 8 + 67 * linkUsPerByte_;
        }
    }
    if (!packed) {
        n = 5;
    }

    if (n == 1) {
        out[0] = CMD_TILE1;
        out[3] = cols[0];
        ++stats_.tilesByColours[0];
        return 4;
    }
    if (n == 2) {
        out[0] = CMD_TILE2;
        out[3] = cols[0];
        out[4] = cols[1];
        for (int r = 0; r < 8; ++r) {
            uint8_t b = 0;
            for (int x = 0; x < 8; ++x) b = static_cast<uint8_t>(b << 1 | (px[r * 8 + x] == cols[1]));
            out[5 + r] = b;
        }
        ++stats_.tilesByColours[1];
        return 13;
    }
    if (n <= 4) {
        for (int k = n; k < 4; ++k) cols[k] = cols[0];
        out[0] = CMD_TILE4;
        std::memcpy(out + 3, cols, 4);
        for (int r = 0; r < 8; ++r) {  // two planes: the colour numbers' bit 0s, then bit 1s
            uint8_t p0 = 0, p1 = 0;
            for (int x = 0; x < 8; ++x) {
                uint8_t v = px[r * 8 + x];
                int k = 0;
                while (cols[k] != v) ++k;
                p0 = static_cast<uint8_t>(p0 << 1 | (k & 1));
                p1 = static_cast<uint8_t>(p1 << 1 | (k >> 1));
            }
            out[7 + r] = p0;
            out[15 + r] = p1;
        }
        ++stats_.tilesByColours[2];
        return 23;
    }
    out[0] = CMD_TILE8;
    std::memcpy(out + 3, px, 64);
    ++stats_.tilesByColours[3];
    return 67;
}

std::vector<InputReport> Display::present(const uint32_t* rgb, int stride, bool dither) {
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    auto t0 = Clock::now();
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

    // Which cells changed: each new tile, then the cell's map entry.
    Writer w;

    std::string key(64, '\0');
    uint8_t cmd[67];
    for (int cy = 0; cy < ROWS; ++cy) {
        for (int cx = 0; cx < COLS; ++cx) {
            for (int r = 0; r < 8; ++r) {
                std::memcpy(&key[r * 8], &frame_[(cy * 8 + r) * WIDTH + cx * 8], 8);
            }
            int c = cy * COLS + cx;
            int cur = cells_[c];
            if (cur >= 0 && slots_[cur].key == key) {
                slots_[cur].lastUsed = frameNo;
                continue;
            }
            bool fresh = byKey_.find(key) == byKey_.end();
            int s = slotFor(key, frameNo);
            if (s < 0) {
                ++stats_.droppedCells;  // out of tile memory: keep the old picture
                continue;
            }
            if (fresh) {
                w.command(cmd, encodeTile(key, slots_[s].index, cmd));
                ++stats_.tilesSent;
            }
            hold(s);
            if (cur >= 0) {
                release(cur);
            }
            cells_[c] = s;
            w.cell(c, slots_[s].index);
            ++stats_.cellsSent;
        }
    }

    settleFreed();
    stats_.slotsUsed = slots_.size() - unused_.size();
    stats_.bytes += w.bytes;

    auto t1 = Clock::now();
    std::vector<InputReport> input = send(w);
    stats_.hostMs += ms(t0, t1);
    stats_.sendMs += ms(t1, Clock::now());
    if (input.empty()) {
        return poll();
    }
    return input;
}

std::vector<std::string> Display::selfTest() {
    std::mt19937 rng(65);
    struct Case {
        int colours;
        uint16_t index;
        std::string key;
    };
    std::vector<Case> cases;
    Writer w;
    for (int colours : {1, 2, 3, 4, 9}) {
        for (int i = 0; i < 8; ++i) {
            uint8_t cols[9];
            for (int k = 0; k < colours; ++k) {
                cols[k] = static_cast<uint8_t>(FIRST_COLOUR + (k * 29 + rng() % 29) % (LAST_COLOUR - FIRST_COLOUR + 1));
            }
            std::string key(64, '\0');
            for (int p = 0; p < 64; ++p) {
                key[p] = static_cast<char>(cols[p < colours ? p : rng() % colours]);  // every colour used
            }
            uint16_t index = slots_[slots_.size() - 1 - cases.size()].index;
            uint8_t cmd[67];
            w.command(cmd, encodeTile(key, index, cmd));
            cases.push_back({colours, index, key});
        }
    }
    send(w);
    std::vector<std::string> bad;
    for (auto& c : cases) {
        auto got = m65_.read(c.index * 64u, 64);
        if (std::memcmp(got.data(), c.key.data(), 64) != 0) {
            int first = 0;
            while (got[first] == static_cast<uint8_t>(c.key[first])) ++first;
            char line[160];
            std::snprintf(line, sizeof line, "%d colours, slot $%04X: pixel %d is $%02X, should be $%02X", c.colours,
                          c.index, first, got[first], static_cast<uint8_t>(c.key[first]));
            bad.push_back(line);
        }
    }
    return bad;
}

int Display::verify() {
    auto map = m65_.read(SCREEN, COLS * ROWS * 2);
    std::unordered_map<uint16_t, std::vector<uint8_t>> tiles;
    int bad = 0;
    for (int c = 0; c < COLS * ROWS; ++c) {
        uint16_t index = static_cast<uint16_t>(map[2 * c] | map[2 * c + 1] << 8);
        auto it = tiles.find(index);
        if (it == tiles.end()) {
            it = tiles.emplace(index, m65_.read(index * 64u, 64)).first;
        }
        int cx = c % COLS, cy = c / COLS;
        for (int r = 0; r < 8; ++r) {
            if (std::memcmp(&it->second[r * 8], &frame_[(cy * 8 + r) * WIDTH + cx * 8], 8) != 0) {
                ++bad;
                break;
            }
        }
    }
    return bad;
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
    std::vector<Packet> one{displayPacket()};  // no commands
    one[0].data()[0] = 0;
    one[0].shorten(xdisp::DATA + 1);
    ++stats_.packets;
    return {parseReply(m65_.transact(one).at(0))};
}

std::vector<InputReport> Display::send(Writer& w) {
    std::vector<Packet> packets = w.take();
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
