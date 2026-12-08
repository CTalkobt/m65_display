// display.hpp — the MEGA65 as a 640x400, 256-colour framebuffer.
//
// The screen is 80 x 50 full-colour tiles of 8 x 8 pixels. Tiles with the
// same pixels share one slot of tile memory (there are fewer slots than
// cells, and most of a desktop repeats), so a frame costs the tiles that
// are new plus 2 bytes per changed cell. A tile of 1, 2 or up to 4 colours
// is sent in 4, 13 or 23 bytes instead of 67. See resident.s45 for the
// MEGA65 side.
#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "m65display/m65display.hpp"

namespace m65display::x {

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
    size_t tilesByColours[4] = {0, 0, 0, 0};  ///< tiles sent as 1, 2, 4 and 256 colours
    size_t bytes = 0;       ///< command bytes sent (tiles, map, headers)
    size_t droppedCells = 0;  ///< cells left stale: no free tile slot
    double hostMs = 0;      ///< time spent quantizing and diffing
    double sendMs = 0;      ///< time until the MEGA65 answered every packet
};

/** How tiles of 2-4 colours are sent. */
enum class TileMode {
    Auto,    ///< packed or raw, whichever costs the MEGA65 and the link less in all
    Packed,  ///< always packed (fewest bytes; the MEGA65 unpacks them)
    Raw,     ///< always 64 bytes (the MEGA65 only copies)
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

    void setTileMode(TileMode m) { tileMode_ = m; }
    /** The link's speed for TileMode::Auto, in bytes a microsecond (default 2). */
    void setLinkRate(double bytesPerUs) { linkUsPerByte_ = 1 / bytesPerUs; }

    /**
     * Check the MEGA65's tile unpacking: write random tiles of 1, 2, 4 and
     * more colours into unused slots, read them back. Call after init(),
     * before present(). Returns the mismatches (empty: all good).
     */
    std::vector<std::string> selfTest();

    /**
     * Read the screen map and the tiles it shows back from the MEGA65 and
     * count the cells whose pixels differ from the last frame presented.
     */
    int verify();

    /** The palette index (16-254) nearest to an RGB colour. */
    uint8_t nearest(uint32_t rgb) const { return lut_[((rgb >> 9) & 0x7C00) | ((rgb >> 6) & 0x3E0) | ((rgb >> 3) & 0x1F)]; }

private:
    struct Slot {
        uint16_t index = 0;  ///< character number: the tile is at index * 64
        int refs = 0;        ///< cells showing it
        uint64_t lastUsed = 0;
        enum : uint8_t { InUse, Unused, Idle, FreedNow } list = Unused;  ///< which free list holds it
        std::string key;     ///< its pixels
    };

    /**
     * A frame's commands for the resident code, packed into packets. Each
     * cell's screen-map entry goes in the packet that carries its tile or a
     * later one, so (packets running in order) no cell shows a slot before
     * its pixels are there.
     */
    class Writer {
    public:
        /** A command, whole in one packet. */
        void command(const uint8_t* bytes, size_t len);
        /** Cell c shows character index (screen-map runs are built here). */
        void cell(int c, uint16_t index);
        /** COPY and FILL anywhere, split as needed. */
        void copy(uint32_t addr, const uint8_t* src, size_t len);
        void fill(uint32_t addr, uint8_t value, size_t len);
        std::vector<Packet> take();
        size_t bytes = 0;  ///< command bytes so far

    private:
        size_t runBytes() const { return run_.empty() ? 0 : 4 + run_.size(); }
        void ensure(size_t len);  ///< room for len more (and the open run)
        void flushRun();
        void finish();
        std::vector<Packet> packets_;
        Packet current_;
        size_t used_ = 0;
        bool open_ = false;
        int runStart_ = 0;
        std::vector<uint8_t> run_;
    };

    std::vector<InputReport> send(Writer& w);
    int slotFor(const std::string& key, uint64_t frame);
    /** A cell starts or stops showing slot s. */
    void hold(int s);
    void release(int s);
    /** End of a frame: the slots freed in it become ordinary idle ones. */
    void settleFreed();
    /** The command that writes tile key into slot s; counts it in stats_. */
    size_t encodeTile(const std::string& key, uint16_t index, uint8_t* out);
    void buildPalette();

    Mega65& m65_;
    int mousePort_;
    std::vector<uint8_t> lut_;                 // 15-bit RGB -> palette index
    std::vector<uint32_t> palette_;            // 256 x 0x00RRGGBB
    std::vector<Slot> slots_;
    std::unordered_map<std::string, int> byKey_;  // pixels -> slot
    // Free slots: never used; shown nowhere (oldest first, by lastUsed);
    // shown nowhere since this frame (taken last: a cell may show them
    // until its packet runs).
    std::vector<int> unused_;
    std::set<std::pair<uint64_t, int>> idle_;
    std::vector<int> freedNow_;
    std::vector<int> cells_;                   // slot shown by each cell (-1: none yet)
    std::vector<uint8_t> frame_;               // indexed pixels being sent
    DisplayStats stats_;
    TileMode tileMode_ = TileMode::Auto;
    double linkUsPerByte_ = 0.5;
};

} // namespace m65display::x
