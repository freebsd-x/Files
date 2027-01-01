#include "desktop.h"
#include "files_view.h"
#include "xkit/files_spoken.h"
#include "open_with.h"
#include "xkit/translator.h"
#include "xkit/app_settings.h"
#include "xkit/element.h"
#include "xkit/widget.h"
#include "xkit/application.h"
#include "xkit/files_client.h"
#include "xkit/format_disk.h"
#include "xkit/clipboard.h"
#include "xkit/dialog.h"
#include "xkit/list_view.h"
#include "xkit/menu.h"
#include "xkit/overlay.h"
#include "xkit/theme.h"
#include "xkit/toast.h"
#include "xkit/open_files.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <dirent.h>
#include <strings.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include "shared/personal_data.h"
#include "shared/icons.h"

using namespace fbx::xkit;
using namespace fbx::shared;
using files::Entry;

namespace {

using Widgets = std::vector<std::shared_ptr<Widget>>;

std::string parentOf(const std::string& path) {
    const size_t at = path.rfind('/');
    return at == 0 || at == std::string::npos ? "/" : path.substr(0, at);
}
std::string lastOf(const std::string& path) { return path.substr(path.rfind('/') + 1); }
// What the desktop says, and a size, in the desktop's language.
std::string inWords(std::string_view s) { return files::spoken(s, [](std::string_view t) { return tr(t); }); }
std::string sizeText(uint64_t bytes) { return inWords(files::size(bytes)); }
std::string items(size_t n) { return trf(n == 1 ? "{0} item" : "{0} items", {std::to_string(n)}); }

// The window: one folder, the list of snapshots, or the Trash.
class Files {
public:
    static constexpr const char* kTrash = "trash:";        // (no path starts so)

    // One of those at the side.
    struct Place {
        enum Kind { Home, Folder, Trash, Snapshots, Drive, Stick, Share, AddShare } kind;
        std::string name, path;
        std::string dev{};          // a stick's: path is empty until it's opened
        std::string type{};         // and what it's formatted as (file_systems.h); a phone's: empty
        bool operator==(const Place&) const = default;
    };

    // A folder another computer shares: in the list, and open if it has a path.
    struct Share {
        std::string name, path, computer, folder, user;
        bool        kept = false;   // its password is in the keychain
        std::string address{};      // where it was found just now (Nearby)
        bool operator==(const Share&) const = default;
    };

    // Asked before the sandbox: the home folder, where its snapshots are, the time zone.
    Files() {
        ::tzset();
        const char* h = std::getenv("HOME");
        home_ = h && *h ? h : "/tmp";
        char real[PATH_MAX];
        struct statfs fs{};
        if (::realpath(home_.c_str(), real) && ::statfs(real, &fs) == 0 && std::strcmp(fs.f_fstypename, "zfs") == 0) {
            const std::string on = std::strcmp(fs.f_mntonname, "/") == 0 ? "" : fs.f_mntonname;
            snapshots_ = on + "/.zfs/snapshot";
            home_in_ = std::string(real).substr(on.size());
        }
        at_ = home_;
        if (DIR* top = ::opendir("/")) {
            while (const dirent* e = ::readdir(top)) top_.push_back(e->d_name);
            ::closedir(top);
        }
        for (const char* name : kUsual) {
            struct stat st{};
            if (::stat((home_ + "/" + name).c_str(), &st) == 0 && S_ISDIR(st.st_mode)) usual_.push_back(name);
        }
    }

    std::shared_ptr<Widget> build() {
        path_ = std::make_shared<TextInputWidget>();           // where it is, and where to go: typed in
        path_->setAccessibilityLabel(tr("Folder path"));
        path_->setFontSize(textSize(TextRole::Body));
        path_->setFixedSize(0, 34);
        path_->setFlexGrow(1.0f);
        path_->setPadding(8);
        path_->setCrossAxisAlignment(CrossAxisAlignment::Center);
        path_->setBackgroundColor(ThemeRole::Background);
        path_->setBorderRadius(radius::control);
        path_->setOnSubmit([this](const std::string& t) { goTyped(t); });
        status_ = label(tr("Loading…"), textSize(TextRole::Body), ThemeRole::TextSecondary);

        list_ = std::make_shared<ListViewWidget>();
        list_->setOnOpen([this](size_t i) { open(i); });
        list_->setOpenByDoubleClick(true);
        list_->setOnMenu([this](size_t i, float x, float y) { menu(i, x, y); });
        list_->setOnPicked([this] { showPicked(); });
        list_->setDragData([this](size_t i) -> std::optional<std::string> {
            if (i >= entries_.size() || inTrash() || snapshotList()) return std::nullopt;
            std::string path = pathOf(i);
            dragged_ = {path, pathsOf(meant(i)), changeable(), std::chrono::steady_clock::now()};
            // The one held first: told to the service, for the desktop if it's let go there (#39).
            std::erase(dragged_.paths, path);
            dragged_.paths.insert(dragged_.paths.begin(), path);
            files::call(FilesOpcode::Drag, FilesDrag{changeable() ? 1u : 0u}, dragged_.paths, nullptr);
            if (!entries_[i].folder()) return path;
            XApplication::startDrag("inode/directory", path);      // (no other app takes those)
            return std::nullopt;
        });
        XApplication::setOnDrop("", [this](float x, float y, const std::string& data) { dropped(x, y, data); });

        places_ = std::make_shared<ListViewWidget>();
        places_->setPlain(true);
        places_->setAccessibilityLabel(tr("Places"));
        places_->setOnOpen([this](size_t i) {
            if (i >= there_.size()) return;
            XApplication::requestFocus(nullptr);           // (the keys are for the folder then)
            goPlace(Place(there_[i]));
        });
        places_->setOnButton([this](size_t i) {
            if (i >= there_.size()) return;
            if (there_[i].kind == Place::Share) closeShare(there_[i].path, there_[i].name);
            else eject(there_[i].dev, there_[i].name);
        });
        places_->setOnMenu([this](size_t i, float x, float y) { placeMenu(i, x, y); });
        filter_ = std::make_shared<TextInputWidget>();
        filter_->setPlaceholder(tr("Filter"));
        filter_->setAccessibilityLabel(tr("Filter this folder by name"));
        filter_->setFontSize(textSize(TextRole::Body));
        filter_->setFixedSize(200, 34);
        filter_->setPadding(8);
        filter_->setCrossAxisAlignment(CrossAxisAlignment::Center);
        filter_->setBackgroundColor(ThemeRole::Background);   // a field, set into the bar
        filter_->setBorderRadius(radius::control);
        filter_->setOnChanged([this](const std::string&) { again(); });

        back_button_ = button(ICON_ARROW_LEFT, [this] { goAlong(Way::Back); });
        back_button_->setAccessibilityLabel(tr("Back"));
        forward_button_ = button(ICON_ARROW_RIGHT, [this] { goAlong(Way::Forward); });
        forward_button_->setAccessibilityLabel(tr("Forward"));
        up_ = button(ICON_ARROW_UP "  " + tr("Up"), [this] { up(); });
        new_folder_ = button("New Folder", [this] { newFolder(); });
        paste_ = button("Paste", [this] { paste(); });
        take_snapshot_ = button("+ Snapshot", [this] { takeSnapshot(); });
        empty_ = button("Empty Trash", [this] { emptyTrash(); });
        header_ = row({});
        picked_row_ = row({});
        picked_row_->setBackgroundColor(ThemeRole::AccentSubtle);
        picked_row_->setVisibility(false);

        job_text_ = label("", textSize(TextRole::Body), ThemeRole::Text);
        job_bar_ = std::make_shared<ProgressBarWidget>(0.0f);
        job_bar_->setFixedSize(220, 6);
        auto cancel = button("Cancel", [this] { cancelJob(); });
        job_row_ = row({job_text_, std::make_shared<Spacer>(1, 1, true), job_bar_, cancel});
        job_row_->setBackgroundColor(ThemeRole::AccentSubtle);
        job_row_->setVisibility(false);

        none_ = label(tr("(empty)"), textSize(TextRole::Subtitle), ThemeRole::TextSecondary);
        none_->setPadding(24);
        none_->setVisibility(false);
        headings_ = std::make_shared<FlexRow>();
        headings_->setCrossAxisAlignment(CrossAxisAlignment::Center);
        headings_->setBackgroundColor(ThemeRole::Surface);
        undo_ = button("Undo", [this] { undo(); });
        undo_->setVisibility(false);
        hidden_box_ = std::make_shared<CheckboxWidget>(hidden_, [this](bool on) { setHidden(on); });
        hidden_box_->setAccessibilityLabel(tr("Show hidden files"));
        auto scroll = std::make_shared<ScrollViewWidget>(list_);
        scroll->setFlexGrow(1.0f);                          // keeps the status line at the bottom
        auto footer = std::make_shared<FlexRow>(Widgets{std::make_shared<Spacer>(8, 1), status_, std::make_shared<Spacer>(1, 1, true), undo_,
                                                        hidden_box_, label(tr("Hidden files"), textSize(TextRole::Body), ThemeRole::TextSecondary), std::make_shared<Spacer>(8, 1)});
        footer->setPadding(8);
        footer->setGap(8);
        footer->setCrossAxisAlignment(CrossAxisAlignment::Center);
        footer->setBackgroundColor(ThemeRole::Surface);
        auto folder = std::make_shared<FlexColumn>();
        folder->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        folder->setFlexGrow(1.0f);
        auto side = std::make_shared<ScrollViewWidget>(places_);
        side->setBackgroundColor(ThemeRole::Surface);
        side->setFixedSize(kSide * textScale(), 0);
        auto middle = std::make_shared<FlexRow>(Widgets{side, folder});
        middle->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        middle->setFlexGrow(1.0f);
        auto root = std::make_shared<FlexColumn>();
        root->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        root->setBackgroundColor(ThemeRole::Background);
        // (What's hidden would still take its room, so it's left out. The bar for what's
        // picked is below the list: the rows stay under the pointer.)
        lay_out_ = [this, r = std::weak_ptr(root), f = std::weak_ptr(folder), middle, scroll, footer] {
            const auto all = r.lock(), in = f.lock();
            if (!all || !in) return;
            auto put = [](const std::shared_ptr<FlexColumn>& c, const Widgets& ws) {
                c->clearChildren();
                for (const auto& w : ws) if (w->isVisible()) c->addChild(w);
            };
            put(in, {headings_, none_, scroll});
            put(all, {header_, middle, picked_row_, job_row_, footer});
            XApplication::requestFrame();
        };
        showHeader();
        return root;
    }

    void start(XBusClient& bus, const std::string& folder) {
        XApplication::setTitle(tr("Files"));
        XApplication::setOnOpen([this](const std::string& path) { if (path.starts_with('/')) go(path); });
        bus.OnBroadcast([this](const XBusMessage& m) {
            if (std::strncmp(m.service_name_, "com.freebsdx.Sticks", sizeof(m.service_name_)) == 0) {
                if (m.opcode_ == static_cast<uint32_t>(StickOpcode::Changed)) { askPlaces(); format_disk::changed(); }
                return;
            }
            if (std::strncmp(m.service_name_, "com.freebsdx.Files", sizeof(m.service_name_)) != 0 ||
                m.opcode_ != static_cast<uint32_t>(FilesOpcode::Event)) return;
            FilesEvent e{};
            std::memcpy(&e, m.payload_, sizeof(e));
            e.text_[sizeof(e.text_) - 1] = '\0';
            jobEvent(e);
        });
        XApplication::setOnShortcut([this](const InputMessage& e) { return key(e); });
        XApplication::setOnFrame([this] {                   // a drive plugged in, or gone
            open_now_.say({at_.starts_with("/network/") ? "" : at_});
            fitColumns();
            keepUp();
            const auto now = std::chrono::steady_clock::now();
            if (now - asked_places_ < std::chrono::seconds(3)) return;
            asked_places_ = now;
            askPlaces();
        });
        asked_places_ = std::chrono::steady_clock::now();
        askPlaces();
        AppSettings::load("sort", [this](const std::string& v) { sort_ = files::sortOf(v); again(); });
        AppSettings::load("hidden", [this](const std::string& v) { if (v == "1") setHidden(true); });
        go(folder.starts_with('/') ? folder : home_);
    }

    // Asked to close: a copy under way isn't cut off without a word.
    void closing() {
        if (!job_) { XApplication::closeWindow(); return; }
        Dialog::confirm(tr("Stop and close?"), tr("What's being done isn't finished. What's done already stays done."), tr("Stop and Close"),
                        [] { XApplication::closeWindow(); });
    }

private:
    // ── Bits of window ───────────────────────────────────────────────────────

