#pragma once

// "Open with…" (#39), for Files' windows and the desktop's icons: the apps that can open
// a file, one of them picked, and "Always use this app", which is the same default as
// Settings > Apps sets (the MIME service's).

#include "xkit/application.h"
#include "xkit/files_client.h"
#include "xkit/overlay.h"
#include "xkit/theme.h"
#include "xkit/widget.h"
#include "shared/protocol.h"
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "shared/icons.h"

namespace openwith {

using namespace fbx::xkit;
using namespace fbx::shared;

struct App {
    std::string id, name;
    bool usual = false;          // what opens it now
};

// The apps for `name` (by its ending), the default first, asked one at a time.
inline void ask(const std::string& name, std::function<void(std::vector<App>, std::string type)> then, std::vector<App> so_far = {}) {
    auto* bus = XApplication::getBus();
    if (!bus) return;
    MimeHandlerAt q{};
    const std::string end = name.size() < sizeof(q.path_) ? name : name.substr(name.size() - (sizeof(q.path_) - 1));
    std::memcpy(q.path_, end.data(), end.size());
    q.is_path_ = 1;
    q.index_ = static_cast<uint32_t>(so_far.size());
    bus->Call("com.freebsdx.MIME", static_cast<uint32_t>(MimeOpcode::HandlerAt), {reinterpret_cast<const uint8_t*>(&q), sizeof(q)},
              [name, then = std::move(then), so_far = std::move(so_far)](const XBusMessage& m) mutable {
        MimeHandlerList l{};
        std::memcpy(&l, m.payload_, sizeof(l));
        l.handler_.app_id_[sizeof(l.handler_.app_id_) - 1] = l.handler_.app_name_[sizeof(l.handler_.app_name_) - 1] = '\0';
        l.handler_.mime_type_[sizeof(l.handler_.mime_type_) - 1] = '\0';
        if (l.count_ == 1 && so_far.size() < 32) {
            so_far.push_back({l.handler_.app_id_, l.handler_.app_name_, l.handler_.is_default_ != 0});
            if (l.has_more_) { ask(name, std::move(then), std::move(so_far)); return; }
        }
        then(std::move(so_far), l.count_ ? l.handler_.mime_type_ : "");
    });
}

// The shell starts it, with the file. A path too long for the message goes beside it.
inline void launch(const std::string& app_id, const std::string& path) {
    auto* bus = XApplication::getBus();
    if (!bus) return;
    ShellLaunchRequest launch{};
    std::strncpy(launch.app_id_, app_id.c_str(), sizeof(launch.app_id_) - 1);
    std::optional<fbx::xserver::UniqueFd> beside;
    if (path.size() < sizeof(launch.file_path_)) std::memcpy(launch.file_path_, path.data(), path.size());
    else beside = files::memory({path});
    bus->Call("com.freebsdx.Shell", static_cast<uint32_t>(ShellOpcode::LaunchWithFile),
              {reinterpret_cast<const uint8_t*>(&launch), sizeof(launch)}, nullptr, std::move(beside));
}

// It opens with what opens it now ("Open"): what's said is given to `say`.
inline void open(const std::string& path, const std::string& name, std::function<void(const std::string&)> say) {
    ask(name, [path, say = std::move(say)](std::vector<App> apps, std::string) {
        if (apps.empty()) { say("No app can open this file type. Try “Open with…”."); return; }
        launch(apps.front().id, path);
        say(fbx::xkit::trf("Opening with {0}…", {fbx::xkit::tr(apps.front().name)}));
    });
}

inline void setUsual(const std::string& type, const std::string& app_id) {
    auto* bus = XApplication::getBus();
    if (!bus || type.empty()) return;
    MimeSetDefaultRequest r{};
    std::strncpy(r.mime_type_, type.c_str(), sizeof(r.mime_type_) - 1);
    std::strncpy(r.app_id_, app_id.c_str(), sizeof(r.app_id_) - 1);
    bus->Call("com.freebsdx.MIME", static_cast<uint32_t>(MimeOpcode::SetDefaultHandler), {reinterpret_cast<const uint8_t*>(&r), sizeof(r)}, nullptr);
}

// The card: "Open “name” with", each app a row to pick, "Always use this app", Open and
// Cancel. `at`: by what was clicked (the desktop's: centred, it could be under windows);
// none: in the middle. Enter opens, Esc goes (the app's key handler sends Esc to the top
// overlay).
inline void show(const std::string& path, const std::string& name, std::optional<overlay::Rect> at, std::function<void(const std::string&)> say) {
    ask(name, [path, name, at, say = std::move(say)](std::vector<App> apps, std::string type) {
        if (apps.empty()) { say("No app can open this file type."); return; }
        const Theme& theme = ThemeManager::getInstance().getCurrentTheme();
        struct State {
            size_t picked = 0;
            bool always = false;
            uint64_t id = 0;
            std::vector<std::shared_ptr<ButtonWidget>> rows;
        };
        auto st = std::make_shared<State>();
        auto title = std::make_shared<TextWidget>(fbx::xkit::trf("Open “{0}” with", {files::shown(name)}), 17.0f);
        auto list = std::make_shared<FlexColumn>();
        list->setGap(4);
        list->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        std::vector<std::string> words(apps.size());
        for (size_t i = 0; i < apps.size(); ++i) words[i] = fbx::xkit::tr(apps[i].name) + (apps[i].usual ? "  " + fbx::xkit::tr("(what opens it now)") : "");
        // The picked one: lit, and ticked (not by its colour alone).
        auto paint = [st, theme, words] {
            for (size_t i = 0; i < st->rows.size(); ++i) {
                const bool on = i == st->picked;
                Color c = theme.accent;
                c.a = on ? 0.35f : 0.0f;
                st->rows[i]->setBackgroundColor(c);
                st->rows[i]->setText((on ? ICON_CHECK "  " : "     ") + words[i]);
                st->rows[i]->setAccessibilityLabel(on ? fbx::xkit::trf("{0}, picked", {words[i]}) : words[i]);
            }
            XApplication::requestFrame();
        };
        auto go = [st, apps, path, type, say] {
            if (st->picked >= apps.size()) return;
            const App& a = apps[st->picked];
            if (st->always) setUsual(type, a.id);
            if (st->id) OverlayManager::instance().dismiss(std::exchange(st->id, 0));
            launch(a.id, path);
            say(fbx::xkit::trf("Opening with {0}…", {fbx::xkit::tr(a.name)}));
        };
        for (size_t i = 0; i < apps.size(); ++i) {
            auto text = std::make_shared<TextWidget>(words[i], textSize(TextRole::Body));
            auto b = std::make_shared<ButtonWidget>(text, [st, i, paint, go] {
                if (st->picked == i) { XApplication::post(go); return; }     // (a second click opens)
                st->picked = i;
                paint();
            });
            b->setPadding(10);
            b->setBorderRadius(radius::control);
            st->rows.push_back(b);
            list->addChild(b);
        }
        paint();
        const std::string ending = name.rfind('.') != std::string::npos && name.rfind('.') > 0 ? name.substr(name.rfind('.')) : "";
        auto always = std::make_shared<CheckboxWidget>(false, [st](bool on) { st->always = on; });
        const std::string always_words = ending.empty() ? fbx::xkit::tr("Always use this app for this kind of file") : fbx::xkit::trf("Always use this app to open {0} files", {ending});
        always->setAccessibilityLabel(always_words);
        auto always_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{always, std::make_shared<TextWidget>(always_words, textSize(TextRole::Body))});
        always_row->setGap(8);
        always_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
        auto open_b = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(fbx::xkit::tr("Open"), textSize(TextRole::Body)), [go] { XApplication::post(go); });
        open_b->setPadding(8);
        open_b->setColor(theme.accent);
        auto cancel = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(fbx::xkit::tr("Cancel"), textSize(TextRole::Body)), [st] {
            if (st->id) OverlayManager::instance().dismiss(std::exchange(st->id, 0));
            XApplication::requestFrame();
        });
        cancel->setPadding(8);
        auto buttons = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{cancel, open_b});
        buttons->setGap(8);
        buttons->setMainAxisAlignment(MainAxisAlignment::End);
        auto card = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{title, list, always_row, buttons});
        card->setGap(12);
        card->setPadding(20);
        card->setBackgroundColor(ThemeRole::SurfaceRaised);
        card->setRaised(true);
        card->setBorderRadius(radius::card);
        card->setFixedSize(420.0f, 0);
        card->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        card->setAccessibilityLabel(fbx::xkit::tr("Open with"));
        OverlaySpec spec;
        spec.content = card;
        if (at) { spec.anchor = *at; spec.preferred = overlay::Side::Right; }
        else spec.centered = true;
        spec.modal = false;                   // (a click beside it, or Esc, puts it away)
        spec.on_dismiss = [st] { st->id = 0; };
        st->id = OverlayManager::instance().show(std::move(spec));
        XApplication::announce(fbx::xkit::trf(apps.size() == 1 ? "Open with. {0} app. {1} is picked." : "Open with. {0} apps. {1} is picked.", {std::to_string(apps.size()), fbx::xkit::tr(apps.front().name)}));
        XApplication::requestFrame();
    });
}

}  // namespace openwith
