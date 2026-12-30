// The desktop's icons (#39): what's in ~/Desktop, on the wallpaper, under every window.
// Files started with "--open desktop:" (by the shell, at sign-in) draws them on a
// see-through surface of its own (kDesktopSurfaceId) that the compositor puts between
// the wallpaper and the windows, and gives the presses on the bare desktop. It does what
// a Files window does, through the same service: nothing outside the user's folders.

#include "desktop.h"
#include "desktop_grid.h"
#include "open_with.h"
#include "xkit/files_spoken.h"
#include "xkit/app_settings.h"
#include "xkit/application.h"
#include "xkit/element.h"
#include "xkit/files_client.h"
#include "xkit/menu.h"
#include "xkit/overlay.h"
#include "xkit/render_node.h"
#include "xkit/theme.h"
#include "xkit/toast.h"
#include "xkit/widget.h"
#include "xrender/image_decoder.h"
#include "shared/icons.h"
#include "shared/protocol.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace fbx::xkit;
using namespace fbx::shared;
using files::Entry;

namespace {

using Widgets = std::vector<std::shared_ptr<Widget>>;
using Clock = std::chrono::steady_clock;

// What the desktop says, in its language.
std::string inWords(std::string_view s) { return files::spoken(s, [](std::string_view t) { return fbx::xkit::tr(t); }); }

// ── The pointer, all of it ───────────────────────────────────────────────────

struct Pointer {
    std::function<void(float x, float y, XApplication::PointerButton b, uint32_t mods)> press;
    std::function<void(float x, float y)> move, release;
};
class AreaWidget : public Widget {
public:
    AreaWidget(std::shared_ptr<Widget> child, Pointer on) : child(std::move(child)), on(std::move(on)) {}
    [[nodiscard]] std::shared_ptr<Element> createElement() noexcept override;
    std::shared_ptr<Widget> child;
    Pointer on;
};
class AreaElement : public Element {
public:
    explicit AreaElement(std::shared_ptr<AreaWidget> w) { widget_ = std::move(w); renderNode_ = std::make_shared<RenderFlexColumn>(); }
    void mount(std::shared_ptr<Element> p) noexcept override {
        parent_ = p;
        renderNode_->setOwnerElement(shared_from_this());
        child_ = me().child->createElement();
        child_->mount(shared_from_this());
        renderNode_->addChild(child_->getRenderNode());
    }
    void update(std::shared_ptr<Widget> w) noexcept override { widget_ = std::move(w); }
    void unmount() noexcept override { if (child_) child_->unmount(); renderNode_->clearChildren(); parent_.reset(); }
    void onThemeChanged(const Theme& t) noexcept override { if (child_) child_->onThemeChanged(t); }
    void syncState() noexcept override { if (child_) child_->syncState(); }
    [[nodiscard]] bool handleEvent(const InputMessage& e) noexcept override {
        const auto x = static_cast<float>(e.value_a_), y = static_cast<float>(e.value_b_);
        if (e.type_ == InputEventType::MouseMove) { if (me().on.move) me().on.move(x, y); return true; }
        if (e.type_ != InputEventType::MouseButton) return false;
        const auto button = XApplication::pointerButton(e);
        if (button == XApplication::PointerButton::Middle) return false;
        if (e.char_value_ != 0) me().on.press(x, y, button, e.modifiers_ & 0xffffu);
        else if (button != XApplication::PointerButton::Right) me().on.release(x, y);
        return true;
    }
private:
    AreaWidget& me() const { return static_cast<AreaWidget&>(*widget_); }
    std::shared_ptr<Element> child_;
};
std::shared_ptr<Element> AreaWidget::createElement() noexcept {
    return std::make_shared<AreaElement>(std::static_pointer_cast<AreaWidget>(shared_from_this()));
}

std::string lastOf(const std::string& path) { return path.substr(path.rfind('/') + 1); }
std::string parentOf(const std::string& path) {
    const size_t at = path.rfind('/');
    return at == 0 || at == std::string::npos ? "/" : path.substr(0, at);
}

const char* glyph(desk::Kind k) {
    switch (k) {
        case desk::Kind::Folder:  return ICON_FOLDER;
        case desk::Kind::Picture: return ICON_PICTURE;
        case desk::Kind::Music:   return ICON_MUSIC;
        case desk::Kind::Video:   return ICON_PLAY;
        case desk::Kind::Archive: return ICON_ARCHIVE;
        case desk::Kind::Text:    return ICON_FILE;
        case desk::Kind::Other:   return ICON_FILE;
    }
    return ICON_FILE;
}
const char* kindWords(desk::Kind k) {
    switch (k) {
        case desk::Kind::Folder:  return "folder";
        case desk::Kind::Picture: return "picture";
        case desk::Kind::Music:   return "music";
        case desk::Kind::Video:   return "video";
        case desk::Kind::Archive: return "archive";
        case desk::Kind::Text:    return "text document";
        case desk::Kind::Other:   return "file";
    }
    return "file";
}

// A name in at most two lines of about `per` letters (not cut inside a letter).
std::string twoLines(const std::string& name, size_t per) {
    auto cut = [](const std::string& s, size_t n) {
        while (n > 0 && n < s.size() && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
        return n;
    };
    if (name.size() <= per) return name;
    size_t a = name.rfind(' ', per);
    if (a == std::string::npos || a < per / 2) a = cut(name, per);
    std::string first = name.substr(0, a), rest = name.substr(a == name.size() ? a : (name[a] == ' ' ? a + 1 : a));
    if (rest.size() > per) rest = rest.substr(0, cut(rest, per - 1)) + "…";
    return first + "\n" + rest;
}

// ── The desktop ──────────────────────────────────────────────────────────────

class Desktop {
public:
    // Before the sandbox: the folders, and where the icons' places are kept.
    Desktop() {
        const char* h = std::getenv("HOME");
        home_ = h && *h ? h : "/tmp";
        dir_ = home_ + "/Desktop";
        const std::string config = home_ + "/.config", ours = config + "/freebsd-x";
        (void)::mkdir(config.c_str(), 0700);
        (void)::mkdir(ours.c_str(), 0700);
        config_fd_ = ::open(ours.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        kept_ = desk::parseKept(readKept());
    }
    ~Desktop() { if (config_fd_ >= 0) ::close(config_fd_); }

    std::shared_ptr<Widget> build() {
        holder_ = std::make_shared<FlexColumn>();
        holder_->setFixedSize(grid_.width, grid_.height + kTaskbar);
        Pointer on;
        on.press = [this](float x, float y, XApplication::PointerButton b, uint32_t mods) { press(x, y, b, mods); };
        on.move = [this](float x, float y) { moved(x, y); };
        on.release = [this](float x, float y) { released(x, y); };
        return std::make_shared<AreaWidget>(holder_, std::move(on));
    }

    void start(XBusClient& bus) {
        XApplication::setOnResize([this](int w, int h) {
            grid_.width = static_cast<float>(w);
            grid_.height = std::max(100.0f, static_cast<float>(h) - kTaskbar);
            holder_->setFixedSize(static_cast<float>(w), static_cast<float>(h));
            place();
        });
        bus.OnBroadcast([this](const XBusMessage& m) {
            if (std::strncmp(m.service_name_, "com.freebsdx.Files", sizeof(m.service_name_)) != 0 ||
                m.opcode_ != static_cast<uint32_t>(FilesOpcode::Event)) return;
            FilesEvent e{};
            std::memcpy(&e, m.payload_, sizeof(e));
            e.text_[sizeof(e.text_) - 1] = '\0';
            jobEvent(e);
        });
        XApplication::setOnShortcut([this](const InputMessage& e) { return key(e); });
        XApplication::setOnDrop("", [this](float x, float y, const std::string& data) { dropped(x, y, data); });
        XApplication::setOnFrame([this] {
            const auto now = Clock::now();
            if (now - looked_ < std::chrono::seconds(2) || busy_) return;
            looked_ = now;
            look();
        });
        AppSettings::load("desk.size", [this](const std::string& v) { grid_.size = desk::sizeOf(v); place(); });
        AppSettings::load("desk.show", [this](const std::string& v) { shown_ = v != "0"; place(); });
        AppSettings::load("desk.sort", [this](const std::string& v) {
            if (desk::sortOf(v) == sort_) return;
            sort_ = desk::sortOf(v);
            again();
        });
        look();
    }

private:
    static constexpr float kTaskbar = 56.0f;          // (the compositor's kDockHeight)
    struct Picture {
        int64_t mtime = 0;
        std::vector<uint8_t> pixels;
        uint32_t w = 0, h = 0;
    };

    // ── What's there ────────────────────────────────────────────────────────

    void look() {
        busy_ = true;
        files::call(FilesOpcode::List, FilesList{0}, {dir_}, [this](files::Reply r) {
            busy_ = false;
            if (r.error == ENOENT && !made_) {                  // no Desktop folder yet: it's made
                made_ = true;
                files::call(FilesOpcode::NewFolder, {home_, "Desktop"}, [this](files::Reply) { look(); });
                return;
            }
            if (r.error) return;
            auto got = files::entries(r.data);
            std::string sig;
            for (const auto& e : got) sig += e.name + '\0' + std::to_string(e.mtime) + '\0' + std::to_string(e.size) + '\0';
            if (sig == signature_) return;
            signature_ = std::move(sig);
            const std::string current = current_ < entries_.size() ? entries_[current_].name : "";
            std::vector<std::string> picked;
            for (size_t i = 0; i < entries_.size(); ++i) if (picked_.size() > i && picked_[i]) picked.push_back(entries_[i].name);
            entries_ = std::move(got);
            std::stable_sort(entries_.begin(), entries_.end(), [this](const Entry& a, const Entry& b) { return desk::before(a, b, sort_); });
            picked_.assign(entries_.size(), false);
            current_ = pressed_ = last_click_ = kNone;    // (a press on one that was there isn't one on these)
            for (size_t i = 0; i < entries_.size(); ++i) {
                if (std::find(picked.begin(), picked.end(), entries_[i].name) != picked.end()) picked_[i] = true;
                if (entries_[i].name == current) current_ = i;
            }
            // What's gone keeps no place. (While files are being brought here, one that has
            // a place may still be on its way.)
            std::erase_if(pictures_, [this](const auto& p) { return std::none_of(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.name == p.first; }); });
            bool forgot = false;
            for (auto it = kept_.begin(); !job_ && !starting_ && it != kept_.end();) {
                const bool there = std::any_of(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.name == it->first; });
                if (there) ++it; else { it = kept_.erase(it); forgot = true; }
            }
            if (forgot) keep();
            place();
            askPictures();
            if (!then_pick_.empty()) {
                const std::string name = std::exchange(then_pick_, {});
                for (size_t i = 0; i < entries_.size(); ++i) if (entries_[i].name == name) { pickOnly(i); break; }
            }
            if (!then_rename_.empty()) {
                const std::string name = std::exchange(then_rename_, {});
                // (Not over a question that's just come: it would close without an answer.)
                for (size_t i = 0; i < entries_.size(); ++i) if (entries_[i].name == name) { pickOnly(i); if (!asked_) rename(i); break; }
            }
        });
    }
    void again() { signature_.clear(); looked_ = {}; look(); }

    // Small pictures of photos, one at a time.
    void askPictures() {
        if (asking_picture_) return;
        for (const auto& e : entries_) {
            if (e.folder() || !desk::hasPicture(e.name) || e.size > (16 << 20)) continue;
            const auto it = pictures_.find(e.name);
            if (it != pictures_.end() && it->second.mtime == e.mtime) continue;
            asking_picture_ = true;
            const std::string name = e.name;
            const int64_t mtime = e.mtime;
            files::call(FilesOpcode::Picture, {dir_ + "/" + name}, [this, name, mtime](files::Reply r) {
                asking_picture_ = false;
                Picture p{mtime, {}, 0, 0};
                if (!r.error && !r.data.empty()) small(r.data, p);
                pictures_[name] = std::move(p);            // (none: it isn't asked again until it changes)
                place();
                askPictures();
            });
            return;
        }
    }

    // A photo, decoded here (in the sandbox: never in the compositor) and made small, each
    // pixel the average of those it stands for.
    static void small(const std::string& bytes, Picture& p) {
        const auto img = fbx::xrender::ImageDecoder::decodeBytes(bytes);
        if (!img || img->width_ == 0 || img->height_ == 0 || img->pixels_.size() < size_t{img->width_} * img->height_ * 4) return;
        constexpr double kSide = 128.0;
        const double by = std::max(1.0, static_cast<double>(std::max(img->width_, img->height_)) / kSide);
        const auto w = static_cast<uint32_t>(std::max(1.0, img->width_ / by)), h = static_cast<uint32_t>(std::max(1.0, img->height_ / by));
        p.pixels.assign(size_t{w} * h * 4, 0);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const auto x0 = std::min(img->width_ - 1, static_cast<uint32_t>(x * by));
                const auto x1 = std::max(x0 + 1, std::min(img->width_, static_cast<uint32_t>((x + 1) * by)));
                const auto y0 = std::min(img->height_ - 1, static_cast<uint32_t>(y * by));
                const auto y1 = std::max(y0 + 1, std::min(img->height_, static_cast<uint32_t>((y + 1) * by)));
                uint64_t sum[4]{};
                for (uint32_t sy = y0; sy < y1; ++sy)
                    for (uint32_t sx = x0; sx < x1; ++sx)
                        for (int c = 0; c < 4; ++c) sum[c] += img->pixels_[(size_t{sy} * img->width_ + sx) * 4 + c];
                const uint64_t n = uint64_t{x1 - x0} * (y1 - y0);
                for (int c = 0; c < 4; ++c) p.pixels[(size_t{y} * w + x) * 4 + c] = static_cast<uint8_t>(sum[c] / n);
            }
        p.w = w;
        p.h = h;
    }

