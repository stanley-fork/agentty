// SPDX-License-Identifier: Apache-2.0
//
// update.cpp — self-update against the GitHub releases of xibe-ai/xibe.
// See include/xibe/util/update.hpp for the design contract.

#include <maya/core/target.hpp>
#include "xibe/util/update.hpp"
#include "xibe/version.hpp"
#include "xibe/util/digits.hpp"

#include "xibe/util/user_root.hpp"   // user_cache_dir()
#include "xibe/util/self_exe.hpp"
#include "xibe/io/http.hpp"
#include "xibe/io/shared_file.hpp"
#include "xibe/util/dbglog.hpp"
#include "xibe/util/url.hpp"
#include "xibe/auth/auth.hpp"     // sha256_hex: verify the asset digest

#include <nlohmann/json.hpp>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#if !MAYA_OS_WINDOWS
#include <unistd.h>     // readlink
#include <sys/stat.h>   // chmod
#endif


namespace xibe::update {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr const char* kRepo = "xibe-ai/xibe";
constexpr auto kCacheTtl = std::chrono::hours{24};
// While a release is still building its binaries, look again this soon.
constexpr auto kPendingTtl = std::chrono::minutes{20};

fs::path cache_path() { return util::user_cache_dir() / "update_check.json"; }

// Where is the running binary? (Windows self-replace isn't wired; MSI is the channel.)
fs::path self_path() {
#if MAYA_OS_WINDOWS
    return {};
#else
    return util::self_exe_path();
#endif
}

struct HttpResult { int status = 0; std::string body; std::string err; std::string location; };

HttpResult https_get(std::string_view host, std::string_view path,
                     std::size_t max_bytes,
                     const std::function<void(std::size_t, std::size_t)>& progress = {},
                     bool binary = false) {
    HttpResult r;
    http::Request req;
    req.method = http::HttpMethod::Get;
    req.host   = std::string{host};
    req.port   = 443;
    req.path   = std::string{path};
    req.headers = {
        {"accept", "application/vnd.github+json"},
        {"user-agent", std::string{"xibe-updater/"} + ::xibe::version()},
    };
    req.max_body_bytes = max_bytes;
    http::Timeouts tos;
    tos.connect = std::chrono::milliseconds(8'000);
    tos.total   = std::chrono::milliseconds(120'000);
    // The binary is tens of megabytes. Two minutes for all of it fails every
    // time on a link slower than a few hundred KB/s, and the next launch
    // starts the same doomed download again. What should end a download is
    // a link that has gone quiet, not one that is slow.
    if (binary) {
        tos.total = std::chrono::minutes(30);
        tos.idle  = std::chrono::seconds(60);
    }
    auto resp = http::default_client(::xibe::IoAccess::grant()).send(req, tos);
    if (!resp) { r.err = resp.error().render(); return r; }
    r.status = resp->status;
    r.body   = std::move(resp->body);
    for (const auto& h : resp->headers) {
        std::string name = h.name;
        for (auto& c : name) c = static_cast<char>(std::tolower((unsigned char)c));
        if (name == "location") { r.location = h.value; break; }
    }
    if (progress && r.status == 200) progress(r.body.size(), r.body.size());
    return r;
}

// Resolve a download redirect to {host, path}. Empty host = refuse it.
//
// HTTPS on the default port only: https_get always dials TLS on 443, so an
// http:// Location (a downgrade) or a host:port it would ignore must not be
// "followed" to somewhere other than where it points. A relative Location
// ("/path") stays on the current host.
std::pair<std::string, std::string> split_url(const std::string& url,
                                              const std::string& current_host) {
    if (url.starts_with('/') && !url.starts_with("//")) return {current_host, url};
    auto u = util::parse_url(url, util::SchemePolicy::HttpsOnly);
    if (!u || u->port != 443) return {};
    return {std::move(u->host), std::move(u->path)};
}

void write_cache(const CheckResult& c) {
    json j = {
        {"checked_at", std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count()},
        {"current", c.current},
        {"latest", c.latest},
        {"target", c.target},
        {"url", c.url},
        {"asset_sha256", c.asset_sha256},
        {"pending", c.pending},
        {"update_available", c.update_available},
    };
    // Was a truncating write: two instances checking at once could leave a
    // torn cache that parsed as "no update". Atomic now; a cache, so no fsync.
    (void)persistence::write_atomic(::xibe::IoAccess::grant(), cache_path(), j.dump(2),
                                    {.durability = persistence::Durability::Atomic});
}

} // namespace

bool version_less(const std::string& a, const std::string& b) {
    auto parse = [](const std::string& s, int out[3]) {
        out[0] = out[1] = out[2] = 0;
        std::size_t i = 0;
        if (i < s.size() && (s[i] == 'v' || s[i] == 'V')) ++i;
        for (int k = 0; k < 3; ++k) {
            int v = 0;
            bool any = false;
            while (i < s.size() && std::isdigit((unsigned char)s[i])) {
                v = ::xibe::util::push_digit(v, s[i]);
                ++i;
                any = true;
            }
            out[k] = any ? v : 0;
            if (i < s.size() && s[i] == '.') ++i;
            else break;
        }
    };
    int va[3], vb[3];
    parse(a, va);
    parse(b, vb);
    for (int k = 0; k < 3; ++k) {
        if (va[k] != vb[k]) return va[k] < vb[k];
    }
    return false;
}

std::string current_version() { return ::xibe::version(); }

std::string platform_asset() {
#if MAYA_OS_WINDOWS
    return "xibe-windows-x86_64.exe";
#elif MAYA_OS_APPLE
#  if MAYA_CPU_ARM64
    return "xibe-macos-arm64";
#  else
    return "xibe-macos-x86_64";
#  endif
#elif MAYA_OS_LINUX
#  if MAYA_CPU_ARM64
    return "xibe-linux-aarch64";
#  elif MAYA_CPU_X86_32
    return "xibe-linux-i686";
#  else
    return "xibe-linux-x86_64";
#  endif
#else
    return {};
#endif
}

std::optional<CheckResult> cached_check() {
    std::ifstream f(cache_path());
    if (!f) return std::nullopt;
    try {
        json j = json::parse(f);
        auto age = std::chrono::system_clock::now().time_since_epoch()
                 - std::chrono::seconds{j.value("checked_at", std::int64_t{0})};
        if (age > kCacheTtl) return std::nullopt;
        CheckResult c;
        c.current          = j.value("current", std::string{});
        c.latest           = j.value("latest", std::string{});
        c.target           = j.value("target", std::string{});
        c.url              = j.value("url", std::string{});
        c.asset_sha256     = j.value("asset_sha256", std::string{});
        c.pending          = j.value("pending", false);
        c.update_available = j.value("update_available", false);
        // A cache written by an OLDER binary is stale the moment the binary
        // changed (post-update relaunch must not re-announce the old delta).
        if (c.current != current_version()) return std::nullopt;
        // Written before `target` existed: its update_available meant "a
        // newer tag exists", which is exactly the claim #119 broke. Re-check.
        if (!j.contains("target")) return std::nullopt;
        // A pending release is about to become installable; a 24h-old
        // "still building" would hide the update for a day. Re-check sooner.
        if (c.pending && age > kPendingTtl) return std::nullopt;
        return c;
    } catch (...) {
        return std::nullopt;
    }
}

CheckResult choose_release(const std::string& releases_json, const std::string& current,
                           const std::string& asset) {
    CheckResult c;
    c.current = current;
    json arr;
    try {
        arr = json::parse(releases_json);
    } catch (const std::exception& e) {
        c.error = std::string{"release JSON parse failed: "} + e.what();
        return c;
    }
    if (!arr.is_array()) { c.error = "release JSON: expected a list"; return c; }

    auto strip_v = [](std::string t) { return (!t.empty() && t.front() == 'v') ? t.substr(1) : t; };
    // An asset counts only once GitHub has the whole file: `state` is
    // "uploaded" (a half-sent --clobber is "starter"), and it is big enough
    // to be a binary, not a placeholder.
    auto ships = [&](const json& rel, std::string& sha) {
        if (asset.empty() || !rel.contains("assets") || !rel["assets"].is_array()) return false;
        for (const auto& a : rel["assets"]) {
            if (a.value("name", std::string{}) != asset) continue;
            if (a.value("state", std::string{"uploaded"}) != "uploaded") return false;
            if (a.value("size", std::int64_t{0}) < 1024 * 1024) return false;
            const std::string d = a.value("digest", std::string{});
            sha = d.starts_with("sha256:") ? d.substr(7) : std::string{};
            return true;
        }
        return false;
    };

    for (const auto& rel : arr) {
        if (!rel.is_object()) continue;
        if (rel.value("draft", false) || rel.value("prerelease", false)) continue;
        const std::string ver = strip_v(rel.value("tag_name", std::string{}));
        if (ver.empty()) continue;
        if (c.latest.empty() || version_less(c.latest, ver)) {
            c.latest = ver;
            if (c.url.empty()) c.url = rel.value("html_url", std::string{});
        }
        // Not newer than us: nothing older can be an update either, but keep
        // scanning only for `latest` -- the list is newest-first in practice
        // and not guaranteed, so do not break on order.
        if (!version_less(current, ver)) continue;
        std::string sha;
        if (!ships(rel, sha)) continue;
        if (c.target.empty() || version_less(c.target, ver)) {
            c.target = ver;
            c.asset_sha256 = std::move(sha);
            c.url = rel.value("html_url", c.url);
        }
    }
    if (c.url.empty()) c.url = std::string{"https://github.com/"} + kRepo + "/releases";
    c.update_available = !c.target.empty();
    // The newest release is ahead of us but not installable here yet -- the
    // streaming window. Said distinctly so the UI can wait instead of failing.
    c.pending = !c.latest.empty() && version_less(current, c.latest) && c.target != c.latest;
    return c;
}

CheckResult check_latest(bool force) {
    if (!force) {
        if (auto c = cached_check()) return *c;
    }
    CheckResult c;
    c.current = current_version();

    // The last few releases, not /releases/latest: "latest" can be a release
    // whose binary for this platform is still building (#119), and the one
    // before it is then the newest thing that can actually be installed.
    auto r = https_get("api.github.com",
                       std::string{"/repos/"} + kRepo + "/releases?per_page=5",
                       4 * 1024 * 1024);
    if (!r.err.empty()) { c.error = r.err; return c; }
    if (r.status != 200) {
        c.error = "GitHub API HTTP " + std::to_string(r.status);
        return c;
    }
    c = choose_release(r.body, c.current, platform_asset());
    if (c.error.empty()) write_cache(c);
    return c;
}

std::string managed_install_reason(std::string_view p) {
    const std::string path{p};
    // Package-manager territory: overwriting under /usr (except /usr/local
    // hand-installs) fights rpm/pacman/portage — tell the user to use them.
    // Homebrew keeps its kegs under /usr/local/Cellar on Intel Macs, so it
    // is checked first.
    if (path.find("/Cellar/") != std::string::npos)
        return "installed by Homebrew (" + path + ") \xe2\x80\x94 update with `brew upgrade xibe`";
    if (path.starts_with("/usr/") && !path.starts_with("/usr/local/"))
        return "installed by a package manager (" + path +
               ") \xe2\x80\x94 update with your package manager instead";
    if (path.find("/nix/store/") != std::string::npos)
        return "installed via nix \xe2\x80\x94 update through your nix configuration";
    return {};
}

std::string_view build_wait_hint() {
    return platform_asset() == "xibe-macos-x86_64"
        ? "the Intel Mac build takes a few hours"
        : "usually under an hour";
}

bool self_update_possible(std::string& reason) {
#if MAYA_OS_WINDOWS
    // Each Windows channel installs to its own directory, so the advice is
    // "the way you installed": the .msi on top of a script install makes a
    // second copy that loses on PATH, and the old one keeps running.
    reason = "self-update is not supported on Windows yet \xe2\x80\x94 update the way "
             "you installed: `irm https://xibe.ai/install.ps1 | iex`, "
             "`scoop update xibe`, or the .msi from "
             "https://github.com/xibe-ai/xibe/releases";
    return false;
#else
#ifndef NDEBUG
    constexpr bool dev_build = true;
#else
    constexpr bool dev_build = false;
#endif
    // A dev build lives in a build tree. Replacing it with the release
    // binary silently swaps out the code you're working on.
    if (dev_build) {
        reason = "this is a development build; rebuild it instead";
        return false;
    }
    fs::path self = self_path();
    if (self.empty()) {
        reason = "could not resolve the running binary's path";
        return false;
    }
    std::string p = self.string();
    // Once the binary is replaced, /proc/self/exe reads "<path> (deleted)".
    // Writing there creates a stray file instead of updating anything.
    if (p.ends_with(" (deleted)")) {
        reason = "the running binary was replaced on disk; restart xibe first";
        return false;
    }
    if (auto why = managed_install_reason(p); !why.empty()) {
        reason = std::move(why);
        return false;
    }
    // Writable check on the parent dir (the atomic rename target).
    auto dir = self.parent_path();
#if !MAYA_OS_WINDOWS
    if (::access(dir.c_str(), W_OK) != 0) {
        reason = "no write permission for " + dir.string() +
                 " — re-run with appropriate permissions";
        return false;
    }
#endif
    return true;
#endif
}

std::string sha256_from_sums(std::string_view sums, std::string_view asset) {
    while (!sums.empty()) {
        const auto nl = sums.find('\n');
        std::string_view line = sums.substr(0, nl);
        sums = nl == std::string_view::npos ? std::string_view{} : sums.substr(nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        // `<64 hex><space><space or *><name>`, as sha256sum writes it.
        if (line.size() < 67 || line[64] != ' ') continue;
        std::string_view name = line.substr(66);
        if (line[65] != ' ' && line[65] != '*') continue;
        if (name != asset) continue;
        std::string hex{line.substr(0, 64)};
        for (auto& c : hex) {
            if (!std::isxdigit(static_cast<unsigned char>(c))) return {};
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return hex;
    }
    return {};
}

std::string perform_update(
    const std::string& tag,
    const std::function<void(std::size_t, std::size_t)>& progress,
    const std::string& expected_sha256) {
    std::string reason;
    if (!self_update_possible(reason)) return reason;

    const std::string asset = platform_asset();
    if (asset.empty()) return "no prebuilt binary for this platform";

    const std::string vtag = tag.starts_with("v") ? tag : "v" + tag;

    // GitHub's stable download URL 302s to a CDN; follow up to 4 hops.
    const std::string base = "/" + std::string{kRepo} + "/releases/download/" + vtag + "/";
    const std::function<void(std::size_t, std::size_t)> quiet;
    auto fetch = [&](const std::string& file, std::size_t cap, bool binary) {
        std::string host = "github.com";
        std::string path = base + file;
        HttpResult r;
        for (int hop = 0; hop < 4; ++hop) {
            r = https_get(host, path, cap, binary ? progress : quiet, binary);
            if (!r.err.empty()) return r;
            if (r.status == 301 || r.status == 302 || r.status == 307
                || r.status == 308) {
                auto [h, p] = split_url(r.location, host);
                if (h.empty()) { r.err = "bad redirect"; return r; }
                host = std::move(h);
                path = std::move(p);
                continue;
            }
            break;
        }
        return r;
    };

    // Nothing is installed without a checksum to hold it to. The release
    // check normally brings GitHub's own digest for the asset; when it did
    // not (the API was unreachable or rate-limited, or the caller had only a
    // version), the release's SHA256SUMS file is the same promise. It is
    // read BEFORE the binary so a release with neither costs no download.
    std::string want = expected_sha256;
    if (want.empty()) {
        const HttpResult s = fetch("SHA256SUMS", 1024 * 1024, /*binary=*/false);
        if (s.err.empty() && s.status == 200) want = sha256_from_sums(s.body, asset);
        if (want.empty())
            return "no checksum is published for " + asset + " in " + vtag +
                   " yet \xe2\x80\x94 nothing installed. Try again later; `xibe update` "
                   "will pick it up.";
    }

    HttpResult r = fetch(asset, 512ull * 1024 * 1024, /*binary=*/true);
    if (!r.err.empty()) return "download failed: " + r.err;
    // A 404 here is almost always the streaming window (#119): the release
    // exists, this platform's binary is still building. Say THAT, not a bare
    // status code -- the user's next move is "wait", not "file a bug".
    if (r.status == 404)
        return "the " + vtag + " binary for this platform (" + asset +
               ") isn't published yet \xe2\x80\x94 " + std::string{build_wait_hint()} +
               ". Try again later; `xibe update` will pick it up.";
    if (r.status != 200)
        return "download failed: HTTP " + std::to_string(r.status) +
               " for " + asset + " (release " + vtag + ")";
    if (r.body.size() < 1024 * 1024)
        return "downloaded binary suspiciously small (" +
               std::to_string(r.body.size()) + " bytes) — aborting";
    // ELF/Mach-O magic sanity: never install an HTML error page as a binary.
#if !MAYA_OS_WINDOWS
    const bool looks_binary =
        (r.body.size() > 4)
        && ((r.body[0] == 0x7f && r.body[1] == 'E' && r.body[2] == 'L'
             && r.body[3] == 'F')                                    // ELF
            || ((unsigned char)r.body[0] == 0xcf
                && (unsigned char)r.body[1] == 0xfa)                 // Mach-O 64
            || ((unsigned char)r.body[0] == 0xca
                && (unsigned char)r.body[1] == 0xfe));               // Mach-O fat
    if (!looks_binary)
        return "downloaded file is not an executable — aborting";
#endif
    // The bytes must match the recorded sha256 before anything is installed:
    // a truncated CDN response or a swapped asset would otherwise become the
    // next launch's binary.
    {
        const std::string got = auth::sha256_hex(r.body);
        if (got != want)
            return "downloaded " + asset + " failed its checksum (got " + got.substr(0, 12) +
                   "\xe2\x80\xa6, expected " + want.substr(0, 12) + "\xe2\x80\xa6) \xe2\x80\x94 nothing installed";
    }

    // Atomic swap over the live binary: the running process keeps executing
    // its old (unlinked) image, the next launch gets the new one. Born 0755,
    // and durable, so a power cut can't leave a half-written xibe.
    fs::path self = self_path();
    if (!persistence::write_atomic(::xibe::IoAccess::grant(), self, r.body,
                                   {.durability = persistence::Durability::Durable,
                                    .mode = 0755}))
        return "could not replace " + self.string();
    std::error_code ec;
    // Invalidate the check cache so the fresh binary re-checks cleanly.
    fs::remove(cache_path(), ec);
    return {};
}

} // namespace xibe::update
