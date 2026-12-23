#include "xibe/tool/agent_feed.hpp"

#include <algorithm>

#include "xibe/tool/util/utf8.hpp"

namespace xibe::tools::agent_feed {

namespace {

constexpr std::string_view kSaidLead = "\n  \xe2\x96\xb8 ";   // "\n  ▸ "

[[nodiscard]] bool says_nothing(std::string_view s) noexcept {
    return s.find_first_not_of(" \t\r") == std::string_view::npos;
}

}  // namespace

std::string reply_snapshot(std::string_view log, std::string_view text, std::string_view thinking) {
    text     = util::progress_tail(text, kSaidKeep);
    thinking = util::progress_tail(thinking, kThoughtPiece);
    std::string out;
    out.reserve(std::min(log.size(), kLogKeep) + text.size() + thinking.size() + 16);
    out += util::progress_tail(log, kLogKeep);
    if (!says_nothing(text)) {
        out += kSaidLead;
        out += text;
    }
    if (!says_nothing(thinking)) {
        out += '\n';
        out += kThoughtMark;
        out += thinking;
    }
    return out;
}

Reply split_reply(std::string_view snap) noexcept {
    Reply r;
    // Thinking is last. Its mark is looked for at a line start only: a
    // private-use code point inside the model's own words is content.
    for (std::size_t at = 0; (at = snap.find(kThoughtMark, at)) != std::string_view::npos; ++at)
        if (at == 0 || snap[at - 1] == '\n') {
            r.thought = snap.substr(at + kThoughtMark.size());
            snap      = snap.substr(0, at == 0 ? 0 : at - 1);
            break;
        }
    if (const auto p = snap.find(kSaidLead); p != std::string_view::npos) {
        r.said = snap.substr(p + kSaidLead.size());
        snap   = snap.substr(0, p);
    }
    r.log = snap;
    return r;
}

void Prose::said(std::string_view text) {
    if (says_nothing(text) || said_ >= kSaidKeep) return;
    text = util::progress_tail(text, kSaidKeep - said_);
    said_ += text.size();
    pieces_.push_back({text, false});
}

void Prose::thought(std::string_view text) {
    if (says_nothing(text) || thought_ >= kThoughtKeep) return;
    text = util::progress_tail(text, std::min(kThoughtPiece, kThoughtKeep - thought_));
    thought_ += text.size();
    pieces_.push_back({text, true});
}

std::string Prose::str() const {
    std::string out;
    out.reserve(said_ + thought_ + pieces_.size() * 8);
    for (auto it = pieces_.rbegin(); it != pieces_.rend(); ++it) {
        if (!it->thought) {
            if (!out.empty()) out += '\n';
            out += it->text;
            continue;
        }
        // Every thinking line carries the mark, so a reader that starts
        // anywhere (a tail cut, the newest three lines) still knows.
        std::string_view rest = it->text;
        while (!rest.empty()) {
            const auto nl = rest.find('\n');
            const std::string_view line = rest.substr(0, nl);
            if (!says_nothing(line)) {
                if (!out.empty()) out += '\n';
                out += kThoughtMark;
                out += line;
            }
            if (nl == std::string_view::npos) break;
            rest.remove_prefix(nl + 1);
        }
    }
    return out;
}

std::string compose(std::string_view status, std::string_view log, const Prose& prose) {
    status = status.substr(0, 512);
    log = util::progress_tail(log, kLogKeep);
    const std::string all = prose.str();
    // The marks on thinking lines add to the pieces' own caps; the oldest
    // lines go first. Cut at a line start, so no line loses its mark.
    const std::string_view said = util::progress_tail(all, kMax - status.size() - log.size() - 8);
    std::string out;
    out.reserve(status.size() + log.size() + said.size() + 8);
    out += status;
    out += '\n';
    out += log;
    if (!said.empty()) {
        out += '\n';
        out += kProseMark;
        out += said;
    }
    return out;
}

Parts split(std::string_view feed) noexcept {
    Parts p;
    if (feed.starts_with(kStatusMark)) {
        const auto nl = feed.find('\n');
        p.status = feed.substr(kStatusMark.size(), nl == std::string_view::npos ? nl : nl - kStatusMark.size());
        feed = nl == std::string_view::npos ? std::string_view{} : feed.substr(nl + 1);
    }
    if (feed.starts_with(kProseMark)) {
        p.prose = feed.substr(kProseMark.size());
        feed    = {};
    } else if (const auto at = feed.find(std::string{"\n"} + std::string{kProseMark});
               at != std::string_view::npos) {
        p.prose = feed.substr(at + 1 + kProseMark.size());
        feed    = feed.substr(0, at);
    }
    while (!feed.empty() && feed.front() == '\n') feed.remove_prefix(1);
    p.log = feed;
    return p;
}

std::vector<Line> newest_lines(std::string_view prose, std::size_t rows, bool with_thought) {
    std::vector<Line> out;
    for (std::size_t end = prose.size(); end > 0 && out.size() < rows;) {
        const auto nl = prose.rfind('\n', end - 1);
        const std::size_t beg = nl == std::string_view::npos ? 0 : nl + 1;
        Line ln{prose.substr(beg, end - beg), false};
        if (ln.text.starts_with(kThoughtMark)) {
            ln.text.remove_prefix(kThoughtMark.size());
            ln.thought = true;
        }
        if (!says_nothing(ln.text) && (with_thought || !ln.thought)) out.push_back(ln);
        if (nl == std::string_view::npos) break;
        end = nl;
    }
    std::ranges::reverse(out);
    return out;
}

std::string plain(std::string_view feed) {
    const Parts p = split(feed);
    std::string out;
    out.reserve(feed.size() + 64);
    if (!p.status.empty()) {
        out += kStatusMark;
        out += p.status;
    }
    if (!p.log.empty()) {
        if (!out.empty()) out += '\n';
        out += p.log;
    }
    bool first = true;
    for (const Line& ln : newest_lines(p.prose, static_cast<std::size_t>(-1))) {
        out += !out.empty() && first ? "\n\n" : out.empty() ? "" : "\n";
        first = false;
        if (ln.thought) out += "\xe2\x9c\xa6 ";   // ✦
        out += ln.text;
    }
    return out;
}

} // namespace xibe::tools::agent_feed