    // ── Drawing them ────────────────────────────────────────────────────────

    void place() {
        std::vector<std::string> names;
        for (const auto& e : entries_) names.push_back(e.name);
        cells_ = desk::arrange(names, kept_, grid_);
        picked_.resize(entries_.size(), false);
        Widgets tiles;
        if (shown_) for (size_t i = 0; i < entries_.size(); ++i) tiles.push_back(tile(i));
        if (band_) {
            auto b = std::make_shared<FlexColumn>();
            Color c = ThemeManager::getInstance().getCurrentTheme().accent;
            c.a = 0.25f;
            b->setBackgroundColor(c);
            b->setBorderRadius(2);
            b->setFixedSize(std::max(1.0f, band_->w), std::max(1.0f, band_->h));
            b->setStackAnchor(StackAnchor::TopLeft);
            b->setMargin(band_->y, 0, 0, band_->x);
            tiles.push_back(b);
        }
        holder_->clearChildren();
        auto stack = std::make_shared<StackWidget>(std::move(tiles));
        stack->setFixedSize(grid_.width, grid_.height);
        holder_->addChild(stack);
        XApplication::requestFrame();
    }

    std::shared_ptr<Widget> tile(size_t i) {
        const Entry& e = entries_[i];
        const desk::Kind kind = desk::kindOf(e.name, e.folder());
        const desk::Box box = grid_.boxOf(cells_[i]);
        const float side = grid_.picture();
        std::shared_ptr<Widget> picture;
        if (const auto it = pictures_.find(e.name); it != pictures_.end() && it->second.w) {
            auto img = std::make_shared<ImageWidget>(it->second.pixels, it->second.w, it->second.h);
            img->setFixedSize(side, side);
            img->setFitMode(ImageFitMode::Contain);
            picture = img;
        } else {
            auto g = std::make_shared<TextWidget>(glyph(kind), side * 0.8f);
            g->setColor(kind == desk::Kind::Folder ? Color{0.98f, 0.78f, 0.32f, 1.0f} : Color{0.92f, 0.94f, 0.98f, 1.0f});
            auto holder = std::make_shared<FlexColumn>(Widgets{g});
            holder->setFixedSize(side, side);
            holder->setMainAxisAlignment(MainAxisAlignment::Center);
            holder->setCrossAxisAlignment(CrossAxisAlignment::Center);
            picture = holder;
        }
        const float font = grid_.size == desk::Size::Small ? 11.0f : 12.0f;
        const size_t per = static_cast<size_t>(std::max(6.0f, (box.w - 8.0f) / (font * 0.55f)));
        // One text per line: a text draws a line break as a space.
        Widgets lines;
        const std::string two = twoLines(files::shown(e.name), per);
        for (size_t at = 0; at <= two.size();) {
            const size_t nl = std::min(two.find('\n', at), two.size());
            auto line = std::make_shared<TextWidget>(two.substr(at, nl - at), font);
            line->setColor({1.0f, 1.0f, 1.0f, cut(i) ? 0.55f : 1.0f});
            lines.push_back(line);
            at = nl + 1;
        }
        auto under = std::make_shared<FlexColumn>(lines);    // (dark under the words: any wallpaper)
        under->setCrossAxisAlignment(CrossAxisAlignment::Center);
        under->setBackgroundColor({0.0f, 0.0f, 0.0f, 0.35f});
        under->setBorderRadius(4);
        under->setPadding(2);
        auto t = std::make_shared<FlexColumn>(Widgets{picture, under});
        t->setGap(4);
        t->setPadding(4);
        t->setCrossAxisAlignment(CrossAxisAlignment::Center);
        t->setFixedSize(box.w - 6.0f, box.h - 4.0f);
        t->setBorderRadius(radius::control);
        const bool on = i < picked_.size() && picked_[i];
        if (on || i == current_) {
            Color c = ThemeManager::getInstance().getCurrentTheme().accent;
            c.a = on ? 0.38f : 0.14f;
            t->setBackgroundColor(c);
        }
        t->setStackAnchor(StackAnchor::TopLeft);
        t->setMargin(box.y + 2.0f, 0, 0, box.x + 3.0f);
        t->setAccessibilityLabel(fbx::xkit::trf(on ? "{0}, {1}, selected" : "{0}, {1}", {files::shown(e.name), fbx::xkit::tr(kindWords(kind))}));
        return t;
    }

