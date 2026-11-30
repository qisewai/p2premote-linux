#pragma once

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <vector>

namespace minirtc {

// Optional H.264 user_data_unregistered SEI. A fresh decoder can always
// display the picture independently. A receiver already displaying this exact
// capture can keep its sharper copy while the new reference is reconstructed.
struct StillPicture {
    uint64_t capture{};
    uint16_t progress{};
};

inline constexpr int kStillRepeatThreshold = 4;
inline constexpr int64_t kStillRestoreIntervalUs = 50'000;

inline constexpr uint8_t kStillSei[] = {0, 0, 1, 6, 5, 36,
    0xb9, 0xa5, 0xd9, 0x73, 0x27, 0xad, 0x4e, 0xf1, 0x89, 0x76, 0x9d, 0x11, 0xce, 0x74, 0xe4, 0x5a};

inline size_t FirstSlice(const uint8_t* data, size_t size) {
    for (size_t i = 2; i + 1 < size; ++i) {
        if (data[i - 2] || data[i - 1] || data[i] != 1) continue;
        const auto type = data[i + 1] & 31;
        if (type >= 1 && type <= 5) return i >= 3 && data[i - 3] == 0 ? i - 3 : i - 2;
    }
    return size;
}

inline void AddStillPicture(std::vector<uint8_t>& bytes, StillPicture still) {
    uint8_t sei[1 + sizeof(kStillSei) + 20 + 1]{};
    std::copy_n(kStillSei, sizeof(kStillSei), sei + 1);
    size_t pos = 1 + sizeof(kStillSei);
    // Nonzero nibbles avoid Annex B emulation-prevention escapes.
    for (int shift = 60; shift >= 0; shift -= 4) sei[pos++] = 0x10 | ((still.capture >> shift) & 15);
    for (int shift = 12; shift >= 0; shift -= 4) sei[pos++] = 0x10 | ((still.progress >> shift) & 15);
    sei[pos] = 0x80;
    bytes.insert(bytes.begin() + FirstSlice(bytes.data(), bytes.size()), std::begin(sei), std::end(sei));
}

inline StillPicture ParseStillPayload(const uint8_t* payload, size_t size) {
    if (size != kStillSei[5] || !std::equal(kStillSei + 6, std::end(kStillSei), payload)) return {};
    const auto digits = payload + 16;
    StillPicture still;
    for (int i = 0; i < 20; ++i) {
        if ((digits[i] & 0xf0) != 0x10) return {};
        if (i < 16) still.capture = (still.capture << 4) | (digits[i] & 15);
        else still.progress = uint16_t((still.progress << 4) | (digits[i] & 15));
    }
    return still;
}

inline StillPicture ReadStillPicture(const uint8_t* data, size_t size) {
    if (!data || !size) return {};
    const auto end = data + FirstSlice(data, size);
    const auto it = std::search(data, end, std::begin(kStillSei), std::end(kStillSei));
    if (it == end || size_t(end - it) < sizeof(kStillSei) + 21 || it[sizeof(kStillSei) + 20] != 0x80) return {};
    return ParseStillPayload(it + 6, kStillSei[5]);
}

inline bool KeepDisplayedStill(StillPicture previous, StillPicture next) {
    return next.capture && next.capture == previous.capture && next.progress < previous.progress;
}

inline bool NeedsCompactRefresh(unsigned width, unsigned height, int bitrate) {
    return bitrate > 0 && int64_t(width) * height / 2 > int64_t(bitrate) * 350 / 1000;
}

inline bool ShouldStartStill(bool restored, bool narrow, bool static_input,
                            bool refresh, StillPicture current) {
    return (restored && narrow) || (static_input && refresh && (narrow || current.capture));
}

inline void StartStill(StillPicture& picture, uint64_t captured) {
    if (!picture.capture) picture.capture = captured;
    picture.progress = 0;
}

inline void AdvanceStill(StillPicture& picture) {
    if (picture.capture && picture.progress < 64) ++picture.progress;
}

} // namespace minirtc
