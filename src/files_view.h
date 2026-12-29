#pragma once

// How Files shows a folder: in which order, which of it, and the words in its columns.
// No window in here, so it can be tested by itself.

#include "xkit/file_names.h"
#include <vector>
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

// A path as it was typed: "~" is home, and one that doesn't begin at the top is from `at`
// (from home, if that's no folder); "." and ".." and what's doubled are taken out. "" for nothing.
inline std::string typedPath(std::string text, const std::string& home, const std::string& at) {
    const char* blank = " \t\r\n";
    text.erase(0, std::min(text.find_first_not_of(blank), text.size()));
    text.erase(text.find_last_not_of(blank) + 1);
    if (text.empty()) return {};
    if (text == "~" || text.starts_with("~/")) text = home + text.substr(1);
    else if (text[0] != '/') text = (at.starts_with('/') ? at : home) + "/" + text;
    std::vector<std::string> parts;
    for (size_t i = 0; i < text.size();) {
        const size_t end = std::min(text.find('/', i), text.size());
        std::string part = text.substr(i, end - i);
        if (part == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!part.empty() && part != ".") parts.push_back(std::move(part));
        i = end + 1;
    }
    std::string out;
    for (const auto& part : parts) out += "/" + part;
    return out.empty() ? "/" : out;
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

}  // namespace files
