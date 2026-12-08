// mega65.cpp — a connection to one MEGA65 in Ethernet remote mode.
#include <algorithm>
#include <cstring>
#include <sstream>

#include "m65display/m65display.hpp"
#include "net.hpp"

namespace m65display {

using namespace ethlet;

// ---------------------------------------------------------------- Packet

Packet Packet::from(const uint8_t (&code)[PAYLOAD_LEN]) {
    Packet p;
    std::memcpy(p.bytes.data(), code, PAYLOAD_LEN);
    return p;
}

static uint16_t onesAdd(uint16_t a, uint16_t b) {
    uint32_t s = uint32_t(a) + b;
    return static_cast<uint16_t>((s & 0xFFFF) + (s >> 16));
}

void Packet::shorten(size_t used, size_t replyLen) {
    size_t end = (used + 1) & ~size_t(1);  // the word goes at an even offset
    if (replyLen % 2 || used < replyLen || end + 2 > bytes.size()) {
        throw Error("Packet::shorten: bad lengths");
    }
    std::fill(bytes.begin() + used, bytes.begin() + end + 2, 0);
    // The checksum covers the UDP length twice (pseudo-header and header) and
    // the payload. The reply keeps [0, replyLen) and is 8 + replyLen long.
    uint16_t dropped = onesSum(bytes.data() + replyLen, end - replyLen, 0);
    uint16_t full = static_cast<uint16_t>(8 + end + 2), part = static_cast<uint16_t>(8 + replyLen);
    uint16_t w = onesAdd(onesAdd(part, part), onesAdd(onesAdd(~full & 0xFFFF, ~full & 0xFFFF), ~dropped & 0xFFFF));
    bytes[end] = static_cast<uint8_t>(w >> 8);
    bytes[end + 1] = static_cast<uint8_t>(w);
    length = end + 2;
}

void Packet::put16(int offset, uint16_t v) {
    bytes.at(offset) = v & 0xFF;
    bytes.at(offset + 1) = v >> 8;
}

void Packet::put32(int offset, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        bytes.at(offset + i) = (v >> (8 * i)) & 0xFF;
    }
}

uint16_t Packet::get16(int offset) const {
    return static_cast<uint16_t>(bytes.at(offset) | (bytes.at(offset + 1) << 8));
}

