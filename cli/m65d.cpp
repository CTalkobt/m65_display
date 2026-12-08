// m65d — the m65display library from the command line.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "m65display/m65display.hpp"

using namespace m65display;

namespace {

void usage() {
    std::fputs(
        "usage: m65d [-t addr%if] [-w window] [-v] <command> [args]\n"
        "  discover                 listen for MEGA65s in remote mode, print them\n"
        "  ping                     does ETHLOAD answer?\n"
        "  attach                   enter remote mode (stops the running program)\n"
        "  peek ADDR [LEN]          hex dump of memory (28-bit address)\n"
        "  dump ADDR LEN FILE       memory to a file\n"
        "  poke ADDR BYTE...        write bytes\n"
        "  write ADDR FILE          write a file's bytes\n"
        "  load FILE.prg            write a program at its load address\n"
        "  run FILE.prg [--jump] [--boot MS]\n"
        "                           load, reset to BASIC 65 and type SYS/RUN\n"
        "                           (--jump: jump to it instead of resetting)\n"
        "  call ADDR [A [X [Y [Z]]]]  JSR in remote mode, print the registers\n"
        "  jump ADDR                leave remote mode at ADDR\n"
        "  reset                    leave remote mode: reset to BASIC 65\n"
        "  type TEXT                type on the MEGA65 (\\r or \\n: RETURN)\n"
        "  bench [KB]               read/write speed test (bank 4)\n"
        "Numbers: $hex, 0xhex or decimal. The target is -t, $M65_TARGET or discovered.\n",
        stderr);
}

uint32_t number(const std::string& s) {
    char* end = nullptr;
    unsigned long v;
    if (!s.empty() && s[0] == '$') {
        v = std::strtoul(s.c_str() + 1, &end, 16);
    } else {
        v = std::strtoul(s.c_str(), &end, 0);
    }
    if (s.empty() || *end) {
        throw Error("not a number: " + s);
    }
    return static_cast<uint32_t>(v);
}

std::vector<uint8_t> readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw Error("cannot open " + path);
    }
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void hexdump(uint32_t addr, const std::vector<uint8_t>& b) {
    for (size_t i = 0; i < b.size(); i += 16) {
        std::printf("%07X ", addr + static_cast<uint32_t>(i));
        for (size_t j = 0; j < 16; ++j) {
            if (i + j < b.size()) {
                std::printf(" %02X", b[i + j]);
            } else {
                std::printf("   ");
            }
        }
        std::printf("  ");
        for (size_t j = 0; j < 16 && i + j < b.size(); ++j) {
            uint8_t c = b[i + j];
            std::putchar(c >= 32 && c < 127 ? c : '.');
        }
        std::putchar('\n');
    }
}

std::string unescape(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char c = s[++i];
            out += c == 'r' ? '\r' : c == 'n' ? '\n' : c;
        } else {
            out += s[i];
        }
    }
    return out;
}

