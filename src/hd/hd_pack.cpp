#include "hd/hd_pack.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sys/stat.h>
#include <tuple>

#include <png.h>

#include "hd/effect_manifest.h"

namespace nespire {

namespace {

constexpr uint32_t kDefaultPalette = 0xFFFFFFFFu;
constexpr int kPixels = FrameLog::kWidth * FrameLog::kLines;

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

bool parse_number(const std::string& s, int base, long& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    out = std::strtol(s.c_str(), &end, base);
    return !*end;
}

bool parse_hex_bytes(const std::string& s, uint8_t* out, size_t bytes) {
    if (s.size() != bytes * 2) return false;
    for (size_t i = 0; i < bytes; ++i) {
        long v;
        if (!parse_number(s.substr(i * 2, 2), 16, v)) return false;
        out[i] = uint8_t(v);
    }
    return true;
}

bool parse_palette(const std::string& s, uint32_t& out) {
    uint8_t p[4];
    if (!parse_hex_bytes(s, p, 4)) return false;
    out = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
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
    return true;
}

// Shrinks an image by `f` in each direction, averaging f x f boxes with
// color weighted by alpha (so transparent pixels don't darken edges).
void shrink(Image& img, uint32_t f) {
    if (f <= 1) return;
    const uint32_t w = img.width / f, h = img.height / f;
    std::vector<uint32_t> out(size_t(w) * h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t r = 0, g = 0, b = 0, a = 0;
            for (uint32_t dy = 0; dy < f; ++dy)
                for (uint32_t dx = 0; dx < f; ++dx) {
                    const uint32_t p = img.rgba[size_t(y * f + dy) * img.width + x * f + dx];
                    const uint32_t pa = p >> 24;
                    r += (p & 0xFF) * pa;
                    g += ((p >> 8) & 0xFF) * pa;
                    b += ((p >> 16) & 0xFF) * pa;
                    a += pa;
                }
            out[size_t(y) * w + x] =
                a ? (r / a) | (g / a) << 8 | (b / a) << 16 | (a / (f * f)) << 24 : 0;
        }
    img.width = w;
    img.height = h;
    img.rgba = std::move(out);
}

uint32_t float_bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

}  // namespace

uint64_t HdPack::data_key(const uint8_t* tile16) {
    // FNV-1a over the 16 bytes, then a final mix.
    uint64_t h = 0xCBF29CE484222325ull;
    for (int i = 0; i < 16; ++i) h = (h ^ tile16[i]) * 0x100000001B3ull;
    h ^= h >> 33;
    return h | (1ull << 63);   // never equal to a ROM tile number
}

const HdPack::Bucket* HdPack::bucket(uint64_t key, uint32_t palette) const {
    auto it = buckets_.find({key, palette});
    return it == buckets_.end() ? nullptr : &it->second;
}

bool HdPack::load(const std::string& path, std::string& error, int max_scale, bool audio_only) {
    std::string file = path;
    if (is_dir(path)) file = path + "/hires.txt";
    const size_t slash = file.find_last_of('/');
    folder_ = slash == std::string::npos ? "." : file.substr(0, slash);
    std::ifstream in(file);
    if (!in) {
        error = "cannot open " + file;
        return false;
    }

    std::vector<Image> images, bg_images;
    struct TileLine {
        int image, x, y;
        uint64_t key;
        uint32_t palette;
        uint8_t brightness;
        bool is_default;
        uint32_t uses_at, uses;
    };
    std::vector<TileLine> lines;
    struct BgLine {
        size_t image;
        uint32_t brightness;
        float h, v;
        int priority, left, top;
        uint32_t uses_at, uses;
    };
    std::vector<BgLine> bgs;
    std::map<std::string, uint32_t> names;   // condition name -> index
    bool any_data = false, any_index = false;

    // Mesen's built-in conditions, used by name without a <condition> line:
    // added the first time a line uses one (sppalette0-3 from version 107).
    auto builtin = [&](const std::string& name) -> bool {
        Condition c;
        c.name = name;
        if (name == "hmirror") c.type = Cond::HMirror;
        else if (name == "vmirror") c.type = Cond::VMirror;
        else if (name == "bgpriority") c.type = Cond::BgPriority;
        else if (version_ >= 107 && name.size() == 10 && name.compare(0, 9, "sppalette") == 0 && name[9] >= '0' &&
                 name[9] <= '3') {
            c.type = Cond::SpritePalette;
            c.a = uint32_t(name[9] - '0');
        } else {
            return false;
        }
        names[name] = uint32_t(conditions_.size());
        conditions_.push_back(std::move(c));
        return true;
    };
    static const char* ops[] = {"==", "!=", ">", "<", "<=", ">="};
    auto parse_op = [&](const std::string& op, uint8_t& out) {
        const auto it = std::find(std::begin(ops), std::end(ops), op);
        if (it == std::end(ops)) return false;
        out = uint8_t(it - std::begin(ops));
        return true;
    };

    // A tile in a <tile> or <condition> line: a CHR ROM tile number (hex
    // from version 104, decimal before) or 32 hex digits of CHR RAM data.
    auto parse_tile = [&](const std::string& s, uint64_t& key, bool count) {
        if (s.size() == 32) {
            uint8_t data[16];
            if (!parse_hex_bytes(s, data, 16)) return false;
            key = data_key(data);
            if (count) any_data = true;
            return true;
        }
        long v;
        if (!parse_number(s, version_ >= 104 ? 16 : 10, v) || v < 0) return false;
        key = uint64_t(v);
        if (count) any_index = true;
        return true;
    };

    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;

        // [cond1&!cond2] prefix.
        uint32_t uses_at = uint32_t(uses_.size()), uses = 0;
        if (line[0] == '[') {
            const size_t close = line.find(']');
            if (close == std::string::npos) {
                ++stats_.bad_lines;
                continue;
            }
            for (std::string name : split(line.substr(1, close - 1), '&')) {
                bool negate = false;
                if (!name.empty() && name[0] == '!') {
                    negate = true;
                    name = trim(name.substr(1));
                }
                auto it = names.find(name);
                if (it == names.end() && builtin(name)) it = names.find(name);
                if (it == names.end()) {
                    ++stats_.unknown_conditions;   // Mesen drops it, matching more widely
                    continue;
                }
                uses_.push_back({it->second, negate});
                ++uses;
            }
            line = trim(line.substr(close + 1));
        }

        const size_t close = line.find('>');
        if (line.empty() || line[0] != '<' || close == std::string::npos) {
            ++stats_.bad_lines;
            continue;
        }
        const std::string tag = line.substr(1, close - 1);
        const std::string value = trim(line.substr(close + 1));
        const auto f = split(value, ',');

        const bool sound = tag == "bgm" || tag == "sfx";
        if (audio_only && !sound && tag != "ver" && tag != "options") continue;

        if (tag == "ver") {
            version_ = std::atoi(value.c_str());
        } else if (sound) {
            const bool bgm = tag == "bgm";
            // Mesen2 refuses extra fields from version 109; before that it
            // ignores them (the Castlevania pack has `<bgm>0,29,f.ogg,255,1`).
            const size_t max_fields = version_ < 109 ? f.size() : bgm ? 4 : 3;
            long album, track, loop = 0;
            if (f.size() < 3 || f.size() > max_fields || !parse_number(f[0], 10, album) ||
                !parse_number(f[1], 10, track) || album < 0 || album > 255 || track < 0 || track > 255 ||
                (bgm && f.size() >= 4 && (!parse_number(f[3], 10, loop) || loop < 0 || uint64_t(loop) > 0xFFFFFFFFull))) {
                ++stats_.bad_lines;
                continue;
            }
            AudioTrack t;
            t.path = folder_ + "/" + f[2];
            t.loop = uint32_t(loop);
            struct stat st;
            if (stat(t.path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                stats_.missing_audio.push_back(f[2]);
                continue;
            }
            (bgm ? bgm_ : sfx_)[uint16_t(album * 256 + track)] = std::move(t);
        } else if (tag == "options") {
            bool used = false;
            for (const std::string& option : f) {
                if (option == "alternateRegisterRange") {
                    alternate_registers_ = true;
                    used = true;
                }
            }
            if (!used) ++stats_.skipped;
        } else if (tag == "scale") {
            scale_ = std::atoi(value.c_str());
        } else if (tag == "img") {
            // A missing image costs only the lines that use it (kept as an
            // empty slot so later image numbers stay right).
            Image img;
            if (load_png(folder_ + "/" + value, img)) ++stats_.images;
            else stats_.missing_images.push_back(value);
            images.push_back(std::move(img));
        } else if (tag == "condition") {
            if (f.size() < 2 || f[0].empty() || f[0].find('!') != std::string::npos) {
                ++stats_.bad_lines;
                continue;
            }
            Condition c;
            c.name = f[0];
            const std::string& type = f[1];
            bool ok = true;
            long a = 0, b = 0;
            if (type == "tileAtPosition" || type == "spriteAtPosition" || type == "tileNearby" ||
                type == "spriteNearby") {
                c.type = type == "tileAtPosition"     ? Cond::TileAtPosition
                         : type == "spriteAtPosition" ? Cond::SpriteAtPosition
                         : type == "tileNearby"       ? Cond::TileNearby
                                                      : Cond::SpriteNearby;
                ok = f.size() >= 6 && parse_number(f[2], 10, a) && parse_number(f[3], 10, b) &&
                     parse_tile(f[4], c.key, false) && parse_palette(f[5], c.palette);
                c.x = int(a);
                c.y = int(b);
            } else if (type == "memoryCheck" || type == "memoryCheckConstant" || type == "ppuMemoryCheck" ||
                       type == "ppuMemoryCheckConstant") {
                const bool constant = type.find("Constant") != std::string::npos;
                const bool ppu = type.compare(0, 3, "ppu") == 0;
                c.type = constant ? Cond::MemoryCheckConstant : Cond::MemoryCheck;
                ok = f.size() >= 5 && parse_number(f[2], 16, a) && parse_number(f[4], 16, b) && parse_op(f[3], c.op);
                long mask = 0xFF;
                if (ok && f.size() >= 6) ok = parse_number(f[5], 16, mask);
                c.mask = uint8_t(mask);
                const long limit = ppu ? 0x3FFF : 0xFFFF;
                ok = ok && a >= 0 && a <= limit && b >= 0 && (constant ? b <= 0xFF : b <= limit);
                c.a = uint32_t(a) | (ppu ? 0x80000000u : 0);
                c.b = uint32_t(b) | (ppu && !constant ? 0x80000000u : 0);
            } else if (type == "frameRange") {
                const int base = version_ < 102 ? 16 : 10;
                ok = f.size() >= 4 && parse_number(f[2], base, a) && parse_number(f[3], base, b) && a >= 0 &&
                     a <= 0xFFFF && b >= 0 && b <= 0xFFFF;
                c.type = Cond::FrameRange;
                c.a = uint32_t(a);
                c.b = uint32_t(b);
            } else if (type == "positionCheckX" || type == "positionCheckY" || type == "originPositionCheckX" ||
                       type == "originPositionCheckY") {
                // name,type,op,operand: decimal, version 108 on (Mesen).
                c.type = type == "positionCheckX"         ? Cond::PositionCheckX
                         : type == "positionCheckY"       ? Cond::PositionCheckY
                         : type == "originPositionCheckX" ? Cond::OriginPositionCheckX
                                                          : Cond::OriginPositionCheckY;
                ok = version_ >= 108 && f.size() == 4 && parse_op(f[2], c.op) && parse_number(f[3], 10, a) &&
                     a >= 0 && a <= 0xFFFF;
                c.a = uint32_t(a);
            } else if (type == "hmirror" || type == "vmirror" || type == "bgpriority") {
                c.type = type == "hmirror" ? Cond::HMirror : type == "vmirror" ? Cond::VMirror : Cond::BgPriority;
            } else {
                ok = false;
            }
            if (!ok) {
                ++stats_.bad_lines;
                continue;
            }
            names[c.name] = uint32_t(conditions_.size());
            conditions_.push_back(std::move(c));
            ++stats_.conditions;
        } else if (tag == "tile") {
            TileLine t{};
            if (f.size() < 5 || version_ < 100 || !parse_tile(f[1], t.key, true) || !parse_palette(f[2], t.palette)) {
                ++stats_.bad_lines;
                continue;
            }
            t.image = std::atoi(f[0].c_str());
            t.x = std::atoi(f[3].c_str());
            t.y = std::atoi(f[4].c_str());
            const double b = f.size() > 5 && !f[5].empty() ? std::atof(f[5].c_str()) : 1.0;
            t.brightness = uint8_t(std::clamp(std::lround(b * 128.0), 0l, 255l));
            t.is_default = f.size() > 6 && (f[6] == "Y" || f[6] == "y");
            t.uses_at = uses_at;
            t.uses = uses;
            lines.push_back(t);
        } else if (tag == "background") {
            // Only conditions that don't depend on the pixel are allowed;
            // otherwise Mesen drops the background.
            bool allowed = true;
            for (uint32_t i = 0; i < uses; ++i) {
                const Cond type = conditions_[uses_[uses_at + i].index].type;
                if (type != Cond::TileAtPosition && type != Cond::SpriteAtPosition && type != Cond::MemoryCheck &&
                    type != Cond::MemoryCheckConstant && type != Cond::FrameRange)
                    allowed = false;
            }
            if (!allowed || f.empty() || f[0].empty()) {
                ++stats_.bad_lines;
                continue;
            }
            Image img;
            if (!load_png(folder_ + "/" + f[0], img)) {
                stats_.missing_images.push_back(f[0]);
                continue;
            }
            BgLine bg{};
            bg.image = bg_images.size();
            bg_images.push_back(std::move(img));
            const double bright = f.size() > 1 && !f[1].empty() ? std::atof(f[1].c_str()) : 1.0;
            bg.brightness = uint32_t(std::clamp(std::lround(bright * 255.0), 0l, 255l));
            bg.h = f.size() > 2 && version_ >= 101 ? float(std::atof(f[2].c_str())) : 0.0f;
            bg.v = f.size() > 3 && version_ >= 101 ? float(std::atof(f[3].c_str())) : 0.0f;
            bg.priority = 10;
            if (f.size() > 4 && version_ >= 102) {
                if (version_ >= 106) bg.priority = std::clamp(std::atoi(f[4].c_str()), 0, 39);
                else bg.priority = (f[4] == "Y" || f[4] == "y") ? 0 : 10;
            }
            if (f.size() > 6 && version_ >= 105) {
                bg.left = std::max(0, std::atoi(f[5].c_str()));
                bg.top = std::max(0, std::atoi(f[6].c_str()));
            }
            bg.uses_at = uses_at;
            bg.uses = uses;
            bgs.push_back(bg);
            ++stats_.backgrounds;
        } else {
            ++stats_.skipped;   // <supportedRom>, <patch>, ...
        }
    }
    stats_.bgm = int(bgm_.size());
    stats_.sfx = int(sfx_.size());
    if (audio_only) {
        if (has_audio()) return true;
        error = "no usable <bgm> or <sfx> lines in " + file;
        return false;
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

    // Drawn below the pack's own scale: shrink the art now (the largest
    // scale that divides the pack's and fits under the limit).
    if (max_scale > 0 && scale_ > max_scale) {
        int target = max_scale;
        while (target > 1 && scale_ % target != 0) --target;
        const uint32_t f = uint32_t(scale_ / target);
        for (Image& img : images) shrink(img, f);
        for (Image& img : bg_images) shrink(img, f);
        for (TileLine& t : lines) {
            t.x /= int(f);
            t.y /= int(f);
        }
        native_scale_ = scale_;
        scale_ = target;
    }

    // Each distinct (image, x, y) becomes one atlas tile.
    const int size = tile_size();
    std::map<std::tuple<int, int, int>, uint32_t> atlas_index;
    std::vector<uint32_t> entry_words, atlas;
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
        const uint32_t entry = uint32_t(entries_.size());
        entries_.push_back({t.uses_at, t.uses});
        entry_words.push_back(it->second | uint32_t(t.brightness) << 24);
        buckets_[{t.key, t.palette}].entries.push_back(entry);
        if (t.is_default) buckets_[{t.key, kDefaultPalette}].entries.push_back(entry);
        ++stats_.tiles;
        if (t.uses) ++stats_.conditional;
    }
    if (entries_.empty() && bgs.empty() && !has_audio()) {
        error = "no usable <tile>, <background>, <bgm> or <sfx> lines in " + file;
        return false;
    }

    gpu_ = std::move(entry_words);
    bg_table_at_ = uint32_t(gpu_.size());
    gpu_.resize(gpu_.size() + bgs.size() * kBgWords);

    // The texture: atlas tiles in a grid (cols x rows per layer), then the
    // backgrounds on shelves below them, starting new layers as needed.
    tex_width_ = kMaxTexture;
    atlas_cols_ = kMaxTexture / uint32_t(size);
    atlas_rows_ = kMaxTexture / uint32_t(size);
    const uint32_t per_layer = atlas_cols_ * atlas_rows_;
    uint32_t layer = atlas_tiles_ ? (atlas_tiles_ - 1) / per_layer : 0;
    const uint32_t last = atlas_tiles_ ? atlas_tiles_ - layer * per_layer : 0;
    uint32_t y = ((last + atlas_cols_ - 1) / atlas_cols_) * uint32_t(size), x = 0, shelf = 0;
    struct Place { uint32_t x, y, layer; };
    std::vector<Place> places(bgs.size());
    std::vector<bool> placed(bgs.size(), false);
    for (size_t i = 0; i < bgs.size(); ++i) {
        const Image& img = bg_images[bgs[i].image];
        if (img.width > kMaxTexture || img.height > kMaxTexture) {
            stats_.missing_images.push_back("(too large) background " + std::to_string(i));
            continue;
        }
        if (x + img.width > kMaxTexture) {
            y += shelf;
            x = shelf = 0;
        }
        if (y + img.height > kMaxTexture) {
            ++layer;
            x = y = shelf = 0;
        }
        places[i] = {x, y, layer};
        placed[i] = true;
        x += img.width;
        shelf = std::max(shelf, img.height);
    }
    tex_layers_ = layer + 1;
    tex_height_ = tex_layers_ > 1 ? kMaxTexture : std::max(1u, y + shelf);
    tex_.assign(size_t(tex_width_) * tex_height_ * tex_layers_, 0);
    auto at = [&](uint32_t px, uint32_t py, uint32_t l) -> uint32_t* {
        return &tex_[(size_t(l) * tex_height_ + py) * tex_width_ + px];
    };
    for (uint32_t t = 0; t < atlas_tiles_; ++t) {
        const uint32_t l = t / per_layer, r = t % per_layer;
        const uint32_t tx = (r % atlas_cols_) * uint32_t(size), ty = (r / atlas_cols_) * uint32_t(size);
        for (int row = 0; row < size; ++row)
            std::memcpy(at(tx, ty + uint32_t(row), l), &atlas[(size_t(t) * size + size_t(row)) * size],
                        size_t(size) * 4);
    }
    for (size_t i = 0; i < bgs.size(); ++i) {
        const BgLine& bg = bgs[i];
        const Image& img = bg_images[bg.image];
        uint32_t* row = &gpu_[bg_table_at_ + i * kBgWords];
        if (placed[i]) {
            for (uint32_t r = 0; r < img.height; ++r)
                std::memcpy(at(places[i].x, places[i].y + r, places[i].layer), &img.rgba[size_t(r) * img.width],
                            size_t(img.width) * 4);
        }
        row[0] = places[i].x;
        row[1] = places[i].y;
        row[2] = places[i].layer;
        row[3] = placed[i] ? img.width : 0;
        row[4] = placed[i] ? img.height : 0;
        row[5] = uint32_t(bg.left);
        row[6] = uint32_t(bg.top);
        row[7] = bg.brightness;
        row[8] = float_bits(bg.h);
        row[9] = float_bits(bg.v);
        backgrounds_.push_back({bg.uses_at, bg.uses, bg.priority});
    }
    return true;
}

// --- Matching ----------------------------------------------------------------

bool HdMatcher::bg_at(int index, uint64_t key, uint32_t palette) const {
    if (index < 0 || index >= kPixels) return false;
    const int y = index >> 8, x = index & 255;
    const int slot = (x + screen_.fine_x[size_t(y)]) >> 3;
    const size_t i = size_t(y) * FrameLog::kTiles + size_t(slot);
    return screen_.bg_key[i] == key && screen_.bg_palette[i] == palette;
}

bool HdMatcher::sprite_at(int index, uint64_t key, uint32_t palette) const {
    if (index < 0 || index >= kPixels) return false;
    const int y = index >> 8, x = index & 255;
    for (int s = 0; s < screen_.sprites[size_t(y)]; ++s) {
        const size_t i = size_t(y) * FrameLog::kSprites + size_t(s);
        const int off = x - screen_.sp_x[i];
        if (off < 0 || off > 7) continue;
        if (screen_.sp_key[i] == key && screen_.sp_palette[i] == palette) return true;
    }
    return false;
}

namespace {

bool compare(uint8_t op, uint32_t a, uint32_t b) {
    switch (op) {
    case 0: return a == b;
    case 1: return a != b;
    case 2: return a > b;
    case 3: return a < b;
    case 4: return a <= b;
    default: return a >= b;
    }
}

}  // namespace

bool HdMatcher::holds(const HdPack& pack, const HdPack::Use& use, const Where& w, const Context& ctx) {
    const HdPack::Condition& c = pack.conditions_[use.index];
    using Cond = HdPack::Cond;
    const int x = w.x, y = w.y, attr = w.attr;
    const bool sprite = w.sprite;
    bool r = false;
    switch (c.type) {
    case Cond::TileAtPosition:
        r = bg_at(c.y * 256 + c.x, c.key, c.palette);
        break;
    case Cond::SpriteAtPosition:
        r = sprite_at(c.y * 256 + c.x, c.key, c.palette);
        break;
    case Cond::TileNearby:
        r = bg_at((c.y + y) * 256 + c.x + x, c.key, c.palette);
        break;
    case Cond::SpriteNearby: {
        // The offset turns with the sprite being matched.
        const int xs = sprite && (attr & 0x40) ? -1 : 1, ys = sprite && (attr & 0x80) ? -1 : 1;
        r = sprite_at((y + c.y * ys) * 256 + x + c.x * xs, c.key, c.palette);
        break;
    }
    case Cond::MemoryCheck:
    case Cond::MemoryCheckConstant: {
        const Peek& peek = *ctx.peek;
        const uint8_t a = peek ? uint8_t(peek(c.a) & c.mask) : 0;
        const uint8_t b = c.type == Cond::MemoryCheck ? (peek ? uint8_t(peek(c.b) & c.mask) : 0) : uint8_t(c.b);
        r = compare(c.op, a, b);
        break;
    }
    // Unsigned, as Mesen: an origin left of or above the screen is huge.
    case Cond::PositionCheckX:
        r = compare(c.op, uint32_t(x), c.a);
        break;
    case Cond::PositionCheckY:
        r = compare(c.op, uint32_t(y), c.a);
        break;
    case Cond::OriginPositionCheckX:
        r = compare(c.op, uint32_t(w.ox), c.a);
        break;
    case Cond::OriginPositionCheckY:
        r = compare(c.op, uint32_t(w.oy), c.a);
        break;
    case Cond::SpritePalette:
        r = sprite && uint32_t(attr & 3) == c.a;
        break;
    case Cond::FrameRange:
        r = c.a != 0 && ctx.frame % c.a >= c.b;
        break;
    case Cond::HMirror:
        r = sprite && (attr & 0x40);
        break;
    case Cond::VMirror:
        r = sprite && (attr & 0x80);
        break;
    case Cond::BgPriority:
        r = sprite && (attr & 0x20);
        break;
    }
    return r != use.negate;
}

bool HdMatcher::all_hold(const HdPack& pack, uint32_t at, uint32_t n, const Where& w, const Context& ctx) {
    for (uint32_t i = 0; i < n; ++i)
        if (!holds(pack, pack.uses_[at + i], w, ctx)) return false;
    return true;
}

uint32_t HdMatcher::find(const HdPack& pack, uint64_t key, uint32_t palette, const Where& w, const Context& ctx) {
    // The tile's own palette first; its default art only if it has none.
    const HdPack::Bucket* b = pack.bucket(key, palette);
    if (!b) b = pack.bucket(key, kDefaultPalette);
    if (!b) return 0;
    for (uint32_t e : b->entries) {
        const HdPack::Entry& entry = pack.entries_[e];
        if (all_hold(pack, entry.uses_at, entry.uses, w, ctx)) return e + 1;
    }
    return 0;
}

void HdMatcher::build(const HdPack* pack, const EffectManifest* fx, const FrameLog& log,
                      const std::vector<uint8_t>& chr, uint64_t frame, const Peek& peek, HdFrame& out) {
    out.refs.assign(size_t(FrameLog::kLines) * HdFrame::kLineRefs, 0);
    out.backgrounds.fill(HdFrame::kNone);
    out.bg_count.fill(0);
    out.shadow_strength = 0;
    if (fx && fx->shadow()) {
        out.shadow_x = fx->shadow_x();
        out.shadow_y = fx->shadow_y();
        out.shadow_strength = uint32_t(std::lround(fx->shadow_strength() * 255.0f));
    }
    if (cache_.empty()) cache_.resize(kCacheSlots);
    if (++gen_ == 0) {
        for (Slot& c : cache_) c.gen = 0;
        gen_ = 1;
    }
    matched_ = looked_up_ = 0;
    const bool by_data = pack && pack->keyed_by_data();

    // Pass 1: what every line drew, as pack keys.
    auto key_of = [&](uint32_t physical) -> uint64_t {
        const uint32_t base = physical & ~0xFu;
        if (!by_data) return base >> 4;
        return base + 16 <= chr.size() ? HdPack::data_key(&chr[base]) : 0;
    };
    for (int y = 0; y < FrameLog::kLines; ++y) {
        const uint32_t* line = log.line(y);
        const uint32_t pal_index = line[1] >> 16;
        uint32_t pal[32] = {};
        if ((size_t(pal_index) + 1) * FrameLog::kPaletteWords <= log.palettes.size()) {
            const uint32_t* pw = &log.palettes[size_t(pal_index) * FrameLog::kPaletteWords];
            for (uint32_t a = 0; a < 32; ++a) pal[a] = (pw[a >> 2] >> ((a & 3) * 8)) & 0x3F;
        }
        screen_.fine_x[size_t(y)] = uint8_t((line[0] >> 8) & 7);
        for (int t = 0; t < FrameLog::kTiles; ++t) {
            const uint32_t w0 = line[FrameLog::kTileWords + t * 2], w1 = line[FrameLog::kTileWords + t * 2 + 1];
            const uint32_t base = ((w0 >> 16) & 3) * 4;
            const size_t i = size_t(y) * FrameLog::kTiles + size_t(t);
            screen_.bg_key[i] = key_of(w1 & 0xFFFFFF);
            screen_.bg_palette[i] = pal[0] << 24 | pal[base + 1] << 16 | pal[base + 2] << 8 | pal[base + 3];
        }
        const int sprites = std::min(FrameLog::sprite_count(line), FrameLog::kSprites);
        screen_.sprites[size_t(y)] = uint8_t(sprites);
        for (int s = 0; s < sprites; ++s) {
            const uint32_t w0 = line[FrameLog::kSpriteWords + s * 2], w1 = line[FrameLog::kSpriteWords + s * 2 + 1];
            const uint32_t base = 0x10 + ((w0 >> 16) & 3) * 4;
            const size_t i = size_t(y) * FrameLog::kSprites + size_t(s);
            screen_.sp_key[i] = key_of(w1 & 0xFFFFFF);
            screen_.sp_palette[i] = 0xFFu << 24 | pal[base + 1] << 16 | pal[base + 2] << 8 | pal[base + 3];
            screen_.sp_x[i] = int16_t(w0 >> 24);
            screen_.sp_attr[i] = uint8_t(w0 >> 16);
        }
    }

    // Pass 2: art and shadow flags for each drawn tile.
    const Context ctx{pack, frame, &peek};
    auto lookup = [&](uint64_t key, uint32_t palette, const Where& w) -> uint32_t {
        if (!pack) return 0;
        ++looked_up_;
        // Tiles whose first candidate has no conditions always get it, so
        // their result can be shared across the frame.
        const HdPack::Bucket* b = pack->bucket(key, palette);
        if (!b) b = pack->bucket(key, kDefaultPalette);
        uint32_t ref;
        if (!b) {
            ref = 0;
        } else if (pack->entries_[b->entries[0]].uses == 0) {
            const uint64_t c = key * 0x9E3779B97F4A7C15ull ^ palette;
            size_t i = size_t(c >> 51) & (kCacheSlots - 1);
            ref = UINT32_MAX;
            for (size_t probe = 0; probe < 32; ++probe, i = (i + 1) & (kCacheSlots - 1)) {
                Slot& slot = cache_[i];
                if (slot.gen != gen_) {
                    slot = Slot{c, b->entries[0] + 1, gen_};
                    ref = slot.ref;
                    break;
                }
                if (slot.key == c) {
                    ref = slot.ref;
                    break;
                }
            }
            if (ref == UINT32_MAX) ref = b->entries[0] + 1;
        } else {
            ref = find(*pack, key, palette, w, ctx);
        }
        if (ref) ++matched_;
        return ref;
    };

    for (int y = 0; y < FrameLog::kLines; ++y) {
        const uint32_t* line = log.line(y);
        uint32_t* refs = &out.refs[size_t(y) * HdFrame::kLineRefs];
        const int fine_x = screen_.fine_x[size_t(y)];
        for (int t = 0; t < FrameLog::kTiles; ++t) {
            // Checked at the tile's first pixel on this line.
            const int x = std::max(0, t * 8 - fine_x);
            if (x > 255) continue;
            const size_t i = size_t(y) * FrameLog::kTiles + size_t(t);
            const uint32_t addr = line[FrameLog::kTileWords + t * 2 + 1] & 0xFFFFFF;
            Where w;
            w.x = x;
            w.y = y;
            w.ox = t * 8 - fine_x;
            w.oy = y - int(addr & 7);   // the fetched row is the row within the tile
            uint32_t ref = lookup(screen_.bg_key[i], screen_.bg_palette[i], w);
            const uint32_t tile = addr >> 4;
            if (fx && fx->background_casts(tile)) ref |= HdFrame::kCaster;
            refs[t] = ref;
        }
        for (int s = 0; s < screen_.sprites[size_t(y)]; ++s) {
            const size_t i = size_t(y) * FrameLog::kSprites + size_t(s);
            const uint32_t addr = line[FrameLog::kSpriteWords + s * 2 + 1] & 0xFFFFFF;
            Where w;
            w.x = std::min(255, int(screen_.sp_x[i]));
            w.y = y;
            w.attr = screen_.sp_attr[i];
            w.sprite = true;
            // The top-left of the (8x8 half of the) sprite on screen: the
            // fetched row counts from the bottom when flipped vertically.
            const int row = int(addr & 7);
            w.ox = screen_.sp_x[i];
            w.oy = y - ((w.attr & 0x80) ? 7 - row : row);
            uint32_t ref = lookup(screen_.sp_key[i], screen_.sp_palette[i], w);
            const uint32_t tile = addr >> 4;
            if (fx && fx->sprite_casts(tile, y)) ref |= HdFrame::kCaster;
            refs[FrameLog::kTiles + s] = ref;
        }
    }

    // Backgrounds, as Mesen (HdNesPack::OnBeforeApplyFilter): per priority
    // 0-39, the first in file order whose conditions hold, so up to ten per
    // layer, in priority order.
    if (pack) {
        for (int p = 0; p < HdFrame::kBgSlots; ++p) {
            const size_t layer = size_t(p / HdFrame::kBgPerLayer);
            for (size_t b = 0; b < pack->backgrounds_.size(); ++b) {
                const auto& bg = pack->backgrounds_[b];
                if (bg.priority != p || !all_hold(*pack, bg.uses_at, bg.uses, Where{}, ctx)) continue;
                out.backgrounds[layer * HdFrame::kBgPerLayer + out.bg_count[layer]++] = uint32_t(b);
                break;
            }
        }
    }
}

}  // namespace nespire
