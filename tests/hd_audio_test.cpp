// HD pack audio (src/hd/hd_audio.h) and pack ROM patches
// (src/hd/rom_patch.h). The patch, SHA-1 and pack-parsing checks need
// nothing; the playback checks make Ogg Vorbis files with oggenc and are
// skipped (exit code 77) without it.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/console.h"
#include "core/state.h"
#include "hd/hd_audio.h"
#include "hd/hd_pack.h"
#include "hd/rom_patch.h"

using namespace nespire;
namespace fs = std::filesystem;

namespace {

int failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

constexpr size_t kFrame = 735;   // samples per NTSC frame, near enough

fs::path temp_dir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("nespire_hd_audio_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

void write_file(const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

// --- SHA-1, IPS, finding a pack's patch --------------------------------------

void test_sha1() {
    CHECK(sha1_hex(nullptr, 0) == "DA39A3EE5E6B4B0D3255BFEF95601890AFD80709");
    const char* abc = "abc";
    CHECK(sha1_hex(reinterpret_cast<const uint8_t*>(abc), 3) == "A9993E364706816ABA3E25717850C26C9CD0D89D");
    const std::string two_blocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK(sha1_hex(reinterpret_cast<const uint8_t*>(two_blocks.data()), two_blocks.size()) ==
          "84983E441C3BD26EBAAE4AA1F95129E5E54670F1");
}

void test_ips() {
    std::vector<uint8_t> rom(16, 0x11);
    // Record: 2 bytes at 4; RLE: 3 x 0x77 at 10; record past the end (18).
    const std::vector<uint8_t> ips = {'P', 'A', 'T', 'C', 'H', 0, 0, 4, 0, 2, 0xAA, 0xBB, 0, 0, 10, 0, 0,
                                      0, 3, 0x77, 0, 0, 18, 0, 1, 0xCC, 'E', 'O', 'F'};
    std::string error;
    CHECK(apply_ips(rom, ips, error));
    CHECK(rom.size() == 19);
    CHECK(rom[3] == 0x11 && rom[4] == 0xAA && rom[5] == 0xBB && rom[6] == 0x11);
    CHECK(rom[10] == 0x77 && rom[12] == 0x77 && rom[13] == 0x11);
    CHECK(rom[16] == 0 && rom[17] == 0 && rom[18] == 0xCC);
    // Applying it again changes nothing.
    std::vector<uint8_t> again = rom;
    CHECK(apply_ips(again, ips, error) && again == rom);

    // Truncation extension.
    std::vector<uint8_t> trunc = {'P', 'A', 'T', 'C', 'H', 'E', 'O', 'F', 0, 0, 8};
    std::vector<uint8_t> small(16, 1);
    CHECK(apply_ips(small, trunc, error) && small.size() == 8);

    // Damaged patches leave the ROM alone.
    std::vector<uint8_t> keep(16, 5);
    const std::vector<uint8_t> cut = {'P', 'A', 'T', 'C', 'H', 0, 0, 4, 0, 9, 1, 2};
    CHECK(!apply_ips(keep, cut, error) && keep == std::vector<uint8_t>(16, 5));
    const std::vector<uint8_t> no_eof = {'P', 'A', 'T', 'C', 'H', 0, 0, 4, 0, 1, 9};
    CHECK(!apply_ips(keep, no_eof, error) && keep == std::vector<uint8_t>(16, 5));
    CHECK(!apply_ips(keep, {'N', 'O', 'P', 'E', 0, 0, 0, 0}, error));
}

void test_find_patch() {
    const std::string hash = "A9993E364706816ABA3E25717850C26C9CD0D89D";
    std::string note;

    fs::path dir = temp_dir("patch_lines");
    write_file(dir / "hires.txt", "<ver>106\n<scale>1\n<patch>other.ips,0000000000000000000000000000000000000000\n"
                                  "<patch>game.ips," + std::string("a9993e364706816aba3e25717850c26c9cd0d89d") + "\n");
    write_file(dir / "game.ips", "x");
    write_file(dir / "other.ips", "x");
    CHECK(find_pack_patch(dir.string(), hash, note) == (dir / "game.ips").string() && note.empty());
    CHECK(find_pack_patch((dir / "hires.txt").string(), hash, note) == (dir / "game.ips").string());
    CHECK(find_pack_patch(dir.string(), "FFFF" + hash.substr(4), note).empty() && !note.empty());

    // No <patch> lines: one .ips in the folder is used, several are not.
    dir = temp_dir("patch_lone");
    write_file(dir / "hires.txt", "<ver>106\n<scale>1\n");
    write_file(dir / "music.IPS", "x");
    CHECK(find_pack_patch(dir.string(), hash, note) == (dir / "music.IPS").string() && note.empty());
    write_file(dir / "second.ips", "x");
    CHECK(find_pack_patch(dir.string(), hash, note).empty() && !note.empty());

    dir = temp_dir("patch_none");
    write_file(dir / "hires.txt", "<ver>106\n<scale>1\n");
    CHECK(find_pack_patch(dir.string(), hash, note).empty() && note.empty());
}

// --- Pack parsing -------------------------------------------------------------

void test_parse() {
    const fs::path dir = temp_dir("parse");
    write_file(dir / "a.ogg", "x");
    write_file(dir / "b.ogg", "x");
    write_file(dir / "hires.txt",
               "<ver>108\n<scale>1\n"
               "<bgm>0,1,a.ogg\n"
               "<bgm>0,1,b.ogg,500\n"          // replaces the line above
               "<bgm>2,255,a.ogg,77\n"
               "<bgm>1,2,missing.ogg\n"        // dropped, listed as missing
               "<bgm>256,0,a.ogg\n"            // bad: album out of range
               "<bgm>x,0,a.ogg\n"              // bad
               "<sfx>0,5,a.ogg\n"
               "<sfx>0,6,a.ogg,9\n"            // before 109 the 4th field is ignored
               "<bgm>0,7,a.ogg,255,1\n"         // and a 5th (loop point 255)
               "<options>alternateRegisterRange\n");
    HdPack pack;
    std::string error;
    CHECK(pack.load(dir.string(), error, 0, true));
    CHECK(pack.bgm().size() == 3 && pack.sfx().size() == 2);
    CHECK(pack.bgm().count(7) && pack.bgm().at(7).loop == 255);
    CHECK(pack.bgm().count(1) && pack.bgm().at(1).loop == 500 && pack.bgm().at(1).path == (dir / "b.ogg").string());
    CHECK(pack.bgm().count(2 * 256 + 255) && pack.bgm().at(2 * 256 + 255).loop == 77);
    CHECK(pack.sfx().count(5) && pack.sfx().count(6));
    CHECK(pack.stats().missing_audio.size() == 1 && pack.stats().bad_lines == 2);
    CHECK(pack.alternate_registers());
    CHECK(!pack.has_graphics());

    // From version 109 an <sfx> line with a 4th field is bad.
    write_file(dir / "hires.txt",
               "<ver>109\n<scale>1\n<sfx>0,6,a.ogg,9\n<sfx>0,7,a.ogg\n<bgm>0,1,a.ogg,5,1\n<bgm>0,2,a.ogg,5\n");
    HdPack v109;
    CHECK(v109.load(dir.string(), error, 0, true));
    CHECK(v109.sfx().size() == 1 && v109.bgm().size() == 1 && v109.stats().bad_lines == 2);

    // Audio-only packs load the full way too (with no art).
    HdPack full;
    CHECK(full.load(dir.string(), error) && full.has_audio() && !full.has_graphics());

    write_file(dir / "hires.txt", "<ver>109\n<scale>1\n");
    HdPack empty;
    CHECK(!empty.load(dir.string(), error, 0, true));
}

// --- Playback -------------------------------------------------------------------

bool have_oggenc() { return std::system("oggenc --version > /dev/null 2>&1") == 0; }

// A sine of `amp` at 440 Hz, `seconds` long, stereo, at `rate`.
bool make_ogg(const fs::path& path, int rate, double seconds, double amp) {
    const fs::path raw = path.string() + ".raw";
    const size_t n = size_t(rate * seconds);
    std::vector<int16_t> pcm(n * 2);
    for (size_t i = 0; i < n; ++i)
        pcm[2 * i] = pcm[2 * i + 1] = int16_t(std::lrint(amp * std::sin(2 * M_PI * 440.0 * double(i) / rate)));
    std::ofstream(raw, std::ios::binary).write(reinterpret_cast<const char*>(pcm.data()), std::streamsize(pcm.size() * 2));
    const std::string cmd = "oggenc -Q -q 6 --raw --raw-chan=2 --raw-rate=" + std::to_string(rate) + " -o '" +
                            path.string() + "' '" + raw.string() + "'";
    return std::system(cmd.c_str()) == 0;
}

double rms(const std::vector<int16_t>& v, size_t from, size_t to) {
    double sum = 0;
    for (size_t i = from; i < to; ++i) sum += double(v[i]) * v[i];
    return std::sqrt(sum / double(to - from));
}

// Mixes `frames` stereo frames into silence and returns them.
std::vector<int16_t> run(HdAudio& audio, size_t frames) {
    std::vector<int16_t> out(frames * 2, 0);
    for (size_t at = 0; at < frames; at += kFrame) audio.mix(&out[at * 2], std::min(kFrame, frames - at));
    return out;
}

uint8_t reg(HdAudio& audio, uint16_t addr) {
    uint8_t v = 0xEE;
    CHECK(audio.read(addr, v));
    return v;
}

void put(HdAudio& audio, uint16_t addr, uint8_t v) { CHECK(audio.write(addr, v)); }

void test_playback(const fs::path& dir) {
    HdPack pack;
    std::string error;
    CHECK(pack.load(dir.string(), error, 0, true));
    HdAudio audio;
    audio.init(pack);

    // Identity and idle status.
    CHECK(reg(audio, 0x4100) == 0 && reg(audio, 0x4101) == 1);
    CHECK(reg(audio, 0x4102) == 'N' && reg(audio, 0x4103) == 'E' && reg(audio, 0x4104) == 'A');
    CHECK(reg(audio, 0x4105) == 0);
    uint8_t v;
    CHECK(!audio.read(0x4107, v) && !audio.write(0x4107, 0) && !audio.read(0x4018, v));

    // A 1 s track: plays at about the file's level times volume/255, then stops.
    put(audio, 0x4102, 255);
    put(audio, 0x4105, 1);
    CHECK(reg(audio, 0x4100) == 1);
    std::vector<int16_t> out = run(audio, 44100 / 2);
    const double level = rms(out, 2000, out.size());
    CHECK(std::fabs(level - 16000 / std::sqrt(2.0)) < 600);
    run(audio, 44100 / 2 - 100);
    CHECK(reg(audio, 0x4100) == 1);
    run(audio, 200);
    CHECK(reg(audio, 0x4100) == 0);

    // Volume 128 by default (here set back): about half.
    put(audio, 0x4102, 128);
    put(audio, 0x4105, 1);
    out = run(audio, 44100 / 4);
    CHECK(std::fabs(rms(out, 2000, out.size()) - level * 128 / 255) < 300);

    // Looping (bit 0 of $4100 applies to the playing track).
    put(audio, 0x4100, 1);
    run(audio, 44100 * 2);
    CHECK(reg(audio, 0x4100) == 1);
    put(audio, 0x4100, 0);
    run(audio, 44100);
    CHECK(reg(audio, 0x4100) == 0);

    // A 22050 Hz track of 0.25 s lasts 0.25 s of output.
    put(audio, 0x4105, 2);
    run(audio, 11025 - 150);
    CHECK(reg(audio, 0x4100) == 1);
    run(audio, 300);
    CHECK(reg(audio, 0x4100) == 0);

    // Pause holds the track silent; resume carries on.
    put(audio, 0x4105, 1);
    run(audio, 1000);
    put(audio, 0x4101, 1);
    CHECK(reg(audio, 0x4100) == 0);
    out = run(audio, 44100 * 2);
    CHECK(rms(out, 0, out.size()) == 0);
    put(audio, 0x4101, 0);
    CHECK(reg(audio, 0x4100) == 1);
    run(audio, 44100 - 2000);
    CHECK(reg(audio, 0x4100) == 1);

    // A missing track flags an error and leaves the music playing; a good
    // one clears it.
    put(audio, 0x4105, 9);
    CHECK(reg(audio, 0x4100) == (1 | 4));
    put(audio, 0x4104, 3);
    put(audio, 0x4105, 1);
    CHECK(reg(audio, 0x4100) == (1 | 4));
    put(audio, 0x4104, 0);
    put(audio, 0x4105, 1);
    CHECK(reg(audio, 0x4100) == 1);

    // Effects play together, and stop with bit 2 of $4101; bit 1 stops music.
    put(audio, 0x4106, 5);
    put(audio, 0x4106, 5);
    CHECK(reg(audio, 0x4100) == (1 | 2) && audio.sfx_playing() == 2);
    put(audio, 0x4106, 6);
    CHECK(reg(audio, 0x4100) == (1 | 2 | 4) && audio.sfx_playing() == 2);
    put(audio, 0x4101, 4);
    CHECK(reg(audio, 0x4100) == (1 | 4));   // the error stays until a play succeeds
    put(audio, 0x4106, 5);
    run(audio, 44100 / 10 + 200);
    CHECK(audio.sfx_playing() == 0);
    for (int i = 0; i < HdAudio::kMaxSfx + 3; ++i) put(audio, 0x4106, 5);
    CHECK(audio.sfx_playing() == HdAudio::kMaxSfx);
    put(audio, 0x4101, 2 | 4);
    CHECK(reg(audio, 0x4100) == 0);

    // Save states: what follows a load is what followed the save.
    put(audio, 0x4100, 1);
    put(audio, 0x4105, 1);
    run(audio, 44100 * 3 / 4);
    put(audio, 0x4106, 5);
    run(audio, 300);
    std::vector<uint8_t> saved;
    State saver = State::saver(saved);
    audio.serialize(saver);
    const std::vector<int16_t> first = run(audio, 44100);
    put(audio, 0x4101, 2 | 4);
    put(audio, 0x4100, 0);
    State loader = State::loader(saved.data(), saved.size());
    audio.serialize(loader);
    CHECK(loader.ok() && loader.size() == saved.size());
    CHECK(reg(audio, 0x4100) == (1 | 2));
    const std::vector<int16_t> second = run(audio, 44100);
    CHECK(first == second);
    // The size doesn't depend on what plays.
    audio.clear();
    std::vector<uint8_t> idle;
    State idle_saver = State::saver(idle);
    audio.serialize(idle_saver);
    CHECK(idle.size() == saved.size());
}

void test_alternate(const fs::path& dir) {
    write_file(dir / "hires.txt", "<ver>106\n<scale>1\n<bgm>0,1,tone.ogg\n<options>alternateRegisterRange\n");
    HdPack pack;
    std::string error;
    CHECK(pack.load(dir.string(), error, 0, true));
    HdAudio audio;
    audio.init(pack);
    uint8_t v;
    CHECK(!audio.read(0x4100, v) && !audio.write(0x4105, 1) && !audio.write(0x3003, 1) && !audio.write(0x3072, 1));
    CHECK(reg(audio, 0x4018) == 0 && reg(audio, 0x4019) == 1);
    put(audio, 0x3052, 1);   // register 5: play
    CHECK(reg(audio, 0x4018) == 1);
}

// A console running a program that starts music and reads the registers
// back, and save states with and without the device.
void test_console(const fs::path& dir) {
    write_file(dir / "hires.txt", "<ver>106\n<scale>1\n<bgm>0,1,tone.ogg\n");
    std::vector<uint8_t> rom(16 + 16384 + 8192, 0);
    std::memcpy(rom.data(), "NES\x1A\x01\x01", 6);
    const uint8_t code[] = {0xA9, 0x00, 0x8D, 0x04, 0x41,   // LDA #0; STA $4104
                            0xA9, 0x01, 0x8D, 0x05, 0x41,   // LDA #1; STA $4105
                            0xAD, 0x00, 0x41, 0x85, 0x00,   // LDA $4100; STA $00
                            0xAD, 0x02, 0x41, 0x85, 0x01,   // LDA $4102; STA $01
                            0x4C, 0x14, 0xC0};              // JMP *
    std::memcpy(&rom[16], code, sizeof code);
    rom[16 + 0x3FFC] = 0x00;
    rom[16 + 0x3FFD] = 0xC0;
    Cartridge cart;
    std::string error;
    CHECK(load_cartridge(rom.data(), rom.size(), cart, error));
    Console console;
    CHECK(console.load(cart, error));
    HdPack pack;
    CHECK(pack.load(dir.string(), error, 0, true));
    HdAudio audio;
    audio.init(pack);
    console.set_bus_device(&audio);
    console.run_frame();
    CHECK(console.ram()[0] == 1 && console.ram()[1] == 'N');
    CHECK(audio.bgm_playing());

    const std::vector<uint8_t> with = console.save_state();
    CHECK(with.size() == console.state_size());
    console.set_bus_device(nullptr);
    const std::vector<uint8_t> without = console.save_state();
    CHECK(without.size() < with.size());
    // With the device's state into a console without one: loads.
    CHECK(console.load_state(with.data(), with.size()));
    // Without it into one with the device: loads, and the device starts over.
    console.set_bus_device(&audio);
    CHECK(console.load_state(without.data(), without.size()));
    CHECK(!audio.bgm_playing());
    // Padded with zeros (as frontends may pass it): the same.
    std::vector<uint8_t> padded = without;
    padded.resize(with.size(), 0);
    CHECK(console.load_state(with.data(), with.size()) && audio.bgm_playing());
    CHECK(console.load_state(padded.data(), padded.size()) && !audio.bgm_playing());
}

}  // namespace

int main() {
    test_sha1();
    test_ips();
    test_find_patch();
    test_parse();

    bool skipped = false;
    if (have_oggenc()) {
        const fs::path dir = temp_dir("play");
        const bool made = make_ogg(dir / "tone.ogg", 44100, 1.0, 16000) &&
                          make_ogg(dir / "short.ogg", 22050, 0.25, 16000) &&
                          make_ogg(dir / "blip.ogg", 44100, 0.1, 8000);
        CHECK(made);
        write_file(dir / "hires.txt",
                   "<ver>106\n<scale>1\n<bgm>0,1,tone.ogg\n<bgm>0,2,short.ogg\n<bgm>0,9,missing.ogg\n"
                   "<sfx>0,5,blip.ogg\n<sfx>0,6,missing.ogg\n");
        if (made) {
            test_playback(dir);
            test_alternate(dir);
            test_console(dir);
        }
    } else {
        std::printf("SKIP playback checks: oggenc not found\n");
        skipped = true;
    }

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("hd_audio_test: all checks passed\n");
    return skipped ? 77 : 0;
}