void progressBar(size_t done, size_t total) {
    std::fprintf(stderr, "\r%zu/%zu bytes", done, total);
    if (done == total) {
        std::fputc('\n', stderr);
    }
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    std::string targetText;
    bool verbose = false;
    int window = 0;
    while (!args.empty() && args[0].size() > 1 && args[0][0] == '-') {
        if (args[0] == "-t" && args.size() > 1) {
            targetText = args[1];
            args.erase(args.begin(), args.begin() + 2);
        } else if (args[0] == "-w" && args.size() > 1) {
            window = std::atoi(args[1].c_str());
            args.erase(args.begin(), args.begin() + 2);
        } else if (args[0] == "-v") {
            verbose = true;
            args.erase(args.begin());
        } else {
            usage();
            return 2;
        }
    }
    if (args.empty()) {
        usage();
        return 2;
    }
    const std::string cmd = args[0];
    auto arg = [&](size_t i) -> const std::string& {
        if (i >= args.size()) {
            throw Error(cmd + ": missing argument");
        }
        return args[i];
    };

    try {
        if (cmd == "discover") {
            auto found = discover(4000, false);
            for (auto& t : found) {
                std::cout << t.toString() << "\n";
            }
            return found.empty() ? 1 : 0;
        }

        if (targetText.empty() && std::getenv("M65_TARGET")) {
            targetText = std::getenv("M65_TARGET");
        }
        Target target;
        if (targetText.empty()) {
            auto found = discover(4000, true);
            if (found.empty()) {
                throw Error("no MEGA65 found (DIP switch 2 on, remote mode armed with SHIFT+POUND?); use -t");
            }
            target = found[0];
            std::cerr << "MEGA65 at " << target.toString() << "\n";
        } else {
            target = Target::parse(targetText);
        }

        Options opt;
        if (window > 0) {
            opt.window = window;
        }
        if (verbose) {
            opt.log = [](LogLevel l, const std::string& m) {
                static const char* names[] = {"debug", "info", "warning", "error"};
                std::cerr << "[" << names[static_cast<int>(l)] << "] " << m << "\n";
            };
        }
        Mega65 m65(target, opt);

        if (cmd == "ping") {
            bool ok = m65.ping(500);
            std::cout << (ok ? "ETHLOAD answers (remote mode)\n" : "no answer\n");
            return ok ? 0 : 1;
        } else if (cmd == "attach") {
            m65.attach();
            std::cout << "in remote mode\n";
        } else if (cmd == "peek") {
            m65.attach();
            uint32_t a = number(arg(1));
            size_t n = args.size() > 2 ? number(args[2]) : 256;
            hexdump(a, m65.read(a, n));
        } else if (cmd == "dump") {
            m65.attach();
            uint32_t a = number(arg(1));
            auto bytes = m65.read(a, number(arg(2)), progressBar);
            std::ofstream out(arg(3), std::ios::binary);
            out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        } else if (cmd == "poke") {
            m65.attach();
            std::vector<uint8_t> bytes;
            for (size_t i = 2; i < args.size(); ++i) {
                bytes.push_back(static_cast<uint8_t>(number(args[i])));
            }
            m65.write(number(arg(1)), bytes);
        } else if (cmd == "write") {
            m65.attach();
            m65.write(number(arg(1)), readFile(arg(2)), progressBar);
        } else if (cmd == "load") {
            m65.load(Prg::fromFile(arg(1)), progressBar);
        } else if (cmd == "run") {
            RunOptions run;
            for (size_t i = 2; i < args.size(); ++i) {
                if (args[i] == "--jump") {
                    run.reset = false;
                } else if (args[i] == "--boot") {
                    run.bootMs = static_cast<int>(number(arg(++i)));
                } else {
                    throw Error("run: unknown option " + args[i]);
                }
            }
            m65.run(Prg::fromFile(arg(1)), run, progressBar);
        } else if (cmd == "call") {
            m65.attach();
            Registers in;
            uint8_t* r[] = {&in.a, &in.x, &in.y, &in.z};
            for (size_t i = 2; i < args.size() && i < 6; ++i) {
                *r[i - 2] = static_cast<uint8_t>(number(args[i]));
            }
            Registers out = m65.call(static_cast<uint16_t>(number(arg(1))), in);
            std::printf("A=%02X X=%02X Y=%02X Z=%02X P=%02X B=%02X SP=%04X\n", out.a, out.x, out.y, out.z,
                        out.p, out.b, out.sp);
        } else if (cmd == "jump") {
            m65.attach();
            m65.jump(static_cast<uint16_t>(number(arg(1))));
        } else if (cmd == "reset") {
            m65.attach();
            m65.reset();
        } else if (cmd == "type") {
            m65.typeText(unescape(arg(1)));
        } else if (cmd == "bench") {
            m65.attach();
            size_t kb = args.size() > 1 ? number(args[1]) : 64;
            std::vector<uint8_t> pattern(kb * 1024);
            for (size_t i = 0; i < pattern.size(); ++i) {
                pattern[i] = static_cast<uint8_t>(i * 7 + (i >> 8));
            }
            auto t0 = std::chrono::steady_clock::now();
            m65.write(0x40000, pattern);
            auto t1 = std::chrono::steady_clock::now();
            auto back = m65.read(0x40000, pattern.size());
            auto t2 = std::chrono::steady_clock::now();
            auto secs = [](auto a, auto b) { return std::chrono::duration<double>(b - a).count(); };
            std::printf("write %zu KB: %.0f KB/s\nread  %zu KB: %.0f KB/s\n%s\n", kb, kb / secs(t0, t1), kb,
                        kb / secs(t1, t2), back == pattern ? "read back matches" : "READ BACK DIFFERS");
            return back == pattern ? 0 : 1;
        } else {
            usage();
            return 2;
        }
    } catch (const std::exception& e) {
        std::cerr << "m65d: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