    // ── The pointer ─────────────────────────────────────────────────────────

    // The icon at a point, if one's drawn there.
    [[nodiscard]] size_t iconAt(float x, float y) const {
        if (!shown_) return kNone;
        for (size_t i = 0; i < cells_.size(); ++i) {
            desk::Box b = grid_.boxOf(cells_[i]);
            b.x += 3; b.w -= 6; b.y += 2; b.h -= 4;
            if (b.has(x, y)) return i;
        }
        return kNone;
    }

    void press(float x, float y, XApplication::PointerButton b, uint32_t mods) {
        dropDragState();
        const size_t i = iconAt(x, y);
        const bool ctrl = mods & 2u, shift = mods & 1u;
        if (b == XApplication::PointerButton::Right) {
            if (i == kNone) { pickNone(); deskMenu(x, y); return; }
            if (!picked_[i]) pickOnly(i);
            current_ = i;
            iconMenu(i, x, y);
            return;
        }
        if (i == kNone) {
            if (!ctrl && !shift) pickNone();
            band_from_ = {x, y};
            band_ = desk::Box{x, y, 0, 0};
            band_had_ = picked_;
            return;
        }
        const auto now = Clock::now();
        if (i == last_click_ && now - last_click_at_ < std::chrono::milliseconds(450) && !ctrl && !shift) {
            last_click_ = kNone;
            open(i);
            return;
        }
        last_click_ = i;
        last_click_at_ = now;
        if (ctrl) { picked_[i] = !picked_[i]; current_ = i; place(); say(); return; }
        if (!picked_[i]) pickOnly(i); else { current_ = i; place(); }
        pressed_ = i;
        press_x_ = x;
        press_y_ = y;
    }

