// tool_body_preview — generic line-oriented tools:
// grep / glob / list_dir / web_search / git_status / git_log / git_commit.
//
// grep gets a STRUCTURED body: xibe's grep emits markdown
// (`## Matches in <path>` headers, `### [sym ›] L<s>-<e>` block tags,
// fenced code rows). grep_body() re-derives per-row line numbers from the
// block tags (rows inside a block are contiguous, so start+index is exact)
// and synthesizes the canonical `path:line:text` shape that
// maya::Kind::GrepMatches renders as a grouped path → right-aligned
// line-number table. The cross-tool grep_hits index (tool_body_common)
// parses the same markdown for FileRead highlights.
//
// The remaining tools render a head+tail CodeBlock preview with
// tail_only OFF: their output is HEAD-heavy (top-ranked files, first
// entries, freshest commits) and ends with pagination/truncation chatter,
// so a tail-anchored window showed exactly the wrong half.
//
// Body renders in text_tertiary (dim) — the category color lives on the
// header NAME where it carries the visual identity; making bodies colorful
// too creates noise and competes with the prose-style markdown above the
// tool group. Only a DONE tool produces a body; otherwise returns false to
// fall through to the shared Failure fallback.

#include "tool_body_common.hpp"

#include <algorithm>
#include <cctype>
#include <deque>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <maya/runtime.hpp>   // loop_bound

#include "xibe/runtime/view/palette.hpp"
#include "xibe/runtime/view/thread/turn/agent_timeline/tool_args.hpp"

namespace xibe::ui::detail {

namespace {

// Parse the trailing `L<start>` out of a `### [breadcrumb ›] L<s>-<e>` block
// tag. Returns 0 when the tag doesn't carry one.
int block_start_line(std::string_view tag) {
    // The line-range marker is the LAST `L<digits>` run on the line (a
    // breadcrumb could itself contain "L"; the range is always terminal).
    for (std::size_t i = tag.size(); i-- > 0;) {
        if (tag[i] != 'L') continue;
        std::size_t j = i + 1;
        int v = 0;
        bool got = false;
        while (j < tag.size() && tag[j] >= '0' && tag[j] <= '9') {
            v = v * 10 + (tag[j] - '0');
            ++j;
            got = true;
        }
        if (got && (j >= tag.size() || tag[j] == '-')) return v;
    }
    return 0;
}

// Tells which rows of a grep block are hits. grep's markdown doesn't mark
// them, so re-test each row with the call's own pattern, using the same
// case/word rules and the same literal fallback for a bad regex.
class HitTest {
public:
    explicit HitTest(const nlohmann::json& args) {
        pat_ = safe_arg(args, "pattern");
        // find_references searches for `symbol` as a whole word.
        const bool symbol = pat_.empty() && !safe_arg(args, "symbol").empty();
        if (symbol) pat_ = safe_arg(args, "symbol");
        // The tool's own rule (check_grep): an explicit case_sensitive wins;
        // without one, an uppercase letter in the pattern makes it exact.
        // Letters of an escape (\W, \S, \D) aren't ones the user typed.
        // Ignoring the smart half marked `session` context rows as hits of
        // a search for `Session`.
        const bool explicit_case = args.is_object() && args.contains("case_sensitive")
                                && args["case_sensitive"].is_boolean();
        bool sensitive = explicit_case && args["case_sensitive"].get<bool>();
        if (!explicit_case)
            for (std::size_t i = 0; i < pat_.size(); ++i) {
                if (pat_[i] == '\\') { ++i; continue; }
                if (std::isupper(static_cast<unsigned char>(pat_[i]))) { sensitive = true; break; }
            }
        icase_ = !symbol && !sensitive;
        const bool word = symbol || (args.is_object() && args.contains("word")
                       && args["word"].is_boolean() && args["word"].get<bool>());
        if (pat_.empty()) return;
        auto flags = std::regex::ECMAScript | std::regex::optimize;
        if (icase_) flags |= std::regex::icase;
        if (auto ex = safe_arg(args, "exclude"); !ex.empty()) {
            try { ex_.emplace(ex, flags); } catch (const std::regex_error&) {}
        }
        try {
            re_.emplace(word ? "\\b(?:" + pat_ + ")\\b" : pat_, flags);
        } catch (const std::regex_error&) {
            re_.reset();   // searched as text, like the tool does
        }
    }
    [[nodiscard]] bool usable() const { return !pat_.empty(); }

