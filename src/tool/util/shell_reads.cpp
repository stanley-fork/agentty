#include "xibe/tool/util/shell_reads.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

namespace xibe::tools::util {

namespace {

using Words = std::vector<std::string>;

template <std::size_t N>
[[nodiscard]] bool one_of(std::string_view w, const std::array<std::string_view, N>& set) {
    return std::ranges::find(set, w) != set.end();
}

// `-o`, `-ofile`, `-ro` (bundled) or `--output[=x]`.
[[nodiscard]] bool has_flag(const Words& w, char brief, std::string_view full) {
    return std::any_of(w.begin() + 1, w.end(), [&](const std::string& a) {
        if (a.starts_with("--")) return !full.empty() && std::string_view{a}.substr(2).starts_with(full);
        return a.size() > 1 && a[0] == '-' && a.find(brief) != std::string::npos;
    });
}

// `sed -n 10,20p file`: a line range printed, no other script.
[[nodiscard]] bool sed_prints_lines(const Words& w) {
    if (w.size() < 3 || w[1] != "-n") return false;
    const std::string_view script = w[2];
    if (!script.ends_with('p')
        || script.find_first_not_of("0123456789,$p;") != std::string_view::npos)
        return false;
    return std::none_of(w.begin() + 3, w.end(),
                        [](const std::string& a) { return a.starts_with('-'); });
}

[[nodiscard]] bool git_reads(const Words& w) {
    static constexpr std::array<std::string_view, 9> kVerbs{
        "log", "show", "diff", "status", "blame", "ls-files", "rev-parse", "describe", "shortlog"};
    // The verb comes first: `git -c alias.x=!cmd x` runs cmd.
    return w.size() >= 2 && one_of(w[1], kVerbs)
        && std::none_of(w.begin() + 2, w.end(), [](const std::string& a) {
               return a.starts_with("--output") || a.starts_with("--ext");
           });
}

[[nodiscard]] bool command_reads(const Words& w) {
    static constexpr std::array<std::string_view, 42> kReaders{
        "ls", "cat", "head", "wc", "grep", "egrep", "fgrep", "du", "df", "stat", "pwd",
        "echo", "printf", "true", "which", "type", "uname", "whoami", "id", "printenv",
        "cut", "tr", "nl", "tac", "rev", "basename", "dirname", "realpath", "readlink",
        "cmp", "diff", "md5sum", "sha1sum", "sha256sum", "strings", "od", "hexdump",
        "column", "jq", "ps", "nproc", "lscpu"};
    const std::string_view name = w.front();
    if (one_of(name, kReaders)) return true;
    if (name == "tail") return !has_flag(w, 'f', "follow") && !has_flag(w, 'F', "retry");
    if (name == "sort") return !has_flag(w, 'o', "o") && !has_flag(w, 'T', "compress");
    if (name == "uniq")   // `uniq in out` writes out
        return std::all_of(w.begin() + 1, w.end(),
                           [](const std::string& a) { return a.starts_with('-'); });
    if (name == "rg") return !has_flag(w, '\0', "pre");
    if (name == "find")
        return std::none_of(w.begin() + 1, w.end(), [](const std::string& a) {
            return a.starts_with("-exec") || a.starts_with("-ok") || a == "-delete"
                || a.starts_with("-fprint") || a == "-fls";
        });
    if (name == "sed") return sed_prints_lines(w);
    if (name == "git") return git_reads(w);
    return false;
}

} // namespace

bool shell_only_reads(std::string_view s) {
    Words words;
    std::string word;
    bool in_word = false;   // "" is a word too
    bool any = false;

    const auto end_word = [&] {
        if (in_word) words.push_back(std::move(word));
        word.clear();
        in_word = false;
    };
    // False when the command just finished is not a reader.
    const auto end_command = [&] {
        end_word();
        if (words.empty()) return true;
        any = true;
        const bool ok = command_reads(words);
        words.clear();
        return ok;
    };

    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const char next = i + 1 < s.size() ? s[i + 1] : '\0';
        switch (c) {
            case '\'': {
                const auto close = s.find('\'', i + 1);
                if (close == std::string_view::npos) return false;
                word.append(s.substr(i + 1, close - i - 1));
                in_word = true;
                i = close;
                break;
            }
            case '"': {
                in_word = true;
                for (++i;; ++i) {
                    if (i >= s.size()) return false;
                    if (s[i] == '"') break;
                    if (s[i] == '`' || (s[i] == '$' && i + 1 < s.size() && s[i + 1] == '('))
                        return false;
                    if (s[i] == '\\' && i + 1 < s.size()) ++i;
                    word += s[i];
                }
                break;
            }
            case '\\':
                if (next == '\0') return false;
                ++i;
                if (next != '\n') { word += next; in_word = true; }
                break;
            case ' ': case '\t': end_word(); break;
            case '\n': case ';':
                if (!end_command()) return false;
                break;
            case '|':
                if (next == '|') ++i;
                if (!end_command()) return false;
                break;
            case '&':
                if (next != '&') return false;   // a background job, or &>file
                ++i;
                if (!end_command()) return false;
                break;
            case '>': {
                // Only the two harmless targets: /dev/null and another stream.
                if (word == "1" || word == "2") { word.clear(); in_word = false; }
                end_word();
                std::string_view rest = s.substr(i + 1);
                while (rest.starts_with(' ')) rest.remove_prefix(1);
                std::size_t len = 0;
                if (rest.starts_with("&1") || rest.starts_with("&2")) len = 2;
                else if (rest.starts_with("/dev/null")) len = 9;
                else return false;
                if (rest.size() > len
                    && std::string_view{" \t\n;|&"}.find(rest[len]) == std::string_view::npos)
                    return false;
                i = static_cast<std::size_t>(rest.data() - s.data()) + len - 1;
                break;
            }
            case '<': case '`': case '(': case ')': return false;
            case '$':
                if (next == '(' || next == '\'') return false;
                word += c; in_word = true;
                break;
            case '{':
                if (!in_word) return false;   // a group, or an expansion that could hide a flag
                word += c;
                break;
            case '#':
                if (in_word) { word += c; break; }
                i = std::min(s.find('\n', i), s.size()) - 1;
                break;
            default: word += c; in_word = true;
        }
    }
    return end_command() && any;
}

} // namespace xibe::tools::util
