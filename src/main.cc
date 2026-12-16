#include "files_client.h"
#include "xkit/widget.h"
#include "xkit/application.h"
#include "xkit/clipboard.h"
#include "xkit/dialog.h"
#include "xkit/list_view.h"
#include "xkit/menu.h"
#include "xkit/overlay.h"
#include "xkit/theme.h"
#include "xkit/toast.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <sys/param.h>
#include <sys/mount.h>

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
std::string items(size_t n) { return std::to_string(n) + (n == 1 ? " item" : " items"); }

// The window: one folder, the list of snapshots, or the Trash.
class Files {
public:
    static constexpr const char* kTrash = "trash:";        // (no path starts so)

    // Asked before the sandbox: the home folder, and where its snapshots are.
    Files() {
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
    }

    std::shared_ptr<Widget> build() {
        path_ = label("", 13.0f, {0.5f, 0.8f, 1.0f, 1.0f});
        status_ = label("Loading…", 12.0f, {0.55f, 0.55f, 0.55f, 1.0f});

        list_ = std::make_shared<ListViewWidget>();
        list_->setOnOpen([this](size_t i) { open(i); });
        list_->setOnMenu([this](size_t i, float x, float y) { menu(i, x, y); });
        list_->setOnPicked([this] { showPicked(); });
        list_->setDragData([this](size_t i) -> std::optional<std::string> {
            if (i >= entries_.size() || entries_[i].folder() || inTrash() || snapshotList()) return std::nullopt;
            std::string path = pathOf(i);
            if (path.size() >= sizeof(DnDStartRequest::data_)) {
                say("That file is in too many folders to be dragged. Open it, or copy it.");
                return std::nullopt;
            }
            return path;
        });

        up_ = button("↑  Up", [this] { up(); });
        new_folder_ = button("New Folder", [this] { newFolder(); });
        paste_ = button("Paste", [this] { paste(); });
        take_snapshot_ = button("+ Snapshot", [this] { takeSnapshot(); });
        empty_ = button("Empty Trash", [this] { emptyTrash(); });
        header_ = row({});
        places_row_ = std::make_shared<FlexColumn>();
        picked_row_ = row({});
        picked_row_->setBackgroundColor({0.12f, 0.17f, 0.27f, 1.0f});
        picked_row_->setVisibility(false);

        job_text_ = label("", 13.0f, {0.85f, 0.85f, 0.85f, 1.0f});
        job_bar_ = std::make_shared<ProgressBarWidget>(0.0f);
        job_bar_->setFixedSize(220, 6);
        auto cancel = button("Cancel", [this] { cancelJob(); });
        job_row_ = row({job_text_, std::make_shared<Spacer>(1, 1, true), job_bar_, cancel});
        job_row_->setBackgroundColor({0.12f, 0.17f, 0.27f, 1.0f});
        job_row_->setVisibility(false);

        none_ = label("(empty)", 14.0f, {0.6f, 0.6f, 0.6f, 1.0f});
        none_->setPadding(24);
        none_->setVisibility(false);
        auto scroll = std::make_shared<ScrollViewWidget>(list_);
        scroll->setFlexGrow(1.0f);                          // keeps the status line at the bottom
        auto footer = std::make_shared<FlexRow>(Widgets{std::make_shared<Spacer>(16, 1), status_});
        footer->setPadding(8);
        footer->setBackgroundColor({0.07f, 0.07f, 0.1f, 1.0f});
        auto root = std::make_shared<FlexColumn>(Widgets{header_, places_row_, picked_row_, none_, scroll, job_row_, footer});
        for (const auto& c : {root, places_row_}) c->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        root->setBackgroundColor({0.08f, 0.1f, 0.14f, 1.0f});
        showHeader();
        return root;
    }

