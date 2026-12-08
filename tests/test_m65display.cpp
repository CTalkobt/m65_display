// test_m65display.cpp — host-side checks that need no MEGA65.
#include <cstdio>
#include <cstring>
#include <random>

#include "m65display/m65display.hpp"

using namespace m65display;

static int failures = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                \
        }                                                              \
    } while (0)

static uint16_t addOnes(uint16_t a, uint16_t b) {
    uint32_t s = uint32_t(a) + b;
    return static_cast<uint16_t>((s & 0xFFFF) + (s >> 16));
}

// read.s45: the reply replaces the identity table's first n bytes with
// memory, and HDR_COMP with ~(~T + D). The payload's ones' complement sum
// must not change, or the host's kernel drops the reply.
static void testReadCompensation() {
    std::mt19937 rng(65);
    for (int round = 0; round < 2000; ++round) {
        size_t n = 2 * (1 + rng() % 512);
        std::vector<uint8_t> table(1024), memory(n);
        for (size_t i = 0; i < table.size(); ++i) table[i] = static_cast<uint8_t>(i);
        for (auto& b : memory) b = static_cast<uint8_t>(rng());

        uint16_t t = onesSum(table.data(), n);
        uint16_t acc = static_cast<uint16_t>(~t);
        // The MEGA65 adds bytes as words, even offsets high.
        for (size_t i = 0; i < n; i += 2) acc = addOnes(acc, uint16_t(memory[i] << 8 | memory[i + 1]));
        uint16_t comp = static_cast<uint16_t>(~acc);

        uint16_t before = onesSum(table.data(), n);  // request: table, comp 0
        uint16_t after = addOnes(onesSum(memory.data(), n), comp);
        // 0x0000 and 0xFFFF are both zero in ones' complement.
        bool same = before == after || (before % 0xFFFF == 0 && after % 0xFFFF == 0);
        CHECK(same);
    }
}

// call.s45 writes each result next to its complement: the pair adds nothing.
static void testShadowPairs() {
    for (int a = 0; a < 256; a += 7) {
        for (int b = 0; b < 256; b += 11) {
            uint8_t pair[4] = {uint8_t(a), uint8_t(b), uint8_t(~a), uint8_t(~b)};
            CHECK(onesSum(pair, 4) == 0xFFFF);
        }
    }
}

static void testOnesSumOddStart() {
    uint8_t bytes[3] = {0x12, 0x34, 0x56};
    CHECK(onesSum(bytes, 3, 0) == 0x1234 + 0x5600);
    CHECK(onesSum(bytes, 3, 1) == 0x0012 + 0x3456);
}

static void testPrg() {
    // 10 SYS 8205, as cc45 writes it
    std::vector<uint8_t> file = {0x01, 0x20, 0x0B, 0x20, 0x0A, 0x00, 0x9E, '8', '2', '0', '5', 0, 0, 0, 0xA9};
    Prg p = Prg::fromBytes(file);
    CHECK(p.loadAddress == 0x2001);
    CHECK(p.isMega65());
    CHECK(p.sysAddress() && *p.sysAddress() == 8205);

    std::vector<uint8_t> hex = {0x01, 0x08, 0x0B, 0x08, 0x0A, 0x00, 0x9E, ' ', '$', 'C', '0', '0', '0', 0, 0, 0};
    CHECK(Prg::fromBytes(hex).sysAddress() == std::optional<uint16_t>(0xC000));

    std::vector<uint8_t> basic = {0x01, 0x20, 0x0B, 0x20, 0x0A, 0x00, 0x99, '"', 'H', '"', 0, 0, 0};
    CHECK(!Prg::fromBytes(basic).sysAddress());

    bool threw = false;
    try {
        Prg::fromBytes({0x01});
    } catch (const Error&) {
        threw = true;
    }
    CHECK(threw);
}

static void testKeys() {
    auto s = keyForChar('s');
    CHECK(s && s->first.scancode == 0x1B && !s->second);
    CHECK(keyForChar('S')->first.scancode == 0x1B);  // letters unshifted
    auto dollar = keyForChar('$');
    CHECK(dollar && dollar->first.scancode == 0x25 && dollar->second);
    CHECK(keyForChar('\r')->first.scancode == 0x5A);
    CHECK(keyForChar(':')->first.scancode == 0x4C);  // the C65's colon key
    CHECK(!keyForChar('~'));
}

static void testTarget() {
    bool threw = false;
    try {
        Target::parse("fe80::1");
    } catch (const Error&) {
        threw = true;
    }
    CHECK(threw);
    Target t = Target::parse("fe80::1%lo");
    CHECK(t.address == "fe80::1" && t.interface == "lo");
    CHECK(t.toString() == "fe80::1%lo");
}

static void testPacket() {
    Packet p = Packet::from(ethlet::ping);
    CHECK(p.bytes[0] == 0xA9);  // ETHLOAD only runs packets starting with LDA #
    p.put32(ethlet::HDR_ADDR, 0x0FFD3000);
    CHECK(p.get16(ethlet::HDR_ADDR) == 0x3000);
    CHECK(p.get8(ethlet::HDR_ADDR + 3) == 0x0F);
    for (auto* e : {ethlet::read, ethlet::write, ethlet::call, ethlet::jump, ethlet::reset}) {
        CHECK(e[0] == 0xA9);
    }
}

// short_reply.s45 keeps [0, DATA) and sets the UDP length to 8 + DATA; the
// checksum field is kept. The sums (payload and the length, counted twice)
// must agree.
static void testShorten() {
    std::mt19937 rng(4510);
    for (int round = 0; round < 3000; ++round) {
        Packet p = Packet::from(ethlet::ping);
        size_t used = ethlet::DATA + rng() % (ethlet::PAYLOAD_LEN - ethlet::DATA - 3);
        for (size_t i = ethlet::HDR; i < used; ++i) p.bytes[i] = static_cast<uint8_t>(rng());
        p.shorten(used);
        CHECK(p.length % 2 == 0 && p.length >= used + 2 && p.length <= used + 3);
        uint16_t full = static_cast<uint16_t>(8 + p.length), part = static_cast<uint16_t>(8 + ethlet::DATA);
        uint16_t request = addOnes(onesSum(p.bytes.data(), p.length), addOnes(full, full));
        uint16_t reply = addOnes(onesSum(p.bytes.data(), ethlet::DATA), addOnes(part, part));
        bool same = request == reply || (request % 0xFFFF == 0 && reply % 0xFFFF == 0);
        CHECK(same);
    }
    bool threw = false;
    try {
        Packet::from(ethlet::ping).shorten(ethlet::DATA - 2);
    } catch (const Error&) {
        threw = true;
    }
    CHECK(threw);
}

int main() {
    testShorten();
    testReadCompensation();
    testShadowPairs();
    testOnesSumOddStart();
    testPrg();
    testKeys();
    testTarget();
    testPacket();
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("all tests passed\n");
    return 0;
}
