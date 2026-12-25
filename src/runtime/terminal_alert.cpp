// terminal_alert.cpp — see terminal_alert.hpp.

#include "xibe/runtime/terminal_alert.hpp"

#include <maya/host/effects.hpp>

#include "xibe/tool/util/utf8.hpp"

namespace xibe::terminal_alert {

Dialect detect(const std::function<std::string_view(const char*)>& env) {
    // Inside a multiplexer the outer terminal's variables are still set, but
    // the multiplexer eats its sequences. It does pass a bell on.
    if (!env("TMUX").empty() || !env("STY").empty() || !env("ZELLIJ").empty()) return Dialect::Bell;
    const auto program = env("TERM_PROGRAM");
    // TERM is what crosses ssh; TERM_PROGRAM does not.
    const auto term = env("TERM");
    if (!env("KITTY_WINDOW_ID").empty() || term == "xterm-kitty") return Dialect::Osc99;
    if (program == "iTerm.app") return Dialect::Osc9;
    if (program == "ghostty" || program == "WezTerm" || program == "WarpTerminal"
        || term == "xterm-ghostty" || term == "wezterm"
        || term.starts_with("foot") || term.starts_with("rxvt"))
        return Dialect::Osc777;
    return Dialect::Bell;
}

namespace {
// One line, no control bytes, no longer than a notification shows.
std::string line_of(std::string_view s, std::size_t max) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7f) {
            if (!out.empty() && out.back() != ' ') out += ' ';
        } else {
            out += c;
        }
    }
    // C1 controls as UTF-8 (C2 80..9F): 8-bit ESC \ and BEL's cousins.
    for (std::size_t i = 0; i + 1 < out.size();)
        if (static_cast<unsigned char>(out[i]) == 0xC2
            && static_cast<unsigned char>(out[i + 1]) < 0xA0)
            out.erase(i, 2);
        else
            ++i;
    if (out.size() > max) {
        out.resize(tools::util::safe_utf8_cut(out, max));
        out += "\xe2\x80\xa6";
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}
}  // namespace

std::string sequence(Dialect d, std::string_view title_in, std::string_view body_in) {
    std::string title = line_of(title_in, 80);
    const std::string body = line_of(body_in, 200);
    switch (d) {
        case Dialect::Osc99:
            // Two parts of one notification: d=0 says more is coming.
            return maya::osc(99, "i=xibe:d=0;" + title).sequence
                 + maya::osc(99, "i=xibe:d=1:p=body;" + body).sequence;
        case Dialect::Osc777:
            // ';' separates the fields; only the body, the last, may hold one.
            for (char& c : title) if (c == ';') c = ',';
            return maya::osc(777, "notify;" + title + ";" + body).sequence;
        case Dialect::Osc9:
            return maya::osc(9, title + ": " + body).sequence;
        case Dialect::Bell: break;
    }
    return "\a";
}

}  // namespace xibe::terminal_alert
