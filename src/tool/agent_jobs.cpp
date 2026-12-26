#include "xibe/tool/agent_jobs.hpp"

#include "xibe/tool/agent_feed.hpp"
#include "xibe/tool/bg_wait.hpp"

#include <map>
#include <utility>

namespace xibe::tools::agent_jobs {

namespace {

struct Entry {
    Info                  info;
    std::stop_source      stop;
    std::vector<Message>  transcript;
    std::optional<Origin> origin;   // set_origin: the user may carry it on
    // The reply streaming at the end of `transcript`. What arrived for it
    // since that snapshot is in the live store, under this snapshot's number.
    bool                  last_is_live = false;
    std::uint64_t         snap = 0;
    // Attached `task` calls waiting to read this run's report (Awaiting).
    int                   awaited = 0;
};

struct Registry {
    std::map<std::string, Entry> by_id;
    std::uint64_t                rev = 0;
    bool                         delivers = false;   // set_host_delivers
};

// Finished runs kept for the panel (their report, what they were told).
constexpr std::size_t kKeepEnded = 12;
// The live feed is a card's worth, not a transcript: what the runner's
// compose() may send. A feed is never longer, so its first line (the status
// row) is never the part cut.
constexpr std::size_t kFeedMax = agent_feed::kMax;

maya::guarded<Registry>& reg() {
    static maya::guarded<Registry> r;
    return r;
}

// ── Streamed text ────────────────────────────────────────────────────────
// The words that arrived since each run's last transcript snapshot, behind a
// lock of their own. They used to live in the registry and move its revision:
// every token of every run then woke every thread waiting on the registry
// (one per attached task, plus the panel's watcher), each of which took the
// lock to find nothing of its own had changed. A fan-out of 16 runs spent a
// third of a core on that. Here a token costs one uncontended lock, and wakes
// only someone looking at a run's conversation.
//
// Two leaves, never nested. The writer (a run's own thread) updates the
// registry first and this second; a reader takes this first and the registry
// second, and uses the text only when its snapshot number matches. So a
// reader sees a snapshot with its tail, or a newer snapshot without one (it
// already contains those words): never a tail on the wrong snapshot, and
// never less text than it showed before.
struct LiveText {
    std::uint64_t snap = 0;   // Entry::snap this text continues
    std::uint64_t n    = 0;   // appends ever: makes a viewer's revision move
    bool          on   = false;
    std::string   text, thinking;
};
struct Live {
    std::map<std::string, LiveText> by_id;
    std::uint64_t                   rev = 0;   // wait_view_past
};
maya::guarded<Live>& live() {
    static maya::guarded<Live> l;
    return l;
}

// A viewer has something new to read that is not streamed text.
void poke_view(const maya::unlocked& cap) {
    live().with(cap, [](Live& l) { ++l.rev; });
}

void touch(Registry& r, Entry& e) { e.info.rev = ++r.rev; }

// `gone` gets the ids dropped, for the live store.
void evict_ended(Registry& r, std::vector<std::string>& gone) {
    // An attached call reads its run's report from here; a wide fan-out
    // ending at once must not evict a report before its call has read it
    // ("the subagent run was lost"). Awaited ones always stay, fresh ones
    // within a hard bound.
    const auto now = std::chrono::steady_clock::now();
    constexpr auto kFresh = std::chrono::seconds{30};
    std::size_t ended = 0;
    for (const auto& [_, e] : r.by_id)
        if (e.info.state != State::Running) ++ended;
    while (ended > kKeepEnded) {
        const bool spare_fresh = ended <= kKeepEnded * 8;
        auto oldest = r.by_id.end();
        for (auto it = r.by_id.begin(); it != r.by_id.end(); ++it) {
            if (it->second.info.state == State::Running) continue;
            if (it->second.awaited > 0) continue;   // its caller hasn't read it
            if (spare_fresh && now - it->second.info.ended < kFresh) continue;
            if (oldest == r.by_id.end() || it->second.info.ended < oldest->second.info.ended)
                oldest = it;
        }
        if (oldest == r.by_id.end()) break;
        gone.push_back(oldest->first);
        r.by_id.erase(oldest);
        --ended;
    }
}

// Keep the newest bytes, cut on a UTF-8 boundary.
std::string tail_of(std::string s, std::size_t max) {
    if (s.size() <= max) return s;
    std::size_t cut = s.size() - max;
    while (cut < s.size() && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) ++cut;
    return s.substr(cut);
}

Entry* running(Registry& r, const std::string& id) {
    auto it = r.by_id.find(id);
    if (it == r.by_id.end() || it->second.info.state != State::Running) return nullptr;
    return &it->second;
}

}  // namespace

void set_host_delivers(const maya::unlocked& cap, bool on) {
    reg().with(cap, [](Registry& r, bool on) { r.delivers = on; }, on);
}
bool host_delivers(const maya::unlocked& cap) {
    return reg().read(cap, [](const Registry& r) { return r.delivers; });
}

std::optional<std::stop_token> begin(const maya::unlocked& cap, Info info) {
    return begin_limited(cap, std::move(info), static_cast<std::size_t>(-1)).stop;
}

namespace {
Begun begin_run(const maya::unlocked& cap, Info info, std::size_t max_background, bool awaited) {
    const std::string id = info.id;
    auto [begun, gone] = reg().with(cap, [](Registry& r, Info info, std::size_t max_background,
                                            bool awaited)
                                            -> std::pair<Begun, std::vector<std::string>> {
        // Running, or ended with its caller yet to read the report: a new
        // run now would replace the report it is about to return.
        if (const auto it = r.by_id.find(info.id);
            it != r.by_id.end()
            && (it->second.info.state == State::Running || it->second.awaited > 0))
            return {};
        if (info.background) {
            std::size_t going = 0;
            for (const auto& [_, e] : r.by_id)
                if (e.info.state == State::Running && e.info.background) ++going;
            if (going >= max_background)
                return {Begun{.stop = std::nullopt, .over_limit = true}, {}};
        }
        info.state   = State::Running;
        info.started = std::chrono::steady_clock::now();
        info.ended   = {};
        info.report.clear();
        Entry& e = r.by_id[info.id];
        // A resumed session keeps what it was told before: the panel shows
        // one conversation with the agent, not one per run.
        auto notes = std::move(e.info.notes);
        for (auto& n : notes) n.read = true;
        auto transcript = std::move(e.transcript);
        const auto trev = e.info.transcript_rev;
        const auto snap = e.snap;
        e      = Entry{};   // its origin too: the runner sets it again
        e.transcript = std::move(transcript);
        e.snap = snap + 1;  // what streamed before this run is not its tail
        e.awaited = awaited ? 1 : 0;
        info.transcript_rev = trev;
        e.info = std::move(info);
        e.info.notes.insert(e.info.notes.begin(),
                            std::make_move_iterator(notes.begin()),
                            std::make_move_iterator(notes.end()));
        touch(r, e);
        std::vector<std::string> gone;
        const auto stop = e.stop.get_token();
        evict_ended(r, gone);
        return {Begun{.stop = stop, .over_limit = false}, std::move(gone)};
    }, std::move(info), max_background, awaited);
    if (begun.stop)
        live().with(cap, [](Live& l, std::string id, std::vector<std::string> gone) {
            for (const auto& g : gone) l.by_id.erase(g);
            if (auto it = l.by_id.find(id); it != l.by_id.end()) {
                it->second.on = false;
                it->second.text.clear();
                it->second.thinking.clear();
            }
            ++l.rev;
        }, id, std::move(gone));
    return begun;
}
}  // namespace

Begun begin_limited(const maya::unlocked& cap, Info info, std::size_t max_background) {
    return begin_run(cap, std::move(info), max_background, false);
}

Begun begin_awaited(const maya::unlocked& cap, Info info, std::size_t max_background) {
    return begin_run(cap, std::move(info), max_background, true);
}

void set_feed(const maya::unlocked& cap, const std::string& id, std::string feed,
              std::vector<ToolUse::Child> children) {
    reg().with(cap, [](Registry& r, std::string id, std::string feed,
                       std::vector<ToolUse::Child> kids) {
        Entry* e = running(r, id);
        if (!e) return;
        e->info.feed     = tail_of(std::move(feed), kFeedMax);
        e->info.children = std::move(kids);
        touch(r, *e);
    }, id, std::move(feed), std::move(children));
}

void set_transcript(const maya::unlocked& cap, const std::string& id, std::vector<Message> messages) {
    const bool found = reg().with(cap, [](Registry& r, std::string id, std::vector<Message> msgs) {
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) return false;
        it->second.transcript   = std::move(msgs);
        it->second.last_is_live = false;
        ++it->second.snap;
        ++it->second.info.transcript_rev;
        touch(r, it->second);
        return true;
    }, id, std::move(messages));
    if (!found) return;
    live().with(cap, [](Live& l, std::string id) {
        if (auto it = l.by_id.find(id); it != l.by_id.end()) {
            it->second.on = false;
            it->second.text.clear();
            it->second.thinking.clear();
        }
        ++l.rev;
    }, id);
}

