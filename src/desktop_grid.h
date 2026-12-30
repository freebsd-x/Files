#pragma once

// Where the desktop's icons go (#39): a grid down the screen's columns from the top
// left, as on Windows, each icon in the cell it was dragged to, the rest in the first
// free ones. Its order, which are in a box drawn round them, and where an arrow key goes.
// No window in here, so it can be tested by itself.

#include "xkit/file_names.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace desk {

enum class Size : uint8_t { Small, Medium, Large };

inline std::string sizeText(Size s) { return s == Size::Small ? "small" : s == Size::Large ? "large" : "medium"; }
inline Size sizeOf(const std::string& s) { return s == "small" ? Size::Small : s == "large" ? Size::Large : Size::Medium; }

struct Cell {
    int col = 0, row = 0;
    bool operator==(const Cell&) const = default;
    auto operator<=>(const Cell&) const = default;
};
struct Box {
    float x = 0, y = 0, w = 0, h = 0;
    [[nodiscard]] bool meets(const Box& o) const { return x < o.x + o.w && o.x < x + w && y < o.y + o.h && o.y < y + h; }
    [[nodiscard]] bool has(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};
// From one corner to the other, whichever way it was drawn.
inline Box between(float x0, float y0, float x1, float y1) {
    return {std::min(x0, x1), std::min(y0, y1), std::abs(x1 - x0), std::abs(y1 - y0)};
}

// The screen less the taskbar, cut into cells.
struct Grid {
    float width = 0, height = 0;          // where icons may be
    Size  size = Size::Medium;
    static constexpr float kEdge = 8.0f;  // from the screen's edges

    [[nodiscard]] float cellW() const { return size == Size::Small ? 76.0f : size == Size::Large ? 124.0f : 96.0f; }
    [[nodiscard]] float cellH() const { return size == Size::Small ? 76.0f : size == Size::Large ? 136.0f : 104.0f; }
    [[nodiscard]] float picture() const { return size == Size::Small ? 32.0f : size == Size::Large ? 72.0f : 48.0f; }
    [[nodiscard]] int cols() const { return std::max(1, static_cast<int>((width - 2 * kEdge) / cellW())); }
    [[nodiscard]] int rows() const { return std::max(1, static_cast<int>((height - 2 * kEdge) / cellH())); }
    [[nodiscard]] Box boxOf(Cell c) const { return {kEdge + c.col * cellW(), kEdge + c.row * cellH(), cellW(), cellH()}; }
    // The cell a point is in, kept on the screen.
    [[nodiscard]] Cell cellAt(float x, float y) const {
        const int col = static_cast<int>(std::floor((x - kEdge) / cellW())), row = static_cast<int>(std::floor((y - kEdge) / cellH()));
        return {std::clamp(col, 0, cols() - 1), std::clamp(row, 0, rows() - 1)};
    }
    [[nodiscard]] bool fits(Cell c) const { return c.col >= 0 && c.row >= 0 && c.col < cols() && c.row < rows(); }
    // Down each column, then the next one to the right.
    [[nodiscard]] Cell nth(int i) const { return {i / rows(), i % rows()}; }
};

// Each name's cell: the kept one if it's on the screen and not taken by one before it,
// else the first free one. More icons than cells: those left over share the last one.
inline std::vector<Cell> arrange(const std::vector<std::string>& names, const std::map<std::string, Cell>& kept, const Grid& g) {
    std::vector<Cell> out(names.size());
    std::vector<bool> placed(names.size(), false);
    std::vector<bool> taken(static_cast<size_t>(g.cols()) * static_cast<size_t>(g.rows()), false);
    auto index = [&](Cell c) { return static_cast<size_t>(c.col) * static_cast<size_t>(g.rows()) + static_cast<size_t>(c.row); };
    for (size_t i = 0; i < names.size(); ++i) {
        const auto it = kept.find(names[i]);
        if (it == kept.end() || !g.fits(it->second) || taken[index(it->second)]) continue;
        out[i] = it->second;
        taken[index(it->second)] = placed[i] = true;
    }
    int next = 0;
    const int cells = g.cols() * g.rows();
    for (size_t i = 0; i < names.size(); ++i) {
        if (placed[i]) continue;
        while (next < cells && taken[index(g.nth(next))]) ++next;
        out[i] = g.nth(std::min(next, cells - 1));
        if (next < cells) taken[index(out[i])] = true;
    }
    return out;
}

// What's kept, one icon a line: "col row name". Bad lines are left out.
inline std::map<std::string, Cell> parseKept(const std::string& text) {
    std::map<std::string, Cell> out;
    size_t at = 0;
    while (at < text.size()) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const size_t a = line.find(' '), b = a == std::string::npos ? a : line.find(' ', a + 1);
        if (b == std::string::npos || b + 1 >= line.size()) continue;
        char* stop = nullptr;
        const long col = std::strtol(line.c_str(), &stop, 10);
        if (stop != line.c_str() + a) continue;
        const long row = std::strtol(line.c_str() + a + 1, &stop, 10);
        if (stop != line.c_str() + b || col < 0 || row < 0 || col > 1000 || row > 1000) continue;
        const std::string name = line.substr(b + 1);
        if (name.find('/') != std::string::npos) continue;
        out[name] = {static_cast<int>(col), static_cast<int>(row)};
    }
    return out;
}
inline std::string keptText(const std::map<std::string, Cell>& kept) {
    std::string out;
    for (const auto& [name, c] : kept)
        if (name.find('\n') == std::string::npos) out += std::to_string(c.col) + ' ' + std::to_string(c.row) + ' ' + name + '\n';
    return out;
}

