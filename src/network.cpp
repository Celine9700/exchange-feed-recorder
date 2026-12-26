#include "network.hpp"

#include <netdb.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <ctime>
#include <list>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>

#include "websocket.hpp"

namespace feed {
namespace {

std::int64_t now(clockid_t id) {
    timespec t{};
    clock_gettime(id, &t);
    return static_cast<std::int64_t>(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
}

constexpr std::int64_t second = 1'000'000'000;
constexpr std::int64_t connect_limit = 15 * second;
constexpr std::int64_t snapshot_wait = 3 * second;
constexpr std::size_t max_message = std::size_t{4} << 20;

std::string tls_error() {
    const unsigned long code = ERR_get_error();
    ERR_clear_error();
    if (!code) return "connection lost";
    char text[200];
    ERR_error_string_n(code, text, sizeof text);
    return text;
}

struct Address {
    sockaddr_storage data{};
    socklen_t size = 0;
};

// Name lookups can block for seconds, so each runs on its own thread and wakes epoll when done.
struct Lookup {
    std::mutex lock;
    bool done = false;
    std::vector<Address> found;
    std::string error;
};

void look_up(std::shared_ptr<Lookup> out, std::string host, std::string port, int wake) {
    addrinfo hints{}, *list = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_ADDRCONFIG;
    const int code = getaddrinfo(host.c_str(), port.c_str(), &hints, &list);
    {
        const std::lock_guard guard(out->lock);
        if (code) out->error = gai_strerror(code);
        for (const addrinfo* a = list; a; a = a->ai_next) {
            Address address;
            std::memcpy(&address.data, a->ai_addr, a->ai_addrlen);
            address.size = a->ai_addrlen;
            out->found.push_back(address);
        }
        out->done = true;
    }
    if (list) freeaddrinfo(list);
    const std::uint64_t one = 1;
    [[maybe_unused]] const auto n = ::write(wake, &one, sizeof one);
}

}  // namespace

std::int64_t mono_now() { return now(CLOCK_MONOTONIC); }
std::int64_t wall_now() { return now(CLOCK_REALTIME); }

std::vector<FeedConfig> public_feeds() {
    FeedConfig b;
    b.venue = Venue::binance;
    b.host = "stream.binance.com";
    b.port = "9443";
    b.path = "/stream?streams=btcusdt@depth@100ms/btcusdt@bookTicker/btcusdt@trade&timeUnit=MICROSECOND";
    b.snapshot_host = b.metadata_host = "api.binance.com";
    b.snapshot_path = "/api/v3/depth?symbol=BTCUSDT&limit=5000";
    b.metadata_path = "/api/v3/exchangeInfo?symbol=BTCUSDT";
    FeedConfig o;
    o.venue = Venue::okx;
    o.host = "ws.okx.com";
    o.port = "443";
    o.path = "/ws/v5/public";
    const std::string books = R"({"channel":"books","instId":"BTC-USDT"})";
    o.subscribe = R"({"op":"subscribe","args":[)" + books +
                  R"(,{"channel":"bbo-tbt","instId":"BTC-USDT"},{"channel":"trades","instId":"BTC-USDT"}]})";
    o.resubscribe[0] = R"({"op":"unsubscribe","args":[)" + books + "]}";
    o.resubscribe[1] = R"({"op":"subscribe","args":[)" + books + "]}";
    o.metadata_host = "www.okx.com";
    o.metadata_path = "/api/v5/public/instruments?instType=SPOT&instId=BTC-USDT";
    o.idle_ping = "ping";
    FeedConfig k;
    k.venue = Venue::kraken;
    k.host = "ws.kraken.com";
    k.port = "443";
    k.path = "/v2";
    const std::string book = R"("params":{"channel":"book","symbol":["BTC/USDT"],"depth":100)";
    k.subscribe = R"({"method":"subscribe",)" + book + "}}\n" +
                  R"({"method":"subscribe","params":{"channel":"trade","symbol":["BTC/USDT"],"snapshot":false}})";
    k.resubscribe[0] = R"({"method":"unsubscribe",)" + book + "}}";
    k.resubscribe[1] = R"({"method":"subscribe",)" + book + "}}";
    k.metadata_host = "api.kraken.com";
    k.metadata_path = "/0/public/AssetPairs?pair=XBTUSDT";
    return {b, o, k};
}

struct Network::Impl {
    enum class Phase { waiting, looking_up, connecting, handshake, upgrading, open, requesting };

