// The notification a terminal shows when background work ends out of sight:
// which dialect for which terminal, and that nothing in the text can end the
// sequence early.
#include "agtest.hpp"

#include "xibe/runtime/terminal_alert.hpp"

#include <map>
#include <string>

namespace ta = xibe::terminal_alert;

namespace {
ta::Dialect of(std::map<std::string, std::string> env) {
    return ta::detect([&](const char* n) -> std::string_view {
        const auto it = env.find(n);
        return it == env.end() ? std::string_view{} : std::string_view{it->second};
    });
}
}  // namespace

TEST_CASE("alert: each terminal gets the dialect it speaks, the rest a bell") {
    CHECK(of({{"TERM", "xterm-kitty"}}) == ta::Dialect::Osc99);
    CHECK(of({{"KITTY_WINDOW_ID", "1"}, {"TERM", "xterm-256color"}}) == ta::Dialect::Osc99);
    CHECK(of({{"TERM_PROGRAM", "iTerm.app"}}) == ta::Dialect::Osc9);
    CHECK(of({{"TERM_PROGRAM", "ghostty"}}) == ta::Dialect::Osc777);
    CHECK(of({{"TERM", "xterm-ghostty"}}) == ta::Dialect::Osc777);   // over ssh
    CHECK(of({{"TERM", "foot-extra"}}) == ta::Dialect::Osc777);
    CHECK(of({{"TERM_PROGRAM", "Apple_Terminal"}}) == ta::Dialect::Bell);
    CHECK(of({}) == ta::Dialect::Bell);
    // tmux swallows the sequence but passes a bell on, whatever is outside.
    CHECK(of({{"TMUX", "/tmp/x,1,0"}, {"KITTY_WINDOW_ID", "1"}}) == ta::Dialect::Bell);
}

TEST_CASE("alert: the text cannot break out of the sequence") {
    const std::string evil = "npm \x1b\\\x1b]52;c;cHduZWQ=\a test\n;done \xc2\x9c!";
    for (auto d : {ta::Dialect::Osc9, ta::Dialect::Osc777, ta::Dialect::Osc99}) {
        const auto s = ta::sequence(d, "xi;be\x1b", evil);
        // Only our own introducers and terminators.
        std::size_t esc = 0;
        for (char c : s) esc += c == '\x1b';
        CHECK(esc == (d == ta::Dialect::Osc99 ? 4u : 2u));
        CHECK(s.find('\a') == std::string::npos);
        CHECK(s.find("\xc2\x9c") == std::string::npos);
        CHECK(s.find('\n') == std::string::npos);
        CHECK(s.ends_with("\x1b\\"));
    }
    CHECK(ta::sequence(ta::Dialect::Osc777, "a;b", "c;d") == "\x1b]777;notify;a,b;c;d\x1b\\");
    CHECK(ta::sequence(ta::Dialect::Bell, "x", "y") == "\a");
    // Long text is cut on a character, not through one.
    std::string cjk;
    for (int i = 0; i < 200; ++i) cjk += "\xe6\xbc\xa2";
    const auto cut = ta::sequence(ta::Dialect::Osc9, "x", cjk);
    CHECK(cut.size() < 230);
    CHECK(cut.find("\xe6\xbc\xa2\xe2\x80\xa6") != std::string::npos);
}