    void moved(float x, float y) {
        if (band_from_) {
            band_ = desk::between(band_from_->first, band_from_->second, x, y);
            std::vector<bool> now = band_had_;
            now.resize(entries_.size(), false);
            for (size_t i : desk::inBox(cells_, grid_, *band_)) now[i] = true;
            picked_ = now;
            place();
            return;
        }
        if (pressed_ == kNone || std::abs(x - press_x_) + std::abs(y - press_y_) < 8.0f) return;
        // Dragged: the compositor takes it from here, to the desktop or a Files window.
        const size_t grabbed = std::exchange(pressed_, kNone);
        std::vector<std::string> paths{pathOf(grabbed)};
        for (size_t i = 0; i < entries_.size(); ++i) if (picked_[i] && i != grabbed) paths.push_back(pathOf(i));
        grabbed_cell_ = cells_[grabbed];
        dragging_ = paths;
        files::call(FilesOpcode::Drag, FilesDrag{1}, paths, nullptr);
        XApplication::startDrag(entries_[grabbed].folder() ? "inode/directory" : "text/uri-list", paths[0]);
    }

    void released(float, float) {
        if (band_from_) {
            band_from_.reset();
            band_.reset();
            place();
            say();
        }
        pressed_ = kNone;
    }

    void dropDragState() {
        band_from_.reset();
        if (band_) { band_.reset(); place(); }
        pressed_ = kNone;
    }