    struct Connection {
        const FeedConfig* feed;
        bool rest = false;
        RecordType rest_type = RecordType::snapshot;
        std::string host, port, path;

        Phase phase = Phase::waiting;
        int fd = -1;
        SSL* ssl = nullptr;
        std::uint32_t id = 0;
        std::uint32_t events = 0;
        std::shared_ptr<Lookup> lookup;
        std::vector<Address> addresses;
        std::size_t next_address = 0;
        std::int64_t started = 0, last_received = 0, last_ping = 0, retry_at = 0, backoff = 0;
        std::int64_t opened = 0, asked_snapshot = 0, snapshot_backoff = snapshot_wait;
        std::string out, in, key;
        ws::Decoder decoder{max_message};
        std::uint64_t unreported_drops = 0;
        bool finished = false;       // a REST request that is over
        bool greeted = false;        // a connected record was written, so an end must be written too
    };

    Impl(NetworkConfig c, Ring& r, const SnapshotWish& w, NetworkCounters& n) : config(std::move(c)), ring(r), wish(w), count(n) {
        context = SSL_CTX_new(TLS_client_method());
        if (!context) throw std::runtime_error("cannot set up TLS");
        SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION);
        SSL_CTX_set_verify(context, SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_mode(context, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        const int trusted = config.ca_file.empty() ? SSL_CTX_set_default_verify_paths(context)
                                                   : SSL_CTX_load_verify_locations(context, config.ca_file.c_str(), nullptr);
        epoll = epoll_create1(EPOLL_CLOEXEC);
        wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        epoll_event e{};
        e.events = EPOLLIN;
        e.data.ptr = nullptr;
        if (trusted != 1 || epoll < 0 || wake < 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, wake, &e) != 0)
            throw std::runtime_error("cannot set up the network");
        for (const FeedConfig& f : config.feeds) {
            Connection& c2 = connections.emplace_back();
            c2.feed = &f;
            c2.host = f.host;
            c2.port = f.port;
            c2.path = f.path;
            if (!f.metadata_path.empty()) request(f, RecordType::metadata, f.metadata_host, f.metadata_path);
        }
    }
    ~Impl() {
        for (Connection& c : connections) shut(c);
        for (std::thread& t : lookups) t.join();
        ::close(epoll);
        ::close(wake);
        SSL_CTX_free(context);
    }

    void request(const FeedConfig& f, RecordType type, const std::string& host, const std::string& path) {
        Connection& c = connections.emplace_back();
        c.feed = &f;
        c.rest = true;
        c.rest_type = type;
        c.host = host;
        c.port = f.venue == Venue::none ? f.port : "443";
        c.path = path;
    }