    // The exact text the pattern matched in `rows`, '\n'-separated, for
    // in-place highlighting. Running the real regex means any pattern
    // lights up -- `resolve\(`, `foo.*bar`, `\bid\b` -- not only plain
    // literals. Falls back to the pattern itself when it isn't a valid
    // regex (the tool searched it as text then). Capped so a pattern like
    // `.` can't hand the renderer thousands of needles.
    [[nodiscard]] std::string matched_needles(std::string_view rows) const {
        if (pat_.empty()) return {};
        if (!re_) return pat_;
        std::vector<std::string> seen;
        std::size_t pos = 0;
        while (pos < rows.size() && seen.size() < 32) {
            auto nl = rows.find('\n', pos);
            if (nl == std::string_view::npos) nl = rows.size();
            std::string_view row = rows.substr(pos, std::min<std::size_t>(nl - pos, 4096));
            pos = nl + 1;
            // Rows are `path:line:text`; only the text is ever highlighted.
            // Skip a Windows drive-letter colon (`C:\...`) in the path.
            const std::size_t from =
                (row.size() > 2 && row[1] == ':' && (row[2] == '\\' || row[2] == '/')) ? 2 : 0;
            if (auto c1 = row.find(':', from); c1 != std::string_view::npos)
                if (auto c2 = row.find(':', c1 + 1); c2 != std::string_view::npos)
                    row.remove_prefix(c2 + 1);
            try {
                for (std::cregex_iterator it(row.data(), row.data() + row.size(), *re_), end;
                     it != end && seen.size() < 32; ++it) {
                    std::string m = it->str();
                    if (m.size() < 2 || m.size() > 120 || m.find('\n') != std::string::npos)
                        continue;
                    if (std::find(seen.begin(), seen.end(), m) == seen.end())
                        seen.push_back(std::move(m));
                }
            } catch (const std::regex_error&) { break; }
        }
        std::string out;
        for (const auto& s : seen) {
            if (!out.empty()) out += '\n';
            out += s;
        }
        return out;
    }