uint16_t onesSum(const uint8_t* bytes, size_t len, size_t firstOffset) {
    uint32_t sum = 0;
    for (size_t i = 0; i < len; ++i) {
        sum += ((firstOffset + i) % 2 == 0) ? bytes[i] << 8 : bytes[i];
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return static_cast<uint16_t>(sum);
}

// ---------------------------------------------------------------- Impl

namespace {

constexpr uint8_t OP_PING = 1, OP_READ = 2, OP_WRITE = 3, OP_CALL = 4, OP_JUMP = 5, OP_RESET = 6;
constexpr size_t CHUNK = 1024;  // data bytes per packet

/** The trap / keyboard frame: "65GSKEYCODE" magic, then the key code. */
std::vector<uint8_t> keyFrame(uint16_t code) {
    static const uint8_t magic[10] = {0x65, 0x47, 0x53, 'K', 'E', 'Y', 'C', 'O', 'D', 'E'};
    std::vector<uint8_t> f(128, 0);
    std::memcpy(&f[0x24], magic, sizeof magic);
    f[0x2E] = code & 0xFF;
    f[0x2F] = code >> 8;
    return f;
}

std::string hex(uint32_t v, int digits) {
    std::ostringstream s;
    s << '$' << std::uppercase << std::hex;
    s.width(digits);
    s.fill('0');
    s << v;
    return s.str();
}

} // namespace

struct Mega65::Impl {
    Target target;
    Options opt;
    net::Socket sock;
    sockaddr_in6 addr{};
    uint16_t seq = 1;
    Mega65::Counters counters;

    void log(LogLevel level, const std::string& msg) {
        if (opt.log) {
            opt.log(level, msg);
        }
    }

    void sendPacket(const Packet& p) { sock.sendTo(addr, p.bytes.data(), p.length); }

    /** One answer from the MEGA65 (a full packet or a short reply), or false on timeout. */
    bool receivePacket(Packet& out, int timeoutMs) {
        long long until = net::nowMs() + timeoutMs;
        for (;;) {
            int left = static_cast<int>(until - net::nowMs());
            sockaddr_in6 from{};
            int n = sock.receive(out.bytes.data(), out.bytes.size(), &from, std::max(left, 0));
            if (n < 0) {
                return false;
            }
            if (n >= static_cast<int>(DATA) && n <= static_cast<int>(PAYLOAD_LEN) && net::sameHost(from, addr)) {
                out.length = static_cast<size_t>(n);
                return true;
            }
            log(LogLevel::Debug, "ignored " + std::to_string(n) + " bytes from " + net::toString(from));
        }
    }

    void sendKeyFrame(uint16_t code) {
        auto f = keyFrame(code);
        sock.setMulticastInterface(addr.sin6_scope_id);
        sock.sendTo(net::allNodes(addr.sin6_scope_id), f.data(), f.size());
    }
};

// ---------------------------------------------------------------- Mega65

Mega65::Mega65(const Target& target, Options options) : impl_(std::make_unique<Impl>()) {
    impl_->target = target;
    impl_->opt = std::move(options);
    impl_->addr = net::resolve(target);
    impl_->seq = static_cast<uint16_t>(net::nowMs());
}

Mega65::~Mega65() = default;

const Target& Mega65::target() const { return impl_->target; }
Options& Mega65::options() { return impl_->opt; }

std::vector<Packet> Mega65::transact(std::vector<Packet> packets, ProgressFn progress) {
    auto& m = *impl_;
    struct Flight {
        size_t index;
        uint16_t seq;
        long long sentAt;
        int sends;
    };
    std::vector<Packet> answers(packets.size());
    std::vector<Flight> flying;
    size_t next = 0, done = 0;
    long long lastAnswer = net::nowMs();
    int window = std::max(1, m.opt.window);

    while (done < packets.size()) {
        while (static_cast<int>(flying.size()) < window && next < packets.size()) {
            uint16_t s = m.seq++;
            packets[next].put16(HDR_SEQ, s);
            m.sendPacket(packets[next]);
            ++m.counters.sent;
            flying.push_back({next, s, net::nowMs(), 1});
            ++next;
        }
        long long now = net::nowMs();
        long long due = now + m.opt.retransmitMs;
        for (auto& f : flying) {
            due = std::min(due, f.sentAt + m.opt.retransmitMs);
        }
        Packet reply;
        if (m.receivePacket(reply, static_cast<int>(std::max(1LL, due - now)))) {
            uint16_t s = reply.get16(HDR_SEQ);
            auto it = std::find_if(flying.begin(), flying.end(), [s](const Flight& f) { return f.seq == s; });
            if (it != flying.end()) {
                answers[it->index] = reply;
                flying.erase(it);
                ++done;
                lastAnswer = net::nowMs();
                if (progress) {
                    progress(done, packets.size());
                }
            } else {
                ++m.counters.stray;
            }
        }
        now = net::nowMs();
        for (auto& f : flying) {
            if (now - f.sentAt >= m.opt.retransmitMs) {
                m.sendPacket(packets[f.index]);
                ++m.counters.sent;
                ++m.counters.resent;
                f.sentAt = now;
                ++f.sends;
                m.log(LogLevel::Debug, "resent seq " + std::to_string(f.seq) + " (" + std::to_string(f.sends) + ")");
            }
        }
        if (now - lastAnswer > m.opt.timeoutMs) {
            throw TimeoutError("the MEGA65 at " + m.target.toString() + " stopped answering (is it in remote mode?)");
        }
    }
    return answers;
}

const Mega65::Counters& Mega65::counters() const { return impl_->counters; }

bool Mega65::ping(int timeoutMs) {
    Options saved = impl_->opt;
    impl_->opt.timeoutMs = timeoutMs;
    impl_->opt.window = 1;
    bool ok = true;
    try {
        Packet p = Packet::from(ethlet::ping);
        p.put8(HDR_OP, OP_PING);
        transact({p});
    } catch (const TimeoutError&) {
        ok = false;
    }
    impl_->opt = saved;
    return ok;
}

void Mega65::triggerRemote() {
    impl_->log(LogLevel::Info, "sending the remote-mode trap frame");
    impl_->sendKeyFrame(0x8000);
}

void Mega65::attach(int timeoutMs) {
    if (ping(300)) {
        return;
    }
    long long until = net::nowMs() + timeoutMs;
    while (net::nowMs() < until) {
        triggerRemote();
        long long retry = net::nowMs() + 1500;
        while (net::nowMs() < std::min(retry, until)) {
            if (ping(250)) {
                impl_->log(LogLevel::Info, "remote mode: ETHLOAD answers");
                return;
            }
        }
    }
    throw TimeoutError("the MEGA65 at " + impl_->target.toString() +
                       " did not enter remote mode (DIP switch 2 on? remote mode armed with SHIFT+POUND?)");
}

std::vector<uint8_t> Mega65::read(uint32_t addr, size_t len, ProgressFn progress) {
    std::vector<Packet> packets;
    std::vector<size_t> sizes;
    for (size_t off = 0; off < len; off += CHUNK) {
        size_t n = std::min(CHUNK, len - off);
        size_t wire = (n + 1) & ~size_t(1);  // the loop copies pairs
        uint32_t a = addr + static_cast<uint32_t>(off);
        Packet p = Packet::from(ethlet::read);
        p.put8(HDR_OP, OP_READ);
        p.put32(HDR_ADDR, a);
        p.put16(HDR_LEN, static_cast<uint16_t>(wire));
        uint8_t* d = p.data();
        for (size_t i = 0; i < CHUNK; ++i) {
            d[i] = static_cast<uint8_t>(i);  // the identity table read.s45 adds with
        }
        uint16_t t = onesSum(d, wire, 0);  // DATA is at an even offset
        uint16_t start = static_cast<uint16_t>(~t);
        p.put8(HDR_ARG, start >> 8);
        p.put8(HDR_ARG + 1, start & 0xFF);
        for (int k = 0; k < 4; ++k) {
            int desc = HDR_DESC + 8 * k;
            size_t first = 256 * k;
            if (wire <= first) {
                continue;
            }
            unsigned count = static_cast<unsigned>(std::min<size_t>(256, wire - first));
            unsigned z = 256 - count;
            p.put8(desc, 1);
            p.put8(desc + 1, static_cast<uint8_t>(z));
            p.put16(desc + 2, static_cast<uint16_t>(TX + DATA + first - z));
            p.put32(desc + 4, a + static_cast<uint32_t>(first) - z);
        }
        packets.push_back(p);
        sizes.push_back(n);
    }
    ProgressFn bytes;
    if (progress) {
        bytes = [&](size_t done, size_t) { progress(std::min(done * CHUNK, len), len); };
    }
    auto answers = transact(std::move(packets), bytes);
    std::vector<uint8_t> out;
    out.reserve(len);
    for (size_t i = 0; i < answers.size(); ++i) {
        out.insert(out.end(), answers[i].data(), answers[i].data() + sizes[i]);
    }
    return out;
}

void Mega65::write(uint32_t addr, const uint8_t* bytes, size_t len, ProgressFn progress, bool romWrite) {
    std::vector<Packet> packets;
    for (size_t off = 0; off < len;) {
        uint32_t a = addr + static_cast<uint32_t>(off);
        // A DMA job stays inside one megabyte.
        size_t toMb = 0x100000 - (a & 0xFFFFF);
        size_t n = std::min({CHUNK, len - off, toMb});
        Packet p = Packet::from(ethlet::write);
        p.put8(HDR_OP, OP_WRITE);
        p.put8(HDR_FLAGS, romWrite ? 1 : 0);
        p.put32(HDR_ADDR, a);
        p.put16(HDR_LEN, static_cast<uint16_t>(n));
        p.put8(write_f_dst_mb, static_cast<uint8_t>(a >> 20));
        p.put16(write_f_count, static_cast<uint16_t>(n));
        p.put16(write_f_dst_addr, static_cast<uint16_t>(a));
        uint8_t bank = (a >> 16) & 0x0F;
        if ((a >> 16) == 0xFFD) {
            bank |= 0x80;  // I/O
        }
        p.put8(write_f_dst_bank, bank);
        std::memcpy(p.data(), bytes + off, n);
        packets.push_back(p);
        off += n;
    }
    ProgressFn byBytes;
    if (progress) {
        byBytes = [&](size_t done, size_t total) { progress(done == total ? len : done * CHUNK, len); };
    }
    transact(std::move(packets), byBytes);
}

Registers Mega65::call(uint16_t addr, const Registers& in, int timeoutMs) {
    auto& m = *impl_;
    Packet p = Packet::from(ethlet::call);
    uint16_t s = m.seq++;
    p.put16(HDR_SEQ, s);
    p.put8(HDR_OP, OP_CALL);
    p.put32(HDR_ADDR, addr);
    p.put8(HDR_ARG, in.a);
    p.put8(HDR_ARG + 1, in.x);
    p.put8(HDR_ARG + 2, in.y);
    p.put8(HDR_ARG + 3, in.z);
    m.sendPacket(p);
    long long start = net::nowMs(), sent = start;
    bool started = false;
    for (;;) {
        long long now = net::nowMs();
        if (now - start > (started ? timeoutMs : m.opt.timeoutMs)) {
            throw TimeoutError(started ? "the routine at " + hex(addr, 4) + " did not return in time"
                                       : "the MEGA65 did not take the call (is it in remote mode?)");
        }
        if (!started && now - sent >= m.opt.retransmitMs) {
            m.sendPacket(p);
            sent = now;
        }
        Packet r;
        if (!m.receivePacket(r, started ? 100 : m.opt.retransmitMs) || r.get16(HDR_SEQ) != s) {
            continue;
        }
        uint8_t status = r.get8(HDR_STATUS);
        if (status == 1 && !started) {
            started = true;
            start = net::nowMs();
        } else if (status == 2) {
            Registers out;
            out.a = r.get8(HDR_RES);
            out.x = r.get8(HDR_RES + 1);
            out.y = r.get8(HDR_RES + 2);
            out.z = r.get8(HDR_RES + 3);
            out.p = r.get8(HDR_RES + 4);
            out.b = r.get8(HDR_RES + 5);
            out.sp = r.get16(HDR_RES + 6);
            return out;
        }
    }
}

void Mega65::jump(uint16_t addr, uint8_t cpuPort, uint8_t ddr) {
    Packet p = Packet::from(ethlet::jump);
    p.put8(HDR_OP, OP_JUMP);
    p.put32(HDR_ADDR, addr);
    p.put8(HDR_ARG, cpuPort);
    p.put8(HDR_ARG + 1, ddr);
    transact({p});
    impl_->log(LogLevel::Info, "jumped to " + hex(addr, 4) + "; remote mode left");
}

void Mega65::reset() {
    Packet p = Packet::from(ethlet::reset);
    p.put8(HDR_OP, OP_RESET);
    transact({p});
    impl_->log(LogLevel::Info, "reset; remote mode left");
}

void Mega65::key(KeyCode code, bool release) {
    uint16_t c = code.scancode | (code.extended ? 0x0100 : 0) | (release ? 0x1000 : 0);
    impl_->sendKeyFrame(c);
}

void Mega65::typeText(const std::string& text) {
    const KeyCode shift{0x12, false};
    int hold = impl_->opt.keyHoldMs;
    for (char c : text) {
        auto k = keyForChar(c);
        if (!k) {
            throw Error(std::string("no MEGA65 key types '") + c + "'");
        }
        if (k->second) {
            key(shift, false);
            net::sleepMs(hold / 2);
        }
        key(k->first, false);
        net::sleepMs(hold);
        key(k->first, true);
        if (k->second) {
            net::sleepMs(hold / 2);
            key(shift, true);
        }
        net::sleepMs(hold);
    }
}

void Mega65::load(const Prg& prg, ProgressFn progress) {
    attach();
    write(prg.loadAddress, prg.body, std::move(progress));
    impl_->log(LogLevel::Info, "loaded " + std::to_string(prg.body.size()) + " bytes at " + hex(prg.loadAddress, 4));
}

void Mega65::run(const Prg& prg, const RunOptions& run, ProgressFn progress) {
    load(prg, std::move(progress));
    auto sys = prg.sysAddress();
    if (!run.reset) {
        jump(sys ? *sys : prg.loadAddress);
        return;
    }
    reset();
    net::sleepMs(run.bootMs);
    std::string cmd = run.command;
    if (cmd.empty()) {
        cmd = sys ? "SYS " + std::to_string(*sys) + "\r" : "RUN\r";
    }
    impl_->log(LogLevel::Info, "typing " + cmd.substr(0, cmd.size() - 1));
    typeText(cmd);
}

} // namespace m65display
