// Effect manifests: per-game settings for NESpire's shader effects
// (docs/ARCHITECTURE.md, "Rules" and "Effect passes"). NES games break
// "sprites are characters, background is scenery" both ways (HUD sprites,
// bosses drawn with background tiles), so a game's manifest says which
// tiles take part. A TOML subset:
//
//   # Super Mario Bros.
//   [shadow]
//   enabled = true
//   offset = [2, 2]          # NES pixels, right and down
//   strength = 0.45          # 0 = none, 1 = black
//   sprites = true           # sprites cast shadows...
//   exclude_tiles = [0xFC, 0x30-0x33]   # ...except these CHR tiles
//   exclude_lines = [0-31]   # ...and sprites on these screen lines (HUD)
//   background_tiles = []    # background tiles that cast too (bosses)
//
// Tile numbers are CHR tile numbers (physical CHR address / 16), as in HD
// packs; decimal, or hex with 0x. Lists take single values and a-b ranges.
// Shadows fall on every pixel whose top layer doesn't cast one.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace nespire {

class EffectManifest {
public:
    bool load(const std::string& path, std::string& error);
    // Drop shadows on every sprite, for games without a manifest.
    static EffectManifest sprite_shadows();

    bool shadow() const { return shadow_; }
    int shadow_x() const { return shadow_x_; }
    int shadow_y() const { return shadow_y_; }
    float shadow_strength() const { return strength_; }

    // Whether a tile casts a shadow. `tile` is the CHR tile number, `line`
    // the screen line it is drawn on.
    bool sprite_casts(uint32_t tile, int line) const;
    bool background_casts(uint32_t tile) const;

private:
    using Ranges = std::vector<std::pair<uint32_t, uint32_t>>;
    static bool in(const Ranges& r, uint32_t v);

    bool shadow_ = false;
    int shadow_x_ = 2, shadow_y_ = 2;
    float strength_ = 0.45f;
    bool sprites_ = true;
    Ranges exclude_tiles_, exclude_lines_, background_tiles_;
};

}  // namespace nespire