void set_transcript_live(const maya::unlocked& cap, const std::string& id, std::vector<Message> messages) {
    // The registry first, the live text second: see the note on Live.
    // (is the last message a streaming reply, the snapshot's number)
    using Set = std::optional<std::pair<bool, std::uint64_t>>;
    const Set set = reg().with(cap, [](Registry& r, std::string id, std::vector<Message> msgs) -> Set {
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) return std::nullopt;
        it->second.last_is_live = !msgs.empty() && msgs.back().role == Role::Assistant;
        it->second.transcript   = std::move(msgs);
        ++it->second.snap;
        ++it->second.info.transcript_rev;
        touch(r, it->second);
        return std::pair{it->second.last_is_live, it->second.snap};
    }, id, std::move(messages));
    if (!set) return;
    live().with(cap, [](Live& l, std::string id, bool is_live, std::uint64_t snap) {
        LiveText& t = l.by_id[id];
        t.snap = snap;
        t.on   = is_live;
        t.text.clear();
        t.thinking.clear();
        ++l.rev;
    }, id, set->first, set->second);
}

void append_live(const maya::unlocked& cap, const std::string& id, std::string_view text,
                 bool thinking) {
    if (text.empty()) return;
    // Not the registry: nobody waiting on a run's card is woken by a word.
    live().with(cap, [](Live& l, std::string id, std::string text, bool thinking) {
        auto it = l.by_id.find(id);
        if (it == l.by_id.end() || !it->second.on) return;
        (thinking ? it->second.thinking : it->second.text).append(text);
        ++it->second.n;
        ++l.rev;
    }, id, std::string{text}, thinking);
}

