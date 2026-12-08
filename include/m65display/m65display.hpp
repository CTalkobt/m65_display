/**
 * m65display — talk to a MEGA65 directly over Ethernet.
 *
 * The MEGA65's Ethernet remote mode (DIP switch 2 on; SHIFT+POUND arms it,
 * the power LED then blinks) answers UDP port 4510 over IPv6 link-local.
 * A magic frame makes the hypervisor stop the running program and start
 * ETHLOAD.M65, which runs each packet that begins with LDA # as code: an
 * "ethlet". This library sends its own ethlets (the ethlets directory, assembled
 * with ca45) to read and write any 28-bit address, call routines, jump,
 * reset, and to type on the MEGA65's keyboard.
 *
 * A Mega65 object is not thread-safe: use it from one thread at a time.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "m65display/ethlets_gen.hpp"

namespace m65display {

/** Any failure: network, protocol, bad argument. */
class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/** The MEGA65 did not answer in time (not in remote mode, or gone). */
class TimeoutError : public Error {
public:
    using Error::Error;
};

/** A MEGA65 on the network: its IPv6 link-local address and our interface. */
struct Target {
    std::string address;    ///< e.g. fe80::54bc:3eff:fe93:784f
    std::string interface;  ///< e.g. eth0

    /** "address%interface", the form parse() reads. */
    std::string toString() const;
    /** Parse "address%interface"; throws Error. */
    static Target parse(const std::string& text);
};

/**
 * Listen for the MEGA65's announcement ("mega65" to ff02::1 port 4510,
 * sent while remote mode is armed) on every IPv6 interface.
 * Returns what was heard within timeoutMs (at most one if firstOnly).
 */
std::vector<Target> discover(int timeoutMs = 3000, bool firstOnly = true);

enum class LogLevel { Debug, Info, Warning, Error };
using LogFn = std::function<void(LogLevel, const std::string&)>;
/** Progress of a transfer: bytes done of total. */
using ProgressFn = std::function<void(size_t done, size_t total)>;

/** Settings of a connection. */
struct Options {
    int timeoutMs = 2000;    ///< silence after which an operation fails
    int retransmitMs = 80;   ///< resend an unanswered packet after this
    int window = 16;         ///< packets in flight at once
    int keyHoldMs = 40;      ///< how long a typed key is held down
    LogFn log;               ///< optional log sink
};

/** CPU registers given to and returned from call(). */
struct Registers {
    uint8_t a = 0, x = 0, y = 0, z = 0;
    uint8_t p = 0, b = 0;    ///< returned only
    uint16_t sp = 0;         ///< returned only
};

/** One packet of the m65display protocol: ethlet code, header and data. */
struct Packet {
    std::array<uint8_t, ethlet::PAYLOAD_LEN> bytes{};
    size_t length = ethlet::PAYLOAD_LEN;  ///< bytes sent (or received)

    /** A packet holding the given ethlet (its full PAYLOAD_LEN bytes). */
    static Packet from(const uint8_t (&ethlet)[ethlet::PAYLOAD_LEN]);
    void put8(int offset, uint8_t v) { bytes.at(offset) = v; }
    void put16(int offset, uint16_t v);  ///< little-endian
    void put32(int offset, uint32_t v);  ///< little-endian
    uint8_t get8(int offset) const { return bytes.at(offset); }
    uint16_t get16(int offset) const;
    uint8_t* data() { return bytes.data() + ethlet::DATA; }
    const uint8_t* data() const { return bytes.data() + ethlet::DATA; }

    /**
     * Send only the first `used` bytes, for an ethlet that answers with only
     * the first replyLen (short_reply.s45). A word after them pays for what
     * the reply leaves out, so that the reply's UDP checksum (the request's,
     * turned around) stays right. used >= replyLen; replyLen even.
     */
    void shorten(size_t used, size_t replyLen = ethlet::DATA);
};

/** A Commodore program file: load address and the bytes after it. */
struct Prg {
    uint16_t loadAddress = 0;
    std::vector<uint8_t> body;

