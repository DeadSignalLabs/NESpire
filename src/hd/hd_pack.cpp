#include "hd/hd_pack.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <sys/stat.h>
#include <tuple>

#include <png.h>

namespace nespire {

namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            out.push_back(trim(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(trim(cur));
    return out;
}

bool is_dir(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool parse_hex(const std::string& s, uint8_t* out, size_t bytes) {
    if (s.size() != bytes * 2) return false;
    for (size_t i = 0; i < bytes; ++i) {
        char* end = nullptr;
        const std::string byte = s.substr(i * 2, 2);
        const long v = std::strtol(byte.c_str(), &end, 16);
        if (*end) return false;
        out[i] = uint8_t(v);
    }
    return true;
}

struct Image {
    uint32_t width = 0, height = 0;
    std::vector<uint32_t> rgba;   // R in the low byte
};

bool load_png(const std::string& path, Image& img) {
    png_image png;
    std::memset(&png, 0, sizeof(png));
    png.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_file(&png, path.c_str())) return false;
    png.format = PNG_FORMAT_RGBA;
    img.width = png.width;
    img.height = png.height;
    img.rgba.assign(size_t(png.width) * png.height, 0);
    if (!png_image_finish_read(&png, nullptr, img.rgba.data(), 0, nullptr)) {
        png_image_free(&png);
        return false;
    }
    return true;   // RGBA bytes in memory order: R is the low byte on little-endian
}

}  // namespace

uint64_t HdPack::data_key(const uint8_t* tile16) {
    // FNV-1a over the 16 bytes, then a final mix.
    uint64_t h = 0xCBF29CE484222325ull;
    for (int i = 0; i < 16; ++i) h = (h ^ tile16[i]) * 0x100000001B3ull;
    h ^= h >> 33;
    return h | (1ull << 63);   // never collides with a ROM tile index
}

int HdPack::find(uint64_t key, uint32_t palette) const {
    auto range = exact_.equal_range(pair_key(key, palette));
    for (auto it = range.first; it != range.second; ++it)
        if (it->second.key == key && it->second.palette == palette) return it->second.entry;
    auto d = defaults_.find(key);
    return d == defaults_.end() ? -1 : d->second;
}

bool HdPack::load(const std::string& path, std::string& error) {
    std::string file = path;
    if (is_dir(path)) file = path + "/hires.txt";
    folder_ = file.substr(0, file.find_last_of('/') == std::string::npos ? 0 : file.find_last_of('/'));
    if (folder_.empty()) folder_ = ".";
    std::ifstream in(file);
    if (!in) {
        error = "cannot open " + file;
        return false;
    }

    std::vector<Image> images;
    struct TileLine {
        int image, x, y;
        uint64_t key;
        uint32_t palette;
        uint8_t brightness;
        bool is_default;
    };
    std::vector<TileLine> lines;
    bool any_data = false, any_index = false;

    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '[') {   // conditional line
            ++stats_.skipped;
            continue;
        }
        const size_t close = line.find('>');
        if (line[0] != '<' || close == std::string::npos) {
            ++stats_.bad_lines;
            continue;
        }
        const std::string tag = line.substr(1, close - 1);
        const std::string value = trim(line.substr(close + 1));
        if (tag == "ver") {
            continue;
        } else if (tag == "scale") {
            scale_ = std::atoi(value.c_str());
        } else if (tag == "img") {
            Image img;
            if (!load_png(folder_ + "/" + value, img)) {
                error = "cannot read image " + folder_ + "/" + value;
                return false;
            }
            images.push_back(std::move(img));
            ++stats_.images;
        } else if (tag == "tile") {
            const auto f = split(value, ',');
            if (f.size() < 5) {
                ++stats_.bad_lines;
                continue;
            }
            TileLine t{};
            t.image = std::atoi(f[0].c_str());
            if (f[1].size() == 32) {
                uint8_t data[16];
                if (!parse_hex(f[1], data, 16)) {
                    ++stats_.bad_lines;
                    continue;
                }
                t.key = data_key(data);
                any_data = true;
            } else {
                t.key = uint64_t(std::strtoul(f[1].c_str(), nullptr, 10));
                any_index = true;
            }
            uint8_t pal[4];
            if (!parse_hex(f[2], pal, 4)) {
                ++stats_.bad_lines;
                continue;
            }
            t.palette = uint32_t(pal[0]) << 24 | uint32_t(pal[1]) << 16 | uint32_t(pal[2]) << 8 | pal[3];
            t.x = std::atoi(f[3].c_str());
            t.y = std::atoi(f[4].c_str());
            const double b = f.size() > 5 && !f[5].empty() ? std::atof(f[5].c_str()) : 1.0;
            t.brightness = uint8_t(std::clamp(std::lround(b * 128.0), 0l, 255l));
            t.is_default = f.size() > 6 && (f[6] == "Y" || f[6] == "y");
            lines.push_back(t);
        } else {
            ++stats_.skipped;
        }
    }

    if (scale_ < 1 || scale_ > 8) {
        error = "unsupported <scale> " + std::to_string(scale_) + " (1-8)";
        return false;
    }
    if (any_data && any_index) {
        error = "mixes CHR ROM tile numbers and CHR RAM tile data";
        return false;
    }
    by_data_ = any_data;

    // Each distinct (image, x, y) becomes one atlas tile.
    const int size = tile_size();
    const size_t tile_words = size_t(size) * size;
    std::map<std::tuple<int, int, int>, uint32_t> atlas_index;
    std::vector<uint32_t> entries;
    std::vector<uint32_t> atlas;
    for (const TileLine& t : lines) {
        if (t.image < 0 || size_t(t.image) >= images.size()) {
            ++stats_.bad_lines;
            continue;
        }
        const Image& img = images[size_t(t.image)];
        if (t.x < 0 || t.y < 0 || uint32_t(t.x + size) > img.width || uint32_t(t.y + size) > img.height) {
            ++stats_.bad_lines;
            continue;
        }
        auto [it, added] = atlas_index.emplace(std::make_tuple(t.image, t.x, t.y), atlas_tiles_);
        if (added) {
            ++atlas_tiles_;
            for (int row = 0; row < size; ++row) {
                const uint32_t* src = &img.rgba[size_t(t.y + row) * img.width + size_t(t.x)];
                atlas.insert(atlas.end(), src, src + size);
            }
        }
        const int entry = int(entries.size());
        entries.push_back(it->second | uint32_t(t.brightness) << 24);
        exact_.emplace(pair_key(t.key, t.palette), Match{t.key, t.palette, entry});
        if (t.is_default) defaults_.emplace(t.key, entry);   // first default wins
        ++stats_.tiles;
    }
    (void)tile_words;
    if (entries.empty()) {
        error = "no usable <tile> lines in " + file;
        return false;
    }
    entry_count_ = uint32_t(entries.size());
    gpu_ = std::move(entries);
    gpu_.insert(gpu_.end(), atlas.begin(), atlas.end());
    return true;
}

