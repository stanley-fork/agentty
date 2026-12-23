// headless_aids — see headless_aids.hpp.

#include "xibe/tool/headless_aids.hpp"

#include <maya/core/target.hpp>   // MAYA_OS_WINDOWS

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>

#if !MAYA_OS_WINDOWS
#include <unistd.h>   // geteuid
#endif
namespace xibe::tools::headless {

namespace fs = std::filesystem;

RepeatGuard::Verdict RepeatGuard::succeeded(std::string_view key, std::uint64_t output_hash) {
    if (ok_ && n_ > 0 && key == key_ && output_hash == out_) {
        ++n_;
    } else {
        key_.assign(key);
        out_ = output_hash;
        ok_  = true;
        n_   = 1;
    }
    if (n_ >= 6) return Verdict::Stop;
    return n_ == 3 ? Verdict::Nudge : Verdict::None;
}

RepeatGuard::Verdict RepeatGuard::failed(std::string_view key) {
    if (!ok_ && n_ > 0 && key == key_) {
        ++n_;
    } else {
        key_.assign(key);
        out_ = 0;
        ok_  = false;
        n_   = 1;
    }
    if (n_ >= 4) return Verdict::Stop;
    return n_ == 3 ? Verdict::Nudge : Verdict::None;
}

std::uint64_t hash_text(std::string_view s) noexcept {
    std::uint64_t h = 14695981039346656037ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

std::optional<std::string> time_check(std::chrono::seconds elapsed, std::chrono::seconds wall,
                                      int& fired) {
    if (wall < std::chrono::minutes(4) || fired >= 2) return std::nullopt;
    const auto at = fired == 0 ? wall / 2 : wall * 3 / 4;
    if (elapsed < at) return std::nullopt;
    // Both checks due at once (a long tool call): send the later one only.
    if (fired == 0 && elapsed >= wall * 3 / 4) fired = 1;
    const long used = static_cast<long>(elapsed.count() / 60);
    const long total = static_cast<long>(wall.count() / 60);
    const long left = std::max(0L, static_cast<long>((wall - elapsed).count() / 60));
    std::string out = "[xibe] Time check: " + std::to_string(used) + " of " + std::to_string(total)
                    + " minutes used, about " + std::to_string(left) + " left. ";
    if (fired == 0)
        out += "If your approach is not converging, change it now rather than polish it, and "
               "keep enough time to verify the result.";
    else
        out += "Land what you have: finish the current step, verify the result against the "
               "task, and don't start anything large. Long jobs must fit in the time left.";
    ++fired;
    return out;
}

bool brief_review(std::chrono::seconds elapsed, int turns) {
    return elapsed < std::chrono::seconds(60) && turns <= 8;
}

std::string completion_review(std::string_view task, bool brief) {
    std::string out =
        "[xibe] Before you finish, check the work against the task once more; an automated "
        "check grades the final state of the machine, and nothing can be changed after you "
        "stop. The task was:\n<task>\n";
    out += task;
    out += "\n</task>\n\nChecklist:\n"
           "- Every requirement is met as written: exact paths, file and function names, output "
           "format, and every case the task lists.\n"
           "- You verified it by running it (the tests, the program on the task's example, or a "
           "check you wrote) and reading the output, not by rereading your code.";
    if (brief) out += " A check you already ran on the final version counts; don't run it again.";
    out += "\n"
           "- It holds beyond the example: other inputs, sizes and values the task allows; "
           "nothing hard-coded to the one sample you saw.\n"
           "- The machine is in the state the task asks for: services it needs are running, "
           "files it names exist, input files it gave you are as they were unless it asked you "
           "to change them (graders often rerun your solution on them), scratch files, binaries "
           "and build output you made in the task's directories are gone unless it asked for "
           "them, and nothing you changed outside the task's scope is left broken.\n";
    out += brief
        ? "If anything is missing or unverified, fix it now, then write your final message "
          "again in full, fix included. If this check needed no fix, reply with only the word "
          "CONFIRMED and no tool calls; your last message stands as the final one."
        : "If anything is missing or unverified, fix it now. If all of it holds, write your "
          "final message again in full (what you changed, how you verified it), with no tool "
          "calls.";
    return out;
}

bool confirms_review(std::string_view reply) {
    auto is_mark = [](char c) {
        return std::isspace(static_cast<unsigned char>(c)) || c == '*' || c == '`' || c == '_'
            || c == '.' || c == '!' || c == '"';
    };
    while (!reply.empty() && is_mark(reply.front())) reply.remove_prefix(1);
    while (!reply.empty() && is_mark(reply.back())) reply.remove_suffix(1);
    constexpr std::string_view kWord = "confirmed";
    if (reply.size() != kWord.size()) return false;
    for (std::size_t i = 0; i < kWord.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(reply[i])) != kWord[i]) return false;
    return true;
}

bool says_unfinished(std::string_view answer) {
    std::string s;
    s.reserve(answer.size());
    for (char c : answer) s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    // Curly apostrophes read as straight ones.
    for (std::size_t p; (p = s.find("\xe2\x80\x99")) != std::string::npos;) s.replace(p, 3, "'");
    static constexpr std::string_view kPhrases[] = {
        "task is not complete", "task is not finished", "task is not done",
        "task is incomplete", "is not complete.", "not completed the task",
        "did not complete the task", "didn't complete the task", "could not complete",
        "couldn't complete", "unable to complete", "was not able to complete",
        "wasn't able to complete", "did not finish", "didn't finish", "not solved",
        "remains unsolved", "i gave up", "giving up", "did not recover", "didn't recover",
        "could not recover", "couldn't recover",
        "required output is missing", "is still missing", "was not written",
        "were not written", "the task is not finished", "not yet complete",
    };
    for (auto p : kPhrases)
        if (s.find(p) != std::string::npos) return true;
    return false;
}

bool says_unverified(std::string_view answer) {
    std::string s;
    s.reserve(answer.size());
    for (char c : answer) s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (std::size_t p; (p = s.find("\xe2\x80\x99")) != std::string::npos;) s.replace(p, 3, "'");
    static constexpr std::string_view kPhrases[] = {
        "unverified", "could not verify", "couldn't verify", "could not confirm",
        "couldn't confirm", "unable to verify", "unable to confirm", "cannot verify",
        "can't verify", "cannot confirm", "can't confirm", "is not verified",
        "are not verified", "not been verified", "have not verified", "haven't verified",
        "did not verify", "didn't verify", "could not test", "couldn't test",
    };
    for (auto p : kPhrases)
        if (s.find(p) != std::string::npos) return true;
    return false;
}

bool worth_persisting(std::chrono::seconds left, std::chrono::seconds wall) {
    return left >= std::chrono::minutes(5) && left * 4 >= wall;
}

std::string persist_note(std::chrono::seconds left, std::chrono::seconds wall, bool unverified) {
    const std::string clock = "about " + std::to_string(left.count() / 60) + " of "
                            + std::to_string(wall.count() / 60) + " minutes are left";
    if (unverified)
        return "[xibe] Your message says the result is not verified, and " + clock
             + ". An unchecked guess often scores zero. Find a way to check it now: run it on "
               "the task's own example, build an expected answer a second, independent way "
               "(another tool, library or a brute-force version), or test the property the "
               "task states; question any assumption you made (a base address, a format, a "
               "unit). Fix what the check shows. If it truly cannot be checked here, write your "
               "final message again.";
    return "[xibe] Your message says the task is not done, and " + clock
         + ". Don't stop while time remains: an unfinished result scores the "
           "same as no attempt. Step back: list what you tried and why each failed, then take a "
           "different approach (another algorithm, tool or decomposition; reread the files you "
           "were given for hints; use what is known about this kind of problem). A long job is "
           "fine if it fits in the time left. Only if no approach can fit, write your final "
           "message. If the task is in fact complete, write your final message again.";
}

namespace {

[[nodiscard]] std::vector<fs::path> path_dirs() {
    std::vector<fs::path> out;
    const char* raw = std::getenv("PATH");
    if (!raw) return out;
#if MAYA_OS_WINDOWS
    constexpr char kSep = ';';
#else
    constexpr char kSep = ':';
#endif
    std::string_view s{raw};
    while (!s.empty()) {
        const auto cut = s.find(kSep);
        const auto part = s.substr(0, cut);
        if (!part.empty()) out.emplace_back(std::string{part});
        if (cut == std::string_view::npos) break;
        s.remove_prefix(cut + 1);
    }
    return out;
}

[[nodiscard]] bool on_path(const std::vector<fs::path>& dirs, std::string_view name) {
    std::error_code ec;
    for (const auto& d : dirs) {
#if MAYA_OS_WINDOWS
        for (const char* ext : {".exe", ".cmd", ".bat", ""}) {
            if (fs::is_regular_file(d / (std::string{name} + ext), ec)) return true;
        }
#else
        if (fs::is_regular_file(d / std::string{name}, ec)) return true;
#endif
    }
    return false;
}

// "MemTotal" / "MemAvailable" from /proc/meminfo, in GiB; -1 when unknown.
[[nodiscard]] double meminfo_gib(std::string_view field) {
    std::ifstream in("/proc/meminfo");
    std::string line;
    while (std::getline(in, line)) {
        if (!line.starts_with(field) || line.size() <= field.size() || line[field.size()] != ':')
            continue;
        try {
            return std::stod(line.substr(field.size() + 1)) / (1024.0 * 1024.0);
        } catch (...) {
            return -1;
        }
    }
    return -1;
}

[[nodiscard]] std::string gib(double v) {
    std::ostringstream o;
    o.setf(std::ios::fixed);
    o.precision(v < 10 ? 1 : 0);
    o << v << " GiB";
    return o.str();
}

}  // namespace

std::string package_notes(const fs::path& root) {
    std::string out;
    std::error_code ec;
    {
        std::ifstream in(root / "etc/os-release");
        std::string line;
        while (std::getline(in, line)) {
            if (!line.starts_with("PRETTY_NAME=")) continue;
            std::string v = line.substr(12);
            if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'')) v = v.substr(1, v.size() - 2);
            if (!v.empty()) out += "os: " + v + '\n';
            break;
        }
    }
    if (fs::is_regular_file(root / "usr/bin/apt-get", ec)) {
        bool fetched = false;
        for (fs::directory_iterator it(root / "var/lib/apt/lists", ec), end; !ec && it != end;
             it.increment(ec))
            if (it->path().filename().string().find("_Packages") != std::string::npos) {
                fetched = true;
                break;
            }
        if (!fetched)
            out += "apt: package lists are empty; run `apt-get update` once before the first "
                   "`apt-get install`\n";
    }
    ec.clear();
    for (const char* lib : {"usr/lib", "usr/local/lib"}) {
        bool managed = false;
        for (fs::directory_iterator it(root / lib, ec), end; !ec && it != end; it.increment(ec)) {
            const auto n = it->path().filename().string();
            std::error_code e2;
            if (n.starts_with("python3") && fs::exists(it->path() / "EXTERNALLY-MANAGED", e2)) {
                managed = true;
                break;
            }
        }
        ec.clear();
        if (managed) {
            out += "pip: the system Python is externally managed (PEP 668); `pip install` needs "
                   "`--break-system-packages`, or use a venv\n";
            break;
        }
    }
    return out;
}