std::optional<Transcript> transcript(const maya::unlocked& cap, const std::string& id) {
    return transcript_since(cap, id, static_cast<std::uint64_t>(-1), false);
}

std::optional<Transcript> transcript_since(const maya::unlocked& cap, const std::string& id,
                                           std::uint64_t rev, bool live) {
    // The live text first, the registry second: see the note on Live.
    LiveText tail = xibe::tools::agent_jobs::live().read(cap, [](const Live& l, std::string id) {
        const auto it = l.by_id.find(id);
        return it == l.by_id.end() ? LiveText{} : it->second;
    }, id);
    return reg().read(cap, [](const Registry& r, std::string id, std::uint64_t rev,
                              bool live, LiveText tail) -> std::optional<Transcript> {
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) {
            if (rev == static_cast<std::uint64_t>(-1)) return std::nullopt;
            Transcript t;
            t.rev  = rev;
            t.gone = true;
            return t;
        }
        const bool now_live = it->second.info.state == State::Running;
        // Both counters only grow, and every change moves one of them, so
        // their sum is a revision: it never repeats a value it had.
        const std::uint64_t now_rev = it->second.info.transcript_rev + tail.n;
        if (now_rev == rev && now_live == live) return std::nullopt;
        Transcript t;
        t.rev      = now_rev;
        t.messages = it->second.transcript;
        if (it->second.last_is_live && !t.messages.empty() && tail.on
            && tail.snap == it->second.snap) {
            t.messages.back().streaming_text += tail.text;
            t.messages.back().thinking       += tail.thinking;
        }
        t.live     = now_live;
        for (const auto& n : it->second.info.notes)
            if (!n.read)
                t.queued.push_back(n.from == From::User ? n.text : "(from xibe) " + n.text);
        return t;
    }, id, rev, live, std::move(tail));
}

