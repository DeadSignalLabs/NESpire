# Vendored code

| Path | Project | Licence | Source |
| --- | --- | --- | --- |
| `chips/m6502.h` | floooh/chips, 6502 CPU | zlib (in the file header) | https://github.com/floooh/chips |
| `libretro/libretro.h`, `libretro/libretro_vulkan.h` | libretro-common | MIT (in the file header) | https://github.com/libretro/libretro-common |
| `nlohmann/json.hpp` | nlohmann/json (tests only) | MIT (in the file header) | https://github.com/nlohmann/json |

Fetched 2026-11-27 from each project's default branch.

Local changes to `chips/m6502.h`, for the NES's 2A03 (both checked by
blargg's `instr_test-v5`):
- LXA/ATX `#` (`$AB`): magic constant `$FF` instead of `$EE`.
- SHY abs,X and SHX abs,Y (`$9C`, `$9E`): the value is the register ANDed
  with the base address's high byte plus 1, and on a page cross it also
  replaces the target address's high byte. Test data
(`tests/data/`, not committed) is Tom Harte's SingleStepTests, MIT:
https://github.com/SingleStepTests/65x02