    // Something let go over the desktop: icons of its own to another place, or what's
    // dragged from a Files window (asked of the service: a path an app names isn't enough).
    void dropped(float x, float y, const std::string& data) {
        dropDragState();
        const desk::Cell at = grid_.cellAt(x, y);
        const size_t on = iconAt(x, y);
        files::call(FilesOpcode::Dragged, {data}, [this, at, on, data](files::Reply r) {
            const auto paths = files::texts(r.data);
            const auto mine = std::exchange(dragging_, {});
            if (r.error || paths.empty()) {
                Toast::show("To bring files from another app, copy them there and paste them here.");
                return;
            }
            const bool changeable = r.job != 0;
            // Onto a folder (not one of those dragged): into it.
            if (on < entries_.size() && entries_[on].folder() && std::find(paths.begin(), paths.end(), pathOf(on)) == paths.end()) {
                std::vector<std::string> with{pathOf(on)};
                with.insert(with.end(), paths.begin(), paths.end());
                run(changeable ? FilesVerb::Move : FilesVerb::Copy, with);
                return;
            }
            const bool here = std::all_of(paths.begin(), paths.end(), [this](const std::string& p) { return parentOf(p) == dir_; });
            if (here && !mine.empty()) {
                // Moved on the desktop: each keeps where it was from the one held.
                const desk::Cell from = grabbed_cell_;
                std::vector<std::pair<std::string, desk::Cell>> to;
                for (const auto& p : paths) {
                    const std::string name = lastOf(p);
                    const auto it = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.name == name; });
                    if (it == entries_.end()) continue;
                    const desk::Cell was = cells_[static_cast<size_t>(it - entries_.begin())];
                    desk::Cell c{at.col + was.col - from.col, at.row + was.row - from.row};
                    c.col = std::clamp(c.col, 0, grid_.cols() - 1);
                    c.row = std::clamp(c.row, 0, grid_.rows() - 1);
                    to.emplace_back(name, c);
                }
                // Those in the way go elsewhere.
                for (auto it = kept_.begin(); it != kept_.end();) {
                    const bool moving = std::any_of(to.begin(), to.end(), [&](const auto& t) { return t.first == it->first; });
                    const bool in_way = std::any_of(to.begin(), to.end(), [&](const auto& t) { return t.second == it->second; });
                    if (!moving && in_way) it = kept_.erase(it); else ++it;
                }
                for (size_t i = 0; i < entries_.size(); ++i) {    // (one not kept, but where it was put)
                    const bool moving = std::any_of(to.begin(), to.end(), [&](const auto& t) { return t.first == entries_[i].name; });
                    if (moving || kept_.contains(entries_[i].name)) continue;
                    const bool in_way = std::any_of(to.begin(), to.end(), [&](const auto& t) { return t.second == cells_[i]; });
                    if (!in_way) kept_[entries_[i].name] = cells_[i];
                }
                for (const auto& [name, c] : to) kept_[name] = c;
                keep();
                place();
                return;
            }
            if (here) return;                                 // (from a Files window showing the desktop)
            // From elsewhere: here, where it was let go.
            for (size_t k = 0; k < paths.size(); ++k) {
                desk::Cell c{at.col, at.row + static_cast<int>(k)};
                if (!grid_.fits(c)) break;
                kept_[lastOf(paths[k])] = c;
            }
            keep();
            std::vector<std::string> with{dir_};
            with.insert(with.end(), paths.begin(), paths.end());
            run(changeable ? FilesVerb::Move : FilesVerb::Copy, with);
        });
    }

    // ── Picking ─────────────────────────────────────────────────────────────

    void pickOnly(size_t i) {
        picked_.assign(entries_.size(), false);
        if (i < picked_.size()) picked_[i] = true;
        current_ = i;
        place();
        say();
    }
    void pickNone() {
        if (std::none_of(picked_.begin(), picked_.end(), [](bool b) { return b; })) return;
        picked_.assign(entries_.size(), false);
        place();
    }
    [[nodiscard]] std::vector<size_t> picked() const {
        std::vector<size_t> out;
        if (!shown_) return out;                          // (the keys do nothing to icons that aren't seen)
        for (size_t i = 0; i < picked_.size(); ++i) if (picked_[i]) out.push_back(i);
        if (out.empty() && current_ < entries_.size()) out.push_back(current_);
        return out;
    }
    [[nodiscard]] std::string pathOf(size_t i) const { return dir_ + "/" + entries_[i].name; }
    [[nodiscard]] bool cut(size_t i) const { return std::find(cut_.begin(), cut_.end(), pathOf(i)) != cut_.end(); }

    // What a screen reader says: the one in focus, and how many are picked.
    void say() {
        const auto p = picked();
        if (p.empty()) return;
        if (p.size() == 1) {
            const Entry& e = entries_[p[0]];
            XApplication::announce(files::shown(e.name) + ", " + fbx::xkit::tr(kindWords(desk::kindOf(e.name, e.folder()))));
        } else {
            XApplication::announce(fbx::xkit::trf("{0} items selected", {std::to_string(p.size())}));
        }
    }

    // ── Doing ───────────────────────────────────────────────────────────────

    void open(size_t i) {
        if (i >= entries_.size()) return;
        const Entry& e = entries_[i];
        if (e.folder()) { openwith::launch("com.freebsdx.files", pathOf(i)); return; }
        if (e.kind == 2) { Toast::show("That isn't a file or a folder that can be opened."); return; }
        openwith::open(pathOf(i), e.name, [](const std::string& s) { Toast::show(s); });
    }

    void hold(FilesVerb verb) {
        const auto rows = picked();
        if (rows.empty()) return;
        std::vector<std::string> paths;
        for (size_t i : rows) paths.push_back(pathOf(i));
        files::call(FilesOpcode::Hold, FilesJob{verb}, paths, [this, verb, paths, n = rows.size()](files::Reply r) {
            if (r.error) { Toast::show(inWords(r.text)); return; }
            cut_ = verb == FilesVerb::Move ? paths : std::vector<std::string>{};
            place();
            const std::string what = n == 1 ? "“" + files::shown(lastOf(paths[0])) + "”" : fbx::xkit::trf("{0} items", {std::to_string(n)});
            Toast::show(fbx::xkit::trf(verb == FilesVerb::Move ? "{0} will move where you paste." : "{0} copied.", {what}));
        });
    }
    void paste() {
        files::call(FilesOpcode::Held, {}, [this](files::Reply r) {
            auto held = files::texts(r.data);
            if (r.error || held.empty() || !r.job) { Toast::show("Nothing has been copied or cut."); return; }
            held.insert(held.begin(), dir_);
            run(static_cast<FilesVerb>(r.job), held);
        });
    }
    void trash() {
        const auto rows = picked();
        std::vector<std::string> paths;
        for (size_t i : rows) paths.push_back(pathOf(i));
        if (!paths.empty()) run(FilesVerb::Trash, paths);
    }
    // Shift+Delete: gone for good, after it's asked.
    void eraseForGood() {
        std::vector<std::string> paths;
        for (size_t i : picked()) paths.push_back(pathOf(i));
        if (paths.empty()) return;
        const bool one = paths.size() == 1;
        const std::string what = one ? files::shown(paths.front().substr(paths.front().rfind('/') + 1)) : std::to_string(paths.size());
        auto says = std::make_shared<TextWidget>(fbx::xkit::trf(one ? "“{0}” is deleted for good, not moved to the Trash. This can't be undone."
                                                                    : "{0} items are deleted for good, not moved to the Trash. This can't be undone.", {what}),
                                                 textSize(TextRole::Body));
        says->setWrap(true);
        Widgets in{std::make_shared<TextWidget>(fbx::xkit::tr(one ? "Delete it for good?" : "Delete them for good?"), textSize(TextRole::Title)), says};
        in.push_back(buttons({button("Cancel", [this] { dropCard(); }),
                              button("Delete", [this, paths] { dropCard(); run(FilesVerb::Erase, paths); })}));
        card(std::move(in), std::nullopt, [] {});
    }
    void undo() { run(FilesVerb::Undo, {}); }

    // New folder, New text document: where the menu was asked for, then named.
    void make(bool folder, desk::Cell at) {
        const std::string name = folder ? fbx::xkit::tr("New folder") : fbx::xkit::tr("New Text Document") + ".txt";
        files::call(folder ? FilesOpcode::NewFolder : FilesOpcode::NewFile, {dir_, name}, [this, at](files::Reply r) {
            if (r.error) { Toast::show(inWords(r.text)); return; }
            const bool taken = std::any_of(kept_.begin(), kept_.end(), [&](const auto& k) { return k.second == at; }) ||
                               std::find(cells_.begin(), cells_.end(), at) != cells_.end();
            if (!taken) { kept_[r.text] = at; keep(); }
            then_rename_ = r.text;
            again();
        });
    }

    void run(FilesVerb verb, const std::vector<std::string>& with) {
        if (job_ || starting_) { Toast::show("Wait until what's being done is finished."); return; }
        starting_ = true;
        verb_ = verb;
        onto_desktop_ = !with.empty() && with[0] == dir_;
        files::call(FilesOpcode::Start, FilesJob{verb}, with, [this](files::Reply r) {
            starting_ = false;
            if (r.error) { Toast::show(inWords(r.text)); return; }
            job_ = r.job;
        });
    }
    void jobEvent(const FilesEvent& e) {
        if (e.job_ != job_) return;
        if (e.kind_ == FilesEventKind::Question) { question(e); return; }
        if (e.kind_ != FilesEventKind::Done) return;
        job_ = 0;
        dropCard();
        if (verb_ == FilesVerb::Move) cut_.clear();
        can_undo_ = e.folder_ != 0;
        if (e.text_[0]) Toast::show(inWords(e.text_));
        again();
    }
    void question(const FilesEvent& e) {
        auto rest = std::make_shared<CheckboxWidget>(false);
        rest->setAccessibilityLabel(fbx::xkit::tr("Do the same for the others"));
        auto answer = [this, rest, job = e.job_](uint32_t choice) {
            files::call(FilesOpcode::Answer, FilesAnswer{job, choice, rest->checked() ? 1u : 0u}, {}, nullptr);
            dropCard();
        };
        Widgets in{std::make_shared<TextWidget>(fbx::xkit::tr("That name is taken"), textSize(TextRole::Title)),
                   std::make_shared<TextWidget>(fbx::xkit::trf(onto_desktop_ ? "“{0}” is on the desktop already." : "“{0}” is there already.", {files::shown(e.text_)}), textSize(TextRole::Subtitle))};
        if (e.items_ > 1) {
            auto same = std::make_shared<FlexRow>(Widgets{rest, std::make_shared<TextWidget>(fbx::xkit::tr("Do the same for the others"), textSize(TextRole::Body))});
            same->setGap(8);
            same->setCrossAxisAlignment(CrossAxisAlignment::Center);
            in.push_back(same);
        }
        in.push_back(buttons({button("Stop", [answer] { answer(4); }), button("Skip", [answer] { answer(3); }),
                              button("Replace", [answer] { answer(1); }), button("Keep Both", [answer] { answer(2); })}));
        card(std::move(in), std::nullopt, [job = e.job_] { files::call(FilesOpcode::Answer, FilesAnswer{job, 4, 0}, {}, nullptr); }, true);
    }

    void rename(size_t i) {
        if (i >= entries_.size()) return;
        const std::string path = pathOf(i), name = entries_[i].name, was = files::shown(name);
        auto field = std::make_shared<TextInputWidget>(was);
        field->setFixedSize(260, 36);
        field->setAutofocus(true);
        field->setAccessibilityLabel(fbx::xkit::trf("New name for {0}", {was}));
        auto done = [this, field, path, name, was, cell = cells_[i]] {
            const std::string s = field->text();
            if (s.empty() || s == "." || s == ".." || s.find('/') != std::string::npos) {
                Toast::show(s.empty() ? "A name is needed." : "A name can't be “.” or “..”, or have “/” in it.");
                return;
            }
            dropCard();
            if (s == was) return;
            files::call(FilesOpcode::Rename, {path, s}, [this, name, cell](files::Reply r) {
                if (r.error) { Toast::show(inWords(r.text)); return; }
                kept_.erase(name);
                kept_[r.text] = cell;                              // (it stays where it was)
                keep();
                can_undo_ = true;
                then_pick_ = r.text;
                again();
            });
        };
        field->setOnSubmit([done](const std::string&) { XApplication::post(done); });
        const desk::Box b = grid_.boxOf(cells_[i]);
        card({std::make_shared<TextWidget>(fbx::xkit::tr("Rename"), textSize(TextRole::Subtitle)), field}, overlay::Rect{b.x, b.y, b.w, b.h}, [] {});
        XApplication::post([field] { XApplication::post([field] { field->selectAll(); }); });
    }

    void properties(size_t i) {
        if (i >= entries_.size()) return;
        const Entry& e = entries_[i];
        const desk::Kind kind = desk::kindOf(e.name, e.folder());
        auto line = [](const std::string& what, const std::string& is) {
            auto a = std::make_shared<TextWidget>(fbx::xkit::tr(what), textSize(TextRole::Body));
            a->setColor(ThemeRole::TextSecondary);
            auto w = std::make_shared<FlexColumn>(Widgets{a});
            w->setFixedSize(90, 0);
            auto r = std::make_shared<FlexRow>(Widgets{w, std::make_shared<TextWidget>(is, textSize(TextRole::Body))});
            r->setGap(8);
            return r;
        };
        std::string type = kindWords(kind);
        type[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(type[0])));
        type = fbx::xkit::tr(type);
        if (const std::string end = desk::ending(e.name); !end.empty() && !e.folder()) type += " (." + end + ")";
        Widgets in{std::make_shared<TextWidget>(files::shown(e.name), textSize(TextRole::Title)), line("Type", type), line("Location", "~/Desktop")};
        if (!e.folder()) in.push_back(line("Size", inWords(files::size(static_cast<uint64_t>(std::max<int64_t>(0, e.size))))));
        in.push_back(line("Modified", files::date(e.mtime)));
        in.push_back(buttons({button("Close", [this] { dropCard(); })}));
        const desk::Box b = grid_.boxOf(cells_[i]);
        card(std::move(in), overlay::Rect{b.x, b.y, b.w, b.h}, [] {});
    }

    // ── Menus ───────────────────────────────────────────────────────────────

    void iconMenu(size_t i, float x, float y) {
        const auto rows = picked();
        const bool one = rows.size() == 1;
        const std::string count = std::to_string(rows.size());
        const auto many = [&](const char* one_word, const char* more) { return one ? fbx::xkit::tr(one_word) : fbx::xkit::trf(more, {count}); };
        // For the file it was opened on: what's here may change while it's open, and then
        // `i` is another one's, or no one's.
        auto its = [this, name = entries_[i].name](std::function<void(size_t)> f) {
            return [this, name, f = std::move(f)] {
                for (size_t k = 0; k < entries_.size(); ++k) if (entries_[k].name == name) { f(k); return; }
                Toast::show("That isn't there any more.");
            };
        };
        std::vector<MenuItem> m;
        if (one) {
            m.push_back({"Open", its([this](size_t i) { open(i); })});
            if (!entries_[i].folder())
                m.push_back({"Open with…", its([this](size_t i) {
                    const desk::Box b = grid_.boxOf(cells_[i]);
                    openwith::show(pathOf(i), entries_[i].name, overlay::Rect{b.x, b.y, b.w, b.h}, [](const std::string& s) { Toast::show(s); });
                })});
            m.push_back(MenuItem::sep());
        }
        m.push_back({many("Cut", "Cut {0} Items"), [this] { hold(FilesVerb::Move); }});
        m.push_back({many("Copy", "Copy {0} Items"), [this] { hold(FilesVerb::Copy); }});
        if (one && entries_[i].folder()) m.push_back({"Paste into folder", its([this](size_t i) {
            files::call(FilesOpcode::Held, {}, [this, to = pathOf(i)](files::Reply r) {
                auto held = files::texts(r.data);
                if (r.error || held.empty() || !r.job) { Toast::show("Nothing has been copied or cut."); return; }
                held.insert(held.begin(), to);
                run(static_cast<FilesVerb>(r.job), held);
            });
        })});
        if (one) m.push_back({"Rename", its([this](size_t i) { rename(i); })});
        m.push_back({many("Move to Trash", "Move {0} Items to Trash"), [this] { trash(); }});
        if (one) {
            m.push_back(MenuItem::sep());
            m.push_back({"Properties", its([this](size_t i) { properties(i); })});
        }
        Menu::showAt(x, y, std::move(m));
    }

    void deskMenu(float x, float y) {
        const desk::Cell at = grid_.cellAt(x, y);
        auto tick = [](bool on, const std::string& s) { return (on ? ICON_CHECK "  " : "     ") + fbx::xkit::tr(s); };
        std::vector<MenuItem> m;
        m.push_back({tick(grid_.size == desk::Size::Large, "Large icons"), [this] { resize(desk::Size::Large); }});
        m.push_back({tick(grid_.size == desk::Size::Medium, "Medium icons"), [this] { resize(desk::Size::Medium); }});
        m.push_back({tick(grid_.size == desk::Size::Small, "Small icons"), [this] { resize(desk::Size::Small); }});
        m.push_back({tick(shown_, "Show desktop icons"), [this] {
            shown_ = !shown_;
            AppSettings::save("desk.show", shown_ ? "1" : "0");
            picked_.assign(entries_.size(), false);
            current_ = kNone;
            place();
        }});
        m.push_back(MenuItem::sep());
        m.push_back({"Sort by name", [this] { sortBy(desk::SortBy::Name); }});
        m.push_back({"Sort by size", [this] { sortBy(desk::SortBy::Size); }});
        m.push_back({"Sort by type", [this] { sortBy(desk::SortBy::Type); }});
        m.push_back({"Sort by date modified", [this] { sortBy(desk::SortBy::Date); }});
        m.push_back({"Refresh", [this] { again(); }});
        m.push_back(MenuItem::sep());
        m.push_back({"Paste", [this] { paste(); }});
        if (can_undo_) m.push_back({"Undo", [this] { undo(); }});
        m.push_back({"New folder", [this, at] { make(true, at); }});
        m.push_back({"New text document", [this, at] { make(false, at); }});
        m.push_back(MenuItem::sep());
        m.push_back({"Display settings", [] { openwith::launch("com.freebsdx.settings", "display"); }});
        m.push_back({"Personalize", [] { openwith::launch("com.freebsdx.settings", "wallpaper"); }});
        Menu::showAt(x, y, std::move(m));
    }

    void resize(desk::Size s) {
        grid_.size = s;
        AppSettings::save("desk.size", desk::sizeText(s));
        kept_.clear();                                    // (the cells aren't the same size)
        keep();
        place();
    }
    void sortBy(desk::SortBy by) {
        sort_ = by;
        AppSettings::save("desk.sort", desk::sortText(by));
        std::stable_sort(entries_.begin(), entries_.end(), [by](const Entry& a, const Entry& b) { return desk::before(a, b, by); });
        picked_.assign(entries_.size(), false);
        current_ = kNone;
        kept_.clear();                                    // all of them in that order
        keep();
        place();
    }

    // ── Keys ────────────────────────────────────────────────────────────────

    bool key(const InputMessage& e) {
        if (e.type_ != InputEventType::KeyPress || e.value_b_ == 0) return false;
        const int k = e.value_a_;
        auto& over = OverlayManager::instance();
        for (const auto& o : over.overlays()) {
            if (!o.interactive) continue;
            if (k != 1) return false;                                          // the card's or menu's
            if (card_) { const auto f = std::move(card_esc_); dropCard(); if (f) f(); }
            else over.dismissTop();
            return true;
        }
        const bool ctrl = e.modifiers_ & 2u, shift = e.modifiers_ & 1u;
        if (e.modifiers_ & 12u) return false;                                  // Alt, Super: not ours
        if (ctrl) {
            switch (k) {
                case 46: hold(FilesVerb::Copy); return true;                   // C
                case 45: hold(FilesVerb::Move); return true;                   // X
                case 47: paste(); return true;                                 // V
                case 44: if (can_undo_) undo(); return true;                   // Z
                case 30: if (shown_) picked_.assign(entries_.size(), true); place(); say(); return true;   // A
                case 49: if (shift) { make(true, firstFree()); return true; } return false;    // Shift+N
                default: return false;
            }
        }
        const auto arrow = [this](desk::Way w) {
            if (entries_.empty() || !shown_) return;
            const auto to = desk::step(cells_, current_, w);
            if (to) pickOnly(*to);
            else if (current_ >= entries_.size()) pickOnly(0);
        };
        switch (k) {
            case 103: arrow(desk::Way::Up); return true;
            case 108: arrow(desk::Way::Down); return true;
            case 105: arrow(desk::Way::Left); return true;
            case 106: arrow(desk::Way::Right); return true;
            case 28: case 96: if (const auto p = picked(); p.size() == 1) open(p[0]); else for (size_t i : p) open(i); return true;
            case 60: if (const auto p = picked(); p.size() == 1) rename(p[0]); return true;    // F2
            case 63: again(); return true;                                                     // F5
            case 111: if (shift) eraseForGood(); else trash(); return true;                    // Delete, Shift+Delete
            case 1: pickNone(); return true;                                                   // Esc
            case 127: case 68: {                                                               // Menu, Shift+F10
                if (k == 68 && !shift) return false;
                if (const auto p = picked(); !p.empty()) {
                    const desk::Box b = grid_.boxOf(cells_[p[0]]);
                    iconMenu(p[0], b.x + b.w / 2, b.y + b.h / 2);
                } else {
                    deskMenu(grid_.width / 2, grid_.height / 2);
                }
                return true;
            }
            default: return false;
        }
    }
    [[nodiscard]] desk::Cell firstFree() const {
        for (int n = 0; n < grid_.cols() * grid_.rows(); ++n)
            if (std::find(cells_.begin(), cells_.end(), grid_.nth(n)) == cells_.end()) return grid_.nth(n);
        return {0, 0};
    }

    // ── Cards ───────────────────────────────────────────────────────────────

    static std::shared_ptr<ButtonWidget> button(const std::string& s, std::function<void()> f) {
        auto b = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(fbx::xkit::tr(s), textSize(TextRole::Body)), std::move(f));
        b->setPadding(8);
        return b;
    }
    static std::shared_ptr<Widget> buttons(Widgets in) {
        auto r = std::make_shared<FlexRow>(std::move(in));
        r->setGap(8);
        r->setMainAxisAlignment(MainAxisAlignment::End);
        return r;
    }
    // Beside what it's about (`at`): centred, a card of the desktop's could be under windows.
    // A question the copying waits for `stays`: closed unanswered, it would wait for ever.
    void card(Widgets in, std::optional<overlay::Rect> at, std::function<void()> esc, bool stays = false) {
        dropCard();
        asked_ = stays;
        auto c = std::make_shared<FlexColumn>(std::move(in));
        c->setGap(10);
        c->setPadding(16);
        c->setBackgroundColor(ThemeRole::SurfaceRaised);
        c->setRaised(true);
        c->setBorderRadius(radius::card);
        c->setFixedSize(360.0f, 0);
        c->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        OverlaySpec spec;
        spec.content = c;
        if (at) { spec.anchor = *at; spec.preferred = overlay::Side::Right; }
        else spec.centered = true;
        spec.stays = stays;
        spec.on_dismiss = [this] { card_ = 0; card_esc_ = nullptr; asked_ = false; };
        card_esc_ = std::move(esc);
        card_ = OverlayManager::instance().show(std::move(spec));
        XApplication::requestFrame();
    }
    void dropCard() {
        card_esc_ = nullptr;
        if (card_) OverlayManager::instance().dismiss(std::exchange(card_, 0));
        XApplication::requestFrame();
    }

    // ── Where they're kept ──────────────────────────────────────────────────

    [[nodiscard]] std::string readKept() const {
        if (config_fd_ < 0) return {};
        const int fd = ::openat(config_fd_, "desktop-places", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return {};
        std::string out;
        char buf[4096];
        for (ssize_t n; (n = ::read(fd, buf, sizeof(buf))) > 0 && out.size() < (1u << 20);) out.append(buf, static_cast<size_t>(n));
        ::close(fd);
        return out;
    }
    void keep() const {
        if (config_fd_ < 0) return;
        const std::string text = desk::keptText(kept_);
        const int fd = ::openat(config_fd_, "desktop-places.new", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return;
        const bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
        ::close(fd);
        if (ok) (void)::renameat(config_fd_, "desktop-places.new", config_fd_, "desktop-places");
    }

    static constexpr size_t kNone = static_cast<size_t>(-1);

    std::string home_, dir_, signature_, then_rename_, then_pick_;
    int config_fd_ = -1;
    desk::Grid grid_{1920.0f, 1080.0f - kTaskbar, desk::Size::Medium};
    desk::SortBy sort_ = desk::SortBy::Name;
    bool shown_ = true, busy_ = false, made_ = false, asking_picture_ = false, can_undo_ = false, starting_ = false, onto_desktop_ = false;
    std::vector<Entry> entries_;
    std::vector<desk::Cell> cells_;
    std::vector<bool> picked_, band_had_;
    std::map<std::string, desk::Cell> kept_;
    std::map<std::string, Picture> pictures_;
    std::vector<std::string> cut_, dragging_;
    size_t current_ = kNone, pressed_ = kNone, last_click_ = kNone;
    float press_x_ = 0, press_y_ = 0;
    desk::Cell grabbed_cell_{};
    std::optional<std::pair<float, float>> band_from_;
    std::optional<desk::Box> band_;
    Clock::time_point looked_{}, last_click_at_{};
    uint32_t job_ = 0;
    FilesVerb verb_{};
    uint64_t card_ = 0;
    bool asked_ = false;                                  // it's a question the copying waits for
    std::function<void()> card_esc_;
    std::shared_ptr<FlexColumn> holder_;
};

}  // namespace

int runDesktop() {
    static Desktop desktop;                               // (what Run's callbacks hold on to)
    const auto root = desktop.build();
    // Sandboxed as the apps are: all it does goes through the Files service.
    XApplication::sandboxShell();
    return XApplication::Run(root, "/tmp/freebsdx.sock", false, true, [](XBusClient& bus) { desktop.start(bus); },
                             true, kDesktopSurfaceId);
}