// "Sort by": folders first, then by name, date (the latest first), size (the largest
// first) or type (the ending of the name, then the name).
enum class SortBy : uint8_t { Name, Date, Size, Type };
inline std::string sortText(SortBy by) { return by == SortBy::Date ? "date" : by == SortBy::Size ? "size" : by == SortBy::Type ? "type" : "name"; }
inline SortBy sortOf(const std::string& s) { return s == "date" ? SortBy::Date : s == "size" ? SortBy::Size : s == "type" ? SortBy::Type : SortBy::Name; }
inline std::string ending(const std::string& name) {
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0) return {};
    std::string e = name.substr(dot + 1);
    for (char& ch : e) ch = static_cast<char>(files::lower(ch));
    return e;
}
template <typename E>
bool before(const E& a, const E& b, SortBy by) {
    if (a.folder() != b.folder()) return a.folder();
    if (by == SortBy::Date && a.mtime != b.mtime) return a.mtime > b.mtime;
    if (by == SortBy::Size && !a.folder() && a.size != b.size) return a.size > b.size;
    if (by == SortBy::Type) {
        const std::string ea = ending(a.name), eb = ending(b.name);
        if (ea != eb) return ea < eb;
    }
    return files::compareNames(a.name, b.name) < 0;
}

// The icons in `box` (drawn on the screen), by their cells.
inline std::vector<size_t> inBox(const std::vector<Cell>& cells, const Grid& g, const Box& box) {
    std::vector<size_t> out;
    for (size_t i = 0; i < cells.size(); ++i) {
        Box b = g.boxOf(cells[i]);
        b.x += 6; b.w -= 12; b.y += 4; b.h -= 8;            // (what's drawn, not the gap round it)
        if (b.meets(box)) out.push_back(i);
    }
    return out;
}

// An arrow key from icon `from`: the nearest icon that way, the same row or column
// first. None that way: nullopt.
enum class Way : uint8_t { Up, Down, Left, Right };
inline std::optional<size_t> step(const std::vector<Cell>& cells, size_t from, Way way) {
    if (from >= cells.size()) return cells.empty() ? std::nullopt : std::optional<size_t>(0);
    const Cell f = cells[from];
    std::optional<size_t> best;
    long best_score = 0;
    for (size_t i = 0; i < cells.size(); ++i) {
        if (i == from) continue;
        const int dc = cells[i].col - f.col, dr = cells[i].row - f.row;
        int along = 0, across = 0;
        switch (way) {
            case Way::Up:    along = -dr; across = dc; break;
            case Way::Down:  along = dr;  across = dc; break;
            case Way::Left:  along = -dc; across = dr; break;
            case Way::Right: along = dc;  across = dr; break;
        }
        if (along <= 0) continue;
        const long score = static_cast<long>(std::abs(across)) * 1000 + along;
        if (!best || score < best_score) { best = i; best_score = score; }
    }
    return best;
}

// The kind of icon a name gets, by its ending.
enum class Kind : uint8_t { Folder, Picture, Music, Video, Archive, Text, Other };
inline Kind kindOf(const std::string& name, bool folder) {
    if (folder) return Kind::Folder;
    const std::string e = ending(name);
    auto any = [&e](std::initializer_list<const char*> list) {
        return std::any_of(list.begin(), list.end(), [&e](const char* x) { return e == x; });
    };
    if (any({"png", "jpg", "jpeg", "gif", "webp", "svg", "bmp", "tif", "tiff", "heic", "heif", "avif", "jxl", "ico"})) return Kind::Picture;
    if (any({"mp3", "flac", "ogg", "opus", "wav", "m4a", "aac", "oga", "wma", "aif", "aiff", "ape", "wv", "mka"})) return Kind::Music;
    if (any({"mp4", "mkv", "webm", "mov", "avi", "m4v", "mpg", "mpeg", "m2ts", "wmv", "flv", "ogv", "3gp"})) return Kind::Video;
    if (any({"zip", "tar", "gz", "tgz", "xz", "txz", "bz2", "tbz", "7z", "zst", "rar", "iso"})) return Kind::Archive;
    if (any({"txt", "md", "log", "conf", "ini", "json", "csv", "c", "cc", "cpp", "h", "hpp", "py", "sh", "js", "ts", "css", "html", "xml", "yml", "yaml", "toml", "rs", "go", "diff", "patch"})) return Kind::Text;
    return Kind::Other;
}
// Small pictures of it are asked for: a PNG or JPEG.
inline bool hasPicture(const std::string& name) {
    const std::string e = ending(name);
    return e == "png" || e == "jpg" || e == "jpeg";
}

}  // namespace desk
