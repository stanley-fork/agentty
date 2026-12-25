// The sandbox proxy's dial, through a real Proxy on real sockets.
//
// The proxy is one thread and one poll. Its connect() used to block on that
// thread, so a destination that drops SYNs held every other connection in the
// box behind it for the kernel's two minutes per address, and stop() joined
// that thread: `curl https://example.com:81` made the tool call outlive its
// own timeout. Found by running exactly that through the shipped spawn path.
#include "agtest.hpp"
#include "agtest_cap.hpp"

#include "xibe/tool/util/sandbox_netproxy.hpp"

#if defined(__linux__)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace np = xibe::tools::util::sandbox::netproxy;
using namespace std::chrono_literals;

namespace {

struct Listener {
    int fd = -1;
    std::uint16_t port = 0;
};

Listener listen_loopback(int backlog) {
    Listener l;
    l.fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(l.fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return l;
    ::listen(l.fd, backlog);
    socklen_t len = sizeof a;
    ::getsockname(l.fd, reinterpret_cast<sockaddr*>(&a), &len);
    l.port = ntohs(a.sin_port);
    return l;
}

int connect_loopback(std::uint16_t port, bool nonblocking = false) {
    const int s = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | (nonblocking ? SOCK_NONBLOCK : 0), 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    (void)::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
    return s;
}

// A port whose SYNs go unanswered: a listener nobody accepts from, with its
// queue already full. What a firewalled port looks like to connect().
struct Blackhole {
    Listener l;
    std::vector<int> fillers;
    Blackhole() : l(listen_loopback(0)) {
        for (int i = 0; i < 4; ++i) fillers.push_back(connect_loopback(l.port, true));
    }
    ~Blackhole() {
        for (int f : fillers) ::close(f);
        ::close(l.fd);
    }
};

// The first line of what the proxy answers within `wait`, or "" for nothing.
std::string first_line(int fd, std::chrono::milliseconds wait) {
    std::string got;
    const auto until = std::chrono::steady_clock::now() + wait;
    while (got.find("\r\n") == std::string::npos) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            until - std::chrono::steady_clock::now()).count();
        if (left <= 0) break;
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, static_cast<int>(left)) <= 0) break;
        char buf[256];
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n <= 0) break;
        got.append(buf, static_cast<std::size_t>(n));
    }
    return got.substr(0, got.find("\r\n"));
}

void send_connect(int fd, std::uint16_t port) {
    const std::string req = "CONNECT 127.0.0.1:" + std::to_string(port) + " HTTP/1.1\r\n\r\n";
    (void)!::write(fd, req.data(), req.size());
}

bool nothing_blocked(std::string_view) noexcept { return false; }

}  // namespace

TEST_CASE("netproxy: a destination that never answers holds up nobody else, and not stop()") {
    const auto& cap = agtest::cap();
    np::set_dial_filter_for_test(&nothing_blocked);
    Blackhole hole;
    Listener good = listen_loopback(8);
    Listener front = listen_loopback(8);
    REQUIRE(hole.l.port != 0);
    REQUIRE(good.port != 0);
    REQUIRE(front.port != 0);

    np::Proxy proxy;
    REQUIRE(proxy.start(front.fd));   // takes the listener

    // One client asks for the blackhole; its dial stays in flight.
    const int stuck = connect_loopback(front.port);
    send_connect(stuck, hole.l.port);
    CHECK(first_line(stuck, 300ms).empty());

    // A second client is served while the first is still dialling.
    const int ok = connect_loopback(front.port);
    send_connect(ok, good.port);
    CHECK(first_line(ok, 5s) == "HTTP/1.1 200 Connection established");

    // And stopping does not wait for the kernel to give up on the first.
    const auto t0 = std::chrono::steady_clock::now();
    proxy.stop(cap);
    CHECK(std::chrono::steady_clock::now() - t0 < 5s);

    ::close(stuck);
    ::close(ok);
    ::close(good.fd);
    np::set_dial_filter_for_test(nullptr);
}

TEST_CASE("netproxy: a refused connect falls through to 502, the filter to 403") {
    const auto& cap = agtest::cap();
    Listener front = listen_loopback(8);
    REQUIRE(front.port != 0);
    // A port nothing listens on: bound, then closed.
    Listener gone = listen_loopback(1);
    ::close(gone.fd);

    np::Proxy proxy;
    REQUIRE(proxy.start(front.fd));

    // The shipped filter: loopback is refused before any socket is made.
    const int a = connect_loopback(front.port);
    send_connect(a, gone.port);
    CHECK(first_line(a, 5s) == "HTTP/1.1 403 Forbidden");
    CHECK(proxy.refused() == 1);
    ::close(a);

    // Filter out of the way: the connect itself is refused (RST), which the
    // non-blocking dial has to read from SO_ERROR rather than a return value.
    np::set_dial_filter_for_test(&nothing_blocked);
    const int b = connect_loopback(front.port);
    send_connect(b, gone.port);
    CHECK(first_line(b, 5s) == "HTTP/1.1 502 Bad Gateway");
    ::close(b);

    proxy.stop(cap);
    np::set_dial_filter_for_test(nullptr);
}

