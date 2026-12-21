// HD pack audio: music (BGM) and sound effects (SFX) from Ogg Vorbis files,
// started by the game through registers, as Mesen's HD packs do (checked
// against Mesen2's HdAudioDevice.cpp and OggMixer.cpp; the format's
// <bgm>/<sfx> lines are in hd/hd_pack.h). The game is usually a ROM patched
// to write these registers in place of, or as well as, its own music.
//
// Registers, at $4100-$4106 (read and write), or with
// <options>alternateRegisterRange writes at $3002, $3012, ... $3062 and
// reads at $4018-$4019:
//
//   write 0  options: bit 0 = loop the music (applies to the playing track)
//   write 1  control: bit 0 = pause the music (set) or resume (clear),
//            bit 1 = stop the music, bit 2 = stop every sound effect
//   write 2  music volume, write 3 effects volume (gain v/255, 128 at start)
//   write 4  album
//   write 5  play music track album:v from its start (replaces the playing
//            one; a missing track leaves it playing)
//   write 6  play sound effect album:v (effects play together, never loop)
//   read 0   status: bit 0 = music playing (and not paused), bit 1 = an
//            effect playing, bit 2 = the last play request failed
//   read 1   revision, 1;  reads 2-4: "NEA";  others 0
//
// Differences from Mesen, all deliberate:
// - Status bit 2 follows Mesen's documentation: set when the track asked
//   for is missing or unreadable, cleared when it starts. Mesen's code sets
//   it after a successful music start and never for a missing effect.
// - At most kMaxSfx effects play at once (the oldest is dropped), so save
//   states have a fixed size.
// - Save states keep everything (positions to the sample, paused, effects
//   in flight, the error flag), because the status register is visible to
//   the game: rewind and netplay must replay it the same way.
//
// Playback follows emulated time, not the host's: mix() is called once per
// emulated frame with the number of samples the APU made, and the status
// register reads the state as of the last mix().
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/console.h"
#include "hd/hd_pack.h"

struct stb_vorbis;

namespace nespire {

class HdAudio : public BusDevice {
public:
    static constexpr int kSampleRate = 44100;   // as the APU's output
    static constexpr int kMaxSfx = 16;
    static constexpr uint8_t kDefaultVolume = 128;

    HdAudio();
    ~HdAudio() override;

    // Takes the pack's track lists and register range, and starts over.
    // Files are read when first played.
    void init(const HdPack& pack);

    bool read(uint16_t addr, uint8_t& v) override;
    bool write(uint16_t addr, uint8_t v) override;
    void serialize(State& s) override;
    void clear() override;

    // Adds `frames` stereo frames (interleaved int16, kSampleRate) of music
    // and effects to `out`, clipping, and moves playback on by that much.
    void mix(int16_t* out, size_t frames);

    // For tests and logs.
    bool bgm_playing() const { return bgm_.active && !paused_; }
    int sfx_playing() const { return int(sfx_.size()); }
    uint8_t status() const;

private:
    struct VorbisCloser {
        void operator()(stb_vorbis* v) const;
    };
    using File = std::shared_ptr<const std::vector<uint8_t>>;

    // One playing file, resampled to kSampleRate with cubic Hermite
    // interpolation between hist[1] and hist[2].
    struct Voice {
        bool active = false;
        bool loop = false;
        bool done = false;       // ran out (not looping): dropped after this mix
        uint16_t key = 0;        // album * 256 + track
        uint32_t next = 0;       // the next source frame to go into hist
        uint32_t phase = 0;      // 0.32 fraction from hist[1] to hist[2]
        int16_t hist[4][2]{};
        // Not saved: rebuilt from the above.
        File file;
        std::unique_ptr<stb_vorbis, VorbisCloser> vorbis;
        uint64_t step = 0;       // source frames per output frame, 32.32
        uint32_t length = 0;     // in source frames
        uint32_t loop_at = 0;
        std::vector<int16_t> buf;
        size_t buf_at = 0, buf_len = 0;   // frames
    };

    void reg_write(int reg, uint8_t v);
    void play(bool bgm, uint16_t key);
    // Opens `key`'s file into `voice` at source frame `at`; false if it
    // isn't in the pack or can't be read.
    bool open(Voice& voice, bool bgm, uint16_t key, uint32_t at);
    void seek(Voice& voice, uint32_t at);
    void pull(Voice& voice, int16_t frame[2]);
    void prime(Voice& voice);
    void render(Voice& voice, uint8_t volume, int16_t* out, size_t frames);
    void save_voice(State& s, Voice& voice, bool bgm);
    File read_file(const std::string& path, bool keep);

    std::map<uint16_t, HdPack::AudioTrack> bgm_tracks_, sfx_tracks_;
    std::map<std::string, File> cache_;   // effects, read once
    bool alternate_ = false;

    uint8_t album_ = 0, options_ = 0;
    uint8_t bgm_volume_ = kDefaultVolume, sfx_volume_ = kDefaultVolume;
    bool paused_ = false, error_ = false;
    Voice bgm_;
    std::vector<Voice> sfx_;   // oldest first
};

}  // namespace nespire
