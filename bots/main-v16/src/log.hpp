#pragma once
// Telemetry: one line per event, parsed by tools/harness.py.
// Format: T|<round>|<champion>|<event>|k=v k=v ...
// stdout is shared by every champion of a team, so each line names its writer.
// Formatting is hand-rolled into a fixed buffer: ostringstream costs ~4k fuel per line.
#include <cambc.h>
#include <charconv>
#include <cstdio>
#include <string>
#include <string_view>
#include <type_traits>

namespace tel {

// Which stage of the turn is running, reported with errors.
inline const char* phase = "-";

inline std::string& who() {
    static std::string name = cambc::is_draft() ? "draft" : cambc::to_string(cambc::self().champion_name());
    return name;
}

struct Line {
    char buf[320];
    std::size_t n = 0;

    void put(std::string_view s) {
        const auto k = std::min(s.size(), sizeof(buf) - 1 - n);
        for (std::size_t i = 0; i < k; ++i) buf[n + i] = s[i];
        n += k;
    }
    void put(char c) { if (n < sizeof(buf) - 1) buf[n++] = c; }
    void put(const char* s) { put(std::string_view{s}); }
    void put(const std::string& s) { put(std::string_view{s}); }
    void put(bool b) { put(b ? '1' : '0'); }
    template<class T> requires std::is_integral_v<T>
    void put(T v) { n = std::to_chars(buf + n, buf + sizeof(buf) - 1, v).ptr - buf; }
    template<class T> requires std::is_floating_point_v<T>
    void put(T v) { put(static_cast<long long>(v)); }  // integer precision is enough for HP/damage
};

// Usage: tel::emit("death", "gems", 12, "by", "camp");
template<class... KV>
void emit(const char* event, const KV&... kv) {
    Line line;
    line.put("T|"); line.put(cambc::round_number()); line.put('|');
    line.put(who()); line.put('|'); line.put(event); line.put('|');
    bool key = true;
    ((line.put(kv), line.put(key ? '=' : ' '), key = !key), ...);
    line.put('\n');
    std::fwrite(line.buf, 1, line.n, stdout);
}

} // namespace tel
