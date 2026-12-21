#include "hd/hd_audio.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>

// The decoder's declarations only; third_party/stb/stb_vorbis.c is built
// on its own with the same options.
#define STB_VORBIS_HEADER_ONLY
#define STB_VORBIS_NO_PUSHDATA_API
#define STB_VORBIS_NO_STDIO
#include "stb/stb_vorbis.c"

namespace nespire {

namespace {

constexpr size_t kChunk = 1024;   // frames decoded at a time
constexpr uint64_t kOne = uint64_t(1) << 32;

int16_t clip(int32_t v) { return int16_t(std::clamp<int32_t>(v, INT16_MIN, INT16_MAX)); }

// Catmull-Rom (cubic Hermite) between y1 and y2, t in [0, 1).
float hermite(float y0, float y1, float y2, float y3, float t) {
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + y1;
}

}  // namespace

void HdAudio::VorbisCloser::operator()(stb_vorbis* v) const { stb_vorbis_close(v); }

HdAudio::HdAudio() = default;
HdAudio::~HdAudio() = default;

void HdAudio::init(const HdPack& pack) {
    bgm_tracks_ = pack.bgm();
    sfx_tracks_ = pack.sfx();
    alternate_ = pack.alternate_registers();
    cache_.clear();
    clear();
}

void HdAudio::clear() {
    album_ = options_ = 0;
    bgm_volume_ = sfx_volume_ = kDefaultVolume;
    paused_ = error_ = false;
    bgm_ = Voice();
    sfx_.clear();
}

uint8_t HdAudio::status() const {
    return uint8_t((bgm_playing() ? 1 : 0) | (sfx_.empty() ? 0 : 2) | (error_ ? 4 : 0));
}

bool HdAudio::read(uint16_t addr, uint8_t& v) {
    if (alternate_ ? addr != 0x4018 && addr != 0x4019 : addr < 0x4100 || addr > 0x4106) return false;
    static constexpr uint8_t kId[8] = {0, 1, 'N', 'E', 'A', 0, 0, 0};
    v = (addr & 7) == 0 ? status() : kId[addr & 7];
    return true;
}

bool HdAudio::write(uint16_t addr, uint8_t v) {
    int reg;
    if (alternate_) {
        // $3002, $3012, ... $3062: mirrors of PPUSTATUS, where writes do nothing.
        if (addr < 0x3002 || addr > 0x3062 || (addr & 0xF) != 2) return false;
        reg = (addr >> 4) & 0xF;
    } else {
        if (addr < 0x4100 || addr > 0x4106) return false;
        reg = addr & 0xF;
    }
    reg_write(reg, v);
    return true;
}

void HdAudio::reg_write(int reg, uint8_t v) {
    switch (reg) {
    case 0:
        options_ = v;
        if (bgm_.active) bgm_.loop = (v & 1) != 0;
        break;
    case 1:
        // Bit 0 sets the state (Mesen's code, though its comment says toggle).
        paused_ = (v & 1) != 0;
        if (v & 2) bgm_ = Voice();
        if (v & 4) sfx_.clear();
        break;
    case 2: bgm_volume_ = v; break;
    case 3: sfx_volume_ = v; break;
    case 4: album_ = v; break;
    case 5: play(true, uint16_t(album_ * 256 + v)); break;
    case 6: play(false, uint16_t(album_ * 256 + v)); break;
    default: break;
    }
}

HdAudio::File HdAudio::read_file(const std::string& path, bool keep) {
    if (keep) {
        const auto it = cache_.find(path);
        if (it != cache_.end()) return it->second;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) return nullptr;
    auto bytes = std::make_shared<std::vector<uint8_t>>((std::istreambuf_iterator<char>(in)),
                                                        std::istreambuf_iterator<char>());
    if (keep) cache_[path] = bytes;
    return bytes;
}

bool HdAudio::open(Voice& voice, bool bgm, uint16_t key, uint32_t at) {
    const auto& tracks = bgm ? bgm_tracks_ : sfx_tracks_;
    const auto it = tracks.find(key);
    if (it == tracks.end()) return false;
    // Music isn't cached (packs can hold hundreds of MB of it), but a track
    // asked for again, or restored by rewind every frame, reuses the open one.
    File file = bgm && bgm_.file && bgm_.key == key ? bgm_.file : read_file(it->second.path, !bgm);
    if (!file || file->empty() || file->size() > size_t(INT32_MAX)) return false;
    int err = 0;
    std::unique_ptr<stb_vorbis, VorbisCloser> vorbis(
        stb_vorbis_open_memory(file->data(), int(file->size()), &err, nullptr));
    if (!vorbis) return false;
    const stb_vorbis_info info = stb_vorbis_get_info(vorbis.get());
    if (info.sample_rate == 0 || info.channels < 1) return false;
    if (at && !stb_vorbis_seek(vorbis.get(), at)) return false;

    voice = Voice();
    voice.active = true;
    voice.loop = bgm && (options_ & 1);
    voice.key = key;
    voice.next = at;
    voice.file = std::move(file);
    voice.vorbis = std::move(vorbis);
    voice.step = (uint64_t(info.sample_rate) << 32) / kSampleRate;
    voice.length = stb_vorbis_stream_length_in_samples(voice.vorbis.get());
    voice.loop_at = it->second.loop < voice.length ? it->second.loop : 0;
    voice.buf.resize(kChunk * 2);
    return true;
}

void HdAudio::seek(Voice& voice, uint32_t at) {
    stb_vorbis_seek(voice.vorbis.get(), at);
    voice.next = at;
    voice.buf_at = voice.buf_len = 0;
}

// The next source frame (stereo; mono files come out on both sides), or
// silence once a track that doesn't loop has ended.
void HdAudio::pull(Voice& voice, int16_t frame[2]) {
    frame[0] = frame[1] = 0;
    if (voice.done) return;
    if (voice.buf_at == voice.buf_len) {
        int n = stb_vorbis_get_samples_short_interleaved(voice.vorbis.get(), 2, voice.buf.data(),
                                                         int(voice.buf.size()));
        if (n <= 0 && voice.loop) {
            seek(voice, voice.loop_at);
            n = stb_vorbis_get_samples_short_interleaved(voice.vorbis.get(), 2, voice.buf.data(),
                                                         int(voice.buf.size()));
        }
        if (n <= 0) {
            voice.done = true;
            return;
        }
        voice.buf_at = 0;
        voice.buf_len = size_t(n);
    }
    frame[0] = voice.buf[voice.buf_at * 2];
    frame[1] = voice.buf[voice.buf_at * 2 + 1];
    ++voice.buf_at;
    ++voice.next;
}

// A voice just opened: its first frame lands exactly on the first output.
void HdAudio::prime(Voice& voice) {
    voice.phase = 0;
    voice.hist[0][0] = voice.hist[0][1] = 0;
    for (int i = 1; i < 4; ++i) pull(voice, voice.hist[i]);
}

void HdAudio::play(bool bgm, uint16_t key) {
    Voice voice;
    if (!open(voice, bgm, key, 0)) {
        error_ = true;   // a missing track leaves what is playing alone
        return;
    }
    prime(voice);
    error_ = false;
    if (bgm) {
        bgm_ = std::move(voice);
        return;
    }
    if (sfx_.size() >= size_t(kMaxSfx)) sfx_.erase(sfx_.begin());
    sfx_.push_back(std::move(voice));
}

void HdAudio::render(Voice& voice, uint8_t volume, int16_t* out, size_t frames) {
    uint64_t phase = voice.phase;
    for (size_t i = 0; i < frames; ++i) {
        const float t = float(phase) * (1.0f / float(kOne));
        for (int c = 0; c < 2; ++c) {
            const float y = hermite(voice.hist[0][c], voice.hist[1][c], voice.hist[2][c], voice.hist[3][c], t);
            const int32_t s = int32_t(std::lrint(std::clamp(y, -32768.0f, 32767.0f)));
            out[2 * i + c] = clip(out[2 * i + c] + s * volume / 255);   // Mesen's gain
        }
        phase += voice.step;
        while (phase >= kOne) {
            phase -= kOne;
            std::copy(&voice.hist[1][0], &voice.hist[4][0], &voice.hist[0][0]);
            pull(voice, voice.hist[3]);
        }
    }
    voice.phase = uint32_t(phase);
}

void HdAudio::mix(int16_t* out, size_t frames) {
    if (bgm_.active && !paused_) {
        render(bgm_, bgm_volume_, out, frames);
        if (bgm_.done) bgm_ = Voice();
    }
    for (Voice& voice : sfx_) render(voice, sfx_volume_, out, frames);
    sfx_.erase(std::remove_if(sfx_.begin(), sfx_.end(), [](const Voice& v) { return v.done; }), sfx_.end());
}

// A voice's state, the same size whether or not it plays. Loading reopens
// its file at the saved position.
void HdAudio::save_voice(State& s, Voice& voice, bool bgm) {
    bool active = voice.active, loop = voice.loop, done = voice.done;
    uint16_t key = voice.key;
    uint32_t next = voice.next, phase = voice.phase;
    int16_t hist[4][2];
    std::copy(&voice.hist[0][0], &voice.hist[4][0], &hist[0][0]);
    s(active)(loop)(done)(key)(next)(phase)(hist);
    if (!s.loading() || !s.ok()) return;
    if (!active) {
        voice = Voice();
        return;
    }
    Voice restored;
    if (!open(restored, bgm, key, next)) {
        voice = Voice();   // the file has gone since the state was saved
        return;
    }
    restored.loop = loop;
    restored.done = done;
    restored.phase = phase;
    std::copy(&hist[0][0], &hist[4][0], &restored.hist[0][0]);
    voice = std::move(restored);
}

void HdAudio::serialize(State& s) {
    s(album_)(options_)(bgm_volume_)(sfx_volume_)(paused_)(error_);
    save_voice(s, bgm_, true);
    uint8_t count = uint8_t(sfx_.size());
    s(count);
    if (s.loading() && count > kMaxSfx) s.fail();
    if (!s.loading()) {
        Voice empty;
        for (int i = 0; i < kMaxSfx; ++i) save_voice(s, i < int(sfx_.size()) ? sfx_[size_t(i)] : empty, false);
        return;
    }
    std::vector<Voice> loaded(kMaxSfx);
    for (Voice& voice : loaded) save_voice(s, voice, false);
    if (!s.ok()) return;
    loaded.resize(count);
    loaded.erase(std::remove_if(loaded.begin(), loaded.end(), [](const Voice& v) { return !v.active; }),
                 loaded.end());
    sfx_ = std::move(loaded);
}

}  // namespace nespire
