#pragma once
// A notification the TERMINAL shows, for work that ends while the user is in
// another window. The card in the thread and the line in the status bar are
// only seen by someone looking at xibe; this is for when nobody is.
//
// There is no one sequence for it, and a wrong one is silent, so the dialect
// is picked once at launch from what the terminal says it is. Anything not
// recognised gets the bell, which every terminal turns into its own signal
// (a sound, a badge on the tab, an urgent window), tmux and screen included.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace xibe::terminal_alert {

enum class Dialect : std::uint8_t {
    Bell,     // BEL
    Osc9,     // iTerm2: one line of text
    Osc777,   // foot, Ghostty, WezTerm, Warp, urxvt: title and body
    Osc99,    // kitty: title and body
};

// `env` looks a variable up ("" when unset). Only app/env.cpp hands it the
// real environment.
[[nodiscard]] Dialect detect(const std::function<std::string_view(const char*)>& env);

// The whole sequence. Control characters are dropped from both strings: they
// carry a command line or a model's words, and an ESC in one would end the
// sequence early and hand the rest to the terminal.
[[nodiscard]] std::string sequence(Dialect d, std::string_view title, std::string_view body);

}  // namespace xibe::terminal_alert