    void start(XBusClient& bus) {
        XApplication::setTitle("Files");
        bus.OnBroadcast([this](const XBusMessage& m) {
            if (std::strncmp(m.service_name_, "com.freebsdx.Files", sizeof(m.service_name_)) != 0 ||
                m.opcode_ != static_cast<uint32_t>(FilesOpcode::Event)) return;
            FilesEvent e{};
            std::memcpy(&e, m.payload_, sizeof(e));
            e.text_[sizeof(e.text_) - 1] = '\0';
            jobEvent(e);
        });
        XApplication::setOnShortcut([this](const InputMessage& e) { return key(e); });
        XApplication::setOnFrame([this] {                   // a drive plugged in, or gone
            const auto now = std::chrono::steady_clock::now();
            if (now - asked_places_ < std::chrono::seconds(3)) return;
            asked_places_ = now;
            askPlaces();
        });
        asked_places_ = std::chrono::steady_clock::now();
        askPlaces();
        go(home_);
    }

    // Asked to close: a copy under way isn't cut off without a word.
    void closing() {
        if (!job_) { XApplication::closeWindow(); return; }
        Dialog::confirm("Stop and close?", "What's being done isn't finished. What's done already stays done.", "Stop and Close",
                        [] { XApplication::closeWindow(); });
    }

private:
    // ── Bits of window ───────────────────────────────────────────────────────

    static std::shared_ptr<TextWidget> label(std::string s, float size, Color c) {
        auto t = std::make_shared<TextWidget>(std::move(s), size);
        t->setColor(c);
        return t;
    }
    static std::shared_ptr<ButtonWidget> button(const std::string& s, std::function<void()> f) {
        auto b = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(s, 14.0f), std::move(f));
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
    void say(const std::string& s) { status_->setText(s); XApplication::requestFrame(); }

    // ── Where it is ──────────────────────────────────────────────────────────

    [[nodiscard]] bool inTrash() const { return at_ == kTrash; }
    [[nodiscard]] bool snapshotList() const { return !snapshots_.empty() && at_ == snapshots_; }
    [[nodiscard]] bool inSnapshot() const { return !snapshots_.empty() && at_.starts_with(snapshots_ + "/"); }
    [[nodiscard]] bool changeable() const { return !inTrash() && !snapshotList() && !inSnapshot(); }

    [[nodiscard]] std::string pathOf(size_t i) const {
        const Entry& e = entries_[i];
        if (inTrash()) return e.path;
        return (at_ == "/" ? "/" : at_ + "/") + e.name + (snapshotList() ? home_in_ : "");   // (a snapshot opens at the home folder as it was)
    }

    void showHeader() {
        header_->clearChildren();
        path_->setText(files::shown(inTrash() ? "Trash" : snapshotList() ? "Snapshots" : at_));
        Widgets w{up_, path_, std::make_shared<Spacer>(1, 1, /*flexible=*/true)};
        if (inTrash()) w.push_back(empty_);
        else if (snapshotList()) w.push_back(take_snapshot_);
        else if (changeable()) { w.push_back(new_folder_); w.push_back(paste_); }
        for (auto& c : w) header_->addChild(c);
        header_->setBackgroundColor(changeable() ? Color{0.1f, 0.12f, 0.18f, 1.0f} : Color{0.08f, 0.12f, 0.16f, 1.0f});
        showPlaces();
    }

    void showPlaces() {
        Widgets w{button("Home", [this] { go(home_); }), button("Trash", [this] { go(kTrash); }), button("Snapshots", [this] { goSnapshots(); })};
        for (const auto& d : drives_) w.push_back(button("Drive " + files::shown(d.name), [this, path = d.path] { go(path); }));
        auto wrap = std::make_shared<WrapRowWidget>(std::move(w));
        wrap->setGap(8);
        wrap->setPadding(8);
        wrap->setBackgroundColor({0.1f, 0.12f, 0.18f, 1.0f});
        places_row_->clearChildren();
        places_row_->addChild(wrap);
        XApplication::requestFrame();
    }

