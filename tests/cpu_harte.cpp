// Runs Tom Harte's nes6502 SingleStepTests against the CPU core.
// https://github.com/SingleStepTests/65x02/tree/main/nes6502
//
// Usage: cpu_harte <folder with XX.json files> [opcode ...] [--verbose]
//   opcodes are hex, e.g. "a9 69"; default is all 256.
//
// Every test checks the bus access of every cycle, then the registers and
// memory after the instruction. Exit status is non-zero if any test of an
// opcode outside kUnstable fails.
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "core/cpu.h"
#include "nlohmann/json.hpp"

using nlohmann::json;

namespace {

// Opcodes whose result depends on analogue effects of the real chip
// ("magic" constants, bus conflicts with the high address byte, or JAM).
// Tom Harte's data models one particular chip; a mismatch here is reported
// but does not fail the run.
const std::set<int> kUnstable = {
    0x8B, 0xAB,                          // ANE, LXA: magic constant
    0x93, 0x9B, 0x9C, 0x9E, 0x9F,        // SHA, TAS, SHY, SHX: unstable high byte
    0x02, 0x12, 0x22, 0x32, 0x42, 0x52,  // JAM
    0x62, 0x72, 0x92, 0xB2, 0xD2, 0xF2,
};

struct Result {
    int passed = 0;
    int failed = 0;
    std::string first_failure;
};

std::string hex(unsigned v, int width) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%0*X", width, v);
    return buf;
}

// Runs one test. Returns an empty string on success, else what went wrong.
std::string run_test(const json& t, std::array<uint8_t, 65536>& mem) {
    const json& init = t["initial"];
    const json& fin = t["final"];
    const json& cycles = t["cycles"];

    std::vector<uint16_t> touched;
    for (const auto& kv : init["ram"]) {
        mem[kv[0].get<uint16_t>()] = kv[1].get<uint8_t>();
        touched.push_back(kv[0].get<uint16_t>());
    }
    auto cleanup = [&] {
        for (uint16_t a : touched) mem[a] = 0;
    };

    nespire::Cpu cpu;
    const uint16_t pc = init["pc"].get<uint16_t>();
    cpu.set_registers(init["a"].get<uint8_t>(), init["x"].get<uint8_t>(), init["y"].get<uint8_t>(),
                      init["s"].get<uint8_t>(), init["p"].get<uint8_t>());
    cpu.force_fetch(pc, mem[pc]);  // this is cycle 0, the opcode fetch

    std::string err;
    const size_t n = cycles.size();
    for (size_t i = 1; i < n && err.empty(); ++i) {
        nespire::BusAccess acc = cpu.tick();
        const json& want = cycles[i];
        const uint16_t want_addr = want[0].get<uint16_t>();
        const uint8_t want_val = want[1].get<uint8_t>();
        const bool want_read = want[2].get<std::string>() == "read";
        touched.push_back(acc.addr);

        uint8_t val;
        if (acc.read) {
            val = mem[acc.addr];
            cpu.set_data(val);
        } else {
            val = acc.data;
            mem[acc.addr] = val;
        }
        if (acc.addr != want_addr || acc.read != want_read || val != want_val) {
            err = "cycle " + std::to_string(i) + ": got " + hex(acc.addr, 4) + " " + hex(val, 2) +
                  (acc.read ? " read" : " write") + ", want " + hex(want_addr, 4) + " " +
                  hex(want_val, 2) + (want_read ? " read" : " write");
        }
    }

    if (err.empty()) {
        // The next tick starts the next instruction's opcode fetch; by then
        // the instruction has finished updating registers.
        nespire::BusAccess acc = cpu.tick();
        touched.push_back(acc.addr);
        const uint16_t want_pc = fin["pc"].get<uint16_t>();
        if (!acc.sync) {
            err = "instruction took more than " + std::to_string(n) + " cycles";
        } else if (acc.addr != want_pc) {
            err = "pc " + hex(acc.addr, 4) + ", want " + hex(want_pc, 4);
        }
    }

    if (err.empty()) {
        struct Reg { const char* name; uint8_t got; };
        const Reg regs[] = {{"a", cpu.a()}, {"x", cpu.x()}, {"y", cpu.y()},
                            {"s", cpu.s()}, {"p", cpu.p()}};
        for (const Reg& r : regs) {
            const uint8_t want = fin[r.name].get<uint8_t>();
            // Bits 4 and 5 of P don't exist in the register; they only
            // appear when P is pushed. Compare the real flags.
            const uint8_t got = r.got;
            const bool is_p = r.name[0] == 'p';
            if (is_p ? ((got ^ want) & 0xCF) != 0 : got != want) {
                err = std::string("register ") + r.name + " = " + hex(got, 2) + ", want " +
                      hex(want, 2);
                break;
            }
        }
    }

    if (err.empty()) {
        for (const auto& kv : fin["ram"]) {
            const uint16_t a = kv[0].get<uint16_t>();
            const uint8_t want = kv[1].get<uint8_t>();
            if (mem[a] != want) {
                err = "ram " + hex(a, 4) + " = " + hex(mem[a], 2) + ", want " + hex(want, 2);
                break;
            }
        }
    }

    cleanup();
    return err;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <nes6502/v1 folder> [opcode ...] [--verbose]\n", argv[0]);
        return 2;
    }
    const std::string dir = argv[1];
    bool verbose = false;
    std::vector<int> opcodes;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--verbose") verbose = true;
        else opcodes.push_back(int(std::strtol(arg.c_str(), nullptr, 16)));
    }
    if (opcodes.empty())
        for (int op = 0; op < 256; ++op) opcodes.push_back(op);

    static std::array<uint8_t, 65536> mem{};
    int hard_failures = 0, unstable_failures = 0, missing = 0;
    long total = 0, total_passed = 0;

    for (int op : opcodes) {
        std::string name = hex(unsigned(op), 2);
        for (char& ch : name) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        const std::string path = dir + "/" + name + ".json";
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            ++missing;
            if (verbose) std::printf("%s: missing\n", name.c_str());
            continue;
        }
        json tests;
        try {
            tests = json::parse(in);
        } catch (const std::exception& e) {
            std::printf("%s: cannot parse: %s\n", name.c_str(), e.what());
            ++hard_failures;
            continue;
        }

        Result r;
        for (const json& t : tests) {
            std::string err = run_test(t, mem);
            if (err.empty()) {
                ++r.passed;
            } else {
                ++r.failed;
                if (r.first_failure.empty())
                    r.first_failure = t["name"].get<std::string>() + ": " + err;
            }
        }
        total += r.passed + r.failed;
        total_passed += r.passed;

        const bool unstable = kUnstable.count(op) != 0;
        if (r.failed) {
            (unstable ? unstable_failures : hard_failures)++;
            std::printf("%s: %d/%d passed%s; first failure: %s\n", name.c_str(), r.passed,
                        r.passed + r.failed, unstable ? " (unstable opcode)" : "",
                        r.first_failure.c_str());
        } else if (verbose) {
            std::printf("%s: %d/%d passed\n", name.c_str(), r.passed, r.passed);
        }
    }

    std::printf("\n%ld/%ld tests passed. %d opcode(s) failed, %d unstable opcode(s) differ, "
                "%d file(s) missing.\n",
                total_passed, total, hard_failures, unstable_failures, missing);
    if (total == 0) {
        std::printf("No test files found in %s. Run tests/fetch_harte.sh first.\n", dir.c_str());
        return 2;
    }
    return hard_failures ? 1 : 0;
}
