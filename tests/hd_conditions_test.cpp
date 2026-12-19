// HD pack conditions (src/hd/hd_pack.h), checked on hand-made frame logs:
// each test writes a small hires.txt, builds a log that draws a few tiles
// and sprites, and checks which <tile> line each one matched. Needs no ROM
// and no GPU.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <png.h>

#include "core/frame_log.h"
#include "hd/hd_pack.h"

using namespace nespire;
namespace fs = std::filesystem;

namespace {

int failures = 0;

void expect(bool ok, const char* test, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s: %s\n", test, what);
        ++failures;
    }
}

// A pack folder holding `body` after a header, and a blank 64x8 image
// (eight 8x8 tiles at scale 1, so <tile> lines can use x = 0, 8, ... 56).
std::string write_pack(const std::string& name, int version, const std::string& body) {
    const fs::path dir = fs::temp_directory_path() / ("nespire_hd_cond_" + name);
    fs::create_directories(dir);
    std::vector<uint32_t> px(64 * 8, 0xFF00FF00u);
    png_image png;
    std::memset(&png, 0, sizeof(png));
    png.version = PNG_IMAGE_VERSION;
    png.width = 64;
    png.height = 8;
    png.format = PNG_FORMAT_RGBA;
    png_image_write_to_file(&png, (dir / "t.png").string().c_str(), 0, px.data(), 0, nullptr);
    std::ofstream out(dir / "hires.txt");
    out << "<ver>" << version << "\n<scale>1\n<img>t.png\n" << body;
    return dir.string();
}

// A log with palette RAM all colour 0, so background tiles have palette
// 00000000 and sprites FF000000.
struct Log {
    FrameLog log;
    Log() {
        log.palettes.assign(FrameLog::kPaletteWords, 0);
        log.complete = true;
    }
    void fine_x(int y, int fx) { log.line(y)[0] = (log.line(y)[0] & ~0x700u) | uint32_t(fx) << 8; }
    // Background tile `tile`, pattern row `row`, in fetch slot `slot`.
    void bg(int y, int slot, uint32_t tile, int row = 0) {
        log.line(y)[FrameLog::kTileWords + slot * 2 + 1] = tile << 4 | uint32_t(row);
    }
    // The next sprite slot on line y.
    void sprite(int y, uint32_t tile, int x, int attr, int row = 0) {
        uint32_t* l = log.line(y);
        const int s = FrameLog::sprite_count(l);
        l[FrameLog::kSpriteWords + s * 2] = uint32_t(attr) << 16 | uint32_t(x) << 24;
        l[FrameLog::kSpriteWords + s * 2 + 1] = tile << 4 | uint32_t(row);
        FrameLog::set_sprite_count(l, s + 1);
    }
};

struct Run {
    HdPack pack;
    HdMatcher matcher;
    HdFrame frame;
    std::vector<uint8_t> chr;
    bool load(const std::string& dir) {
        std::string error;
        if (!pack.load(dir, error)) {
            std::fprintf(stderr, "load %s: %s\n", dir.c_str(), error.c_str());
            return false;
        }
        return true;
    }
    void build(const Log& log, uint64_t frame_no = 0, const HdMatcher::Peek& peek = nullptr) {
        matcher.build(&pack, nullptr, log.log, chr, frame_no, peek, frame);
    }
    // The <tile> line (0 = first in the file) matched, or -1 for none.
    int bg(int y, int slot) const { return entry(frame.refs[size_t(y) * HdFrame::kLineRefs + size_t(slot)]); }
    int sprite(int y, int s) const {
        return entry(frame.refs[size_t(y) * HdFrame::kLineRefs + FrameLog::kTiles + size_t(s)]);
    }
    static int entry(uint32_t ref) {
        ref &= ~HdFrame::kCaster;
        return ref ? int(ref) - 1 : -1;
    }
};

const char* kBg = "00000000";
const char* kSp = "FF000000";

std::string tile(const std::string& cond, int t, const char* pal, int img_x) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%s<tile>0,%X,%s,%d,0,1,N\n", cond.c_str(), t, pal, img_x);
    return buf;
}

