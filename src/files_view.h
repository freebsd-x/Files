#pragma once

// How Files shows a folder: in which order, which of it, and the words in its columns.
// No window in here, so it can be tested by itself.

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <string>

namespace files {

enum class SortBy : uint8_t { Name, Size, Date };
struct Sort {
    SortBy by = SortBy::Name;
    bool   down = false;            // largest, latest, last first
    bool operator==(const Sort&) const = default;
};

// As it's remembered ("date down"), and back; anything else is by name.
inline std::string sortText(Sort s) {
    return std::string(s.by == SortBy::Size ? "size" : s.by == SortBy::Date ? "date" : "name") + (s.down ? " down" : "");
}
inline Sort sortOf(const std::string& s) {
    Sort out;
    const std::string by = s.substr(0, s.find(' '));
    out.by = by == "size" ? SortBy::Size : by == "date" ? SortBy::Date : SortBy::Name;
    out.down = s.ends_with(" down");
    return out;
}
// A click on a heading: that one, or the other way round if it's that already. Sizes
// and dates start with the largest and the latest, which is what they're looked at for.
inline Sort clicked(Sort now, SortBy by) {
    return now.by == by ? Sort{by, !now.down} : Sort{by, by != SortBy::Name};
}

inline unsigned char lower(char c) { return static_cast<unsigned char>(c >= 'A' && c <= 'Z' ? c + 32 : c); }

// Names as people sort them: "File 2" before "file 10". Never 0 for two that differ.
inline int compareNames(const std::string& a, const std::string& b) {
    auto digit = [](char c) { return c >= '0' && c <= '9'; };
    size_t i = 0, k = 0;
    while (i < a.size() && k < b.size()) {
        if (digit(a[i]) && digit(b[k])) {
            size_t i0 = i, k0 = k;
            while (i0 < a.size() && a[i0] == '0') ++i0;
            while (k0 < b.size() && b[k0] == '0') ++k0;
            size_t i1 = i0, k1 = k0;
            while (i1 < a.size() && digit(a[i1])) ++i1;
            while (k1 < b.size() && digit(b[k1])) ++k1;
            if (i1 - i0 != k1 - k0) return i1 - i0 < k1 - k0 ? -1 : 1;
            if (const int c = a.compare(i0, i1 - i0, b, k0, k1 - k0)) return c < 0 ? -1 : 1;
            i = i1;
            k = k1;
            continue;
        }
        if (lower(a[i]) != lower(b[k])) return lower(a[i]) < lower(b[k]) ? -1 : 1;
        ++i;
        ++k;
    }
    if (i < a.size() || k < b.size()) return i < a.size() ? 1 : -1;
    const int c = a.compare(b);
    return c < 0 ? -1 : c > 0 ? 1 : 0;
}

// Folders first whichever way it's sorted; what's alike, by name.
template <typename E>
bool before(const E& a, const E& b, Sort s) {
    if (a.folder() != b.folder()) return a.folder();
    int c = 0;
    if (s.by == SortBy::Size && !a.folder()) c = a.size < b.size ? -1 : a.size > b.size ? 1 : 0;
    if (s.by == SortBy::Date) c = a.mtime < b.mtime ? -1 : a.mtime > b.mtime ? 1 : 0;
    if (c == 0) {
        c = compareNames(a.name, b.name);
        if (s.by != SortBy::Name) return c < 0;
    }
    return s.down ? c > 0 : c < 0;
}

// Every word of `filter` is somewhere in the name.
inline bool matches(const std::string& name, const std::string& filter) {
    auto same = [](char a, char b) { return lower(a) == lower(b); };
    for (size_t at = 0; at < filter.size();) {
        const size_t end = std::min(filter.find(' ', at), filter.size());
        if (end > at && std::search(name.begin(), name.end(), filter.begin() + static_cast<long>(at), filter.begin() + static_cast<long>(end), same) == name.end()) return false;
        at = end + 1;
    }
    return true;
}

// "2026-12-16 14:05", where the computer is.
inline std::string date(int64_t when) {
    if (when <= 0) return {};
    const auto t = static_cast<std::time_t>(when);
    std::tm tm{};
    if (!::localtime_r(&t, &tm)) return {};
    char out[32];
    return std::strftime(out, sizeof(out), "%Y-%m-%d %H:%M", &tm) ? out : "";
}

}  // namespace files
