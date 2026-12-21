// Save states. Each part of the console has one serialize(State&) that
// both saves and loads, so the two can't drift apart: State copies each
// field into its buffer when saving and back out when loading.
//
// The format is the fields in order, in the host's byte order (every target
// NESpire builds for is little-endian), after a small header. Vectors are
// stored with their length, and loading refuses a length that differs from
// the running game's (a state from another ROM). Bump kVersion whenever a
// serialize() changes; old states are then refused rather than misread.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace nespire {

class State {
public:
    static constexpr uint32_t kMagic = 0x5350534E;   // "NSPS"
    static constexpr uint32_t kVersion = 1;

    // Saving appends to `out`; counting only measures.
    static State saver(std::vector<uint8_t>& out) { return State(&out, nullptr, 0); }
    static State counter() { return State(nullptr, nullptr, 0); }
    static State loader(const uint8_t* data, size_t size) { return State(nullptr, data, size); }

    bool loading() const { return in_ != nullptr; }
    // False once a load ran past the end or met a mismatch; it then stops
    // changing anything.
    bool ok() const { return ok_; }
    size_t size() const { return pos_; }
    // Bytes left to load.
    size_t remaining() const { return in_ && pos_ < in_size_ ? in_size_ - pos_ : 0; }
    void fail() { ok_ = false; }

    void bytes(void* p, size_t n) {
        if (!ok_) return;
        if (in_) {
            if (n > in_size_ - pos_) {
                ok_ = false;
                return;
            }
            std::memcpy(p, in_ + pos_, n);
        } else if (out_) {
            const auto* b = static_cast<const uint8_t*>(p);
            out_->insert(out_->end(), b, b + n);
        }
        pos_ += n;
    }

    template <class T>
    State& operator()(T& v) {
        static_assert(std::is_trivially_copyable<T>::value, "use bytes() or a vector overload");
        bytes(&v, sizeof v);
        return *this;
    }

    // A vector whose length is fixed by the game (RAM sizes and the like).
    template <class T>
    State& operator()(std::vector<T>& v) {
        static_assert(std::is_trivially_copyable<T>::value, "vector of plain values only");
        uint64_t n = v.size();
        (*this)(n);
        if (loading() && n != v.size()) ok_ = false;
        bytes(v.data(), v.size() * sizeof(T));
        return *this;
    }

    // Writes or checks the header. `tag` ties a state to its game's board.
    void header(uint32_t tag) {
        uint32_t magic = kMagic, version = kVersion, t = tag;
        (*this)(magic)(version)(t);
        if (loading() && (magic != kMagic || version != kVersion || t != tag)) ok_ = false;
    }

private:
    State(std::vector<uint8_t>* out, const uint8_t* in, size_t in_size)
        : out_(out), in_(in), in_size_(in_size) {}

    std::vector<uint8_t>* out_;
    const uint8_t* in_;
    size_t in_size_;
    size_t pos_ = 0;
    bool ok_ = true;
};

}  // namespace nespire