    // Every message goes through here. If the ring is full the loss is counted, and a dropped
    // record goes in ahead of the next message that fits, so the book builder always learns of it.
    void put(Connection& c, RecordType type, std::string_view payload, std::int64_t mono, std::int64_t wall, bool fault = false) {
        Header h{};
        h.venue = c.feed->venue;
        h.connection = c.id;
        h.mono_ns = mono;
        h.wall_ns = wall;
        h.flags = fault ? injected : 0;
        if (!report_drops(c, h)) {
            ++c.unreported_drops;
            count.dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        h.type = type;
        if (!ring.push(h, payload)) {
            ++c.unreported_drops;
            count.dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    bool report_drops(Connection& c, Header h) {
        if (!c.unreported_drops) return true;
        h.type = RecordType::dropped;
        h.seq_a = static_cast<std::int64_t>(c.unreported_drops);
        if (!ring.push(h, {})) return false;
        c.unreported_drops = 0;
        return true;
    }

    void watch(Connection& c) {
        const std::uint32_t want = EPOLLIN | (c.phase == Phase::connecting || !c.out.empty() ? static_cast<std::uint32_t>(EPOLLOUT) : 0U);
        if (want == c.events || c.fd < 0) return;
        epoll_event e{};
        e.events = want;
        e.data.ptr = &c;
        epoll_ctl(epoll, c.events ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, c.fd, &e);
        c.events = want;
    }

    void shut(Connection& c) {
        if (c.ssl) SSL_free(c.ssl);
        if (c.fd >= 0) ::close(c.fd);
        c.ssl = nullptr;
        c.fd = -1;
        c.events = 0;
        c.lookup.reset();
        c.out.clear();
        c.in.clear();
        c.decoder = ws::Decoder(max_message);
        c.phase = Phase::waiting;
    }

    void end(Connection& c, const std::string& why, bool fault = false) {
        const std::int64_t t = mono_now();
        if (c.greeted) {
            put(c, RecordType::disconnected, why, t, wall_now(), fault);
            count.disconnects.fetch_add(1, std::memory_order_relaxed);
        } else {
            std::fprintf(stderr, "%s %s: %s\n", c.host.c_str(), c.rest ? "request" : "connection", why.c_str());
        }
        c.greeted = false;
        shut(c);
        if (c.rest) {
            c.finished = true;
            return;
        }
        // Start again from a short wait only if the last connection really worked.
        if (c.opened && t - c.opened > 10 * second) c.backoff = 0;
        c.opened = 0;
        c.backoff = c.backoff ? std::min(2 * c.backoff, config.max_backoff_ns) : config.first_backoff_ns;
        unsigned char random = 0;
        RAND_bytes(&random, 1);
        c.retry_at = t + c.backoff + c.backoff * random / 1024;  // up to a quarter more, so venues do not line up
    }

    void start(Connection& c, std::int64_t t) {
        c.started = t;
        c.id = ++last_id;
        c.phase = Phase::looking_up;
        c.lookup = std::make_shared<Lookup>();
        lookups.emplace_back(look_up, c.lookup, c.host, c.port, wake);
    }

    void looked_up(Connection& c) {
        {
            const std::lock_guard guard(c.lookup->lock);
            if (!c.lookup->done) return;
            if (!c.lookup->found.empty()) c.addresses = c.lookup->found;
            else if (c.addresses.empty()) c.next_address = 0;
        }
        const std::string lookup_error = c.lookup->error;
        c.lookup.reset();
        if (c.addresses.empty()) return end(c, "name lookup: " + lookup_error);
        // A name can have addresses this computer cannot reach at all, such as IPv6 without a route.
        // Those fail at once, so go straight on to the next instead of waiting for a retry.
        int error = 0;
        for (std::size_t tries = 0; tries < c.addresses.size(); ++tries) {
            const Address& a = c.addresses[c.next_address++ % c.addresses.size()];
            c.fd = ::socket(a.data.ss_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (c.fd >= 0) {
                const int one = 1;
                setsockopt(c.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                if (::connect(c.fd, reinterpret_cast<const sockaddr*>(&a.data), a.size) == 0 || errno == EINPROGRESS) {
                    c.phase = Phase::connecting;
                    return watch(c);
                }
            }
            error = errno;
            if (c.fd >= 0) ::close(c.fd);
            c.fd = -1;
        }
        end(c, std::string("connect: ") + std::strerror(error));
    }

    void connected(Connection& c) {
        int error = 0;
        socklen_t size = sizeof error;
        getsockopt(c.fd, SOL_SOCKET, SO_ERROR, &error, &size);
        if (error) return end(c, std::string("connect: ") + std::strerror(error));
        c.ssl = SSL_new(context);
        // The certificate must be trusted and must be for exactly the host that was asked for.
        SSL_set_hostflags(c.ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (!c.ssl || !SSL_set1_host(c.ssl, c.host.c_str()) || !SSL_set_tlsext_host_name(c.ssl, c.host.c_str()) ||
            !SSL_set_fd(c.ssl, c.fd))
            return end(c, "cannot set up TLS");
        SSL_set_connect_state(c.ssl);
        c.phase = Phase::handshake;
        handshake(c);
    }

    void handshake(Connection& c) {
        ERR_clear_error();
        const int code = SSL_do_handshake(c.ssl);
        if (code != 1) {
            const int why = SSL_get_error(c.ssl, code);
            if (why == SSL_ERROR_WANT_READ || why == SSL_ERROR_WANT_WRITE) return watch(c);
            const long verify = SSL_get_verify_result(c.ssl);
            return end(c, verify != X509_V_OK ? std::string("certificate refused: ") + X509_verify_cert_error_string(verify)
                                              : "TLS: " + tls_error());
        }
        const std::int64_t t = mono_now();
        c.last_received = c.last_ping = t;
        if (c.rest) {
            c.phase = Phase::requesting;
            c.out = "GET " + c.path + " HTTP/1.1\r\nHost: " + c.host +
                    "\r\nUser-Agent: feed-recorder/1.0\r\nAccept: application/json\r\nConnection: close\r\n\r\n";
        } else {
            c.phase = Phase::upgrading;
            unsigned char nonce[16];
            if (RAND_bytes(nonce, sizeof nonce) != 1) return end(c, "no random numbers");
            c.key = ws::base64({reinterpret_cast<const char*>(nonce), sizeof nonce});
            c.out = ws::upgrade_request(c.host, c.path, c.key);
        }
        flush(c);
    }

    void send(Connection& c, ws::Op op, std::string_view payload) {
        std::array<unsigned char, 4> mask{};
        if (RAND_bytes(mask.data(), 4) != 1) return end(c, "no random numbers");
        c.out += ws::encode(op, payload, mask);
        flush(c);
    }

    void flush(Connection& c) {
        while (!c.out.empty()) {
            ERR_clear_error();
            const int n = SSL_write(c.ssl, c.out.data(), static_cast<int>(std::min<std::size_t>(c.out.size(), 1U << 20)));
            if (n > 0) {
                c.out.erase(0, static_cast<std::size_t>(n));
                continue;
            }
            const int why = SSL_get_error(c.ssl, n);
            if (why == SSL_ERROR_WANT_READ || why == SSL_ERROR_WANT_WRITE) break;
            return end(c, "write: " + tls_error());
        }
        watch(c);
    }

    void read(Connection& c, std::int64_t woke) {
        char chunk[65536];
        std::int64_t mono = woke;
        while (c.fd >= 0) {
            ERR_clear_error();
            const int n = SSL_read(c.ssl, chunk, sizeof chunk);
            if (n <= 0) {
                const int why = SSL_get_error(c.ssl, n);
                if (why == SSL_ERROR_WANT_READ || why == SSL_ERROR_WANT_WRITE) break;
                if (c.phase == Phase::requesting) return finish_request(c, true);
                return end(c, why == SSL_ERROR_ZERO_RETURN ? "closed by the server" : "read: " + tls_error());
            }
            count.bytes.fetch_add(static_cast<std::uint64_t>(n), std::memory_order_relaxed);
            c.last_received = c.last_ping = mono;
            consume(c, chunk, static_cast<std::size_t>(n), mono);
            mono = mono_now();  // later reads may hold bytes that arrived after the wake-up
        }
        watch(c);
    }

    void consume(Connection& c, const char* data, std::size_t size, std::int64_t mono) {
        if (c.phase == Phase::requesting) {
            c.in.append(data, size);
            if (c.in.size() > 2 * max_message) return end(c, "the answer is too large");
            return finish_request(c, false);
        }
        if (c.phase == Phase::upgrading) {
            c.in.append(data, size);
            std::string error;
            const int used = ws::check_upgrade(c.in, c.key, error);
            if (used < 0) return end(c, error);
            if (used == 0) return;
            c.decoder.feed(c.in.data() + used, c.in.size() - static_cast<std::size_t>(used));
            c.in.clear();
            c.phase = Phase::open;
            c.opened = c.asked_snapshot = mono;
            c.snapshot_backoff = snapshot_wait;
            c.greeted = true;
            count.connects.fetch_add(1, std::memory_order_relaxed);
            put(c, RecordType::connected, std::string(SSL_get_version(c.ssl)) + " " + SSL_get_cipher_name(c.ssl), mono, wall_now());
            std::string_view rest = c.feed->subscribe;
            while (!rest.empty() && c.fd >= 0) {
                const std::size_t line = rest.find('\n');
                send(c, ws::Op::text, rest.substr(0, line));
                rest = line == std::string_view::npos ? std::string_view{} : rest.substr(line + 1);
            }
        } else {
            c.decoder.feed(data, size);
        }
        const std::int64_t wall = wall_now() - (mono_now() - mono);  // the same moment on the other clock
        ws::Op op{};
        std::string_view payload;
        while (c.fd >= 0) {
            switch (c.decoder.next(op, payload)) {
                case ws::Decoder::Status::need_more:
                    return;
                case ws::Decoder::Status::message:
                    count.received.fetch_add(1, std::memory_order_relaxed);
                    put(c, RecordType::message, payload, mono, wall);
                    break;
                case ws::Decoder::Status::control:
                    if (op == ws::Op::ping) {
                        send(c, ws::Op::pong, payload);
                    } else if (op == ws::Op::close) {
                        send(c, ws::Op::close, payload.substr(0, 2));
                        if (c.fd >= 0) end(c, "the server closed the WebSocket");
                    }
                    break;
                case ws::Decoder::Status::error: {
                    const std::uint16_t code = c.decoder.close_code();
                    const char bytes[2] = {static_cast<char>(code >> 8), static_cast<char>(code & 0xFF)};
                    const std::string why = "protocol error: " + c.decoder.error();
                    send(c, ws::Op::close, {bytes, 2});
                    if (c.fd >= 0) end(c, why);
                    return;
                }
            }
        }
    }

    // Parses an HTTP answer that has a Content-Length or is chunked.
    void finish_request(Connection& c, bool closed) {
        const std::string_view all = c.in;
        const std::size_t split = all.find("\r\n\r\n");
        if (split == std::string_view::npos) {
            if (closed || all.size() > 65536) end(c, "no HTTP answer");
            return;
        }
        std::string head(all.substr(0, split));
        std::ranges::transform(head, head.begin(), [](unsigned char x) { return static_cast<char>(std::tolower(x)); });
        const std::string_view raw = all.substr(split + 4);
        const auto field = [&head](std::string_view name) -> std::optional<std::size_t> {
            const std::size_t at = head.find("\r\n" + std::string(name) + ":");
            if (at == std::string::npos) return {};
            const char* p = head.data() + at + name.size() + 3;
            while (*p == ' ') ++p;
            std::size_t value = 0;
            if (std::from_chars(p, head.data() + head.size(), value).ec != std::errc{}) return {};
            return value;
        };
        std::string body;
        if (head.find("\r\ntransfer-encoding: chunked") != std::string::npos) {
            std::string_view rest = raw;
            while (true) {
                const std::size_t line = rest.find("\r\n");
                std::size_t n = 0;
                if (line == std::string_view::npos ||
                    std::from_chars(rest.data(), rest.data() + line, n, 16).ec != std::errc{} || n > max_message ||
                    rest.size() < line + 2 + n + 2) {
                    if (closed) end(c, "the HTTP answer was cut short");
                    return;
                }
                if (n == 0) break;
                body += rest.substr(line + 2, n);
                rest.remove_prefix(line + 2 + n + 2);
            }
        } else if (const auto length = field("content-length")) {
            if (raw.size() < *length) {
                if (closed) end(c, "the HTTP answer was cut short");
                return;
            }
            body = raw.substr(0, *length);
        } else {
            if (!closed) return;
            body = raw;
        }
        if (!head.starts_with("http/1.1 200")) {
            // Told to slow down (429, 418): stay away for as long as the venue asks, a minute if it does not say.
            const auto wait = static_cast<std::int64_t>(field("retry-after").value_or(60));
            if (head.starts_with("http/1.1 429") || head.starts_with("http/1.1 418"))
                rest_blocked_until = mono_now() + std::min<std::int64_t>(wait, 86400) * second;
            return end(c, "HTTP " + head.substr(9, 3));
        }
        put(c, c.rest_type, body, mono_now(), wall_now());
        shut(c);
        c.finished = true;
    }

    void housekeeping(std::int64_t t) {
        for (auto i = connections.begin(); i != connections.end();) {
            Connection& c = *i;
            if (c.finished) {
                i = connections.erase(i);
                continue;
            }
            ++i;
            if (c.unreported_drops) {
                Header h{};
                h.venue = c.feed->venue;
                h.connection = c.id;
                h.mono_ns = t;
                h.wall_ns = wall_now();
                report_drops(c, h);
            }
            if (c.phase == Phase::looking_up) looked_up(c);
            if (c.phase == Phase::waiting) {
                if (!c.finished && t >= c.retry_at) start(c, t);
            } else if (c.phase != Phase::open) {
                if (t - c.started > connect_limit) end(c, "took too long");
            } else {
                tend(c, t);
            }
        }
    }

    void tend(Connection& c, std::int64_t t) {
        if (t - c.last_received > config.idle_close_ns) return end(c, "nothing received for too long");
        if (t - c.last_ping > config.idle_ping_ns) {
            c.last_ping = t;
            if (c.feed->idle_ping.empty()) send(c, ws::Op::ping, {});
            else send(c, ws::Op::text, c.feed->idle_ping);
            if (c.fd < 0) return;
        }
        const auto v = static_cast<std::size_t>(c.feed->venue);
        if (v < venue_count && wish.wanted[v].load(std::memory_order_acquire)) {
            const bool first = c.feed->snapshot_path.empty() ? false : c.snapshot_backoff == snapshot_wait;
            if (first || t - c.asked_snapshot > c.snapshot_backoff) ask_snapshot(c, t);
        } else if (t - c.asked_snapshot > 60 * second) {
            c.snapshot_backoff = snapshot_wait;
        }
    }

    void ask_snapshot(Connection& c, std::int64_t t) {
        if (c.feed->snapshot_path.empty()) {
            if (c.feed->resubscribe[0].empty()) return;
            send(c, ws::Op::text, c.feed->resubscribe[0]);
            if (c.fd >= 0) send(c, ws::Op::text, c.feed->resubscribe[1]);
        } else {
            if (t < rest_blocked_until) return;
            const bool busy = std::ranges::any_of(connections, [&c](const Connection& x) {
                return x.rest && x.feed == c.feed && x.rest_type == RecordType::snapshot && !x.finished;
            });
            if (busy) return;
            request(*c.feed, RecordType::snapshot, c.feed->snapshot_host, c.feed->snapshot_path);
        }
        count.snapshots_requested.fetch_add(1, std::memory_order_relaxed);
        c.asked_snapshot = t;
        c.snapshot_backoff = std::min(2 * c.snapshot_backoff, 60 * second);
    }

    void run(const std::atomic<bool>& stop) {
        std::int64_t next_cut = config.cut_every_ns ? mono_now() + config.cut_every_ns : 0;
        std::size_t cut = 0;
        epoll_event ready[16];
        while (!stop.load(std::memory_order_relaxed)) {
            const int n = epoll_wait(epoll, ready, 16, 20);
            const std::int64_t woke = mono_now();
            if (n < 0 && errno != EINTR) throw std::runtime_error("epoll failed");
            if (watch_sleep.slept(woke, config.wall_clock())) {
                // Whatever waits in the sockets is old and would look new. Switch every book off and start again.
                for (Connection& c : connections)
                    if (c.phase != Phase::waiting && !c.finished) end(c, "this computer slept or stood still");
                continue;
            }
            for (int i = 0; i < n; ++i) {
                auto* c = static_cast<Connection*>(ready[i].data.ptr);
                if (!c) {
                    std::uint64_t ignored;
                    [[maybe_unused]] const auto got = ::read(wake, &ignored, sizeof ignored);
                    continue;
                }
                if (c->fd < 0) continue;
                switch (c->phase) {
                    case Phase::connecting: connected(*c); break;
                    case Phase::handshake: handshake(*c); break;
                    default:
                        if (ready[i].events & EPOLLOUT) flush(*c);
                        if (c->fd >= 0 && (ready[i].events & ~static_cast<std::uint32_t>(EPOLLOUT))) read(*c, woke);
                }
            }
            if (next_cut && woke > next_cut) {
                next_cut = woke + config.cut_every_ns;
                std::size_t at = cut++ % config.feeds.size();
                for (Connection& c : connections)
                    if (!c.rest && at-- == 0 && c.phase == Phase::open) end(c, "cut on purpose", true);
            }
            housekeeping(woke);
            if (lookups.size() > 64) {  // all but the newest few finished long ago
                for (std::size_t i = 0; i < 32; ++i) lookups[i].join();
                lookups.erase(lookups.begin(), lookups.begin() + 32);
            }
        }
        for (Connection& c : connections) {
            if (c.phase == Phase::open) send(c, ws::Op::close, std::string_view("\x03\xE8", 2));
            if (c.greeted) end(c, "stopped by the user");
        }
        Header h{};
        h.type = RecordType::stop;
        h.venue = Venue::none;
        h.mono_ns = mono_now();
        h.wall_ns = wall_now();
        while (!ring.push(h, {})) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    NetworkConfig config;
    Ring& ring;
    const SnapshotWish& wish;
    NetworkCounters& count;
    SSL_CTX* context = nullptr;
    int epoll = -1, wake = -1;
    std::list<Connection> connections;
    std::vector<std::thread> lookups;
    std::uint32_t last_id = 0;
    std::int64_t rest_blocked_until = 0;
    SleepWatch watch_sleep;
};

Network::Network(NetworkConfig config, Ring& ring, const SnapshotWish& wish)
    : impl_(std::make_unique<Impl>(std::move(config), ring, wish, counters_)) {}
Network::~Network() = default;
void Network::run(const std::atomic<bool>& stop) { impl_->run(stop); }

}  // namespace feed