void set_model(const maya::unlocked& cap, const std::string& id, std::string model) {
    reg().with(cap, [](Registry& r, std::string id, std::string model) {
        Entry* e = running(r, id);
        if (!e || e->info.model == model) return;
        e->info.model = std::move(model);
        touch(r, *e);
    }, id, std::move(model));
}

void set_usage(const maya::unlocked& cap, const std::string& id, Usage usage) {
    reg().with(cap, [](Registry& r, std::string id, Usage u) {
        Entry* e = running(r, id);
        if (!e || e->info.usage == u) return;
        e->info.usage = std::move(u);
        touch(r, *e);
    }, id, std::move(usage));
}

std::vector<Note> take_unread(const maya::unlocked& cap, const std::string& id) {
    auto notes = reg().with(cap, [](Registry& r, std::string id) {
        std::vector<Note> out;
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) return out;
        for (auto& n : it->second.info.notes)
            if (!n.read) { n.read = true; out.push_back(n); }
        if (!out.empty()) {
            ++it->second.info.transcript_rev;   // its view drops them from "queued"
            touch(r, it->second);
        }
        return out;
    }, id);
    if (!notes.empty()) poke_view(cap);
    return notes;
}

bool has_unread(const maya::unlocked& cap, const std::string& id) {
    return reg().read(cap, [](const Registry& r, std::string id) {
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) return false;
        for (const auto& n : it->second.info.notes)
            if (!n.read) return true;
        return false;
    }, id);
}

void finish(const maya::unlocked& cap, const std::string& id, State state, std::string report) {
    (void)finish_and_get(cap, id, state, std::move(report));
}

std::optional<Info> finish_and_get(const maya::unlocked& cap, const std::string& id,
                                   State state, std::string report) {
    auto [info, gone] = reg().with(cap, [](Registry& r, std::string id, State state,
                              std::string report)
                                 -> std::pair<std::optional<Info>, std::vector<std::string>> {
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) return {};
        Entry& e = it->second;
        e.info.state  = state;
        e.info.ended  = std::chrono::steady_clock::now();
        e.info.report = std::move(report);
        // A message sent after the run's last look but before this: steer()
        // said "it reads your message before its next step", and there is
        // no next step. Say so in the report, in the same lock that ends the
        // run, so no note is ever accepted and then dropped.
        std::string unread;
        for (auto& n : e.info.notes)
            if (!n.read) {
                n.read = true;
                unread += "\n- " + (n.from == From::User ? std::string{"(from the user) "}
                                                       : std::string{}) + n.text;
            }
        if (!unread.empty()) {
            e.info.report += "\n\n[It finished before reading these messages; send them "
                             "again with task(session_id: \"" + id + "\", prompt) to carry "
                             "on:" + unread + "]";
            ++e.info.transcript_rev;
        }
        e.info.usage.streaming = false;
        touch(r, e);
        std::optional<Info> out = e.info;
        std::vector<std::string> gone;
        evict_ended(r, gone);
        return {std::move(out), std::move(gone)};
    }, id, state, std::move(report));
    // A viewer's run is no longer live; the dropped ones have no text to keep.
    live().with(cap, [](Live& l, std::vector<std::string> gone) {
        for (const auto& g : gone) l.by_id.erase(g);
        ++l.rev;
    }, std::move(gone));
    return info;
}