void builtins_need_no_definition() {
    const char* T = "builtins";
    // Lines 0-5: hmirror, vmirror, bgpriority, sppalette2, !hmirror on a bg
    // tile (true: bg tiles are never mirrored), then the plain fallback.
    const std::string body = tile("[hmirror]", 5, kSp, 0) + tile("[vmirror]", 5, kSp, 8) +
                             tile("[bgpriority]", 5, kSp, 16) + tile("[sppalette2]", 5, kSp, 24) +
                             tile("[!hmirror]", 6, kBg, 32) + tile("", 5, kSp, 40);
    Run r;
    if (!r.load(write_pack("builtins", 107, body))) return ++failures, void();
    expect(r.pack.stats().unknown_conditions == 0, T, "built-in names resolve");
    Log log;
    log.sprite(10, 5, 40, 0x40);
    log.sprite(10, 5, 60, 0x80);
    log.sprite(10, 5, 80, 0x20);
    log.sprite(10, 5, 100, 0x02);
    log.sprite(10, 5, 120, 0x01);
    log.bg(10, 3, 6);
    r.build(log);
    expect(r.sprite(10, 0) == 0, T, "hmirror sprite");
    expect(r.sprite(10, 1) == 1, T, "vmirror sprite");
    expect(r.sprite(10, 2) == 2, T, "bgpriority sprite");
    expect(r.sprite(10, 3) == 3, T, "sppalette2 sprite");
    expect(r.sprite(10, 4) == 5, T, "palette 1 sprite falls through");
    expect(r.bg(10, 3) == 4, T, "!hmirror on a background tile");
}

void sppalette_needs_107() {
    const char* T = "sppalette_version";
    Run r;
    if (!r.load(write_pack("sppal106", 106, tile("[sppalette0]", 5, kSp, 0)))) return ++failures, void();
    expect(r.pack.stats().unknown_conditions == 1, T, "sppalette0 unknown before 107");
}

void position_checks() {
    const char* T = "position";
    const std::string body = "<condition>right,positionCheckX,>=,128\n"
                             "<condition>low,positionCheckY,>,100\n" +
                             tile("[right]", 7, kBg, 0) + tile("[low]", 7, kBg, 8) + tile("", 7, kBg, 16);
    Run r;
    if (!r.load(write_pack("position", 108, body))) return ++failures, void();
    expect(r.pack.stats().conditions == 2 && r.pack.stats().bad_lines == 0, T, "parsed");
    Log log;
    log.bg(10, 2, 7);    // x 16
    log.bg(10, 20, 7);   // x 160
    log.bg(150, 2, 7);
    r.build(log);
    expect(r.bg(10, 2) == 2, T, "left, high: neither");
    expect(r.bg(10, 20) == 0, T, "right");
    expect(r.bg(150, 2) == 1, T, "low");

    Run old;
    if (!old.load(write_pack("position107", 107, "<condition>c,positionCheckX,==,1\n" + tile("", 1, kBg, 0)))) return ++failures, void();
    expect(old.pack.stats().conditions == 0 && old.pack.stats().bad_lines == 1, T, "needs version 108");
    Run extra;
    if (!extra.load(write_pack("position5", 108, "<condition>c,positionCheckX,==,1,2\n" + tile("", 1, kBg, 0)))) return ++failures, void();
    expect(extra.pack.stats().bad_lines == 1, T, "five fields rejected");
}