    static Prg fromFile(const std::string& path);
    static Prg fromBytes(const std::vector<uint8_t>& file);
    /** The address of a leading "SYS n" BASIC line, if there is one. */
    std::optional<uint16_t> sysAddress() const;
    /** True for a BASIC 65 program ($2001), false for C64 ($0801) or other. */
    bool isMega65() const { return loadAddress == 0x2001; }
};

/** How run() starts a program. */
struct RunOptions {
    bool reset = true;       ///< reset to BASIC 65 first (else jump directly)
    int bootMs = 3500;       ///< time the ROM takes to reach READY after reset
    /** Text typed after the reset; empty: "SYS <addr>\r", or "RUN\r". */
    std::string command;
};

/** PS/2 set-2 key event as the MEGA65's Ethernet keyboard input takes it. */
struct KeyCode {
    uint8_t scancode = 0;
    bool extended = false;
};

/** The key (and whether SHIFT is needed) that types an ASCII character. */
std::optional<std::pair<KeyCode, bool>> keyForChar(char c);

/** A connection to one MEGA65. */
class Mega65 {
public:
    explicit Mega65(const Target& target, Options options = {});
    ~Mega65();
    Mega65(const Mega65&) = delete;
    Mega65& operator=(const Mega65&) = delete;

    const Target& target() const;
    Options& options();

    /** True if ETHLOAD answers (the MEGA65 is in remote mode). */
    bool ping(int timeoutMs = 300);
    /** Send the frame that stops the running program and starts ETHLOAD. */
    void triggerRemote();
    /**
     * Make sure the MEGA65 is in remote mode: ping, and if it does not
     * answer, trigger remote mode and wait for ETHLOAD. The running program
     * stops (its memory stays as it was; its registers are lost).
     */
    void attach(int timeoutMs = 5000);

    /** Read len bytes from 28-bit address addr. */
    std::vector<uint8_t> read(uint32_t addr, size_t len, ProgressFn progress = {});
    /** Write bytes to 28-bit address addr; romWrite lifts ROM protection. */
    void write(uint32_t addr, const uint8_t* bytes, size_t len, ProgressFn progress = {},
               bool romWrite = false);
    void write(uint32_t addr, const std::vector<uint8_t>& bytes, ProgressFn progress = {},
               bool romWrite = false) {
        write(addr, bytes.data(), bytes.size(), std::move(progress), romWrite);
    }

    /**
     * JSR to a routine (16-bit CPU address, ETHLOAD's memory map: see
     * ethlets/call.s45) and return the registers it left. Not resent once
     * the MEGA65 has it: a lost answer is a TimeoutError.
     */
    Registers call(uint16_t addr, const Registers& in = {}, int timeoutMs = 5000);
    /** Leave remote mode: clear MAP, optionally set $00/$01, JMP addr. */
    void jump(uint16_t addr, uint8_t cpuPort = 0, uint8_t ddr = 0);
    /** Leave remote mode: reset into the ROM (BASIC 65). */
    void reset();

    /** Press or release a key through the Ethernet keyboard input. */
    void key(KeyCode code, bool release);
    /** Type ASCII text (\r or \n is RETURN). Works in or out of remote mode. */
    void typeText(const std::string& text);

    /** Write a program at its load address (attaches first). */
    void load(const Prg& prg, ProgressFn progress = {});
    /** Load a program and start it (see RunOptions). */
    void run(const Prg& prg, const RunOptions& run = {}, ProgressFn progress = {});

    /**
     * Send packets (sequence numbers are filled in) with up to
     * options().window in flight, resending each until it is answered, and
     * return the answers in order. The building block of read() and write(),
     * open to other ethlets that answer once with the same length.
     */
    std::vector<Packet> transact(std::vector<Packet> packets, ProgressFn progress = {});

    /** Traffic counters since the connection was made. */
    struct Counters {
        size_t sent = 0;     ///< packets sent, resends included
        size_t resent = 0;   ///< packets sent again after retransmitMs
        size_t stray = 0;    ///< replies that matched nothing in flight (late or duplicate)
    };
    const Counters& counters() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/** 16-bit ones' complement sum of bytes as big-endian words (bytes[0] high). */
uint16_t onesSum(const uint8_t* bytes, size_t len, size_t firstOffset = 0);

} // namespace m65display
