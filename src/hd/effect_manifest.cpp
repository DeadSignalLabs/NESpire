#include "hd/effect_manifest.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>

namespace nespire {

namespace {

std::string trim(std::string s) {
    const size_t hash = s.find('#');
    if (hash != std::string::npos) s.erase(hash);
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool parse_uint(const std::string& s, uint32_t& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    const unsigned long v = std::strtoul(s.c_str(), &end, 0);   // 0x.. hex, else decimal
    if (*end) return false;
    out = uint32_t(v);
    return true;
}

// "[a, b-c, d]" or "a, b-c" -> ranges.
bool parse_ranges(std::string s, std::vector<std::pair<uint32_t, uint32_t>>& out) {
    out.clear();
    s.erase(std::remove(s.begin(), s.end(), '['), s.end());
    s.erase(std::remove(s.begin(), s.end(), ']'), s.end());
    size_t start = 0;
    while (start <= s.size()) {
        size_t comma = s.find(',', start);
        if (comma == std::string::npos) comma = s.size();
        const std::string item = trim(s.substr(start, comma - start));
        start = comma + 1;
        if (item.empty()) continue;
        // A range is a-b; "0x30-0x33" has its dash after the first number.
        const size_t dash = item.find('-', 1);
        uint32_t lo, hi;
        if (dash == std::string::npos) {
            if (!parse_uint(item, lo)) return false;
            hi = lo;
        } else if (!parse_uint(trim(item.substr(0, dash)), lo) || !parse_uint(trim(item.substr(dash + 1)), hi)) {
            return false;
        }
        out.emplace_back(std::min(lo, hi), std::max(lo, hi));
    }
    return true;
}

bool parse_bool(const std::string& s, bool& out) {
    if (s == "true" || s == "1" || s == "yes") return out = true, true;
    if (s == "false" || s == "0" || s == "no") return out = false, true;
    return false;
}

}  // namespace

EffectManifest EffectManifest::sprite_shadows() {
    EffectManifest m;
    m.shadow_ = true;
    return m;
}

bool EffectManifest::in(const Ranges& r, uint32_t v) {
    for (const auto& p : r)
        if (v >= p.first && v <= p.second) return true;
    return false;
}

bool EffectManifest::sprite_casts(uint32_t tile, int line) const {
    return shadow_ && sprites_ && !in(exclude_tiles_, tile) && !in(exclude_lines_, uint32_t(line));
}

bool EffectManifest::background_casts(uint32_t tile) const { return shadow_ && in(background_tiles_, tile); }

bool EffectManifest::load(const std::string& path, std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::string section, line;
    int number = 0;
    while (std::getline(in, line)) {
        ++number;
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']' && line.find('=') == std::string::npos) {
            section = trim(line.substr(1, line.size() - 2));
            continue;
        }
        const size_t eq = line.find('=');
        const std::string where = path + ":" + std::to_string(number) + ": ";
        if (eq == std::string::npos) {
            error = where + "expected key = value";
            return false;
        }
        const std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        bool ok = true;
        if (section != "shadow") continue;   // other effects: not yet
        if (key == "enabled") {
            ok = parse_bool(value, shadow_);
        } else if (key == "sprites") {
            ok = parse_bool(value, sprites_);
        } else if (key == "strength") {
            char* end = nullptr;
            strength_ = std::strtof(value.c_str(), &end);
            ok = !*end && strength_ >= 0.0f && strength_ <= 1.0f;
        } else if (key == "offset") {
            std::string v = value;
            v.erase(std::remove(v.begin(), v.end(), '['), v.end());
            v.erase(std::remove(v.begin(), v.end(), ']'), v.end());
            const size_t comma = v.find(',');
            ok = comma != std::string::npos;
            if (ok) {
                shadow_x_ = std::atoi(trim(v.substr(0, comma)).c_str());
                shadow_y_ = std::atoi(trim(v.substr(comma + 1)).c_str());
                ok = std::abs(shadow_x_) <= 16 && std::abs(shadow_y_) <= 16;
            }
        } else if (key == "exclude_tiles") {
            ok = parse_ranges(value, exclude_tiles_);
        } else if (key == "exclude_lines") {
            ok = parse_ranges(value, exclude_lines_);
        } else if (key == "background_tiles") {
            ok = parse_ranges(value, background_tiles_);
        } else {
            error = where + "unknown key " + key;
            return false;
        }
        if (!ok) {
            error = where + "bad value for " + key;
            return false;
        }
    }
    return true;
}

}  // namespace nespire