void HdMatcher::build(const HdPack& pack, const FrameLog& log, const std::vector<uint8_t>& chr,
                      std::vector<uint32_t>& refs) {
    refs.assign(size_t(FrameLog::kLines) * kLineRefs, 0);
    if (cache_.empty()) cache_.resize(kCacheSlots);
    if (++gen_ == 0) {   // wrapped: forget every slot
        for (Slot& c : cache_) c.gen = 0;
        gen_ = 1;
    }
    matched_ = looked_up_ = 0;

    auto resolve = [&](uint32_t base, uint32_t palette) -> uint32_t {
        uint64_t key;
        if (pack.keyed_by_data()) {
            if (base + 16 > chr.size()) return 0;
            key = HdPack::data_key(&chr[base]);
        } else {
            key = base >> 4;
        }
        const int entry = pack.find(key, palette);
        return entry < 0 ? 0 : uint32_t(entry) + 1;
    };
    auto lookup = [&](uint32_t physical, uint32_t palette) -> uint32_t {
        const uint32_t base = physical & ~0xFu;
        const uint64_t c = uint64_t(base) << 32 | palette;
        size_t i = size_t((c * 0x9E3779B97F4A7C15ull) >> 51) & (kCacheSlots - 1);
        for (size_t probe = 0; probe < 32; ++probe, i = (i + 1) & (kCacheSlots - 1)) {
            Slot& slot = cache_[i];
            if (slot.gen != gen_) {
                slot = Slot{c, resolve(base, palette), gen_};
                return slot.ref;
            }
            if (slot.key == c) return slot.ref;
        }
        return resolve(base, palette);   // table crowded: look it up uncached
    };

    for (int y = 0; y < FrameLog::kLines; ++y) {
        const uint32_t* line = log.line(y);
        const uint32_t pal_index = line[1] >> 16;
        if ((size_t(pal_index) + 1) * FrameLog::kPaletteWords > log.palettes.size()) continue;
        const uint32_t* pal_words = &log.palettes[size_t(pal_index) * FrameLog::kPaletteWords];
        auto pal_byte = [&](uint32_t a) { return (pal_words[a >> 2] >> ((a & 3) * 8)) & 0x3F; };
        auto palette_key = [&](uint32_t base) {
            return pal_byte(0) << 24 | pal_byte(base + 1) << 16 | pal_byte(base + 2) << 8 | pal_byte(base + 3);
        };
        uint32_t* out = &refs[size_t(y) * kLineRefs];
        for (int t = 0; t < FrameLog::kTiles; ++t) {
            const uint32_t w0 = line[FrameLog::kTileWords + t * 2];
            const uint32_t w1 = line[FrameLog::kTileWords + t * 2 + 1];
            out[t] = lookup(w1 & 0xFFFFFF, palette_key(((w0 >> 16) & 3) * 4));
            ++looked_up_;
            if (out[t]) ++matched_;
        }
        const int sprites = int((line[0] >> 12) & 0xF);
        for (int s = 0; s < sprites && s < FrameLog::kSprites; ++s) {
            const uint32_t w0 = line[FrameLog::kSpriteWords + s * 2];
            const uint32_t w1 = line[FrameLog::kSpriteWords + s * 2 + 1];
            out[FrameLog::kTiles + s] = lookup(w1 & 0xFFFFFF, palette_key(0x10 + ((w0 >> 16) & 3) * 4));
            ++looked_up_;
            if (out[FrameLog::kTiles + s]) ++matched_;
        }
    }
}

}  // namespace nespire