Sent steer(const maya::unlocked& cap, const std::string& id, From from, std::string text) {
    const Sent sent = reg().with(cap, [](Registry& r, std::string id, From from, std::string text) {
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) return Sent::Unknown;
        if (it->second.info.state != State::Running) return Sent::Ended;
        it->second.info.notes.push_back(Note{from, std::move(text), false});
        ++it->second.info.transcript_rev;   // its view shows it queued
        touch(r, it->second);
        return Sent::Ok;
    }, id, from, std::move(text));
    if (sent == Sent::Ok) poke_view(cap);
    return sent;
}

bool stop(const maya::unlocked& cap, const std::string& id) {
    // request_stop runs the run's stop_callbacks inline (its stream cancel,
    // its tool waits); do it after the registry lock is released, so none of
    // them can ever run, or block, under it.
    auto src = reg().with(cap, [](Registry& r, std::string id) -> std::optional<std::stop_source> {
        Entry* e = running(r, id);
        if (!e) return std::nullopt;
        touch(r, *e);
        return e->stop;
    }, id);
    if (!src) return false;
    src->request_stop();
    return true;
}

bool move_to_background(const maya::unlocked& cap, const std::string& id) {
    return reg().with(cap, [](Registry& r, std::string id) {
        Entry* e = running(r, id);
        if (!e || e->info.background) return false;
        e->info.background = true;
        touch(r, *e);
        return true;
    }, id);
}

void set_origin(const maya::unlocked& cap, const std::string& id, Origin origin) {
    reg().with(cap, [](Registry& r, std::string id, Origin o) {
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) return;
        it->second.origin = std::move(o);
        it->second.info.resumable = true;
        touch(r, it->second);
    }, id, std::move(origin));
}

std::optional<Origin> origin(const maya::unlocked& cap, const std::string& id) {
    return reg().read(cap, [](const Registry& r, std::string id) -> std::optional<Origin> {
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) return std::nullopt;
        return it->second.origin;
    }, id);
}

std::vector<Info> list(const maya::unlocked& cap) {
    return reg().read(cap, [](const Registry& r) {
        std::vector<Info> out;
        out.reserve(r.by_id.size());
        for (const auto& [_, e] : r.by_id) out.push_back(e.info);
        return out;
    });
}

std::optional<Info> find(const maya::unlocked& cap, const std::string& id) {
    return reg().read(cap, [](const Registry& r, std::string id) -> std::optional<Info> {
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) return std::nullopt;
        return it->second.info;
    }, id);
}

Moved find_if_moved(const maya::unlocked& cap, const std::string& id, std::uint64_t rev) {
    return reg().read(cap, [](const Registry& r, std::string id, std::uint64_t rev) -> Moved {
        auto it = r.by_id.find(id);
        if (it == r.by_id.end()) return Moved{.gone = true, .info = std::nullopt};
        if (it->second.info.rev == rev) return Moved{};
        return Moved{.gone = false, .info = it->second.info};
    }, id, rev);
}

std::size_t running_in_background(const maya::unlocked& cap) {
    return reg().read(cap, [](const Registry& r) {
        std::size_t n = 0;
        for (const auto& [_, e] : r.by_id)
            if (e.info.state == State::Running && e.info.background) ++n;
        return n;
    });
}

std::uint64_t revision(const maya::unlocked& cap) {
    return reg().read(cap, [](const Registry& r) { return r.rev; });
}

std::uint64_t wait_past(const maya::unlocked& cap, std::uint64_t since,
                        std::chrono::milliseconds d) {
    return wait_past(cap, std::stop_token{}, since, d);
}