std::string environment_probe(const fs::path& cwd) {
    std::string out = "<environment-probe>\n";
    std::error_code ec;

    // The working directory: what the task most likely means by "here".
    {
        std::vector<std::string> names;
        std::size_t total = 0;
        for (fs::directory_iterator it(cwd, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            ++total;
            if (names.size() >= 40) continue;
            std::string n = it->path().filename().string();
            std::error_code e2;
            if (it->is_directory(e2)) n += '/';
            names.push_back(std::move(n));
        }
        std::sort(names.begin(), names.end());
        out += "cwd " + cwd.string() + ": ";
        if (ec) {
            out += "(unreadable)";
        } else if (total == 0) {
            out += "empty";
        } else {
            for (std::size_t i = 0; i < names.size(); ++i) out += (i ? ", " : "") + names[i];
            if (total > names.size())
                out += ", ... (" + std::to_string(total - names.size()) + " more)";
        }
        out += '\n';
    }

    // Tools: found and missing, so "python: not found" is known before the
    // first command rather than learned from it.
    {
        static constexpr std::string_view kTools[] = {
            "python3", "python", "pip3", "pip", "uv", "node", "npm", "gcc", "g++", "clang",
            "make", "cmake", "cargo", "go", "java", "git", "curl", "wget", "sqlite3", "jq",
            "tmux", "docker", "apt-get", "apk", "dnf", "yum", "brew"};
        const auto dirs = path_dirs();
        std::string have, missing;
        for (auto t : kTools) {
            std::string& dst = on_path(dirs, t) ? have : missing;
            if (!dst.empty()) dst += ", ";
            dst += t;
        }
        out += "on PATH: " + (have.empty() ? std::string{"none of the usual tools"} : have) + '\n';
        if (!missing.empty()) out += "not found: " + missing + '\n';
    }

    // Hardware: sizes how big a build, training run or brute force can be.
    {
        std::string hw;
        if (const unsigned n = std::thread::hardware_concurrency(); n > 0)
            hw += std::to_string(n) + " CPUs";
        const double total = meminfo_gib("MemTotal");
        const double avail = meminfo_gib("MemAvailable");
        if (total > 0) {
            if (!hw.empty()) hw += ", ";
            hw += gib(total) + " RAM";
            if (avail > 0) hw += " (" + gib(avail) + " available)";
        }
        if (const auto sp = fs::space(cwd, ec); !ec) {
            if (!hw.empty()) hw += ", ";
            hw += gib(static_cast<double>(sp.available) / (1024.0 * 1024.0 * 1024.0))
                + " free disk";
        }
        std::error_code e2;
        if (fs::exists("/dev/nvidia0", e2) || fs::exists("/dev/dri/renderD128", e2))
            hw += hw.empty() ? "GPU device present" : ", GPU device present";
        else if (fs::exists("/proc/meminfo", e2))
            hw += hw.empty() ? "no GPU device" : ", no GPU device";
        if (!hw.empty()) out += "machine: " + hw + '\n';
    }

#if !MAYA_OS_WINDOWS
    out += ::geteuid() == 0 ? "user: root (installing packages works without sudo)\n"
                            : "user: not root\n";
#endif
    out += package_notes(fs::path{"/"});
    out += "</environment-probe>";
    return out;
}

}  // namespace xibe::tools::headless