TEST_CASE("netproxy: an upload larger than one buffer arrives whole, and its answer comes back") {
    // Payload was held to the 64 KiB limit meant for a request head, so a
    // fast upload was read past it and the client declared gone. Run in the
    // box before the fix: a 3 MB POST died after 130915 bytes, which is every
    // `git push`. And a client that half-closes after sending (HTTP/1.0, nc)
    // was dropped before its answer.
    const auto& cap = agtest::cap();
    np::set_dial_filter_for_test(&nothing_blocked);
    Listener sink = listen_loopback(4);
    Listener front = listen_loopback(8);
    REQUIRE(sink.port != 0);
    REQUIRE(front.port != 0);

    // The upstream: count bytes until the sender is done, then say how many.
    std::thread server([fd = sink.fd] {
        const int c = ::accept(fd, nullptr, nullptr);
        if (c < 0) return;
        std::size_t total = 0;
        char buf[65536];
        for (;;) {
            const ssize_t n = ::read(c, buf, sizeof buf);
            if (n <= 0) break;
            total += static_cast<std::size_t>(n);
        }
        const std::string reply = std::to_string(total) + "\r\n";
        (void)!::write(c, reply.data(), reply.size());
        ::close(c);
    });

    np::Proxy proxy;
    REQUIRE(proxy.start(front.fd));
    const int c = connect_loopback(front.port);
    send_connect(c, sink.port);
    // The whole reply, to its blank line: what follows on this socket is the
    // upstream's. (One read usually carries all of it, so a second blocking
    // read for the blank line waited forever.)
    {
        std::string head;
        const auto until = std::chrono::steady_clock::now() + 5s;
        while (head.find("\r\n\r\n") == std::string::npos
               && std::chrono::steady_clock::now() < until) {
            pollfd p{c, POLLIN, 0};
            if (::poll(&p, 1, 200) <= 0) continue;
            char b[64];
            const ssize_t n = ::read(c, b, sizeof b);
            if (n <= 0) break;
            head.append(b, static_cast<std::size_t>(n));
        }
        CHECK(head == "HTTP/1.1 200 Connection established\r\n\r\n");
    }

    constexpr std::size_t kTotal = 3 * 1024 * 1024;
    const std::string chunk(64 * 1024, 'x');
    std::size_t sent = 0;
    while (sent < kTotal) {
        const ssize_t w = ::write(c, chunk.data(), chunk.size());
        if (w <= 0) break;
        sent += static_cast<std::size_t>(w);
    }
    CHECK(sent == kTotal);
    ::shutdown(c, SHUT_WR);   // done sending; still listening
    CHECK(first_line(c, 10s) == std::to_string(kTotal));

    ::close(c);
    server.join();
    proxy.stop(cap);
    ::close(sink.fd);
    np::set_dial_filter_for_test(nullptr);
}

TEST_CASE("netproxy: the machine's own addresses and translated v4 are refused") {
    // A host's own global address is not in any private range, and every
    // service bound to 0.0.0.0 or :: answers on it.
    CHECK(np::is_host_address("127.0.0.1"));          // lo: every host has it
    CHECK_FALSE(np::is_host_address("203.0.113.7"));  // documentation range: nobody's
    CHECK_FALSE(np::is_host_address("not-an-address"));

    // NAT64 and SIIT wrap a v4 address; a translator unwraps it.
    CHECK(np::is_blocked_address("64:ff9b::7f00:1"));       // 127.0.0.1
    CHECK(np::is_blocked_address("64:ff9b::a9fe:a9fe"));    // 169.254.169.254
    CHECK(np::is_blocked_address("64:ff9b::c0a8:1"));       // 192.168.0.1
    CHECK_FALSE(np::is_blocked_address("64:ff9b::5db8:d822")); // 93.184.216.34, public
    CHECK(np::is_blocked_address("64:ff9b:1::1"));          // local-use NAT64
    CHECK(np::is_blocked_address("::ffff:0:7f00:1"));       // SIIT 127.0.0.1
    CHECK(np::is_blocked_address("fec0::1"));               // site-local
    CHECK(np::is_blocked_address("2001:db8::1"));           // documentation
    CHECK_FALSE(np::is_blocked_address("2606:4700:4700::1111"));   // a public resolver
}

#endif  // __linux__
