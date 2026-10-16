#pragma once
// Map plan: map analysis done by the draft process (10x fuel on its first turn) and passed to the
// champion processes through draft memory (1024 bytes, read-only in the match).
//   bytes 0-2 "PM1" | 3 groups G | 4 ward spots K | 5-16 opening plan per champion_type (group + 1,
//   bit 7 = co-op; 0 = none) | K x (x, y) | G x (da, de, dalt)
// da/de = path distance from our/the enemy spawn, dalt = from the nearest altar's tribute range (255 = far).
#include <cambc.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace plan {

inline constexpr int kMaxWards = 6;
inline constexpr int kTypes = 12;

struct Plan {
    bool ok = false;
    int groups = 0;
    std::vector<std::uint8_t> da, de, dalt;
    std::vector<cambc::vec2> wards;
    std::array<std::uint8_t, kTypes> open{};

    std::vector<std::uint8_t> encode() const {
        std::vector<std::uint8_t> b = {'P', 'M', '1', std::uint8_t(groups), std::uint8_t(wards.size())};
        b.insert(b.end(), open.begin(), open.end());
        for (auto w : wards) { b.push_back(std::uint8_t(w.x)); b.push_back(std::uint8_t(w.y)); }
        for (int g = 0; g < groups; ++g) { b.push_back(da[g]); b.push_back(de[g]); b.push_back(dalt[g]); }
        return b;
    }

    static Plan decode(const std::byte* p, std::size_t n) {
        Plan r;
        auto at = [&](std::size_t i) { return i < n ? std::uint8_t(p[i]) : std::uint8_t(0); };
        if (n < 17 || at(0) != 'P' || at(1) != 'M' || at(2) != '1') return r;
        r.groups = at(3);
        const int k = at(4);
        if (17 + 2 * std::size_t(k) + 3 * std::size_t(r.groups) > n || k > kMaxWards) return r;
        for (int i = 0; i < kTypes; ++i) r.open[i] = at(5 + i);
        std::size_t o = 17;
        for (int i = 0; i < k; ++i, o += 2) r.wards.push_back({int(at(o)), int(at(o + 1))});
        for (int g = 0; g < r.groups; ++g, o += 3) { r.da.push_back(at(o)); r.de.push_back(at(o + 1)); r.dalt.push_back(at(o + 2)); }
        r.ok = true;
        return r;
    }
};

// Champion side: decoded once from draft memory.
inline const Plan& get() {
    static const Plan p = [] {
        cambc::draft_memory_buffer buf;  // reads the frozen team bytes now
        return Plan::decode(buf.data(), buf.size());
    }();
    return p;
}

}  // namespace plan