    [[nodiscard]] bool hit(std::string_view row) const {
        if (row.size() > 4096) row = row.substr(0, 4096);   // bound regex cost
        if (ex_) {
            try { if (std::regex_search(row.begin(), row.end(), *ex_)) return false; }
            catch (const std::regex_error&) {}
        }
        if (re_) {
            try { return std::regex_search(row.begin(), row.end(), *re_); }
            catch (const std::regex_error&) { return false; }
        }
        if (!icase_) return row.find(pat_) != std::string_view::npos;
        auto lo = [](unsigned char c) { return std::tolower(c); };
        return std::search(row.begin(), row.end(), pat_.begin(), pat_.end(),
                           [&](char a, char b) { return lo(a) == lo(b); })
               != row.end();
    }
private:
    std::string pat_;
    bool icase_ = true;
    std::optional<std::regex> re_;
    std::optional<std::regex> ex_;
};

// Walk grep's markdown (`## Matches in <path>`, `### [sym ›] L<s>-<e>`, fenced
// rows): block(path, start) at each block tag, row(path, line, text) for each
// row inside its fence. Rows of a block are contiguous, so start + index is
// the row's real line number. The headline ("Found N matches…"), the paging
// trailer and blank separators are passed over.
template <class Block, class Row>
void walk_grep(std::string_view raw, Block&& block, Row&& row) {
    constexpr std::string_view kPathTag  = "## Matches in ";
    constexpr std::string_view kBlockTag = "### ";
    std::string_view path;
    int  next_line = 0;
    bool in_fence  = false;
    for (std::size_t pos = 0; pos < raw.size();) {
        const auto nl  = raw.find('\n', pos);
        const auto end = (nl == std::string::npos) ? raw.size() : nl;
        const std::string_view line(raw.data() + pos, end - pos);
        pos = (nl == std::string::npos) ? raw.size() : nl + 1;
        if (in_fence) {
            if (line.starts_with("```")) { in_fence = false; continue; }
            if (!path.empty() && next_line > 0) row(path, next_line++, line);
            continue;
        }
        if (line.starts_with(kPathTag)) {
            path = line.substr(kPathTag.size());
        } else if (line.starts_with(kBlockTag)) {
            next_line = block_start_line(line);
            if (!path.empty() && next_line > 0) block(path, next_line);
        } else if (line.starts_with("```")) {
            in_fence = true;
        }
    }
}

// One grep call's hit lines, kept so a frame doesn't run the call's regex
// over its rows again: the index is rebuilt every frame a batch is live.
// The output of a settled call never changes, so id + size names it.
struct HitLines {
    using Lines = std::vector<std::pair<std::string, int>>;
    static constexpr std::size_t kCap = 64;
    std::unordered_map<std::string, std::shared_ptr<const Lines>> map;
    std::deque<std::string> order;   // oldest first
};
maya::loop_bound<HitLines> g_hit_lines;

HitLines::Lines hit_lines_of(const ToolUse& tc, std::string_view raw) {
    const HitTest test{tc.args};
    HitLines::Lines out;
    // A block with no row the card-side test accepts (a regex feature
    // std::regex lacks, a multiline pattern, a tool with no pattern) still
    // points somewhere: its first line, as before.
    std::string_view open_path;
    int  open_start = 0;
    bool open_hit   = false;
    const auto close = [&] {
        if (open_start > 0 && !open_hit) out.emplace_back(std::string{open_path}, open_start);
    };
    walk_grep(raw,
        [&](std::string_view path, int start) {
            close();
            open_path = path; open_start = start; open_hit = false;
        },
        [&](std::string_view path, int line, std::string_view text) {
            if (!test.usable() || !test.hit(text)) return;
            out.emplace_back(std::string{path}, line);
            open_hit = true;
        });
    close();
    return out;
}

} // namespace

void accumulate_grep_hits(const ToolUse& tc, GrepHits& out) {
    const std::string_view raw = card_output(tc);
    if (raw.empty()) return;
    std::string key = tc.id.value;
    key += '|';
    key += std::to_string(raw.size());
    auto lines = g_hit_lines.with([&](HitLines& c) -> std::shared_ptr<const HitLines::Lines> {
        if (auto it = c.map.find(key); it != c.map.end()) return it->second;
        return nullptr;
    });
    if (!lines) {
        lines = std::make_shared<const HitLines::Lines>(hit_lines_of(tc, raw));
        // Only a settled call is kept: a running one has no final output.
        if (tc.is_terminal() && !tc.id.value.empty())
            g_hit_lines.with([&](HitLines& c) {
                if (c.map.emplace(key, lines).second) c.order.push_back(key);
                while (c.order.size() > HitLines::kCap) {
                    c.map.erase(c.order.front());
                    c.order.pop_front();
                }
            });
    }
    for (const auto& [path, line] : *lines) out[path].insert(line);
}

bool grep_body(const ToolUse& tc, maya::ToolBodyPreview::Config& out) {
    using Kind = maya::ToolBodyPreview::Kind;
    if (!tc.is_done()) return false;
    const std::string_view raw = card_output(tc);
    if (raw.empty()) return true;

    // Walk the markdown shape and synthesize `path:line:text` rows. `rows`
    // keeps every row; `hits` only the ones the pattern matches, which is
    // what the card shows (a 1-match block with 20 lines of context used to
    // preview its first 8 context lines and never the match).
    //
    // The path is the one a person reads: relative to where xibe was
    // started, as every card's header already shows it. grep prints
    // absolute paths for the model, and a card of them was mostly prefix.
    const HitTest test{tc.args};
    std::string rows, hits;
    rows.reserve(raw.size());
    std::string_view shown_of;   // the tag line `shown` was made from
    std::string shown;
    walk_grep(raw,
        [](std::string_view, int) {},
        [&](std::string_view path, int line_no, std::string_view line) {
            if (path.data() != shown_of.data()) {
                shown_of = path;
                shown = pretty_path(std::string{path});
            }
            std::string row = shown;
            row += ':';
            row += std::to_string(line_no);
            row += ':';
            row += line;
            row += '\n';
            if (test.usable() && test.hit(line)) hits += row;
            rows += row;
        });

    if (rows.empty()) {
        // No parsable fences (no-matches message, size-cap notice, an MCP
        // grep with a different shape) — keep the raw text readable.
        out.kind = Kind::CodeBlock;
        out.text = std::string{raw};
        out.text_color = text_primary;   // plain output reads as normal text
        out.tail_only = false;
        return true;
    }
    out.kind = Kind::GrepMatches;
    // No row matched card-side (a regex feature std::regex lacks, a
    // multiline pattern): show every row rather than nothing.
    out.text = hits.empty() ? std::move(rows) : std::move(hits);
    out.text_color = text_primary;   // plain output reads as normal text
    // Light up the searched-for text inside each hit: whatever the regex
    // actually matched in the rows shown. A grep points at a thing; the row
    // should too.
    out.match_needle = test.matched_needles(out.text);
    return true;
}

bool generic_list_body(const ToolUse& tc, maya::ToolBodyPreview::Config& out) {
    using Kind = maya::ToolBodyPreview::Kind;
    if (!tc.is_done()) return false;
    if (tc.name.value == "git_status") {
        // The header already says branch and counts. Keep only the porcelain
        // file rows, with the two-letter code spelled as a word.
        std::string rows;
        const std::string_view s = card_output(tc);
        for (std::size_t p = 0; p < s.size();) {
            auto e = s.find('\n', p);
            if (e == std::string_view::npos) e = s.size();
            const auto ln = s.substr(p, e - p);
            p = e + 1;
            if (ln.size() < 4 || ln[2] != ' ') continue;
            const auto code = ln.substr(0, 2);
            const char* word =
                code == "??" ? "new      " :
                code.find('D') != std::string_view::npos ? "deleted  " :
                code.find('A') != std::string_view::npos ? "added    " :
                code.find('R') != std::string_view::npos ? "renamed  " :
                code.find('U') != std::string_view::npos ? "conflict " :
                code.find('M') != std::string_view::npos ? "modified " : nullptr;
            if (!word) continue;
            rows += word;
            rows += ln.substr(3);
            rows += '\n';
        }
        if (!rows.empty()) {
            rows.pop_back();
            out.kind = Kind::CodeBlock;
            out.text = std::move(rows);
            out.text_color = text_primary;
            out.tail_only = false;
            return true;
        }
    }
    if (!card_output(tc).empty()) {
        out.kind = Kind::CodeBlock;
        out.text = clean_output(card_output(tc));
        out.text_color = text_primary;   // plain output reads as normal text
        // Head-heavy output: show the FIRST lines (plus a small tail via
        // the head_tail profile) instead of the tail-anchored window that
        // surfaced only the pagination footer.
        out.tail_only = false;
    }
    return true;
}

} // namespace xibe::ui::detail
