// Runs the real network code against a small TLS WebSocket server on this computer.
#include <arpa/inet.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <sys/socket.h>
#include <unistd.h>

#include <csignal>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>

#include "check.hpp"
#include "network.hpp"
#include "websocket.hpp"

using namespace feed;
using namespace std::string_literals;

namespace {

struct Certificate {
    EVP_PKEY* key = EVP_EC_gen("P-256");
    X509* x = X509_new();
    Certificate(const char* host, long from_seconds, long to_seconds) {
        X509_set_version(x, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
        X509_gmtime_adj(X509_getm_notBefore(x), from_seconds);
        X509_gmtime_adj(X509_getm_notAfter(x), to_seconds);
        X509_set_pubkey(x, key);
        X509_NAME* name = X509_get_subject_name(x);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("feed test"), -1, -1, 0);
        X509_set_issuer_name(x, name);
        X509_EXTENSION* e = X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name, ("DNS:"s + host).c_str());
        X509_add_ext(x, e, -1);
        X509_EXTENSION_free(e);
        X509_sign(x, key, EVP_sha256());
    }
    ~Certificate() {
        X509_free(x);
        EVP_PKEY_free(key);
    }
    Certificate(const Certificate&) = delete;
    Certificate& operator=(const Certificate&) = delete;
    void save(const std::string& path) const {
        FILE* f = std::fopen(path.c_str(), "w");
        PEM_write_X509(f, x);
        std::fclose(f);
    }
};

// Serves `script` to each connection that completes TLS and the upgrade.
class Server {
public:
    Server(const Certificate& c, std::function<void(SSL*, int)> script) : script_(std::move(script)) {
        context_ = SSL_CTX_new(TLS_server_method());
        SSL_CTX_use_certificate(context_, c.x);
        SSL_CTX_use_PrivateKey(context_, c.key);
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listener_, reinterpret_cast<sockaddr*>(&a), sizeof a);
        ::listen(listener_, 8);
        socklen_t n = sizeof a;
        ::getsockname(listener_, reinterpret_cast<sockaddr*>(&a), &n);
        port = std::to_string(ntohs(a.sin_port));
        thread_ = std::thread([this] { serve(); });
    }
    ~Server() {
        done_ = true;
        ::shutdown(listener_, SHUT_RDWR);
        thread_.join();
        ::close(listener_);
        SSL_CTX_free(context_);
    }
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    std::string port;

private:
    void serve() {
        for (int visit = 0; !done_; ++visit) {
            const int fd = ::accept(listener_, nullptr, nullptr);
            if (fd < 0) return;
            const timeval limit{5, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
            SSL* s = SSL_new(context_);
            SSL_set_fd(s, fd);
            if (SSL_accept(s) == 1) {
                std::string request;
                char c;
                while (!request.ends_with("\r\n\r\n") && SSL_read(s, &c, 1) == 1) request += c;
                const std::size_t at = request.find("Sec-WebSocket-Key: ");
                if (at != std::string::npos) {
                    const std::string key = request.substr(at + 19, 24);
                    const std::string answer = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + ws::accept_key(key) + "\r\n\r\n";
                    SSL_write(s, answer.data(), static_cast<int>(answer.size()));
                    script_(s, visit);
                }
            }
            SSL_free(s);
            ::close(fd);
        }
    }
    std::function<void(SSL*, int)> script_;
    SSL_CTX* context_;
    int listener_;
    std::atomic<bool> done_{false};
    std::thread thread_;
};

void send(SSL* s, const std::string& bytes) { SSL_write(s, bytes.data(), static_cast<int>(bytes.size())); }

// Reads one masked client frame shorter than 126 bytes. Returns its type byte and its text.
std::string receive(SSL* s) {
    unsigned char h[6];
    for (int got = 0; got < 6;) {
        const int n = SSL_read(s, h + got, 6 - got);
        if (n <= 0) return "";
        got += n;
    }
    if (!(h[1] & 0x80)) return "not masked";
    std::string text(h[1] & 0x7F, '\0');
    for (std::size_t got = 0; got < text.size();) {
        const int n = SSL_read(s, text.data() + got, static_cast<int>(text.size() - got));
        if (n <= 0) return "";
        got += static_cast<std::size_t>(n);
    }
    for (std::size_t i = 0; i < text.size(); ++i) text[i] = static_cast<char>(static_cast<unsigned char>(text[i]) ^ h[2 + i % 4]);
    return std::to_string(h[0] & 15) + ":" + text;
}

struct Outcome {
    std::string text;  // what the ring received, in order
    std::uint64_t connects;
};

