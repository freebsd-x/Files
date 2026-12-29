#pragma once

// How Files shows a folder: in which order, which of it, and the words in its columns.
// No window in here, so it can be tested by itself.

#include "xkit/file_names.h"
#include "shared/hangul_names.h"
#include <vector>
#include <utility>
#include <string_view>
#include <optional>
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

// A shared folder's address, as Windows and others write it: \\computer\folder or
// smb://computer/folder. The computer and the folder ("" if only the computer is said; what's
// further in is left out); nothing for what's no such address. With `here`, what's at the top of
// this computer: //computer/folder too, if that's nothing here.
inline std::optional<std::pair<std::string, std::string>> typedShare(std::string_view text, const std::vector<std::string>* here = nullptr) {
    while (!text.empty() && static_cast<unsigned char>(text.front()) <= ' ') text.remove_prefix(1);
    while (!text.empty() && static_cast<unsigned char>(text.back()) <= ' ') text.remove_suffix(1);
    constexpr std::string_view kScheme = "smb://";
    const bool link = text.size() > kScheme.size() && std::equal(kScheme.begin(), kScheme.end(), text.begin(), [](char a, char b) { return a == (b >= 'A' && b <= 'Z' ? b + 32 : b); });
    if (link) text.remove_prefix(kScheme.size());
    else if (text.starts_with("\\\\")) text.remove_prefix(2);
    else if (here && text.starts_with("//")) {
        text.remove_prefix(2);
        const size_t end = text.find('/');
        if (end == 0 || end == text.npos || end + 1 == text.size() || std::find(here->begin(), here->end(), text.substr(0, end)) != here->end()) return std::nullopt;
    } else return std::nullopt;
    const char* between = link ? "/" : "\\/";
    const auto part = [&] {
        const size_t end = std::min(text.find_first_of(between), text.size());
        const std::string_view one = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        return one;
    };
    std::string_view computer = part(), folder = part();
    if (const size_t user = computer.rfind('@'); link && user != computer.npos) computer.remove_prefix(user + 1);
    if (computer.empty()) return std::nullopt;
    std::string name;
    const auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (size_t i = 0; i < folder.size(); ++i) {
        const int high = link && folder[i] == '%' && i + 2 < folder.size() ? hex(folder[i + 1]) : -1, low = high >= 0 ? hex(folder[i + 2]) : -1;
        if (low >= 0) { name += static_cast<char>(high * 16 + low); i += 2; }
        else name += folder[i];
    }
    return std::pair{std::string(computer), name};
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
inline bool matches(const std::string& as_named, const std::string& typed) {
    const std::string name = fbx::shared::wholeSyllables(as_named), filter = fbx::shared::wholeSyllables(typed);   // (a Mac's names)
    auto same = [](char a, char b) { return lower(a) == lower(b); };
    for (size_t at = 0; at < filter.size();) {
        const size_t end = std::min(filter.find(' ', at), filter.size());
        if (end > at && std::search(name.begin(), name.end(), filter.begin() + static_cast<long>(at), filter.begin() + static_cast<long>(end), same) == name.end()) return false;
        at = end + 1;
    }
    return true;
}

}  // namespace files
