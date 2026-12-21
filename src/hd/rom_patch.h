// ROM patches that come with HD packs. Packs whose music and sound effects
// need the game to write the HD audio registers (hd/hd_audio.h) ship an IPS
// patch that does that.
//
// Mesen's way: a `<patch>file.ips,SHA1` line in hires.txt, applied when the
// SHA-1 of the whole ROM file (header included; hex, either case) matches.
// Several lines can name different ROM revisions; for one hash the last
// line wins, as in Mesen. NESpire also applies a lone .ips file in the
// pack's folder when hires.txt has no <patch> lines at all. Applying an IPS
// patch twice gives the same bytes as once, so a ROM already patched by
// hand is unharmed.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nespire {

// SHA-1 of `data`, 40 uppercase hex digits.
std::string sha1_hex(const uint8_t* data, size_t size);

// Applies an IPS patch (with RLE records and the truncation extension) to
// `rom`, growing it if a record writes past the end. On failure `rom` is
// unchanged and `error` says why.
bool apply_ips(std::vector<uint8_t>& rom, const std::vector<uint8_t>& ips, std::string& error);

// The patch file the HD pack at `pack_path` (a hires.txt or its folder)
// has for a ROM whose SHA-1 is `sha1`, or "" if none. `note` says why not
// when a pack has patches but none applies (empty otherwise).
std::string find_pack_patch(const std::string& pack_path, const std::string& sha1, std::string& note);

}  // namespace nespire
