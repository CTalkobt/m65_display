// display.hpp — the MEGA65 as a 640x400, 256-colour framebuffer.
//
// The screen is 80 x 50 full-colour tiles of 8 x 8 pixels. Tiles with the
// same pixels share one slot of tile memory (there are fewer slots than
// cells, and most of a desktop repeats), so a frame costs the tiles that
// are new plus 2 bytes per changed cell. See resident.s45 for the MEGA65
// side.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "innards/innards.hpp"

namespace innards::x {

/** What the MEGA65's keyboard and mouse port reported in one reply. */
struct InputReport {
    uint8_t keys[4] = {0, 0, 0, 0};  ///< $D610 key codes, 0 = none
    uint8_t modifiers = 0;           ///< $D611
    uint8_t potX = 0, potY = 0;      ///< SID pots of the mouse port
    uint8_t cia1A = 0xFF, cia1B = 0xFF;  ///< $DC00, $DC01 (joystick lines, low = pressed)
};

/** Counters for the status line. */
struct DisplayStats {
    size_t frames = 0;
    size_t tilesSent = 0;
    size_t cellsSent = 0;
    size_t packets = 0;
    size_t slotsUsed = 0;
    size_t slotsTotal = 0;
};

class Display {
public:
    static constexpr int WIDTH = 640, HEIGHT = 400;
    static constexpr int COLS = WIDTH / 8, ROWS = HEIGHT / 8;

    /** mousePort: 1 or 2. */
    Display(Mega65& m65, int mousePort = 1);

    /** Attach, load the resident code and palette, set the mode, clear. */
    void init();

    /**
     * Show a frame of 0x00RRGGBB pixels (WIDTH x HEIGHT, stride in pixels).
     * Returns the input the replies carried.
     */
    std::vector<InputReport> present(const uint32_t* rgb, int stride, bool dither = false);
    /** Send no change, only collect input. */
    std::vector<InputReport> poll();

    const DisplayStats& stats() const { return stats_; }

    /** The palette index (16-254) nearest to an RGB colour. */
    uint8_t nearest(uint32_t rgb) const { return lut_[((rgb >> 9) & 0x7C00) | ((rgb >> 6) & 0x3E0) | ((rgb >> 3) & 0x1F)]; }

private:
    struct Slot {
        uint16_t index;      ///< character number: the tile is at index * 64
        int refs = 0;        ///< cells showing it
        uint64_t lastUsed = 0;
        std::string key;     ///< its pixels
    };

    /** Commands for the resident code, packed into packets. */
    class Batch {
    public:
        void copy(uint32_t addr, const uint8_t* bytes, size_t len);
        void fill(uint32_t addr, uint8_t value, size_t len);
        std::vector<Packet> take();
        bool empty() const { return packets_.empty() && used_ == 0; }

    private:
        uint8_t* room(size_t len);
        std::vector<Packet> packets_;
        Packet current_;
        size_t used_ = 0;
    };

    std::vector<InputReport> send(Batch& batch);
    int slotFor(const std::string& key, uint64_t frame);
    void buildPalette();

    Mega65& m65_;
    int mousePort_;
    std::vector<uint8_t> lut_;                 // 15-bit RGB -> palette index
    std::vector<uint32_t> palette_;            // 256 x 0x00RRGGBB
    std::vector<Slot> slots_;
    std::unordered_map<std::string, int> byKey_;  // pixels -> slot
    std::vector<int> cells_;                   // slot shown by each cell (-1: none yet)
    std::vector<uint8_t> frame_;               // indexed pixels being sent
    DisplayStats stats_;
};

} // namespace innards::x
