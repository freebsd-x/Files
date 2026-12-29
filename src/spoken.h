#pragma once

// What the desktop says of a job ("3 items moved.") comes in English, with its numbers and
// names in it: said again here in the desktop's language. No window in here, so it can be
// tested by itself: `tr` gives a sentence's translation, or the sentence itself.

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <string_view>

namespace files {

// The sentences that have something in them, or others after them (file_ops.cc: say, sayUndone;
// file_names.h: size). {0} and {1} in “” are names, else numbers.
inline constexpr const char* kSpoken[] = {
    "{0} item copied.", "{0} items copied.", "{0} item moved.", "{0} items moved.",
    "{0} item moved to the Trash.", "{0} items moved to the Trash.", "{0} item put back.", "{0} items put back.",
    "{0} item deleted.", "{0} items deleted.",
    "“{0}” couldn't be copied.", "“{0}” couldn't be moved.", "“{0}” couldn't be moved to the Trash.",
    "“{0}” couldn't be put back.", "“{0}” couldn't be deleted.",
    "{0} items couldn't be copied. “{1}”:", "{0} items couldn't be moved. “{1}”:", "{0} items couldn't be moved to the Trash. “{1}”:",
    "{0} items couldn't be put back. “{1}”:", "{0} items couldn't be deleted. “{1}”:",
    "Undone: it has its old name again.", "Undone: the new folder is gone.",
    "Undone: the copy is in the Trash.", "Undone: {0} copies are in the Trash.",
    "Undone: {0} item moved back.", "Undone: {0} items moved back.", "Undone: {0} item put back.", "Undone: {0} items put back.",
    "“{0}” stays as it is.", "{0} items stay as they are. “{1}”:",
    "Stopped.", "{0} byte", "{0} bytes",
};

// How much of `s` is the sentence `like`, with what's in it in `in`; 0: it isn't that one.
inline size_t begins(std::string_view s, std::string_view like, std::array<std::string_view, 2>& in) {
    size_t at = 0;
    for (;;) {
        const size_t slot = like.find('{');
        const std::string_view words = like.substr(0, slot);
        if (s.substr(at, words.size()) != words) return 0;
        at += words.size();
        if (slot == std::string_view::npos) return at == s.size() || s[at] == ' ' ? at : 0;
        const auto n = static_cast<size_t>(like[slot + 1] - '0');
        like.remove_prefix(slot + 3);
        size_t end = at;
        if (words.ends_with("“")) end = s.find(like.substr(0, like.find('{')), at);   // (there are always words after one)
        else while (end < s.size() && std::isdigit(static_cast<unsigned char>(s[end]))) ++end;
        if (end == std::string_view::npos || end == at) return 0;
        in[n] = s.substr(at, end - at);
        at = end;
    }
}

template <typename Tr>
std::string spoken(std::string_view s, Tr&& tr) {
    if (std::string whole = tr(s); whole != s) return whole;
    for (const std::string_view like : kSpoken) {
        std::array<std::string_view, 2> in;
        const size_t n = begins(s, like, in);
        if (!n) continue;
        const std::string way = tr(like);
        std::string out;
        for (size_t i = 0; i < way.size(); ++i)            // (at once: a name may have "{1}" in it)
            if (way[i] == '{' && i + 2 < way.size() && (way[i + 1] == '0' || way[i + 1] == '1') && way[i + 2] == '}') { out += in[static_cast<size_t>(way[i + 1] - '0')]; i += 2; }
            else out += way[i];
        const std::string_view rest = s.substr(std::min(n + 1, s.size()));
        return rest.empty() ? out : out + " " + spoken(rest, tr);
    }
    return std::string(s);
}

}  // namespace files
