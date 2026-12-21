#include "hd/rom_patch.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <sys/stat.h>

namespace nespire {

namespace {

uint32_t rol(uint32_t v, int n) { return v << n | v >> (32 - n); }

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string upper(std::string s) {
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

bool is_dir(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

}  // namespace

// FIPS 180-4.
std::string sha1_hex(const uint8_t* data, size_t size) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::vector<uint8_t> msg(data, data + size);
    const uint64_t bits = uint64_t(size) * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i) msg.push_back(uint8_t(bits >> (i * 8)));
    for (size_t at = 0; at < msg.size(); at += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = uint32_t(msg[at + 4 * i]) << 24 | uint32_t(msg[at + 4 * i + 1]) << 16 |
                   uint32_t(msg[at + 4 * i + 2]) << 8 | msg[at + 4 * i + 3];
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol(b, 30);
            b = a;
            a = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    static const char* digits = "0123456789ABCDEF";
    std::string out;
    for (uint32_t v : h)
        for (int i = 28; i >= 0; i -= 4) out += digits[(v >> i) & 0xF];
    return out;
}

bool apply_ips(std::vector<uint8_t>& rom, const std::vector<uint8_t>& ips, std::string& error) {
    if (ips.size() < 8 || std::memcmp(ips.data(), "PATCH", 5) != 0) {
        error = "not an IPS patch";
        return false;
    }
    std::vector<uint8_t> out = rom;
    size_t at = 5;
    auto need = [&](size_t n) { return ips.size() - at >= n; };
    for (;;) {
        if (!need(3)) {
            error = "IPS patch ends without EOF";
            return false;
        }
        const size_t offset = size_t(ips[at]) << 16 | size_t(ips[at + 1]) << 8 | ips[at + 2];
        at += 3;
        if (offset == 0x454F46) break;   // "EOF"
        if (!need(2)) {
            error = "IPS record cut short";
            return false;
        }
        size_t length = size_t(ips[at]) << 8 | ips[at + 1];
        at += 2;
        uint8_t fill = 0;
        const bool rle = length == 0;
        if (rle) {
            if (!need(3)) {
                error = "IPS RLE record cut short";
                return false;
            }
            length = size_t(ips[at]) << 8 | ips[at + 1];
            fill = ips[at + 2];
            at += 3;
        } else if (!need(length)) {
            error = "IPS record cut short";
            return false;
        }
        if (out.size() < offset + length) out.resize(offset + length, 0);
        if (rle) {
            std::fill_n(out.begin() + std::ptrdiff_t(offset), length, fill);
        } else {
            std::copy_n(ips.begin() + std::ptrdiff_t(at), length, out.begin() + std::ptrdiff_t(offset));
            at += length;
        }
    }
    // Lunar IPS's extension: a 3-byte size to truncate the file to.
    if (need(3)) {
        const size_t size = size_t(ips[at]) << 16 | size_t(ips[at + 1]) << 8 | ips[at + 2];
        if (size < out.size()) out.resize(size);
    }
    rom = std::move(out);
    return true;
}

std::string find_pack_patch(const std::string& pack_path, const std::string& sha1, std::string& note) {
    note.clear();
    std::string folder = pack_path;
    if (!is_dir(pack_path)) {
        const size_t slash = pack_path.find_last_of('/');
        folder = slash == std::string::npos ? "." : pack_path.substr(0, slash);
    }
    std::ifstream in(folder + "/hires.txt");
    if (!in) return "";
    const std::string want = upper(sha1);
    std::map<std::string, std::string> by_hash;
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.compare(0, 7, "<patch>") != 0) continue;
        const std::string value = line.substr(7);
        const size_t comma = value.find(',');
        if (comma == std::string::npos) continue;
        std::string hash = trim(value.substr(comma + 1));
        const size_t extra = hash.find(',');   // Mesen ignores more fields before version 109
        if (extra != std::string::npos) hash = trim(hash.substr(0, extra));
        if (hash.size() != 40) continue;
        by_hash[upper(hash)] = trim(value.substr(0, comma));
    }
    if (!by_hash.empty()) {
        const auto it = by_hash.find(want);
        if (it != by_hash.end()) return folder + "/" + it->second;
        note = "the pack's <patch> lines are for other ROMs (this one's SHA-1 is " + want + ")";
        return "";
    }

    // No <patch> lines: a lone .ips file in the folder.
    std::vector<std::string> found;
    if (DIR* dir = opendir(folder.c_str())) {
        while (const dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name.size() > 4 && upper(name.substr(name.size() - 4)) == ".IPS") found.push_back(name);
        }
        closedir(dir);
    }
    if (found.size() == 1) return folder + "/" + found[0];
    if (found.size() > 1) note = "the pack's folder has several .ips files and no <patch> lines to choose one";
    return "";
}

}  // namespace nespire