Outcome client(const std::string& port, const std::string& trusted, std::int64_t run_ms, std::int64_t idle_ms = 0, const char* host = "localhost", std::function<std::int64_t()> wall = wall_now) {
    FeedConfig f;
    f.venue = Venue::okx;
    f.host = host;
    f.port = port;
    f.path = "/feed";
    f.subscribe = "first\nsecond";
    f.idle_ping = "ping";
    NetworkConfig c;
    c.feeds = {f};
    c.ca_file = trusted;
    c.first_backoff_ns = 20'000'000;
    c.wall_clock = std::move(wall);
    if (idle_ms) {
        c.idle_ping_ns = idle_ms * 1'000'000;
        c.idle_close_ns = 3 * idle_ms * 1'000'000;
    }
    Ring ring(1 << 16);
    SnapshotWish wish;
    Network network(c, ring, wish);
    std::atomic<bool> stop{false};
    std::thread t([&] { network.run(stop); });
    Outcome out{};
    const std::int64_t until = mono_now() + run_ms * 1'000'000;
    while (true) {
        Header h;
        std::string_view p;
        if (!ring.front(h, p)) {
            if (mono_now() > until) stop = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        const RecordType type = h.type;
        if (type == RecordType::connected) out.text += "[up]";
        if (type == RecordType::disconnected) out.text += "[down " + std::string(p) + "]";
        if (type == RecordType::message) out.text += std::string(p) + ";";
        ring.pop();
        if (type == RecordType::stop) break;
    }
    t.join();
    out.connects = network.counters().connects.load();
    return out;
}

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

}  // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    const std::string folder = (std::filesystem::temp_directory_path() / ("feed-net-" + std::to_string(::getpid()))).string();
    std::filesystem::create_directory(folder);
    const Certificate good("localhost", -60, 3600), other("elsewhere.test", -60, 3600), old("localhost", -7200, -3600);
    good.save(folder + "/good.pem");
    other.save(folder + "/other.pem");
    old.save(folder + "/old.pem");

    {
        std::string heard;
        Server s(good, [&heard](SSL* c, int visit) {
            if (visit == 0) {
                heard = receive(c) + ",";
                heard += receive(c) + ",";
                send(c, "\x01\x03one\x89\x02hi\x00\x04 and\x80\x04 two\x81\x05three"s);
                heard += receive(c);
                send(c, "\x88\x02\x03\xe8"s);     // close, and expect a close back
                heard += "," + receive(c);
            } else if (visit == 1) {
                receive(c), receive(c);
                send(c, "\x81\x04" "back\x81\x81"s);  // then a frame a server must not send
                receive(c);
            } else {
                receive(c), receive(c);
                receive(c);
            }
        });
        // Long enough for waits that double when "localhost" is tried on IPv6 first, where nothing listens.
        const Outcome o = client(s.port, folder + "/good.pem", 2500);
        CHECK(heard == "1:first,1:second,10:hi,8:\x03\xe8");
        CHECK(has(o.text, "[up]one and two;three;[down the server closed the WebSocket][up]back;[down protocol error: the server masked a frame][up]"));
        CHECK(o.connects >= 3);
    }
    {
        std::string heard;
        Server s(good, [&heard](SSL* c, int visit) {
            if (visit) return;
            receive(c), receive(c);
            heard = receive(c);  // silence: the client must ask, then give up
            receive(c), receive(c);
        });
        const Outcome o = client(s.port, folder + "/good.pem", 900, 150);
        CHECK(heard == "1:ping");
        CHECK(has(o.text, "[down nothing received for too long]"));
    }
    {
        // Wall time jumps an hour while bytes wait to be read. They must not reach the books.
        std::atomic<std::int64_t> slept{0};
        Server s(good, [&slept](SSL* c, int visit) {
            receive(c), receive(c);
            send(c, visit ? "\x81\x05" "fresh"s : "\x81\x03" "old"s);
            if (visit == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                slept = 3'600'000'000'000;
                send(c, "\x81\x05" "stale"s);
            }
            receive(c);
        });
        const Outcome o = client(s.port, folder + "/good.pem", 700, 0, "localhost", [&slept] { return wall_now() + slept; });
        CHECK(has(o.text, "[up]old;[down this computer slept or stood still][up]fresh;"));
        CHECK(!has(o.text, "stale"));
        CHECK(o.connects == 2);
    }
    const auto refused = [&](const Certificate& c, const std::string& trusted, const char* host = "localhost") {
        bool reached = false;
        Server s(c, [&reached](SSL*, int) { reached = true; });
        const Outcome o = client(s.port, trusted, 250, 0, host);
        return o.text.empty() && o.connects == 0 && !reached;
    };
    CHECK(refused(good, folder + "/other.pem"));                  // nobody trusted vouches for it
    CHECK(refused(good, ""));                                     // nor do the system's certificates
    CHECK(refused(other, folder + "/other.pem"));                 // trusted, but for another host
    CHECK(refused(old, folder + "/old.pem"));                     // expired
    CHECK(refused(good, folder + "/good.pem", "127.0.0.1"));      // the address is not the name
    std::filesystem::remove_all(folder);
    return finish("network tests");
}