void origin_checks() {
    const char* T = "origin";
    const std::string body = "<condition>top16,originPositionCheckY,==,16\n"
                             "<condition>left5,originPositionCheckX,==,5\n"
                             "<condition>spr20,originPositionCheckY,==,20\n"
                             "<condition>offleft,originPositionCheckX,>,60000\n" +
                             tile("[top16]", 8, kBg, 0) + tile("[left5]", 9, kBg, 8) + tile("[spr20]", 4, kSp, 16) +
                             tile("[offleft]", 10, kBg, 24);
    Run r;
    if (!r.load(write_pack("origin", 108, body))) return ++failures, void();
    Log log;
    log.bg(16, 4, 8, 0);   // tile top on line 16
    log.bg(19, 4, 8, 3);   // same tile, row 3: top still 16
    log.bg(19, 5, 8, 0);   // a tile starting on line 19
    log.fine_x(30, 3);
    log.bg(30, 1, 9);      // slot 1 with fine x 3: left edge at 5
    log.bg(30, 2, 9);      // left edge at 13
    log.bg(30, 0, 10);     // left edge at -3: huge unsigned
    log.sprite(20, 4, 50, 0x80, 7);   // flipped: row 7 is the top line
    log.sprite(22, 4, 50, 0x80, 5);   // two lines down
    log.sprite(22, 4, 70, 0x00, 5);   // unflipped: top at 17
    r.build(log);
    expect(r.bg(16, 4) == 0, T, "bg top at 16, row 0");
    expect(r.bg(19, 4) == 0, T, "bg top at 16, row 3");
    expect(r.bg(19, 5) == -1, T, "bg top at 19");
    expect(r.bg(30, 1) == 1, T, "bg left 5 with fine x");
    expect(r.bg(30, 2) == -1, T, "bg left 13");
    expect(r.bg(30, 0) == 3, T, "bg left of the screen compares unsigned");
    expect(r.sprite(20, 0) == 2, T, "vflipped sprite top line");
    expect(r.sprite(22, 0) == 2, T, "vflipped sprite lower line");
    expect(r.sprite(22, 1) == -1, T, "unflipped sprite top 17");
}

void older_conditions() {
    const char* T = "older";
    const std::string body = "<condition>near,tileNearby,8,0,B,00000000\n"
                             "<condition>mem,memoryCheckConstant,10,==,2A\n"
                             "<condition>mem2,memoryCheck,10,>,11\n"
                             "<condition>odd,frameRange,2,1\n" +
                             tile("[near]", 0xA, kBg, 0) + tile("[mem&!mem2]", 0xC, kBg, 8) + tile("[odd]", 0xD, kBg, 16);
    Run r;
    if (!r.load(write_pack("older", 108, body))) return ++failures, void();
    expect(r.pack.stats().conditions == 4, T, "parsed");
    Log log;
    log.bg(40, 3, 0xA);
    log.bg(40, 4, 0xB);
    log.bg(40, 8, 0xA);
    log.bg(40, 10, 0xC);
    log.bg(40, 12, 0xD);
    uint8_t ram[0x20] = {};
    ram[0x10] = 0x2A;
    ram[0x11] = 0x30;
    const HdMatcher::Peek peek = [&](uint32_t a) -> uint8_t { return a < sizeof(ram) ? ram[a] : 0; };
    r.build(log, 1, peek);
    expect(r.bg(40, 3) == 0, T, "tileNearby: B to the right");
    expect(r.bg(40, 8) == -1, T, "tileNearby: nothing to the right");
    expect(r.bg(40, 10) == 1, T, "memory 2A, not > 30");
    expect(r.bg(40, 12) == 2, T, "frame 1 is odd");
    ram[0x11] = 0x01;
    r.build(log, 2, peek);
    expect(r.bg(40, 10) == -1, T, "memory 2A > 01");
    expect(r.bg(40, 12) == -1, T, "frame 2 is even");
}

void backgrounds_reject_pixel_conditions() {
    const char* T = "background";
    const std::string body = std::string("<condition>px,positionCheckX,==,1\n[px]<background>t.png,1\n[hmirror]<background>t.png,1\n") + tile("", 1, kBg, 0);
    Run r;
    if (!r.load(write_pack("bgrej", 108, body))) return ++failures, void();
    expect(r.pack.background_count() == 0 && r.pack.stats().bad_lines == 2, T, "dropped");
}

}  // namespace

int main() {
    builtins_need_no_definition();
    sppalette_needs_107();
    position_checks();
    origin_checks();
    older_conditions();
    backgrounds_reject_pixel_conditions();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("hd_conditions_test: all passed\n");
    return 0;
}
