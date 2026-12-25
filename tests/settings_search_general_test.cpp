// settings_search_general_test — #133: the hub search must find the General
// hub's own rows (toggles like "Keep retrying on errors"), not only the
// fields of the form panes, and opening such a hit lands on that row.

#include "agtest.hpp"

#include "xibe/runtime/app/update.hpp"
#include "xibe/runtime/app/update/internal.hpp"   // settings_search_index
#include "xibe/runtime/panel/settings/categories.hpp"
#include "xibe/runtime/panel/settings/items.hpp"

#include <string>

namespace pn = xibe::ui::panel;
namespace se = xibe::settings;
using namespace xibe;

TEST_CASE("settings search: every General action row is indexed") {
    Model m;
    const auto rows = se::items_for(m, se::Category::General);
    const auto idx  = app::detail::settings_search_index(m);
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        const auto& r = rows[static_cast<std::size_t>(i)];
        if (r.action == se::Action::None) continue;
        bool found = false;
        for (const auto& h : idx)
            if (h.pane == se::ListOpen::Pane::General && h.item == i
                && h.label == r.primary) found = true;
        INFO(r.primary);
        CHECK(found);
    }
}

TEST_CASE("settings search: \"retry\" finds and opens Keep retrying on errors") {
    Model m;
    m = app::update(std::move(m),
                    Msg{OpenSettingsList{se::Category::General}}).first;
    REQUIRE(m.ui.panel.is<pn::SettingsList>());
    for (char32_t c : std::u32string{U"retry"})
        m = app::update(std::move(m), Msg{SettingsSearchInput{c}}).first;

    const auto* o = m.ui.panel.get<pn::SettingsList>();
    REQUIRE(o);
    const auto hits = se::search(o->index_rows, o->query);
    REQUIRE(!hits.empty());
    const auto& top = o->index_rows[static_cast<std::size_t>(hits.front())];
    CHECK(top.label == "Keep retrying on errors");
    CHECK(top.pane == se::ListOpen::Pane::General);

    m = app::update(std::move(m), Msg{SettingsListActivate{}}).first;
    const auto* hub = m.ui.panel.get<pn::SettingsList>();
    REQUIRE(hub);
    CHECK(hub->concern == se::Category::General);
    CHECK(hub->query.empty());
    const auto rows = se::items_for(m, se::Category::General);
    REQUIRE(hub->index >= 0);
    REQUIRE(hub->index < static_cast<int>(rows.size()));
    CHECK(rows[static_cast<std::size_t>(hub->index)].primary
          == "Keep retrying on errors");

    // Esc returns to the search, query intact.
    m = app::update(std::move(m), Msg{CloseSettingsList{}}).first;
    const auto* back = m.ui.panel.get<pn::SettingsList>();
    REQUIRE(back);
    CHECK(back->query == "retry");
}

TEST_CASE("settings: Background commands cycles react, note, silent and saves") {
    Model m;
    m = app::update(std::move(m), Msg{OpenSettingsList{se::Category::General}}).first;
    const auto row_of = [](const Model& mm) {
        const auto rows = se::items_for(mm, se::Category::General);
        for (int i = 0; i < static_cast<int>(rows.size()); ++i)
            if (rows[static_cast<std::size_t>(i)].action == se::Action::CycleBackgroundNotify) {
                // Named for what it governs; "job" is not a word the UI uses.
                CHECK(rows[static_cast<std::size_t>(i)].primary == "Background commands");
                CHECK(rows[static_cast<std::size_t>(i)].secondary.find("job") == std::string::npos);
                return std::pair{i, rows[static_cast<std::size_t>(i)].secondary};
            }
        return std::pair{-1, std::string{}};
    };
    auto [idx, text] = row_of(m);
    REQUIRE(idx >= 0);
    CHECK(text.starts_with("react"));
    for (const char* want : {"message", "off", "turn"}) {
        m.ui.panel.get<pn::SettingsList>()->index = row_of(m).first;
        m = app::update(std::move(m), Msg{SettingsListActivate{}}).first;
        CHECK(m.d.persisted.background_notify == want);
    }
    CHECK(row_of(m).second.starts_with("react"));
}

TEST_CASE("settings: every value row reads 'value · what it does'") {
    Model m;
    for (const auto& r : se::items_for(m, se::Category::General)) {
        if (r.control == se::Item::Control::None) continue;
        INFO(r.primary);
        const auto cut = r.secondary.find(" \xc2\xb7 ");
        REQUIRE(cut != std::string::npos);
        CHECK(cut > 0);
        CHECK(cut <= 24);   // the value fits on the row beside the label
        CHECK(r.secondary.size() > cut + 3);
    }
}

TEST_CASE("settings: ←/→ step a cycle both ways and set a switch") {
    Model m;
    m = app::update(std::move(m), Msg{OpenSettingsList{se::Category::General}}).first;
    const auto focus = [&](se::Action a) {
        const auto rows = se::items_for(m, se::Category::General);
        for (int i = 0; i < static_cast<int>(rows.size()); ++i)
            if (rows[static_cast<std::size_t>(i)].action == a)
                m.ui.panel.get<pn::SettingsList>()->index = i;
    };
    focus(se::Action::CycleToolProfile);
    m.d.persisted.tool_profile = "auto";
    m = app::update(std::move(m), Msg{SettingsListStep{1}}).first;
    CHECK(m.d.persisted.tool_profile == "core");
    m = app::update(std::move(m), Msg{SettingsListStep{-1}}).first;
    CHECK(m.d.persisted.tool_profile == "auto");
    m = app::update(std::move(m), Msg{SettingsListStep{-1}}).first;
    CHECK(m.d.persisted.tool_profile == "full");   // wraps

    focus(se::Action::CycleBackgroundNotify);
    m = app::update(std::move(m), Msg{SettingsListStep{-1}}).first;
    CHECK(m.d.persisted.background_notify == "off");

    focus(se::Action::CycleBackgroundAlert);
    for (const char* want : {"bell", "off", "auto"}) {
        m = app::update(std::move(m), Msg{SettingsListStep{1}}).first;
        CHECK(m.d.persisted.background_alert == want);
    }

    // A switch: → turns it on, again does nothing; ← turns it off.
    focus(se::Action::ToggleCommitAttribution);
    m.d.persisted.commit_attribution = false;
    m = app::update(std::move(m), Msg{SettingsListStep{1}}).first;
    CHECK(m.d.persisted.commit_attribution);
    m = app::update(std::move(m), Msg{SettingsListStep{1}}).first;
    CHECK(m.d.persisted.commit_attribution);
    m = app::update(std::move(m), Msg{SettingsListStep{-1}}).first;
    CHECK(!m.d.persisted.commit_attribution);

    // A door ignores ←/→.
    focus(se::Action::OpenPrefill);
    m = app::update(std::move(m), Msg{SettingsListStep{1}}).first;
    CHECK(m.ui.panel.is<pn::SettingsList>());
}