    void askPlaces() {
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
            const bool lost = gone(at_);
            drives_ = std::move(now);
            showPlaces();
            if (lost) go(home_, {}, "That drive isn't there any more.");
        });
    }

    // Shows `path`; `show`: the name to have in sight, as the one the keys are on.
    void go(const std::string& path, const std::string& show = {}, const std::string& note = {}) {
        const uint32_t n = ++asked_;
        if (note.empty()) say("Loading…");
        auto got = [this, n, path, show, note](files::Reply r) {
            if (n != asked_) return;                        // somewhere else was asked for since
            if (r.error) {
                say(r.error == EACCES ? "Files can look in your home folder, /tmp, snapshots and drives." : r.text);
                return;
            }
            const bool same = path == at_;
            const size_t was = list_->current();
            const std::string current = same && was < entries_.size() ? entries_[was].name : "";
            at_ = path;
            entries_ = files::entries(r.data);
            fill(show.empty() ? current : show, !show.empty(), same);
            showHeader();
            counted_ = note.empty() ? count() : note;
            say(counted_);
        };
        if (path == kTrash) files::call(FilesOpcode::ListTrash, {}, got);
        else files::call(FilesOpcode::List, {path}, got);
    }
    void reload(const std::string& show = {}, const std::string& note = {}) { go(at_, show, note); }

    void fill(const std::string& current, bool in_sight, bool same) {
        std::vector<ListRow> rows;
        rows.reserve(entries_.size());
        size_t at = ListViewWidget::kNone;
        for (size_t i = 0; i < entries_.size(); ++i) {
            const Entry& e = entries_[i];
            ListRow r{files::shown(e.name), e.folder() || snapshotList() ? ListRow::Icon::Folder : ListRow::Icon::File, {}, false};
            if (inTrash() && !e.origin.empty()) r.detail = "from " + files::shown(tilde(parentOf(e.origin)));
            r.dim = std::find(cut_.begin(), cut_.end(), pathOf(i)) != cut_.end();
            if (!current.empty() && e.name == current) at = i;
            rows.push_back(std::move(r));
        }
        list_->setRows(std::move(rows));
        if (at != ListViewWidget::kNone && in_sight) list_->show(at);
        else if (at != ListViewWidget::kNone) list_->setCurrent(at);
        if (!same && !(in_sight && at != ListViewWidget::kNone)) list_->showTop();
        none_->setText(snapshotList() ? "(no snapshots)" : inTrash() ? "(nothing in the Trash)" : "(empty)");
        none_->setVisibility(entries_.empty());
        showPicked();
    }

    [[nodiscard]] std::string tilde(const std::string& p) const {
        return p == home_ ? "~" : p.starts_with(home_ + "/") ? "~" + p.substr(home_.size()) : p;
    }
    [[nodiscard]] std::string count() const {
        return snapshotList() ? std::to_string(entries_.size()) + (entries_.size() == 1 ? " snapshot" : " snapshots") : items(entries_.size());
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

        // Which app is for it: by the end of its name.
        const std::string path = pathOf(i), name = entries_[i].name;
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
            say(std::string("Opening with ") + list.handler_.app_name_ + "…");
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
        picked_row_->setVisibility(n > 0);
        picked_row_->clearChildren();
        XApplication::requestFrame();
        if (!n) { if (!counted_.empty()) say(counted_); return; }
        Widgets w{label(std::to_string(n) + " selected", 14.0f, {0.85f, 0.9f, 1.0f, 1.0f}), std::make_shared<Spacer>(1, 1, true)};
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
        const std::string those = one ? "" : " " + std::to_string(rows.size()) + " Items";
        std::vector<MenuItem> m;
        if (one && !inTrash()) m.push_back({"Open", [this, i] { open(i); }});
        if (!list_->picked(i)) m.push_back({"Select", [this, i] { list_->pick(i, true); }});
        if (inTrash()) {
            m.push_back({"Put Back" + those, [this, rows] { putBack(rows); }});
        } else if (!snapshotList()) {
            m.push_back(MenuItem::sep());
            m.push_back({"Copy" + those, [this, rows] { hold(FilesVerb::Copy, rows); }});
            if (changeable()) {
                m.push_back({"Cut" + those, [this, rows] { hold(FilesVerb::Move, rows); }});
                if (one) m.push_back({"Rename…", [this, i] { rename(i); }});
            }
            if (one) m.push_back({"Copy path", [this, i] {
                Clipboard::setString(*XApplication::getBus(), pathOf(i));
                Toast::show("Copied path");
            }});
            if (changeable()) {
                m.push_back(MenuItem::sep());
                m.push_back({"Move" + those + " to Trash", [this, rows] { trash(rows); }});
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
            say(what + (verb == FilesVerb::Move ? " will move where you paste." : " copied. Paste to put a copy somewhere."));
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
        if (!rows.empty() && changeable()) run(FilesVerb::Trash, pathsOf(rows));
    }
    void putBack(const std::vector<size_t>& rows) {
        if (!rows.empty() && inTrash()) run(FilesVerb::Restore, pathsOf(rows));
    }
    void emptyTrash() {
        if (entries_.empty()) { say("The Trash is empty."); return; }
        Dialog::confirm("Empty the Trash?", (entries_.size() == 1 ? "1 item is" : std::to_string(entries_.size()) + " items are") + std::string(" deleted for good. This can't be undone."),
                        "Empty Trash", [this] { run(FilesVerb::Empty, {}); });
    }

    void rename(size_t i) {
        if (i >= entries_.size() || !changeable()) return;
        const std::string path = pathOf(i), was = files::shown(entries_[i].name);
        askName("Rename", was, "Rename", [this, path, was](const std::string& name) {
            if (name == was) return;
            files::call(FilesOpcode::Rename, {path, name}, [this, name](files::Reply r) {
                if (r.error) say(r.text);
                else reload(name, "Renamed.");
            });
        });
    }
    void newFolder() {
        if (!changeable()) return;
        askName("New Folder", "New Folder", "Create", [this](const std::string& name) {
            files::call(FilesOpcode::NewFolder, {at_, name}, [this](files::Reply r) {
                if (r.error) say(r.text);
                else reload(r.text, "“" + files::shown(r.text) + "” is made.");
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
        c->setBackgroundColor(ThemeManager::getInstance().getCurrentTheme().surface);
        c->setBorderRadius(12);
        c->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        OverlaySpec spec;
        spec.content = c;
        spec.centered = true;
        spec.modal = true;
        card_esc_ = std::move(esc);
        card_ = OverlayManager::instance().show(std::move(spec));
        XApplication::requestFrame();
    }
    void dropCard() {
        card_esc_ = nullptr;
        if (card_) OverlayManager::instance().dismiss(std::exchange(card_, 0));
        XApplication::requestFrame();
    }
    static std::shared_ptr<Widget> buttons(Widgets in) {
        auto r = std::make_shared<FlexRow>(std::move(in));
        r->setGap(8);
        r->setMainAxisAlignment(MainAxisAlignment::End);
        return r;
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
        card({std::make_shared<TextWidget>(title, 17.0f), field, buttons({button("Cancel", [this] { dropCard(); }), go})}, [] {});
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
            job_text_->setText(std::string(doing()) + "…");
            job_bar_->setValue(0.0f);
        });
    }
    [[nodiscard]] const char* doing() const {
        switch (verb_) {
            case FilesVerb::Copy:    return "Copying";
            case FilesVerb::Move:    return "Moving";
            case FilesVerb::Trash:   return "Moving to the Trash";
            case FilesVerb::Restore: return "Putting back";
            case FilesVerb::Empty:   return "Emptying the Trash";
        }
        return "";
    }

    void cancelJob() {
        if (!job_) return;
        files::call(FilesOpcode::Cancel, FilesAnswer{job_, 0, 0}, {}, nullptr);
        job_text_->setText("Stopping…");
        dropCard();
    }

    void jobEvent(const FilesEvent& e) {
        if (e.job_ != job_) return;
        switch (e.kind_) {
            case FilesEventKind::Progress: {
                // (What's over in a blink doesn't flash a bar.)
                if (std::chrono::steady_clock::now() - job_since_ > std::chrono::milliseconds(300)) job_row_->setVisibility(true);
                std::string s = std::string(doing()) + " “" + files::shown(std::string(e.text_)).substr(0, 120) + "”";
                if (e.items_ > 1) s += "  ·  " + std::to_string(e.item_) + " of " + std::to_string(e.items_);
                if (e.total_) s += "  ·  " + files::size(e.bytes_) + " of " + files::size(e.total_);
                job_text_->setText(s);
                job_bar_->setValue(e.total_ ? static_cast<float>(static_cast<double>(e.bytes_) / static_cast<double>(e.total_))
                                            : e.items_ ? static_cast<float>(e.item_) / static_cast<float>(e.items_) : 0.0f);
                break;
            }
            case FilesEventKind::Question: question(e); break;
            case FilesEventKind::Done:
                job_ = 0;
                dropCard();
                job_row_->setVisibility(false);
                if (verb_ == FilesVerb::Move) cut_.clear();
                list_->pickNone();
                reload({}, e.text_);
                if (e.failed_) Dialog::alert("Not everything could be done", e.text_);
                break;
        }
        XApplication::requestFrame();
    }

    void question(const FilesEvent& e) {
        auto rest = std::make_shared<CheckboxWidget>(false);
        rest->setAccessibilityLabel("Do the same for the others");
        auto answer = [this, rest, job = e.job_](uint32_t choice) {
            files::call(FilesOpcode::Answer, FilesAnswer{job, choice, rest->checked() ? 1u : 0u}, {}, nullptr);
            dropCard();
        };
        auto keep = button("Keep Both", [answer] { answer(2); });
        keep->setColor(ThemeManager::getInstance().getCurrentTheme().accent);
        Widgets in{std::make_shared<TextWidget>("That name is taken", 17.0f),
                   std::make_shared<TextWidget>("“" + shorter(files::shown(e.text_)) + "” is there already.", 14.0f),
                   std::make_shared<TextWidget>(e.folder_ ? "Replacing it moves the folder that's there to the Trash, with all that's in it."
                                                          : "Replacing it moves the one that's there to the Trash.", 13.0f)};
        if (e.items_ > 1) {
            auto same = std::make_shared<FlexRow>(Widgets{rest, std::make_shared<TextWidget>("Do the same for the others", 13.0f)});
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
            else if (!over.overlays().back().modal) over.dismissTop();
            return true;
        }
        const bool shift = e.modifiers_ & 1u, ctrl = e.modifiers_ & 2u, alt = e.modifiers_ & 4u;
        if (e.modifiers_ & 8u) return false;
        const size_t none = ListViewWidget::kNone;
        if (ctrl) {
            switch (k) {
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
            case 1:   if (!list_->pickedCount()) return false; list_->pickNone(); return true;
            case 14:  up(); return true;                                       // Backspace
            case 60:  if (const auto m = meant(none); m.size() == 1) rename(m[0]); return true;   // F2
            case 63:  reload(); return true;                                   // F5
            case 111: trash(meant(none)); return true;                         // Delete
            default:  return false;
        }
    }

    struct Drive {
        std::string name, path;
        bool operator==(const Drive&) const = default;
    };

    std::string home_, home_in_, snapshots_, at_, counted_;
    std::vector<Entry> entries_;
    std::vector<Drive> drives_;
    std::vector<std::string> cut_;
    uint32_t asked_ = 0;
    std::chrono::steady_clock::time_point asked_places_{}, job_since_{};

    uint32_t job_ = 0;
    bool starting_ = false;
    FilesVerb verb_{FilesVerb::Copy};
    uint64_t card_ = 0;
    std::function<void()> card_esc_;

    std::shared_ptr<TextWidget> path_, status_, none_, job_text_;
    std::shared_ptr<ListViewWidget> list_;
    std::shared_ptr<ButtonWidget> up_, new_folder_, paste_, take_snapshot_, empty_;
    std::shared_ptr<FlexRow> header_, picked_row_, job_row_;
    std::shared_ptr<FlexColumn> places_row_;
    std::shared_ptr<ProgressBarWidget> job_bar_;
};

}  // namespace

int main() {
    Files app;
    const auto root = app.build();
    XApplication::setOnCloseRequest([&app] { app.closing(); });
    return XApplication::Run(root, "/tmp/freebsdx.sock", false, false, [&app](XBusClient& bus) { app.start(bus); });
}