// These only read, so they leave without waking the other waiters
// (wait_read_for): with one thread waiting per attached task, each change
// used to have every waiter wake every other one on its way out.
std::uint64_t wait_past(const maya::unlocked& cap, std::stop_token stop, std::uint64_t since,
                        std::chrono::milliseconds d) {
    auto [rev, ok] = reg().wait_read_for(cap, std::move(stop), d,
        [](const Registry& r, std::uint64_t s) { return r.rev > s; },
        [](const Registry& r, std::uint64_t) { return r.rev; },
        since);
    (void)ok;
    return rev;
}

void wait_moved(const maya::unlocked& cap, std::stop_token stop, const std::string& id,
                std::uint64_t rev, std::chrono::milliseconds d) {
    (void)reg().wait_read_for(cap, std::move(stop), d,
        [](const Registry& r, const std::string& id, std::uint64_t rev) {
            const auto it = r.by_id.find(id);
            return it == r.by_id.end() || it->second.info.rev != rev;
        },
        [](const Registry&, const std::string&, std::uint64_t) { return true; },
        id, rev);
}

std::uint64_t wait_view_past(const maya::unlocked& cap, std::stop_token stop,
                             std::uint64_t since, std::chrono::milliseconds d) {
    auto [rev, ok] = live().wait_read_for(cap, std::move(stop), d,
        [](const Live& l, std::uint64_t s) { return l.rev > s; },
        [](const Live& l, std::uint64_t) { return l.rev; },
        since);
    (void)ok;
    return rev;
}

Awaiting::Awaiting(const maya::unlocked& cap, std::string id) : cap_(cap), id_(std::move(id)) {
    reg().with(cap_, [](Registry& r, std::string id) {
        if (auto it = r.by_id.find(id); it != r.by_id.end()) ++it->second.awaited;
    }, id_);
}
Awaiting::Awaiting(const maya::unlocked& cap, std::string id, adopt_t)
    : cap_(cap), id_(std::move(id)) {}
Awaiting::~Awaiting() {
    reg().with(cap_, [](Registry& r, std::string id) {
        if (auto it = r.by_id.find(id); it != r.by_id.end() && it->second.awaited > 0)
            --it->second.awaited;
    }, id_);
}

bool wait_read(const maya::unlocked& cap, std::stop_token stop, const std::string& id,
               std::chrono::milliseconds d) {
    return reg().wait_read_for(cap, std::move(stop), d,
        [](const Registry& r, const std::string& id) {
            const auto it = r.by_id.find(id);
            return it == r.by_id.end() || it->second.info.state == State::Running
                || it->second.awaited == 0;
        },
        [](const Registry&, const std::string&) { return true; },
        id).second;
}

void reset_for_test(const maya::unlocked& cap) {
    reg().with(cap, [](Registry& r) {
        for (auto& [_, e] : r.by_id) e.stop.request_stop();
        r.by_id.clear();
        ++r.rev;
    });
    live().with(cap, [](Live& l) {
        l.by_id.clear();
        ++l.rev;
    });
}

std::string format_notes(const std::vector<Note>& notes) {
    std::string out;
    for (const auto& n : notes) {
        if (!out.empty()) out += "\n\n";
        out += n.from == From::User
            ? std::string{kUserNoteHead} + " Take it into account "
              "from here on; it may change what you should do.]\n"
            : std::string{kAgentNoteHead} + " Take it into account from here on.]\n";
        out += n.text;
    }
    return out;
}

std::string format_elapsed(std::chrono::steady_clock::duration d) {
    const auto s = std::chrono::duration_cast<std::chrono::seconds>(d).count();
    if (s < 0) return "0s";
    if (s >= 3600) return std::to_string(s / 3600) + "h " + std::to_string((s % 3600) / 60) + "m";
    if (s >= 60)   return std::to_string(s / 60) + "m " + std::to_string(s % 60) + "s";
    return std::to_string(s) + "s";
}

}  // namespace xibe::tools::agent_jobs