    static std::shared_ptr<TextWidget> label(std::string s, float size, ThemeRole c) {
        auto t = std::make_shared<TextWidget>(std::move(s), size);
        t->setColor(c);
        return t;
    }
    static std::shared_ptr<ButtonWidget> button(const std::string& s, std::function<void()> f) {
        auto b = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(tr(s), textSize(TextRole::Body)), std::move(f));   // (its words: the desktop's language)
        b->setPadding(8);
        return b;
    }
    static std::shared_ptr<FlexRow> row(Widgets in) {
        auto r = std::make_shared<FlexRow>(std::move(in));
        r->setPadding(12);
        r->setGap(8);
        r->setCrossAxisAlignment(CrossAxisAlignment::Center);
        return r;
    }
    void visible(const std::shared_ptr<Widget>& w, bool yes) {
        w->setVisibility(yes);
        if (lay_out_) lay_out_();
    }
    void say(const std::string& s) {
        said_ = inWords(s);   // (words joined with a name here come translated)
        status_->setText(fitted(said_, 12.0f, wide() - 300.0f * textScale()));
        XApplication::requestFrame();
    }
    [[nodiscard]] static float wide() {
        int w = 0, h = 0;
        XApplication::windowSize(w, h);
        return w > 0 ? static_cast<float>(w) : 1000.0f;
    }
    // As much of it, from its start, as there's room for.
    static std::string fitted(const std::string& s, float size, float room) {
        auto fits = [&](const std::string& t) { return fbx::xrender::FontManager::measureText(t, size * textScale()) <= room; };
        if (fits(s)) return s;
        std::vector<size_t> letters;
        for (size_t i = 0; i < s.size(); ++i) if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) letters.push_back(i);
        size_t lo = 0, hi = letters.size();                // the first lo letters fit
        while (hi - lo > 1) {
            const size_t mid = (lo + hi) / 2;
            (fits(s.substr(0, letters[mid]) + "…") ? lo : hi) = mid;
        }
        return letters.empty() ? s : s.substr(0, letters[lo]) + "…";
    }
    [[nodiscard]] std::string shownPath() const { return files::shown(inTrash() ? tr("Trash") : snapshotList() ? tr("Snapshots") : at_); }
    [[nodiscard]] static bool typingIn(const std::shared_ptr<TextInputWidget>& field) {
        const auto focused = XApplication::getFocusedElement();
        return focused && focused->sourceWidget() == field;
    }
    void showPath() {
        if (!typingIn(path_)) path_->setText(shownPath());     // (not over what's being typed)
    }

    // ── Where it is ──────────────────────────────────────────────────────────

    [[nodiscard]] bool inTrash() const { return at_ == kTrash; }
    [[nodiscard]] bool snapshotList() const { return !snapshots_.empty() && at_ == snapshots_; }
    [[nodiscard]] bool inSnapshot() const { return !snapshots_.empty() && at_.starts_with(snapshots_ + "/"); }
    [[nodiscard]] bool changeable() const { return !inTrash() && !snapshotList() && !inSnapshot() && !onlyLooking(); }
    // In the rest of the computer, which one who administers it may look at and not change
    // here: not the home folder, /tmp, a drive, a phone or a share.
    [[nodiscard]] bool onlyLooking() const {
        if (inTrash() || at_.empty()) return false;
        for (const std::string& ours : {home_, std::string("/tmp"), std::string("/media"), std::string("/network")})
            if (!ours.empty() && (at_ == ours || at_.starts_with(ours + "/"))) return at_ == "/media" || at_ == "/network";
        return deviceOf(at_).empty();
    }

    [[nodiscard]] std::string pathOf(size_t i) const {
        const Entry& e = entries_[i];
        if (inTrash()) return e.path;
        return (at_ == "/" ? "/" : at_ + "/") + e.name + (snapshotList() ? home_in_ : "");   // (a snapshot opens at the home folder as it was)
    }

    void showHeader() {
        header_->clearChildren();
        showPath();
        showAlong();
        Widgets w{back_button_, forward_button_, up_, path_, filter_};
        if (inTrash()) w.push_back(empty_);
        else if (snapshotList()) w.push_back(take_snapshot_);
        else if (changeable()) { w.push_back(new_folder_); w.push_back(paste_); }
        if (const StickInfo* s = stickHere()) {
            const std::string dev = s->dev_, name = s->name_;
            if (const std::string type = typeOf(*s); !type.empty()) w.push_back(label(format_disk::typeWord(type), textSize(TextRole::Body), ThemeRole::TextSecondary));
            if (s->free_) w.push_back(label(trf("{0} free", {sizeText(s->free_)}), textSize(TextRole::Body), ThemeRole::TextSecondary));   // (a phone's isn't known here)
            w.push_back(button(ICON_EJECT "  " + tr("Eject"), [this, dev, name] { eject(dev, name); }));
        }
        for (auto& c : w) header_->addChild(c);
        header_->setBackgroundColor(changeable() ? ThemeRole::Surface : ThemeRole::Background);   // (one that can't be changed: set back)
        showPlaces();
        showHeadings();
    }

    void showPlaces() {
        std::vector<Place> now{{Place::Home, "Home", home_}};
        for (const auto& u : usual_) now.push_back({Place::Folder, u, home_ + "/" + u});
        now.push_back({Place::Trash, "Trash", kTrash});
        now.push_back({Place::Snapshots, "Snapshots", snapshots_});
        for (const auto& s : sticks_) now.push_back({Place::Stick, files::shown(s.name_), s.path_, s.dev_, typeOf(s)});
        for (const auto& d : drives_)
            if (std::none_of(sticks_.begin(), sticks_.end(), [&](const StickInfo& s) { return d.path == s.path_; }))
                now.push_back({Place::Drive, trf("Drive {0}", {files::shown(d.name)}), d.path});
        for (const auto& n : shares_) {                    // (its computer too only if it takes that to tell it from another)
            const bool alone = std::count_if(shares_.begin(), shares_.end(), [&](const Share& o) { return o.folder == n.folder; }) == 1;
            now.push_back({Place::Share, files::shown(alone ? n.folder : n.name), n.path, n.name});
        }
        now.push_back({Place::AddShare, "Shared folder…", ""});
        if (now != there_) {
            there_ = std::move(now);
            static constexpr ListRow::Icon kIcons[] = {ListRow::Icon::Home, ListRow::Icon::Folder, ListRow::Icon::Trash, ListRow::Icon::Past, ListRow::Icon::Drive, ListRow::Icon::Drive, ListRow::Icon::Drive, ListRow::Icon::Folder};
            std::vector<ListRow> rows;
            for (const auto& p : there_) {
                const bool own = p.kind == Place::Stick || p.kind == Place::Share;       // (a name of its own; it may be closed)
                ListRow row{.text = own ? p.name : tr(p.name), .icon = kIcons[p.kind], .dim = own && p.path.empty(), .menu = own};
                if (p.kind == Place::Stick && !p.type.empty() && p.type != "unknown") row.detail = format_disk::typeWord(p.type);
                if (p.kind == Place::Stick || (p.kind == Place::Share && !p.path.empty())) row.button = ICON_EJECT;
                rows.push_back(std::move(row));
            }
            places_->setRows(std::move(rows));
        }
        // The innermost one that the folder is in.
        size_t in = ListViewWidget::kNone, most = 0;
        for (size_t i = 0; i < there_.size(); ++i) {
            const std::string& p = there_[i].path;
            if (p.size() > most && (at_ == p || at_.starts_with(p + "/"))) { in = i; most = p.size(); }
        }
        places_->setCurrent(in);
        XApplication::requestFrame();
    }
    void goPlace(const Place& p) {
        if (p.kind == Place::Snapshots) goSnapshots();
        else if (p.kind == Place::Stick && p.path.empty()) openStick(p.dev);
        else if (p.kind == Place::AddShare) askShare({}, "");
        else if (p.kind == Place::Share && p.path.empty()) { if (const Share* n = shareNamed(p.dev)) { if (n->kept) openShare(*n, {.how = "kept"}); else askShare(*n, ""); } }
        else go(p.path);
    }
    // Which of the usual folders there are, from the home folder's list.
    void seeUsual() {
        usual_.clear();
        for (const char* u : kUsual)
            if (std::any_of(all_.begin(), all_.end(), [u](const Entry& e) { return e.folder() && e.name == u; })) usual_.push_back(u);
    }

    // The headings, over the columns they're for.
    [[nodiscard]] files::Sort& sort() { return inTrash() ? trash_sort_ : sort_; }
    void showHeadings() {
        headings_->clearChildren();
        visible(headings_, !snapshotList());
        list_->setColumns(snapshotList() ? std::vector<ListColumn>{} : columns_);
        XApplication::requestFrame();
        if (snapshotList()) return;
        const float ts = textScale();
        auto heading = [this](const std::string& s, files::SortBy by) {
            const bool on = sort().by == by;
            auto t = label(tr(s) + (on ? sort().down ? " " ICON_SMALL_DOWN : " " ICON_SMALL_UP : ""), textSize(TextRole::Body), on ? ThemeRole::Text : ThemeRole::TextSecondary);
            auto b = std::make_shared<ButtonWidget>(t, [this, by] { sortBy(by); });
            b->setBackgroundColor(kTransparent);
            b->setPadding(8);
            b->setAccessibilityLabel(trf(!on ? "Sort by {0}" : sort().down ? "Sort by {0}, now last to first" : "Sort by {0}, now first to last", {tr(s)}));
            return b;
        };
        headings_->addChild(std::make_shared<Spacer>(40, 1));
        headings_->addChild(heading("Name", files::SortBy::Name));
        headings_->addChild(std::make_shared<Spacer>(1, 1, true));
        for (size_t i = 0; i < columns_.size(); ++i) {
            auto b = i == 0 ? heading("Size", files::SortBy::Size) : heading(inTrash() ? "Deleted" : "Modified", files::SortBy::Date);
            auto cell = std::make_shared<FlexRow>(Widgets{b});
            cell->setFixedSize(columns_[i].width * ts, 30.0f * ts);
            cell->setCrossAxisAlignment(CrossAxisAlignment::Center);
            cell->setMainAxisAlignment(columns_[i].right ? MainAxisAlignment::End : MainAxisAlignment::Start);
            headings_->addChild(cell);
        }
        headings_->addChild(std::make_shared<Spacer>(44, 1));      // (over the "⋯")
    }
    void sortBy(files::SortBy by) {
        sort() = files::clicked(sort(), by);
        if (!inTrash()) AppSettings::save("sort", files::sortText(sort_));
        showHeadings();
        again();
    }
    // As many columns as there's room for, the name first.
    void fitColumns() {
        const float w = wide();
        if (w == fitted_to_) return;
        fitted_to_ = w;
        showPath();
        say(said_);
        const float room = w / textScale() - kSide;
        std::vector<ListColumn> now;
        if (room >= 400.0f) now.push_back({90.0f, true});
        if (room >= 560.0f) now.push_back({150.0f, false});
        if (now == columns_) return;
        columns_ = std::move(now);
        showHeadings();
    }

    void setHidden(bool on) {
        if (hidden_ == on) return;
        hidden_ = on;
        hidden_box_->setChecked(on);
        AppSettings::save("hidden", on ? "1" : "0");
        reload();
    }

    // ── USB sticks and cards ─────────────────────────────────────────────────

    void askStick(StickOpcode op, const std::string& dev, std::function<void(const StickReply&)> then) {
        StickName n{};
        std::strncpy(n.dev_, dev.c_str(), sizeof(n.dev_) - 1);
        if (auto* bus = XApplication::getBus())
            bus->Call("com.freebsdx.Sticks", static_cast<uint32_t>(op), {reinterpret_cast<const uint8_t*>(&n), sizeof(n)}, [then](const XBusMessage& m) {
                StickReply r{};
                std::memcpy(&r, m.payload_, sizeof(r));
                r.path_[sizeof(r.path_) - 1] = r.text_[sizeof(r.text_) - 1] = '\0';
                then(r);
            });
    }
    void openStick(const std::string& dev) {
        say("Opening it…");
        askStick(StickOpcode::Open, dev, [this](const StickReply& r) {
            if (r.ok_) { ejected_.clear(); askPlaces(); go(r.path_); }   // (what was said of one ejected before isn't this one's)
            else say(r.text_);
        });
    }
    void eject(const std::string& dev, const std::string& name) {
        if (dev.empty()) return;
        say(trf("Ejecting {0}…", {name}));
        ++ejecting_;
        askStick(StickOpcode::Eject, dev, [this, path = at_](const StickReply& r) {
            --ejecting_;
            const bool left = std::exchange(left_, false);      // (the lists knew before this answer came)
            if (r.ok_ && (left || stickHere()) && at_ == path) go(home_, {}, r.text_);
            else if (left) leaveStick();
            else say(r.text_);
            ejected_ = r.ok_ ? r.text_ : "";
            askPlaces();
        });
    }
    // What it's formatted as; empty for a phone or a camera, which has no such thing.
    [[nodiscard]] std::string typeOf(const StickInfo& s) const {
        if (s.kind_ != static_cast<uint32_t>(StickKind::Stick) && s.kind_ != static_cast<uint32_t>(StickKind::Card)) return {};
        const auto it = stick_types_.find(s.dev_);
        return it == stick_types_.end() || it->second.empty() ? "unknown" : it->second;
    }
    void formatStick(const std::string& dev) {
        whenFree([this, dev] {
            format_disk::ask(dev, [this](const std::string& s) {
                if (stickHere()) ejected_ = s;                 // (it's closed first: that's why, not "taken out")
                say(s);
            }, [this, dev](bool ok) {
                ejected_.clear();
                askPlaces();
                if (ok) openStick(dev);
            });
        });
    }
    // The stick the folder shown is on.
    [[nodiscard]] const StickInfo* stickHere() const {
        for (const auto& s : sticks_) if (const std::string p = s.path_; !p.empty() && (at_ == p || at_.starts_with(p + "/"))) return &s;
        return nullptr;
    }
    void askSticks(uint32_t at = 0, std::vector<StickInfo> so_far = {}, std::map<std::string, std::string> types = {}) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        bus->Call("com.freebsdx.Sticks", static_cast<uint32_t>(StickOpcode::List), {reinterpret_cast<const uint8_t*>(&at), sizeof(at)},
                  [this, at, so_far = std::move(so_far), types = std::move(types)](const XBusMessage& m) mutable {
            StickPage p{};
            std::memcpy(&p, m.payload_, sizeof(p));
            if (at < p.count_) {
                p.stick_.dev_[sizeof(p.stick_.dev_) - 1] = p.stick_.name_[sizeof(p.stick_.name_) - 1] = p.stick_.path_[sizeof(p.stick_.path_) - 1] = '\0';
                p.type_[sizeof(p.type_) - 1] = '\0';
                so_far.push_back(p.stick_);
                types[p.stick_.dev_] = p.type_;
                if (at + 1 < p.count_ && at < 31) { askSticks(at + 1, std::move(so_far), std::move(types)); return; }
            }
            const bool same = std::equal(so_far.begin(), so_far.end(), sticks_.begin(), sticks_.end(),
                                         [](const StickInfo& a, const StickInfo& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; });
            if (same && types == stick_types_) return;
            const bool was = stickHere();
            sticks_ = std::move(so_far);
            stick_types_ = std::move(types);
            if (was && !stickHere()) leaveStick();
            else if (was || stickHere()) showHeader();           // (started in one: its Eject, once it's known)
            else showPlaces();
        });
    }

    // ── Folders other computers share ────────────────────────────────────────

    [[nodiscard]] const Share* shareNamed(const std::string& name) const {
        for (const auto& n : shares_) if (n.name == name) return &n;
        return nullptr;
    }
    [[nodiscard]] const Share* shareOf(const std::string& path) const {
        for (const auto& n : shares_) if (!n.path.empty() && (path == n.path || path.starts_with(n.path + "/"))) return &n;
        return nullptr;
    }
    struct Near { std::string shown, computer, address; };
    struct { int left = 0; bool wall = false; std::vector<Near> found{}; } near_;   // the last look round, or the one that's on
    std::function<void()> near_show_;
    void askShares() {
        files::call(FilesOpcode::Shares, {}, [this](files::Reply r) {
            if (r.error) return;
            const auto t = files::texts(r.data);
            std::vector<Share> now;
            for (size_t i = 0; i + 5 < t.size(); i += 6) now.push_back({t[i], t[i + 1], t[i + 2], t[i + 3], t[i + 4], t[i + 5] == "1"});
            if (now == shares_) return;
            const std::string was = shareOf(at_) ? shareOf(at_)->name : "";
            shares_ = std::move(now);
            showPlaces();
            if (!was.empty() && !shareOf(at_)) go(home_, {}, closed_ == was ? trf("{0} is closed.", {files::shown(was)}) : trf("The connection to {0} was lost.", {files::shown(was)}));
            closed_.clear();
        });
    }
    // Which one, and as whom. `it` with a name: one in the list, only its user and password.
    // `why`: what was wrong with the last try.
    void askShare(const Share& it, const std::string& why) {
        const bool known = !it.name.empty();
        auto field = [](const char* label, const std::string& text) {
            auto f = std::make_shared<TextInputWidget>(text);
            f->setPadding(8);
            f->setBackgroundColor(ThemeRole::Background);
            f->setBorderRadius(radius::control);
            f->setAccessibilityLabel(tr(label));
            f->setFixedSize(380, 40);
            return f;
        };
        auto computer = field("Computer", it.computer), folder = field("Shared folder", it.folder), user = field("User name", it.user), password = field("Password", "");
        password->setPasswordMode(true);
        auto keep = std::make_shared<CheckboxWidget>(it.kept);
        keep->setAccessibilityLabel(tr("Remember the password"));
        (!known && it.computer.empty() ? computer : !known && it.folder.empty() && why.empty() ? folder : it.user.empty() && why.empty() ? user : password)->setAutofocus(true);
        auto chosen = std::make_shared<std::pair<std::string, std::string>>(it.computer, it.address);   // (one of those nearby, and where)
        // (The whole address typed or pasted for the computer: each part in its own field.)
        auto split = [computer, folder] {
            static const std::vector<std::string> kNone;       // (a computer it is, here)
            const auto share = files::typedShare(computer->text(), &kNone);
            if (!share) return;
            computer->setText(share->first);
            if (!share->second.empty()) folder->setText(share->second);
        };
        auto done = [this, split, it, computer, folder, user, password, keep, chosen] {
            Share to = it;
            if (to.name.empty()) {
                split();
                to.computer = computer->text();
                to.folder = folder->text();
                to.address = to.computer == chosen->first ? chosen->second : "";
            }
            to.user = user->text();
            if (to.computer.empty()) { (void)XApplication::focusWidget(computer); return; }
            // (A guest has none.)
            const Password with{password->text(), keep->checked() && !to.user.empty() ? "keep" : "", {}};
            to.kept = keep->checked();
            dropCard();
            openShare(to, with);
        };
        for (const auto& f : {user, password}) f->setOnSubmit([done](const std::string&) { XApplication::post(done); });
        // (Enter goes on to what's still to be said; only Open is a guest's, or asks which folders there are.)
        computer->setOnSubmit([done, split, folder, user](const std::string&) { XApplication::post([done, split, folder, user] { split(); if (!folder->text().empty() && user->text().empty()) (void)XApplication::focusWidget(user); else if (folder->text().empty()) (void)XApplication::focusWidget(folder); else done(); }); });
        folder->setOnSubmit([done, user](const std::string& s) { XApplication::post([done, user, none = s.empty()] { if (none && user->text().empty()) (void)XApplication::focusWidget(user); else done(); }); });
        if (!known) folder->setPlaceholder(tr("Empty: choose from a list"));
        auto go = button("Open", done);
        go->setColor(ThemeManager::getInstance().getCurrentTheme().accent);
        Widgets in{std::make_shared<TextWidget>(known ? trf("Open {0}", {files::shown(it.name)}) : tr("A folder another computer shares"), textSize(TextRole::Title))};
        if (!why.empty()) {
            auto t = label(tr(why), textSize(TextRole::Body), ThemeRole::Danger);
            t->setWrap(true);
            in.push_back(t);
        }
        if (!known && it.computer.empty()) in.push_back(nearby([computer, folder, chosen](const std::string& name, const std::string& address) {
            *chosen = {name, address};
            computer->setText(name);
            (void)XApplication::focusWidget(folder);
            XApplication::requestFrame();
        }));
        const auto add = [&](const char* name, const std::shared_ptr<TextInputWidget>& f) {
            in.push_back(label(tr(name), textSize(TextRole::Body), ThemeRole::TextSecondary));
            in.push_back(f);
        };
        if (!known) { add("Computer", computer); add("Shared folder", folder); }
        add("User name", user);
        add("Password", password);
        auto remember = std::make_shared<FlexRow>(Widgets{keep, std::make_shared<TextWidget>(tr("Remember the password"), textSize(TextRole::Body))});
        remember->setGap(8);
        remember->setCrossAxisAlignment(CrossAxisAlignment::Center);
        in.push_back(remember);
        in.push_back(label(tr("Without a user name, it's opened as a guest."), textSize(TextRole::Body), ThemeRole::TextSecondary));
        in.push_back(buttons({button("Cancel", [this] { dropCard(); }), go}));
        card(std::move(in), [] {});
        typing_ = true;
    }
    // The computers nearby that share folders, as they answer: looked for once, now, in the two
    // ways there are. (A computer that answers both is one: by its address.)
    std::shared_ptr<Widget> nearby(std::function<void(const std::string&, const std::string&)> choose) {
        auto says = label(tr("Looking for computers nearby…"), textSize(TextRole::Body), ThemeRole::TextSecondary);
        says->setWrap(true);
        auto list = std::make_shared<FlexColumn>(Widgets{});
        list->setGap(2);
        list->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        auto view = std::make_shared<ScrollViewWidget>(list);
        view->setVisibility(false);
        auto all = std::make_shared<FlexColumn>(Widgets{says, view});
        all->setGap(6);
        all->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        near_show_ = [this, choose = std::move(choose), says = std::weak_ptr(says), list = std::weak_ptr(list), view = std::weak_ptr(view)] {
            const auto s = says.lock();
            const auto l = list.lock();
            const auto v = view.lock();
            if (!s || !l || !v) return;                          // (the card has gone)
            const auto& all = near_.found;
            l->clearChildren();
            for (const auto& f : all) {
                // (Two of one name: told apart by where they are.)
                const bool one = std::count_if(all.begin(), all.end(), [&](const Near& o) { return o.shown == f.shown; }) < 2;
                const std::string name = one ? f.shown : f.shown + " (" + f.address + ")";
                auto b = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(fitted(name, textSize(TextRole::Body), 390.0f * textScale()), textSize(TextRole::Body)),
                                                        [choose, f] { choose(f.computer, f.address); });
                b->setPadding(6);
                b->setAccessibilityLabel(name);
                l->addChild(b);
            }
            v->setVisibility(!all.empty());
            v->setFixedSize(0, 34.0f * textScale() * static_cast<float>(std::min<size_t>(all.size(), 3)));
            s->setText(tr(!all.empty() ? "Nearby" : near_.left > 0 ? "Looking for computers nearby…"
                          : near_.wall ? "No computers were found. The firewall is on, and may keep their answers out. You can type the name."
                                       : "No computers were found. You can type the name."));
            XApplication::requestFrame();
        };
        // (Closed and opened again before that look was over: it's still that one.)
        if (near_.left > 0) { near_show_(); return all; }
        near_ = {.left = 2};
        for (const char* way : {"bonjour", "windows"})
            files::call(FilesOpcode::Nearby, {way}, [this](files::Reply r) {
                --near_.left;
                near_.wall = near_.wall || r.job == 1;
                const auto t = files::texts(r.data);
                const size_t before = near_.found.size();
                for (size_t i = 0; !r.error && i + 2 < t.size(); i += 3)
                    if (std::none_of(near_.found.begin(), near_.found.end(), [&](const Near& o) { return o.address == t[i + 2]; })) near_.found.push_back({t[i], t[i + 1], t[i + 2]});
                if (near_show_ && (near_.found.size() != before || near_.left == 0)) near_show_();
            });
        return all;
    }
    // How a share is opened: the password typed, to be kept ("keep") or not (""), or the one
    // that is ("kept"); and the keychain's own, if that has to be unlocked first.
    struct Password { std::string text{}, how{}, keychain{}; };
    void openShare(const Share& it, const Password& with) {
        if (it.folder.empty()) { askFolders(it, with); return; }
        say(trf("Connecting to {0}…", {files::shown(it.computer)}));
        files::call(FilesOpcode::ShareOpen, {it.computer, it.folder, it.user, with.text, with.how, with.keychain, it.address}, [this, it, with](files::Reply r) {
            if (r.error == kShareKeychainNew || r.error == kShareKeychainLocked || r.error == kShareKeychainWrong) {
                say("");
                whenFree([this, it, with, e = r.error] { askKeychain(it, with, e); });
                return;
            }
            if (r.error == kShareMoved) {
                say("");
                whenFree([this, it, with, at = r.text] { askMoved(it, with, at); });
                return;
            }
            if (r.error == ENOTSUP) {                   // (what opens them isn't installed)
                say("");
                whenFree([this, it, with] { askHelper(it, with, ""); });
                return;
            }
            if (r.error) {
                say(r.text);
                whenFree([this, it, why = r.text] { askShare(it, why); });
                return;
            }
            askShares();
            go(r.text);
        });
    }
    // No folder was named: which does the computer share?
    void askFolders(const Share& it, const Password& with) {
        say(trf("Connecting to {0}…", {files::shown(it.computer)}));
        files::call(FilesOpcode::ShareFolders, {it.computer, it.user, with.text, it.address}, [this, it, with](files::Reply r) {
            if (r.error == ENOTSUP) {
                say("");
                whenFree([this, it, with] { askHelper(it, with, ""); });
                return;
            }
            const auto names = files::texts(r.data);
            const std::string why = r.error ? r.text : names.empty() ? "That computer doesn't say which folders it shares. Type the folder's name." : "";
            say(why);
            if (!why.empty()) { whenFree([this, it, why] { askShare(it, why); }); return; }
            Share at = it;
            if (!r.text.empty()) at.address = r.text;            // (found there: not looked for again)
            whenFree([this, at, with, names] { chooseFolder(at, with, names); });
        });
    }
    void chooseFolder(const Share& it, const Password& with, const std::vector<std::string>& names) {
        auto list = std::make_shared<FlexColumn>(Widgets{});
        list->setGap(2);
        list->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        std::shared_ptr<ButtonWidget> first;
        for (const auto& n : names) {
            auto b = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(fitted(files::shown(n), textSize(TextRole::Body), 390.0f * textScale()), textSize(TextRole::Body)), [this, it, with, n] {
                Share to = it;
                to.folder = n;
                dropCard();
                openShare(to, with);
            });
            b->setPadding(6);
            b->setAccessibilityLabel(files::shown(n));
            if (!first) first = b;
            list->addChild(b);
        }
        auto view = std::make_shared<ScrollViewWidget>(list);
        view->setFixedSize(0, 34.0f * textScale() * static_cast<float>(std::min<size_t>(names.size(), 7)));
        card({std::make_shared<TextWidget>(trf("Folders on {0}", {files::shown(it.computer)}), textSize(TextRole::Title)), view,
              buttons({button("Cancel", [this] { dropCard(); })})}, [] {});
        typing_ = true;                                          // (a copy that ends doesn't take it away)
        XApplication::post([first] { (void)XApplication::focusWidget(first); });
    }
    // A password for a computer that isn't surely the one at that address: asked first.
    void askMoved(const Share& it, const Password& with, const std::string& address) {
        auto go = button("Use the Password", [this, it, with, address] {
            Share to = it;
            to.address = address;
            dropCard();
            openShare(to, with);
        });
        auto says = label(trf("A computer answers at {1}, but it isn't sure that it's {0}. This may be another network, or its address has changed, and another computer can use its name. Is it the right one?", {files::shown(it.computer), address}), textSize(TextRole::Body), ThemeRole::TextSecondary);
        says->setWrap(true);
        card({std::make_shared<TextWidget>(trf("Use the password for {0} there?", {files::shown(it.computer)}), textSize(TextRole::Title)), says,
              buttons({button("Cancel", [this] { dropCard(); }), go})}, [] {});
        typing_ = true;
    }
    // What opens them is a package of its own, and a lot for something few need: got when it's
    // wanted. Then the share's opened, if nobody went elsewhere meanwhile.
    void askHelper(const Share& it, const Password& with, const std::string& why) {
        auto go = button("Install", [this, it, with] { dropCard(); getHelper(it, with, "install", at_); });
        go->setColor(ThemeManager::getInstance().getCurrentTheme().accent);
        Widgets in{std::make_shared<TextWidget>(tr("Something has to be installed first"), textSize(TextRole::Title))};
        const auto line = [&](const std::string& s, ThemeRole c) {
            auto t = label(s, textSize(TextRole::Body), c);
            t->setWrap(true);
            in.push_back(t);
        };
        if (!why.empty()) line(tr(why), ThemeRole::Danger);
        line(tr("Folders shared by Windows computers and network disks are opened with Samba, which isn't part of the desktop. The package is freebsd-x-shares; with what it needs it's about 140 MB."), ThemeRole::TextSecondary);
        in.push_back(buttons({button("Cancel", [this] { dropCard(); }), go}));
        card(std::move(in), [] {});
        typing_ = true;
    }
    void getHelper(const Share& it, const Password& with, const char* how, const std::string& from) {
        if (std::string_view(how) == "install") say("Installing freebsd-x-shares…");
        files::call(FilesOpcode::ShareHelper, {how}, [this, it, with, from](files::Reply r) {
            if (r.error == EINPROGRESS) { getHelper(it, with, "wait", from); return; }
            say("");
            // (Another question may be up by now, or a name being typed: that isn't taken away.)
            const bool free = at_ == from && !typing_ && !card_;
            if (r.error && free) askHelper(it, with, r.text);
            else if (r.error) say(r.text);
            else if (free) openShare(it, with);
            else say("Shared folders can be opened now.");
        });
    }
    // The keychain has to be unlocked first; or has no password yet, and gets one.
    void askKeychain(const Share& it, const Password& with, int why) {
        const bool fresh = why == kShareKeychainNew;
        auto field = [](const char* name) {
            auto f = std::make_shared<TextInputWidget>();
            f->setPadding(8);
            f->setBackgroundColor(ThemeRole::Background);
            f->setBorderRadius(radius::control);
            f->setAccessibilityLabel(tr(name));
            f->setFixedSize(380, 40);
            f->setPasswordMode(true);
            return f;
        };
        auto password = field("The keychain's password"), again = field("Once more");
        password->setAutofocus(true);
        auto wrong = label("", textSize(TextRole::Body), ThemeRole::Danger);
        wrong->setWrap(true);
        if (why == kShareKeychainWrong) wrong->setText(tr("That isn't the keychain's password."));
        auto done = [this, it, with, fresh, password, again, wrong] {
            if (password->text().empty()) { (void)XApplication::focusWidget(password); return; }
            if (fresh && again->text() != password->text()) {
                wrong->setText(tr(again->text().empty() ? "Type it once more, so that it's the one you meant." : "The two aren't the same."));
                (void)XApplication::focusWidget(again);
                XApplication::requestFrame();
                return;
            }
            Password now = with;
            now.keychain = password->text();
            dropCard();
            openShare(it, now);
        };
        for (const auto& f : {password, again}) f->setOnSubmit([done](const std::string&) { XApplication::post(done); });
        auto go = button(fresh ? "Set It" : "Unlock", done);
        go->setColor(ThemeManager::getInstance().getCurrentTheme().accent);
        auto what = label(tr(fresh ? "Remembered passwords are kept in the keychain, which has a password of its own. You're asked for it the first time after you log in. If it's forgotten, what's in the keychain is lost."
                                   : "Its password opens what's remembered, until you log out."), textSize(TextRole::Body), ThemeRole::TextSecondary);
        what->setWrap(true);
        Widgets in{std::make_shared<TextWidget>(tr(fresh ? "Choose a password for the keychain" : "The keychain is locked"), textSize(TextRole::Title)), what, wrong};
        in.push_back(label(tr("The keychain's password"), textSize(TextRole::Body), ThemeRole::TextSecondary));
        in.push_back(password);
        if (fresh) {
            in.push_back(label(tr("Once more"), textSize(TextRole::Body), ThemeRole::TextSecondary));
            in.push_back(again);
        }
        in.push_back(buttons({button("Cancel", [this] { dropCard(); }), button("Go On Without It", [this, it, with] {
            dropCard();
            if (with.how == "kept") askShare(it, "");      // (it's typed, this time)
            else openShare(it, {with.text, "", {}});
        }), go}));
        card(std::move(in), [] {});
        typing_ = true;
    }
    void closeShare(const std::string& path, const std::string& name) {
        if (path.empty()) return;
        closed_ = shareOf(path) ? shareOf(path)->name : "";
        files::call(FilesOpcode::ShareClose, {path}, [this, name](files::Reply r) {
            say(r.error ? r.text : trf("{0} is closed.", {name}));
            askShares();
        });
    }
    void placeMenu(size_t i, float x, float y) {
        if (i >= there_.size()) return;
        const Place p = there_[i];
        if (p.kind == Place::Stick) {
            std::vector<MenuItem> m;
            m.push_back({tr("Open"), [this, p] { goPlace(p); }});
            m.push_back({tr("Eject"), [this, p] { eject(p.dev, p.name); }});
            if (!p.type.empty()) {                             // (not a phone or a camera)
                m.push_back(MenuItem::sep());
                m.push_back({tr("Format…"), [this, p] { formatStick(p.dev); }});
            }
            Menu::showAt(x, y, std::move(m));
            return;
        }
        if (p.kind != Place::Share) return;
        const Share* n = shareNamed(p.dev);
        if (!n) return;
        std::vector<MenuItem> m;
        m.push_back({tr("Open"), [this, p] { goPlace(p); }});
        if (!p.path.empty()) m.push_back({tr("Close"), [this, p] { closeShare(p.path, p.name); }});
        m.push_back(MenuItem::sep());
        if (n->kept) m.push_back({tr("Forget its password"), [this, it = *n] {
            files::call(FilesOpcode::ShareForget, {it.computer, it.folder, "password"}, [this, it](files::Reply r) {
                say(r.error ? r.text : trf("The password for {0} is forgotten.", {files::shown(it.name)}));
                askShares();
            });
        }});
        m.push_back({tr("Remove from the list"), [this, it = *n] {
            closed_ = it.name;
            files::call(FilesOpcode::ShareForget, {it.computer, it.folder}, [this, it](files::Reply r) {
                say(r.error ? r.text : trf("{0} isn't in the list any more. Nothing in it was changed.", {files::shown(it.name)}));
                askShares();
            });
        }});
        Menu::showAt(x, y, std::move(m));
    }

    // The stick that's open was taken out. (Both lists may notice.) While one is being
    // ejected the answer to that says why it's gone.
    void leaveStick() {
        if (ejecting_ > 0) { left_ = true; return; }
        if (leaving_.empty()) leaving_ = ejected_.empty() ? tr("It was taken out.") : ejected_;
        ejected_.clear();
        go(home_, {}, leaving_);
    }

    void askPlaces() {
        askSticks();
        askShares();
        files::call(FilesOpcode::Places, {}, [this](files::Reply r) {
            if (r.error) return;
            const auto t = files::texts(r.data);
            std::vector<Drive> now;
            for (size_t i = 0; i + 2 < t.size(); i += 3) now.push_back({t[i], t[i + 1]});
            if (now == drives_) return;
            const auto gone = [&](const std::string& at) {
                auto in = [&](const std::vector<Drive>& v) {
                    return std::any_of(v.begin(), v.end(), [&](const Drive& d) { return at == d.path || at.starts_with(d.path + "/"); });
                };
                return in(drives_) && !in(now);
            };
            const bool lost = gone(at_), stick = stickHere();
            drives_ = std::move(now);
            showPlaces();
            if (lost && stick) leaveStick();
            else if (lost && leaving_.empty() && !left_) go(home_, {}, "That drive isn't there any more.");
        });
    }

    enum class Way { New, Back, Forward, Typed };
    struct Been { std::string path, on; };      // a folder, and the name the keys were on in it

    // Where it was before (Alt+Left), and from there on again (Alt+Right).
    void goAlong(Way way) {
        const auto& from = way == Way::Back ? back_ : forward_;
        if (!from.empty()) go(from.back().path, from.back().on, {}, way);
    }
    void showAlong() {
        back_button_->setEnabled(!back_.empty());
        forward_button_->setEnabled(!forward_.empty());
    }
    void remember(Way way, Been left) {
        constexpr size_t kMost = 100;
        if (way == Way::Back) back_.pop_back();
        else if (way == Way::Forward) forward_.pop_back();
        else forward_.clear();
        auto& to = way == Way::Back ? forward_ : back_;
        to.push_back(std::move(left));
        if (to.size() > kMost) to.erase(to.begin());
    }

    // Another computer's folder, by its address: gone to if it's open, else asked as whom.
    void goShare(const std::string& computer, const std::string& folder) {
        const auto same = [](const std::string& a, const std::string& b) { return a.size() == b.size() && strcasecmp(a.c_str(), b.c_str()) == 0; };
        showPath();
        for (const auto& s : shares_)
            if (same(s.computer, computer) && same(s.folder, folder)) {
                if (s.path.empty()) askShare(s, "");
                else go(s.path);
                return;
            }
        Share to;
        to.computer = computer;
        to.folder = folder;
        askShare(to, "");
    }

    // What was typed for a path: gone to. A file's: its folder, with the file in sight.
    void goTyped(const std::string& text) {
        XApplication::requestFocus(nullptr);
        if (text == shownPath()) { reload(); return; }
        if (const auto share = files::typedShare(text, &top_)) { goShare(share->first, share->second); return; }
        const std::string path = text == tr("Trash") ? kTrash : files::typedPath(text, home_, at_);
        if (path.empty()) showPath();
        else go(path, {}, {}, Way::Typed);
    }

    // Shows `path`; `show`: the name to have in sight, as the one the keys are on.
    void go(const std::string& path, const std::string& show = {}, const std::string& note = {}, Way way = Way::New) {
        const uint32_t n = ++asked_;
        if (note.empty()) say("Loading…");
        if (path != at_) filter_->setText("");
        auto got = [this, n, path, show, note, way](files::Reply r) {
            if (n != asked_) return;                        // somewhere else was asked for since
            leaving_.clear();
            if (r.error) {
                if (way == Way::Typed && r.error == ENOTDIR && path != "/") { go(parentOf(path), lastOf(path), {}, way); return; }
                if (way == Way::Typed) (void)XApplication::focusWidget(path_);   // (to be put right)
                const char* none = way == Way::Typed && r.error == ENOENT ? "There's no folder or file at that path." : nullptr;
                if (auto& gone = way == Way::Back ? back_ : forward_; (way == Way::Back || way == Way::Forward) && !gone.empty()) { gone.pop_back(); showAlong(); }   // (the next time: the one before it)
                say(none ? none : r.text);
                return;
            }
            const bool same = path == at_;
            const size_t was = list_->current();
            const std::string current = same && was < entries_.size() ? entries_[was].name : "";
            if (!same && been_) remember(way, {at_, was < entries_.size() ? entries_[was].name : ""});
            been_ = true;
            at_ = path;
            all_ = files::entries(r.data);
            if (path == home_) seeUsual();
            // (What's to be shown isn't left out.)
            if (!show.empty() && !files::matches(show, filter_->text())) filter_->setText("");
            arrange();
            fill(show.empty() ? current : show, !show.empty(), same);
            showHeader();
            counted_ = note.empty() ? count() : note;
            say(counted_);
        };
        if (path == kTrash) files::call(FilesOpcode::ListTrash, {}, got);
        else files::call(FilesOpcode::List, FilesList{hidden_ ? 1u : 0u}, {path}, got);
    }
    void reload(const std::string& show = {}, const std::string& note = {}) { go(at_, show, note); }

    // The folder shown, looked at now and then: what other programs and computers put in it or
    // take out is seen without F5. Not a phone's (it's slow, and busy then), and one that takes
    // long to read less often.
    void keepUp() {
        using namespace std::chrono_literals;
        const auto now = std::chrono::steady_clock::now();
        if (looking_ || !been_ || now - looked_ < look_wait_ || inUse() || snapshotList()) return;
        if (const auto* s = stickHere(); s && s->kind_ != static_cast<uint32_t>(StickKind::Stick) && s->kind_ != static_cast<uint32_t>(StickKind::Card)) return;
        looking_ = true;
        looked_ = now;
        auto got = [this, n = asked_, path = at_, now](files::Reply r) {
            looking_ = false;
            const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - now);
            look_wait_ = std::clamp<std::chrono::milliseconds>(took * 20, path.starts_with("/network/") ? 5000ms : 2000ms, 60000ms);
            if (r.error || n != asked_ || path != at_ || inUse()) return;     // (the next time)
            auto all = files::entries(r.data);
            if (std::equal(all.begin(), all.end(), all_.begin(), all_.end(), [](const Entry& a, const Entry& b) {
                    return a.name == b.name && a.size == b.size && a.mtime == b.mtime && a.kind == b.kind && a.origin == b.origin; })) return;
            const std::string said = said_ == inWords(counted_) ? "" : said_;  // (a message stays)
            all_ = std::move(all);
            again(true);
            say(said.empty() ? counted_ : said);
        };
        if (at_ == kTrash) files::call(FilesOpcode::ListTrash, {}, got);
        else files::call(FilesOpcode::List, FilesList{hidden_ ? 1u : 0u}, {at_}, got);
    }
    // Something's being done with the rows as they are.
    [[nodiscard]] bool inUse() const {
        return job_ || card_ || XApplication::getPointerCapture() || !OverlayManager::instance().empty();
    }

    // Of all there is, what the filter lets through, as it's sorted.
    void arrange() {
        entries_.clear();
        for (const auto& e : all_) if (files::matches(e.name, filter_->text())) entries_.push_back(e);
        std::stable_sort(entries_.begin(), entries_.end(), [s = snapshotList() ? files::Sort{} : sort()](const Entry& a, const Entry& b) { return files::before(a, b, s); });
    }
    // The same folder, sorted or filtered otherwise: what's picked and still in sight stays so.
    void again(bool same = false) {
        std::vector<std::string> picked = pathsOf(list_->pickedRows());
        std::sort(picked.begin(), picked.end());
        const std::string current = list_->current() < entries_.size() ? entries_[list_->current()].name : "";
        arrange();
        fill(current, false, same);
        if (!picked.empty())
            for (size_t i = 0; i < entries_.size(); ++i)
                if (std::binary_search(picked.begin(), picked.end(), pathOf(i))) list_->pick(i, true);
        counted_ = count();
        if (!same && !list_->pickedCount()) say(counted_);
    }

    void fill(const std::string& current, bool in_sight, bool same) {
        std::vector<ListRow> rows;
        rows.reserve(entries_.size());
        size_t at = ListViewWidget::kNone;
        for (size_t i = 0; i < entries_.size(); ++i) {
            const Entry& e = entries_[i];
            ListRow r{files::shown(e.name), e.folder() || snapshotList() ? ListRow::Icon::Folder : ListRow::Icon::File, {}, false};
            if (!snapshotList()) r.cells = {e.kind == 0 ? sizeText(static_cast<uint64_t>(std::max<int64_t>(0, e.size))) : "", files::date(e.mtime)};
            if (inTrash() && !e.origin.empty()) r.detail = trf("from {0}", {files::shown(tilde(parentOf(e.origin)))});
            r.dim = std::find(cut_.begin(), cut_.end(), pathOf(i)) != cut_.end();
            if (!current.empty() && e.name == current) at = i;
            rows.push_back(std::move(r));
        }
        list_->setRows(std::move(rows));
        if (at != ListViewWidget::kNone && in_sight) list_->show(at);
        else if (at != ListViewWidget::kNone) list_->setCurrent(at);
        if (!same && !(in_sight && at != ListViewWidget::kNone)) list_->showTop();
        none_->setText(tr(!all_.empty() ? "(nothing has that in its name)" : snapshotList() ? "(no snapshots)" : inTrash() ? "(nothing in the Trash)" : "(empty)"));
        visible(none_, entries_.empty());
        showPicked();
    }

    [[nodiscard]] std::string tilde(const std::string& p) const {
        return p == home_ ? "~" : p.starts_with(home_ + "/") ? "~" + p.substr(home_.size()) : p;
    }
    [[nodiscard]] std::string count() const {
        if (entries_.size() != all_.size()) return trf("{0} of {1}", {std::to_string(entries_.size()), items(all_.size())});
        return snapshotList() ? trf(entries_.size() == 1 ? "{0} snapshot" : "{0} snapshots", {std::to_string(entries_.size())}) : items(entries_.size());
    }

    void up() {
        if (inTrash() || snapshotList()) { go(home_); return; }
        // Out of a snapshot's home folder to the list of them.
        if (inSnapshot() && at_.size() == at_.find('/', snapshots_.size() + 1) + home_in_.size()) { go(snapshots_); return; }
        const std::string parent = parentOf(at_);
        if (parent != at_) go(parent, lastOf(at_));
    }

    void goSnapshots() {
        if (snapshots_.empty()) say("Your home folder isn't on ZFS, so it has no snapshots.");
        else go(snapshots_);
    }

    void takeSnapshot() {
        say("Taking a snapshot…");
        ZfsActionRequest req{};
        std::strncpy(req.path_, home_.c_str(), sizeof(req.path_) - 1);
        XApplication::getBus()->Call("com.freebsdx.Portal", static_cast<uint32_t>(PortalOpcode::ZfsSnapshot),
                                     {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, [this](const XBusMessage& resp) {
            ZfsActionResponse ar{};
            std::memcpy(&ar, resp.payload_, sizeof(ar));
            ar.message_[sizeof(ar.message_) - 1] = '\0';
            say(ar.message_);
            if (ar.success_ && snapshotList()) reload({}, ar.message_);   // show it in the list
        });
    }

    // ── Opening ──────────────────────────────────────────────────────────────

    void open(size_t i) {
        if (i >= entries_.size()) return;
        if (inTrash()) { say("Put it back to open it."); return; }
        if (entries_[i].folder() || snapshotList()) { go(pathOf(i)); return; }
        if (entries_[i].kind == 2) { say("That isn't a file or a folder that can be opened."); return; }

        const std::string path = pathOf(i), name = entries_[i].name;
        // On a phone, a camera or a share: a copy here is opened (and changes to it stay here).
        if (const std::string from = deviceOf(at_); !from.empty()) {
            say(trf("Getting {0} from {1}…", {name, from}));
            files::call(FilesOpcode::Fetch, {path}, [this, name, device = from](files::Reply r) {
                const auto got = files::texts(r.data);
                if (r.error || got.empty()) { say(r.text.empty() ? "It couldn't be got from there." : r.text); return; }
                openWith(got.front(), name);
                if (got.size() > 1 && !got[1].empty())
                    Dialog::alert(tr("Your earlier copy is in Downloads"), trf("“{0}” was opened before and may have been changed here, so that copy was kept, as “{1}”.",
                                  {files::shown(name), files::shown(got[1].substr(got[1].rfind('/') + 1))}));
                else say(trf("This is a copy. Changes to it don't go to {0}.", {device}));
            });
            return;
        }
        openWith(path, name);
    }
    void openWith(const std::string& path, const std::string& name) {
        // Which app is for it: by the end of its name.
        MimeQueryRequest q{};
        const std::string end = name.size() < sizeof(q.path_) ? name : name.substr(name.size() - (sizeof(q.path_) - 1));
        std::memcpy(q.path_, end.data(), end.size());
        q.is_path_ = 1;
        XApplication::getBus()->Call("com.freebsdx.MIME", static_cast<uint32_t>(MimeOpcode::QueryHandler),
                                     {reinterpret_cast<const uint8_t*>(&q), sizeof(q)}, [this, path](const XBusMessage& resp) {
            MimeHandlerList list{};
            std::memcpy(&list, resp.payload_, sizeof(list));
            if (list.count_ == 0) { say("No app can open this file type."); return; }
            // The shell starts it, with the file. A path too long for the message goes beside it.
            ShellLaunchRequest launch{};
            std::strncpy(launch.app_id_, list.handler_.app_id_, sizeof(launch.app_id_) - 1);
            std::optional<fbx::xserver::UniqueFd> beside;
            if (path.size() < sizeof(launch.file_path_)) std::memcpy(launch.file_path_, path.data(), path.size());
            else beside = files::memory({path});
            XApplication::getBus()->Call("com.freebsdx.Shell", static_cast<uint32_t>(ShellOpcode::LaunchWithFile),
                                         {reinterpret_cast<const uint8_t*>(&launch), sizeof(launch)}, nullptr, std::move(beside));
            say(trf("Opening with {0}…", {tr(list.handler_.app_name_)}));
        });
    }

    // ── What's picked, and what to do with it ────────────────────────────────

    // What a menu or a key is for: those picked, if `i` is one of them (or no row is
    // meant); else that one.
    [[nodiscard]] std::vector<size_t> meant(size_t i) const {
        if (list_->pickedCount() && (i == ListViewWidget::kNone || list_->picked(i))) return list_->pickedRows();
        if (i == ListViewWidget::kNone) i = list_->current();
        return i < entries_.size() ? std::vector<size_t>{i} : std::vector<size_t>{};
    }
    [[nodiscard]] std::vector<std::string> pathsOf(const std::vector<size_t>& rows) const {
        std::vector<std::string> out;
        for (const size_t i : rows) out.push_back(pathOf(i));
        return out;
    }

    void showPicked() {
        const size_t n = list_->pickedCount();
        visible(picked_row_, n > 0);
        picked_row_->clearChildren();
        XApplication::requestFrame();
        if (!n) { if (!counted_.empty()) say(counted_); return; }
        Widgets w{label(trf("{0} selected", {std::to_string(n)}), textSize(TextRole::Subtitle), ThemeRole::Text), std::make_shared<Spacer>(1, 1, true)};
        const size_t none = ListViewWidget::kNone;
        if (inTrash()) {
            w.push_back(button("Put Back", [this] { putBack(meant(none)); }));
        } else if (!snapshotList()) {
            w.push_back(button("Copy", [this] { hold(FilesVerb::Copy, meant(none)); }));
            if (changeable()) {
                w.push_back(button("Cut", [this] { hold(FilesVerb::Move, meant(none)); }));
                w.push_back(button("Move to Trash", [this] { trash(meant(none)); }));
            }
        }
        w.push_back(button("Done", [this] { list_->pickNone(); }));
        for (auto& c : w) picked_row_->addChild(c);
        say(n == 1 ? files::shown(entries_[list_->pickedRows()[0]].name) : "Click others to add them. Esc ends this.");
    }

    void menu(size_t i, float x, float y) {
        if (i >= entries_.size()) return;
        const auto rows = meant(i);
        const bool one = rows.size() == 1;
        const std::string count = std::to_string(rows.size());
        const auto many = [&](const char* one_word, const char* more) { return one ? tr(one_word) : trf(more, {count}); };
        // For the files it was opened on: the list may change while it's open (a copy ends),
        // and then these rows are others'.
        auto its = [this, paths = pathsOf(rows)](std::function<void(const std::vector<size_t>&)> f) {
            return [this, paths, f = std::move(f)] {
                std::vector<size_t> now;
                for (const auto& p : paths)
                    for (size_t k = 0; k < entries_.size(); ++k) if (pathOf(k) == p) { now.push_back(k); break; }
                if (now.size() == paths.size()) f(now);
                else say(paths.size() == 1 ? "That isn't there any more." : "Some of those aren't there any more.");
            };
        };
        using Rows = std::vector<size_t>;
        std::vector<MenuItem> m;
        if (one && !inTrash()) m.push_back({tr("Open"), its([this](const Rows& r) { open(r[0]); })});
        if (one && !inTrash() && !snapshotList() && !entries_[i].folder() && entries_[i].kind != 2)
            m.push_back({tr("Open with…"), its([this](const Rows& r) {
                openwith::show(pathOf(r[0]), entries_[r[0]].name, std::nullopt, [this](const std::string& s) { say(s); });
            })});
        if (!list_->picked(i)) m.push_back({tr("Select"), its([this](const Rows& r) { list_->pick(r[0], true); })});
        if (inTrash()) {
            m.push_back({many("Put Back", "Put Back {0} Items"), its([this](const Rows& r) { putBack(r); })});
        } else if (!snapshotList()) {
            m.push_back(MenuItem::sep());
            m.push_back({many("Copy", "Copy {0} Items"), its([this](const Rows& r) { hold(FilesVerb::Copy, r); })});
            if (changeable()) {
                m.push_back({many("Cut", "Cut {0} Items"), its([this](const Rows& r) { hold(FilesVerb::Move, r); })});
                if (one) m.push_back({tr("Rename…"), its([this](const Rows& r) { rename(r[0]); })});
                m.push_back({many("Compress", "Compress {0} Items"), its([this](const Rows& r) { compress(r); })});
                if (one && files::isArchive(entries_[i].name) && !entries_[i].folder())
                    m.push_back({"Extract Here", [this, p = pathOf(i)] { extract(p, ""); }});
            }
            if (one && changeable() && entries_[i].folder() && shareable(pathOf(i)))
                m.push_back({tr("Share…"), its([this](const Rows& r) { askSharing(pathOf(r[0]), entries_[r[0]].name); })});
            if (one) m.push_back({"Copy path", [p = pathOf(i)] {
                Clipboard::setString(*XApplication::getBus(), p);
                Toast::show("Copied path");
            }});
            if (changeable()) {
                m.push_back(MenuItem::sep());
                m.push_back({many("Move to Trash", "Move {0} Items to Trash"), its([this](const Rows& r) { trash(r); })});
            }
        }
        Menu::showAt(x, y, std::move(m));
    }

    void hold(FilesVerb verb, const std::vector<size_t>& rows) {
        if (rows.empty() || snapshotList() || inTrash() || (verb == FilesVerb::Move && !changeable())) return;
        const auto paths = pathsOf(rows);
        const std::string what = rows.size() == 1 ? "“" + files::shown(entries_[rows[0]].name) + "”" : items(rows.size());
        files::call(FilesOpcode::Hold, FilesJob{verb}, paths, [this, verb, paths, what](files::Reply r) {
            if (r.error) { say(r.text); return; }
            cut_ = verb == FilesVerb::Move ? paths : std::vector<std::string>{};
            for (size_t i = 0; i < entries_.size(); ++i) list_->setDim(i, std::find(cut_.begin(), cut_.end(), pathOf(i)) != cut_.end());
            list_->pickNone();
            say(trf(verb == FilesVerb::Move ? "{0} will move where you paste." : "{0} copied. Paste to put a copy somewhere.", {what}));
        });
    }

    void paste() {
        if (!changeable()) return;
        files::call(FilesOpcode::Held, {}, [this, to = at_](files::Reply r) {
            auto held = files::texts(r.data);
            if (r.error || held.empty() || !r.job) { say("Nothing has been copied or cut."); return; }
            held.insert(held.begin(), to);
            run(static_cast<FilesVerb>(r.job), held);
        });
    }

    void trash(const std::vector<size_t>& rows) {
        if (inTrash()) { say("“Empty Trash” deletes what's here for good."); return; }
        if (rows.empty() || !changeable()) return;
        if (const std::string on = deviceOf(at_); !on.empty()) { deleteFromDevice(pathsOf(rows), on); return; }
        run(FilesVerb::Trash, pathsOf(rows));
    }
    // Shift+Delete: gone for good, after it's asked (in the Trash: from there).
    void eraseForGood(const std::vector<size_t>& rows) {
        if (rows.empty() || snapshotList() || inSnapshot()) return;
        const auto paths = pathsOf(rows);
        const bool one = paths.size() == 1;
        const std::string what = one ? files::shown(paths.front().substr(paths.front().rfind('/') + 1)) : std::to_string(paths.size());
        if (!inTrash() && !changeable()) return;
        if (const std::string on = inTrash() ? "" : deviceOf(at_); !on.empty()) { deleteFromDevice(paths, on); return; }
        const char* says = inTrash() ? (one ? "“{0}” is deleted from the Trash for good. This can't be undone."
                                            : "{0} items are deleted from the Trash for good. This can't be undone.")
                                     : (one ? "“{0}” is deleted for good, not moved to the Trash. This can't be undone."
                                            : "{0} items are deleted for good, not moved to the Trash. This can't be undone.");
        Dialog::confirm(tr(one ? "Delete it for good?" : "Delete them for good?"), trf(says, {what}), "Delete",
                        [this, paths, verb = inTrash() ? FilesVerb::Empty : FilesVerb::Erase] { run(verb, paths); });
    }
    // A phone, a camera or a share has no Trash: said, before.
    void deleteFromDevice(const std::vector<std::string>& paths, const std::string& device) {
        // (Whole sentences, one for each count: a translation can't take "is" and "items are" in.)
        const bool one = paths.size() == 1;
        const std::string what = one ? files::shown(paths.front().substr(paths.front().rfind('/') + 1)) : std::to_string(paths.size());
        Dialog::confirm(trf("Delete from {0}?", {device}),
                        trf(one ? "“{0}” is deleted for good: {1} has no Trash. This can't be undone."
                                : "{0} items are deleted for good: {1} has no Trash. This can't be undone.", {what, device}),
                        "Delete", [this, paths] { run(FilesVerb::Trash, paths); });
    }
    // The name of the phone, camera or share that `path` is on; empty: it's on none.
    [[nodiscard]] std::string deviceOf(const std::string& path) const {
        for (const auto& s : sticks_) {
            const std::string p = s.path_;
            const bool device = s.kind_ == static_cast<uint32_t>(StickKind::Phone) || s.kind_ == static_cast<uint32_t>(StickKind::Camera);
            if (device && !p.empty() && (path == p || path.starts_with(p + "/"))) return s.name_;
        }
        const Share* n = shareOf(path);
        return n ? files::shown(n->name) : "";
    }
    void putBack(const std::vector<size_t>& rows) {
        if (!rows.empty() && inTrash()) run(FilesVerb::Restore, pathsOf(rows));
    }
    void emptyTrash() {
        // As it is now, and all of it: the list may be older, or filtered. What's counted here
        // is what goes, not what comes to the Trash while the question is there.
        files::call(FilesOpcode::ListTrash, {}, [this](files::Reply r) {
            if (r.error) { say(r.text); return; }
            std::vector<std::string> all;
            for (const auto& e : files::entries(r.data)) all.push_back(e.path);
            if (all.empty()) { say("The Trash is empty."); return; }
            if (!inTrash() || Dialog::isOpen()) return;          // (gone elsewhere meanwhile, or pressed twice)
            Dialog::confirm(tr("Empty the Trash?"), trf(all.size() == 1 ? "1 item is deleted for good. This can't be undone." : "{0} items are deleted for good. This can't be undone.", {std::to_string(all.size())}),
                            tr("Empty Trash"), [this, all] {
                                size_t bytes = 0;
                                for (const auto& p : all) bytes += p.size() + 1;
                                run(FilesVerb::Empty, bytes < (7u << 20) ? all : std::vector<std::string>{});   // (more names than can be sent: all of it)
                            });
            XApplication::requestFrame();
        });
    }

    // ── Archives ─────────────────────────────────────────────────────────────

    void compress(const std::vector<size_t>& rows) {
        if (rows.empty() || !changeable()) return;
        auto with = pathsOf(rows);
        const auto& first = entries_[rows[0]];
        const size_t dot = first.name.rfind('.');
        const std::string base = rows.size() > 1 ? "Archive" : first.folder() || dot == std::string::npos || dot == 0 ? first.name : first.name.substr(0, dot);
        with.insert(with.begin(), (at_ == "/" ? "/" : at_ + "/") + base + ".zip");
        run(FilesVerb::Pack, with);
    }
    void extract(const std::string& archive, const std::string& password) {
        extracted_ = archive;
        if (changeable()) run(FilesVerb::Unpack, {archive, parentOf(archive), password});
    }
    void askPassword(bool again) {
        auto field = std::make_shared<TextInputWidget>();
        field->setPasswordMode(true);
        field->setPadding(8);
        field->setBackgroundColor(ThemeRole::Background);
        field->setBorderRadius(radius::control);
        field->setAccessibilityLabel(tr("Password"));
        field->setFixedSize(380, 40);
        field->setAutofocus(true);
        auto done = [this, field] {
            const std::string s = field->text();
            if (s.empty()) return;
            dropCard();
            extract(extracted_, s);
        };
        field->setOnSubmit([done](const std::string&) { XApplication::post(done); });
        auto go = button("Extract", done);
        go->setColor(ThemeManager::getInstance().getCurrentTheme().accent);
        card({std::make_shared<TextWidget>(tr(again ? "That isn't its password" : "It needs a password"), textSize(TextRole::Title)),
              std::make_shared<TextWidget>("“" + shorter(files::shown(extracted_.substr(extracted_.rfind('/') + 1))) + "”", textSize(TextRole::Subtitle)), field,
              buttons({button("Cancel", [this] { dropCard(); }), go})}, [] {});
    }

    // ── Undo ─────────────────────────────────────────────────────────────────

    void undo() {
        if (undo_->isVisible()) run(FilesVerb::Undo, {});
        else say("There's nothing to undo.");
    }
    void canUndo(bool yes) { undo_->setVisibility(yes); XApplication::requestFrame(); }

    // ── Dropped on a place at the side ───────────────────────────────────────

    void dropped(float x, float y, const std::string& data) {
        const Dragged what = std::exchange(dragged_, {});
        const size_t at = places_->rowAt(x, y);
        if (at >= there_.size()) {
            // From the desktop's icons (#39), into the folder that's open: the service says
            // what it was. (Out of this window's own list and back: nothing to do.)
            if ((!what.paths.empty() && what.data == data) || !changeable() || inTrash()) return;
            files::call(FilesOpcode::Dragged, {data}, [this](files::Reply r) {
                const auto paths = files::texts(r.data);
                if (r.error || paths.empty()) { say("To bring files from another window, copy them there and paste them here."); return; }
                if (std::all_of(paths.begin(), paths.end(), [this](const std::string& p) { return parentOf(p) == at_; })) return;
                std::vector<std::string> with{at_};
                with.insert(with.end(), paths.begin(), paths.end());
                run(r.job ? FilesVerb::Move : FilesVerb::Copy, with);
            });
            return;
        }
        // Only what was dragged here: another app's word on what to move isn't enough.
        if (what.paths.empty() || what.data != data || std::chrono::steady_clock::now() - what.when > std::chrono::minutes(1)) {
            say("To bring files from another window, copy them there and paste them here.");
            return;
        }
        const Place to = there_[at];
        if (to.kind == Place::Snapshots) { say("A snapshot can't be changed."); return; }
        if (to.kind == Place::AddShare) return;
        if (to.path.empty()) { say(trf("Press {0} to open it first.", {to.name})); return; }
        if (to.kind == Place::Trash) {
            if (const std::string on = deviceOf(what.paths.front()); what.changeable && !on.empty()) deleteFromDevice(what.paths, on);
            else if (what.changeable) run(FilesVerb::Trash, what.paths);
            else say("A snapshot can't be changed.");
            return;
        }
        // Moved; from a snapshot, or to another drive, copied.
        const bool copied = !what.changeable || ((to.kind == Place::Drive || to.kind == Place::Stick) && !what.data.starts_with(to.path + "/"));
        if (!copied && parentOf(what.data) == to.path) { say(what.paths.size() == 1 ? "It's there already." : "They're there already."); return; }
        std::vector<std::string> with{to.path};
        with.insert(with.end(), what.paths.begin(), what.paths.end());
        run(copied ? FilesVerb::Copy : FilesVerb::Move, with);
    }

    void rename(size_t i) {
        if (i >= entries_.size() || !changeable()) return;
        const std::string path = pathOf(i), was = files::shown(entries_[i].name);
        askName("Rename", was, "Rename", [this, path, was](const std::string& name) {
            if (name == was) return;
            files::call(FilesOpcode::Rename, {path, name}, [this, name](files::Reply r) {
                if (r.error) { say(r.text); return; }
                canUndo(true);
                reload(name, "Renamed.");
            });
        });
    }
    void newFolder() {
        if (!changeable()) return;
        askName(tr("New Folder"), tr("New Folder"), "Create", [this](const std::string& name) {
            files::call(FilesOpcode::NewFolder, {at_, name}, [this](files::Reply r) {
                if (r.error) { say(r.text); return; }
                canUndo(true);
                reload(r.text, trf("“{0}” is made.", {files::shown(r.text)}));
            });
        });
    }

    // ── Cards over the window ────────────────────────────────────────────────

    // `esc`: what Esc does (and then the card goes).
    void card(Widgets in, std::function<void()> esc) {
        dropCard();
        auto c = std::make_shared<FlexColumn>(std::move(in));
        c->setGap(12);
        c->setPadding(20);
        c->setBackgroundColor(ThemeRole::SurfaceRaised);
        c->setRaised(true);
        c->setBorderRadius(radius::card);
        c->setFixedSize(460.0f * textScale(), 0);
        c->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        OverlaySpec spec;
        spec.content = c;
        spec.centered = true;
        spec.modal = true;
        card_esc_ = std::move(esc);
        card_ = OverlayManager::instance().show(std::move(spec));
        XApplication::requestFrame();
    }
    // At once, or when the name being typed is done with: that isn't taken away.
    void whenTyped(std::function<void()> then) {
        if (typing_) after_typing_ = std::move(then);
        else then();
    }
    // When no question's up at all: what comes of a connection may come late, and takes
    // nobody's question away.
    void whenFree(std::function<void()> then) {
        if (card_) after_card_ = std::move(then);
        else then();
    }
    void dropCard() {
        card_esc_ = nullptr;
        typing_ = false;
        if (after_card_) XApplication::post([this, then = std::exchange(after_card_, nullptr)] { whenFree(then); });
        if (after_typing_) XApplication::post([this, then = std::exchange(after_typing_, nullptr)] { whenTyped(then); });
        if (card_) OverlayManager::instance().dismiss(std::exchange(card_, 0));
        XApplication::requestFrame();
    }
    static std::shared_ptr<Widget> buttons(Widgets in) {
        auto r = std::make_shared<FlexRow>(std::move(in));
        r->setGap(8);
        r->setMainAxisAlignment(MainAxisAlignment::End);
        return r;
    }

    // ── Sharing a folder with other computers (com.freebsdx.Sharing) ──────────

    // A checkbox and what it means, side by side.
    static std::shared_ptr<Widget> checkRow(std::shared_ptr<CheckboxWidget> box, const char* words) {
        auto row = std::make_shared<FlexRow>();
        row->setGap(8);
        row->addChild(std::move(box));
        row->addChild(label(tr(words), textSize(TextRole::Body), ThemeRole::Text));
        return row;
    }

    // One of the person's own folders, as sharing has them: in the home, nothing hidden on the way.
    [[nodiscard]] bool shareable(const std::string& path) const {
        if (path.size() <= home_.size() + 1 || path.compare(0, home_.size() + 1, home_ + "/") != 0) return false;
        for (size_t at = home_.size() + 1; at < path.size();) {
            const size_t end = std::min(path.find('/', at), path.size());
            if (end == at || path[at] == '.') return false;
            at = end + 1;
        }
        return true;
    }

    struct SharedOne { std::string name, path; bool writable = false, mine = false; };
    // Everything shared, one at a time (each answer is one), then `then`.
    void sharedList(std::function<void(std::vector<SharedOne>, bool others)> then,
                    std::shared_ptr<std::vector<SharedOne>> got = nullptr, uint32_t index = 0) {
        if (!got) got = std::make_shared<std::vector<SharedOne>>();
        XApplication::getBus()->Call("com.freebsdx.Sharing", static_cast<uint32_t>(SharingOpcode::List),
                                     {reinterpret_cast<const uint8_t*>(&index), sizeof(index)},
                                     [this, then, got, index](const XBusMessage& m) {
            SharingEntry e{};
            std::memcpy(&e, m.payload_, sizeof(e));
            if (e.result_ == 0 && index < 64) {
                got->push_back({std::string(e.name_, ::strnlen(e.name_, sizeof(e.name_))),
                                std::string(e.path_, ::strnlen(e.path_, sizeof(e.path_))), e.writable_ != 0, e.mine_ != 0});
                if (got->size() < e.total_) { sharedList(then, got, index + 1); return; }
            }
            then(*got, e.others_ != 0);
        });
    }

    // The name other computers see: the folder's own, without what Windows can't have in one.
    static std::string networkName(const std::string& folder) {
        std::string out;
        for (const char c : folder) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x20 || u == 0x7f || std::strchr("\\/:*?\"<>|\t", c)) continue;
            out += c;
        }
        out = fbx::shared::personal::cut(out, sizeof(SharingFolder::name_) - 1);   // (not half a letter)
        return out.empty() ? "Shared" : out;
    }

    static std::string sharingWhy(int32_t r) {
        switch (-r) {
        case EPERM:      return "Only an administrator can share folders with other computers.";
        case EBUSY:      return "Someone else on this computer shares their folders. Only one person's can be shared at a time.";
        case EEXIST:     return "Another shared folder has that name.";
        case EINVAL:     return "That folder can't be shared: only your own folders in your home can.";
        case EADDRINUSE: return "Another program has the port that sharing uses (445).";
        case ENOTCONN:   return "The system's service for sharing isn't running.";
        default:         return trf("It couldn't be done (error {0}).", {std::to_string(-r)});
        }
    }

    void askSharing(const std::string& path, const std::string& folder) {
        sharedList([this, path, folder](std::vector<SharedOne> all, bool others) {
            if (others) { say(sharingWhy(-EBUSY)); return; }
            // (Compared by the folder's own name at the end too: what's kept is its real path,
            // and $HOME may be a link to it.)
            const auto was = std::find_if(all.begin(), all.end(), [&](const SharedOne& s) {
                char real[PATH_MAX];
                return s.path == path || (::realpath(path.c_str(), real) && s.path == real);
            });
            const bool shared = was != all.end();
            auto name = std::make_shared<TextInputWidget>(shared ? was->name : networkName(folder));
            name->setFixedSize(380, 40);
            name->setAccessibilityLabel(tr("Name on the network"));
            name->setAutofocus(true);
            auto change = std::make_shared<CheckboxWidget>(shared && was->writable);
            change->setAccessibilityLabel(tr("It can be changed from other computers"));
            auto mine = std::make_shared<CheckboxWidget>(shared && was->mine);
            mine->setAccessibilityLabel(tr("Only I can open it"));
            auto says = label(tr("Other computers on this network can open it. They sign in with the name and sharing password of someone who uses this computer (Settings > Accounts)."),
                              textSize(TextRole::Body), ThemeRole::TextSecondary);
            says->setWrap(true);
            auto send = [this, path, folder, name, change, mine](bool stop) {
                SharingFolder f{};
                f.writable_ = change->checked() ? 1 : 0;
                f.mine_ = mine->checked() ? 1 : 0;
                const std::string n = name->text();
                if (!stop && n.empty()) { say("A name is needed."); return; }
                fbx::shared::personal::put(f.name_, n);
                std::strncpy(f.path_, path.c_str(), sizeof(f.path_) - 1);
                if (path.size() >= sizeof(f.path_)) { say("That folder's path is too long to share."); return; }
                dropCard();
                say(stop ? "Stopping sharing…" : "Sharing…");
                XApplication::getBus()->Call("com.freebsdx.Sharing", static_cast<uint32_t>(stop ? SharingOpcode::Stop : SharingOpcode::Share),
                                             {reinterpret_cast<const uint8_t*>(&f), sizeof(f)}, [this, stop, folder, n](const XBusMessage& m) {
                    SharingResult r{};
                    std::memcpy(&r, m.payload_, sizeof(r));
                    if (r.result_ != 0) { say(sharingWhy(r.result_)); return; }
                    say(stop ? trf("“{0}” isn't shared any more.", {files::shown(folder)})
                             : trf("“{0}” is shared as {1}.", {files::shown(folder), n}));
                });
            };
            auto go = button(shared ? "Save" : "Share", [send] { send(false); });
            go->setColor(ThemeManager::getInstance().getCurrentTheme().accent);
            name->setOnSubmit([send](const std::string&) { XApplication::post([send] { send(false); }); });
            Widgets row{button("Cancel", [this] { dropCard(); })};
            if (shared) row.push_back(button("Stop Sharing", [send] { send(true); }));
            row.push_back(go);
            card({std::make_shared<TextWidget>(trf("Share “{0}”", {files::shown(folder)}), textSize(TextRole::Title)), says,
                  label(tr("Name on the network"), textSize(TextRole::Body), ThemeRole::TextSecondary), name,
                  checkRow(change, "It can be changed from other computers"),
                  checkRow(mine, "Only I can open it (from another computer, with my sharing password)"),
                  buttons(std::move(row))}, [] {});
            typing_ = true;
        });
    }

    void askName(const std::string& title, const std::string& name, const std::string& ok, std::function<void(const std::string&)> then) {
        auto field = std::make_shared<TextInputWidget>(name);
        field->setFixedSize(380, 40);
        field->setAutofocus(true);
        auto done = [this, field, then] {
            const std::string s = field->text();
            if (s.empty() || s == "." || s == ".." || s.find('/') != std::string::npos) {
                say(s.empty() ? "A name is needed." : "A name can't be “.” or “..”, or have “/” in it.");
                return;
            }
            dropCard();
            then(s);
        };
        field->setOnSubmit([done](const std::string&) { XApplication::post(done); });   // (not while the field's still at it)
        auto go = button(ok, done);
        go->setColor(ThemeManager::getInstance().getCurrentTheme().accent);
        card({std::make_shared<TextWidget>(tr(title), textSize(TextRole::Title)), field, buttons({button("Cancel", [this] { dropCard(); }), go})}, [] {});
        typing_ = true;
        // Typing replaces the name (once the field's there).
        XApplication::post([field] { XApplication::post([field] { field->selectAll(); }); });
    }

    // ── A job: copying, moving, the Trash ────────────────────────────────────

    void run(FilesVerb verb, const std::vector<std::string>& with) {
        if (job_ || starting_) { say("Wait until what's being done is finished."); return; }
        starting_ = true;
        verb_ = verb;
        files::call(FilesOpcode::Start, FilesJob{verb}, with, [this](files::Reply r) {
            starting_ = false;
            if (r.error) { say(r.text); return; }
            job_ = r.job;
            job_since_ = std::chrono::steady_clock::now();
            job_text_->setText(tr(doing()) + "…");
            job_bar_->setValue(0.0f);
        });
    }
    [[nodiscard]] const char* doing() const {
        switch (verb_) {
            case FilesVerb::Copy:    return "Copying";
            case FilesVerb::Move:    return "Moving";
            case FilesVerb::Trash:   return !deviceOf(at_).empty() ? "Deleting" : "Moving to the Trash";
            case FilesVerb::Restore: return "Putting back";
            case FilesVerb::Empty:   return "Emptying the Trash";
            case FilesVerb::Undo:    return "Undoing";
            case FilesVerb::Pack:    return "Packing";
            case FilesVerb::Unpack:  return "Extracting";
            case FilesVerb::Erase:   return "Deleting";
        }
        return "";
    }

    void cancelJob() {
        if (!job_) return;
        files::call(FilesOpcode::Cancel, FilesAnswer{job_, 0, 0}, {}, nullptr);
        job_text_->setText(tr("Stopping…"));
        dropCard();
    }

    void jobEvent(const FilesEvent& e) {
        if (e.job_ != job_) return;
        switch (e.kind_) {
            case FilesEventKind::Progress: {
                // (What's over in a blink doesn't flash a bar.)
                if (std::chrono::steady_clock::now() - job_since_ > std::chrono::milliseconds(300)) visible(job_row_, true);
                std::string s = tr(doing()) + " “" + fbx::shared::personal::cut(files::shown(std::string(e.text_)), 120) + "”";
                if (e.items_ > 1) s += "  ·  " + trf("{0} of {1}", {std::to_string(e.item_), std::to_string(e.items_)});
                if (e.total_) s += "  ·  " + trf("{0} of {1}", {sizeText(e.bytes_), sizeText(e.total_)});
                job_text_->setText(s);
                job_bar_->setValue(e.total_ ? static_cast<float>(static_cast<double>(e.bytes_) / static_cast<double>(e.total_))
                                            : e.items_ ? static_cast<float>(e.item_) / static_cast<float>(e.items_) : 0.0f);
                break;
            }
            case FilesEventKind::Question: whenTyped([this, e] { if (e.job_ == job_) question(e); }); break;
            case FilesEventKind::Done:
                job_ = 0;
                if (!typing_) dropCard();                      // (its question; a name being typed stays)
                visible(job_row_, false);
                if (verb_ == FilesVerb::Move) cut_.clear();
                canUndo(e.folder_ != 0);
                list_->pickNone();
                reload({}, e.text_);
                if (verb_ == FilesVerb::Unpack && (e.error_ == ENEEDAUTH || e.error_ == EAUTH)) whenTyped([this, again = e.error_ == EAUTH] { askPassword(again); });
                else if (e.failed_) whenTyped([this, e] { Dialog::alert(tr(verb_ == FilesVerb::Undo ? "Not everything could be undone" : "Not everything could be done"), inWords(e.text_)); });
                break;
        }
        XApplication::requestFrame();
    }

    void question(const FilesEvent& e) {
        auto rest = std::make_shared<CheckboxWidget>(false);
        rest->setAccessibilityLabel(tr("Do the same for the others"));
        auto answer = [this, rest, job = e.job_](uint32_t choice) {
            files::call(FilesOpcode::Answer, FilesAnswer{job, choice, rest->checked() ? 1u : 0u}, {}, nullptr);
            dropCard();
        };
        auto keep = button("Keep Both", [answer] { answer(2); });
        keep->setColor(ThemeManager::getInstance().getCurrentTheme().accent);
        Widgets in{std::make_shared<TextWidget>(tr("That name is taken"), textSize(TextRole::Title)),
                   std::make_shared<TextWidget>(trf("“{0}” is there already.", {shorter(files::shown(e.text_))}), textSize(TextRole::Subtitle)),
                   std::make_shared<TextWidget>(tr(e.folder_ ? "Replacing it moves the folder that's there to the Trash, with all that's in it."
                                                             : "Replacing it moves the one that's there to the Trash."), textSize(TextRole::Body))};
        if (e.items_ > 1) {
            auto same = std::make_shared<FlexRow>(Widgets{rest, std::make_shared<TextWidget>(tr("Do the same for the others"), textSize(TextRole::Body))});
            same->setGap(8);
            same->setCrossAxisAlignment(CrossAxisAlignment::Center);
            in.push_back(same);
        }
        in.push_back(buttons({button("Stop", [answer] { answer(4); }), button("Skip", [answer] { answer(3); }),
                              button("Replace", [answer] { answer(1); }), keep}));
        card(std::move(in), [job = e.job_] { files::call(FilesOpcode::Answer, FilesAnswer{job, 4, 0}, {}, nullptr); });
    }
    static std::string shorter(const std::string& s) {
        if (s.size() <= 90) return s;
        size_t a = 60, b = s.size() - 24;
        while (a && (static_cast<unsigned char>(s[a]) & 0xC0) == 0x80) --a;
        while (b < s.size() && (static_cast<unsigned char>(s[b]) & 0xC0) == 0x80) ++b;
        return s.substr(0, a) + "…" + s.substr(b);
    }

    // ── Keys ─────────────────────────────────────────────────────────────────

    bool key(const InputMessage& e) {
        if (e.type_ != InputEventType::KeyPress || e.value_b_ == 0) return false;
        const int k = e.value_a_;
        // Over the window is a card, a dialog or a menu: the keys are for that.
        auto& over = OverlayManager::instance();
        for (const auto& o : over.overlays()) {
            if (!o.interactive) continue;
            if (k != 1) return false;                                          // Esc
            if (card_) { const auto f = std::move(card_esc_); dropCard(); if (f) f(); }
            else if (!over.overlays().back().modal || over.overlays().back().escapes) over.dismissTop();
            return true;
        }
        const bool shift = e.modifiers_ & 1u, ctrl = e.modifiers_ & 2u, alt = e.modifiers_ & 4u;
        if (e.modifiers_ & 8u) return false;
        const size_t none = ListViewWidget::kNone;
        if (ctrl && !alt && k == 33) { filter_->focus(); filter_->selectAll(); return true; }   // F
        if (ctrl && !alt && k == 38) { path_->focus(); path_->selectAll(); return true; }       // L
        if (alt && !ctrl && !shift && (k == 105 || k == 106)) { goAlong(k == 105 ? Way::Back : Way::Forward); return true; }   // Left, Right
        if (typingIn(path_)) {
            if (k != 1 && k != 108) return false;                              // (Enter: goTyped)
            XApplication::requestFocus(nullptr);                               // Esc, Down: as it was
            path_->setText(shownPath());
            XApplication::requestFrame();
            return true;
        }
        const auto focused = XApplication::getFocusedElement();
        if (focused && focused->getRenderNode() && focused->getRenderNode()->cursor() == CursorShape::Text) {
            if (k == 1) { filter_->setText(""); again(); XApplication::requestFocus(nullptr); return true; }   // Esc
            if (k == 108) { XApplication::requestFocus(nullptr); list_->show(list_->current() == none ? 0 : list_->current()); XApplication::requestFrame(); return true; }
            if ((k == 28 || k == 96) && !filter_->text().empty()) { open(list_->current() == none ? 0 : list_->current()); return true; }
            return false;                                                      // the rest is the field's
        }
        // "/" begins a path (no name has one in it), "\\" a Windows PC's; letters go to the filter.
        if (!ctrl && !alt && (e.char_value_ == '/' || e.char_value_ == '\\')) { path_->focus(); path_->selectAll(); return false; }
        if (!ctrl && !alt && static_cast<uint32_t>(e.char_value_) > 32 && static_cast<uint32_t>(e.char_value_) != 127) { filter_->focus(); return false; }
        if (ctrl) {
            switch (k) {
                case 44: if (shift) return false; undo(); return true;         // Z
                case 35: setHidden(!hidden_); return true;                     // H
                case 46: hold(FilesVerb::Copy, meant(none)); return true;      // C
                case 45: hold(FilesVerb::Move, meant(none)); return true;      // X
                case 47: paste(); return true;                                 // V
                case 30: list_->pickAll(); return true;                        // A
                case 49: if (shift) { newFolder(); return true; } return false;   // N
                default: return false;
            }
        }
        if (alt) {
            if (k == 103) { up(); return true; }                               // Up
            return false;
        }
        switch (k) {
            case 1:   if (!filter_->text().empty() && !list_->pickedCount()) { filter_->setText(""); again(); return true; }
                      if (!list_->pickedCount()) return false; list_->pickNone(); return true;
            case 14:  up(); return true;                                       // Backspace
            case 60:  if (const auto m = meant(none); m.size() == 1) rename(m[0]); return true;   // F2
            case 63:  reload(); return true;                                   // F5
            case 111: if (shift) eraseForGood(meant(none)); else trash(meant(none)); return true;   // Delete, Shift+Delete
            // (Nothing has the keyboard: the list gets it. The filter came first, and took
            // the arrows and Enter.)
            default:  if (!focused) (void)XApplication::focusWidget(list_); return false;
        }
    }

    struct Drive {
        std::string name, path;
        bool operator==(const Drive&) const = default;
    };

    // What's being dragged out of the list, as it was told to the desktop.
    struct Dragged {
        std::string data;
        std::vector<std::string> paths;
        bool changeable = false;
        std::chrono::steady_clock::time_point when{};
    };
    static constexpr const char* kUsual[] = {"Desktop", "Documents", "Downloads", "Music", "Pictures", "Videos"};
    static constexpr float kSide = 264.0f;

    OpenFilesNow open_now_;
    std::string home_, home_in_, snapshots_, at_, counted_;
    std::vector<std::string> top_;     // what is at the top of this computer
    std::vector<Entry> all_, entries_;          // the folder; what's shown of it, in its order
    files::Sort sort_, trash_sort_{files::SortBy::Date, true};
    std::vector<ListColumn> columns_;
    float fitted_to_ = 0.0f;
    bool hidden_ = false;
    std::string said_;
    std::vector<std::string> usual_;
    std::vector<Place> there_;                  // the rows at the side
    Dragged dragged_;
    std::vector<Drive> drives_;
    std::vector<StickInfo> sticks_;             // USB sticks and cards, opened or not
    std::map<std::string, std::string> stick_types_;   // and what each is formatted as, by its dev_
    std::vector<Share> shares_;
    std::string closed_;                        // the share just closed here (not lost)
    std::string ejected_;                       // what was said about the one just ejected
    std::string leaving_;           // what's said on the way out of a stick
    int ejecting_ = 0;              // asked for, not answered yet
    bool left_ = false;             // the stick that's open went meanwhile
    std::vector<std::string> cut_;
    uint32_t asked_ = 0;
    std::chrono::steady_clock::time_point asked_places_{}, job_since_{}, looked_{};
    std::chrono::milliseconds look_wait_{2000};
    bool looking_ = false;

    uint32_t job_ = 0;
    bool starting_ = false;
    std::string extracted_;                     // the archive, when its password is asked for
    FilesVerb verb_{FilesVerb::Copy};
    uint64_t card_ = 0;
    bool typing_ = false;                                    // the card up is one a name is typed in
    std::function<void()> card_esc_, after_typing_, after_card_, lay_out_;

    std::vector<Been> back_, forward_;
    bool been_ = false;             // (somewhere: the first folder has none before it)

    std::shared_ptr<TextWidget> status_, none_, job_text_;
    std::shared_ptr<ListViewWidget> list_, places_;
    std::shared_ptr<TextInputWidget> filter_, path_;
    std::shared_ptr<CheckboxWidget> hidden_box_;
    std::shared_ptr<ButtonWidget> back_button_, forward_button_, up_, new_folder_, paste_, take_snapshot_, empty_, undo_;
    std::shared_ptr<FlexRow> header_, picked_row_, job_row_, headings_;
    std::shared_ptr<ProgressBarWidget> job_bar_;
};

}  // namespace

int main(int argc, char** argv) {
    std::string folder;                                 // --open <folder>: from the search, or a notification
    for (int i = 1; i + 1 < argc; ++i) if (std::strcmp(argv[i], "--open") == 0) folder = argv[i + 1];
    if (folder == "desktop:") return runDesktop();      // the desktop's icons (the shell starts it)
    Files app;
    const auto root = app.build();
    XApplication::setOnCloseRequest([&app] { app.closing(); });
    return XApplication::Run(root, "/tmp/freebsdx.sock", false, false, [&app, folder](XBusClient& bus) { app.start(bus, folder); });
}
