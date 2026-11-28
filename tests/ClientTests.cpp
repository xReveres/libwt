// In-process tests for libwt::Client against libwt::Server on 127.0.0.1.
// Plain main, no framework: every expectation waits with a timeout; prints only failures.
#include <libwt/Client.hpp>
#include <libwt/Server.hpp>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace libwt;
using Clock = std::chrono::steady_clock;

#define CHECK(cond)                                                                                \
    do                                                                                             \
    {                                                                                              \
        if (!(cond))                                                                               \
        {                                                                                          \
            std::fprintf(stderr, "  check failed at line %d: %s\n", __LINE__, #cond);              \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

constexpr int kWaitMs = 5000;

std::string g_dir, g_cert, g_key, g_cert_der;

bool Run(const std::string &command)
{
    return std::system((command + " >/dev/null 2>&1").c_str()) == 0;
}

std::string ReadFile(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool MakeCertificate()
{
    char pattern[] = "/tmp/libwt-client-tests-XXXXXX";
    if (!mkdtemp(pattern))
        return false;
    g_dir = pattern;
    g_cert = g_dir + "/cert.pem";
    g_key = g_dir + "/key.pem";
    g_cert_der = g_dir + "/cert.der";
    return Run("openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 2 "
               "-subj /CN=localhost -addext subjectAltName=DNS:localhost,IP:127.0.0.1 -keyout " +
               g_key + " -out " + g_cert) &&
           Run("openssl x509 -in " + g_cert + " -outform der -out " + g_cert_der);
}

uint16_t FreePort()
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    uint16_t port = 0;
    socklen_t len = sizeof addr;
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0 &&
        getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len) == 0)
        port = ntohs(addr.sin_port);
    close(fd);
    return port;
}

struct StreamRec
{
    bool local = false;
    bool bidi = false;
    std::string data;
    bool finished = false;
    bool closed = false;
};

// Shared observation state; always accessed under m.
struct Events
{
    std::mutex m;
    std::condition_variable cv;
    int c_session = 0, c_close = 0, c_fail = 0;
    int s_session = 0, s_close = 0, s_request = 0;
    int c_drain = 0, s_drain = 0;
    std::string fail_reason;
    std::optional<SessionCloseInfo> c_info, s_info; // From on_close.
    SessionPtr client_session, server_session;
    Request server_request;
    std::vector<std::string> client_datagrams;
    std::vector<std::shared_ptr<StreamRec>> client_streams; // Peer-opened, seen by the client.
    std::string server_bidi_received;                        // Data the server got on its own bidi.
    std::string server_stream_data;                          // Data on client-opened bidi (server).
    std::vector<uint64_t> server_uni_finished;               // Stream ids, in finish order.
};

template <class P> bool WaitUntil(Events &e, P pred, int ms = kWaitMs)
{
    std::unique_lock<std::mutex> lock(e.m);
    return e.cv.wait_for(lock, std::chrono::milliseconds(ms), pred);
}

template <class F> void Update(Events &e, F f)
{
    {
        std::lock_guard<std::mutex> lock(e.m);
        f();
    }
    e.cv.notify_all();
}

struct Fixture
{
    Events ev;
    std::atomic<bool> accept{true};
    uint32_t idle_ms = 30000;
    bool close_on_drain = false; // The client closes with (3, "done") when asked to drain.
    uint16_t port = 0;
    std::string bind_address = "127.0.0.1";
    LogLevel server_log_level = LogLevel::Warning;
    std::vector<LogRecord> server_logs; // Guarded by ev.m.
    std::unique_ptr<Server> server;
    std::unique_ptr<Client> client;

    ~Fixture()
    {
        client.reset();
        if (server)
            server->Stop();
        server.reset();
    }

    bool StartServer()
    {
        port = FreePort();
        if (!port)
            return false;
        ServerConfig c;
        c.bind_address = bind_address;
        c.port = port;
        c.certificate_file = g_cert;
        c.private_key_file = g_key;
        c.log_level = server_log_level;
        Events *e = &ev;
        c.on_log = [this, e](const LogRecord &r) { Update(*e, [&] { server_logs.push_back(r); }); };
        c.on_request = [this, e](const Request &r) {
            Update(*e, [&] {
                e->server_request = r;
                ++e->s_request;
            });
            return accept.load();
        };
        c.on_session = [e](const SessionPtr &s) {
            s->SetDatagramHandler([](Session &self, const uint8_t *d, size_t n) { self.SendDatagram(d, n); });
            s->SetStreamHandler([e](Session &, const StreamPtr &st) {
                if (st->IsBidirectional())
                    st->SetDataHandler([e](Stream &x, const uint8_t *d, size_t n) {
                        Update(*e, [&] { e->server_stream_data.append(reinterpret_cast<const char *>(d), n); });
                        x.Send(d, n);
                    });
                else
                    st->SetDataHandler([](Stream &, const uint8_t *, size_t) {});
                st->SetEventHandler([e](Stream &x, const StreamEvent &ev2) {
                    if (ev2.type == StreamEventType::Finished && !x.IsBidirectional())
                        Update(*e, [&] { e->server_uni_finished.push_back(x.Id()); });
                    if (ev2.type == StreamEventType::Finished && x.IsBidirectional())
                        x.Finish();
                });
            });
            s->SetDrainHandler([e](Session &) { Update(*e, [&] { ++e->s_drain; }); });
            Update(*e, [&] {
                e->server_session = s;
                ++e->s_session;
            });
        };
        c.idle_timeout_ms = idle_ms;
        c.on_close = [e](const SessionPtr &, const SessionCloseInfo &i) {
            Update(*e, [&] {
                e->s_info = i;
                ++e->s_close;
            });
        };
        server = std::make_unique<Server>(std::move(c));
        std::string err;
        if (!server->Start(err))
        {
            std::fprintf(stderr, "  server start failed: %s\n", err.c_str());
            return false;
        }
        return true;
    }

    std::string Url(const std::string &path = "/chat/room") const
    {
        return "https://127.0.0.1:" + std::to_string(port) + path;
    }

    // Client config with recording callbacks and a verify_certificate that accepts anything
    // unless trust_system is set.
    ClientConfig MakeConfig(uint16_t to_port, bool trust_system = false)
    {
        ClientConfig c;
        c.url = "https://127.0.0.1:" + std::to_string(to_port) + "/chat/room";
        c.origin = "https://example.test";
        c.stream_send_queue_bytes = 4 << 20;
        if (!trust_system)
            c.verify_certificate = [](const uint8_t *, size_t) { return true; };
        Events *e = &ev;
        c.on_session = [e, this](const SessionPtr &s) {
            s->SetDatagramHandler([e](Session &, const uint8_t *d, size_t n) {
                Update(*e, [&] { e->client_datagrams.emplace_back(reinterpret_cast<const char *>(d), n); });
            });
            s->SetStreamHandler([e](Session &, const StreamPtr &st) {
                auto rec = std::make_shared<StreamRec>();
                rec->local = st->IsLocal();
                rec->bidi = st->IsBidirectional();
                Update(*e, [&] { e->client_streams.push_back(rec); });
                st->SetDataHandler([e, rec](Stream &x, const uint8_t *d, size_t n) {
                    Update(*e, [&] { rec->data.append(reinterpret_cast<const char *>(d), n); });
                    if (x.IsBidirectional())
                        x.Send("reply", 5, true);
                });
                st->SetEventHandler([e, rec](Stream &, const StreamEvent &ev2) {
                    Update(*e, [&] {
                        if (ev2.type == StreamEventType::Finished)
                            rec->finished = true;
                        if (ev2.type == StreamEventType::Closed)
                            rec->closed = true;
                    });
                });
            });
            s->SetDrainHandler([e, this](Session &self) {
                Update(*e, [&] { ++e->c_drain; });
                if (close_on_drain)
                    self.Close(3, "done");
            });
            Update(*e, [&] {
                e->client_session = s;
                ++e->c_session;
            });
        };
        c.idle_timeout_ms = idle_ms;
        c.on_close = [e](const SessionPtr &, const SessionCloseInfo &i) {
            Update(*e, [&] {
                e->c_info = i;
                ++e->c_close;
            });
        };
        c.on_failure = [e](const std::string &reason) {
            Update(*e, [&] {
                ++e->c_fail;
                e->fail_reason = reason;
            });
        };
        return c;
    }

    bool Connect(ClientConfig c)
    {
        client = std::make_unique<Client>(std::move(c));
        std::string err;
        if (!client->Connect(err))
        {
            std::fprintf(stderr, "  Connect failed: %s\n", err.c_str());
            return false;
        }
        return true;
    }

    // Starts the server, connects a client and waits until both sides have the session.
    bool Up()
    {
        if (!StartServer() || !Connect(MakeConfig(port)))
            return false;
        return WaitUntil(ev, [&] { return ev.c_session == 1 && ev.s_session == 1; });
    }
};

bool TestConnect()
{
    Fixture f;
    CHECK(f.StartServer());
    CHECK(f.Connect(f.MakeConfig(f.port)));
    CHECK(WaitUntil(f.ev, [&] { return f.ev.c_session == 1 && f.ev.s_session == 1; }));
    std::lock_guard<std::mutex> lock(f.ev.m);
    const std::string authority = "127.0.0.1:" + std::to_string(f.port);
    const Request &cr = f.ev.client_session->GetRequest();
    CHECK(cr.authority == authority);
    CHECK(cr.path == "/chat/room");
    CHECK(cr.origin == "https://example.test");
    CHECK(f.ev.server_request.path == "/chat/room");
    CHECK(f.ev.server_request.origin == "https://example.test");
    CHECK(f.ev.server_request.authority == authority);
    const Request &sr = f.ev.server_session->GetRequest();
    CHECK(sr.path == "/chat/room");
    CHECK(sr.origin == "https://example.test");
    CHECK(f.ev.client_session->GetProtocolVersion() == ProtocolVersion::Draft14);
    CHECK(f.ev.server_session->GetProtocolVersion() == ProtocolVersion::Draft14);
    CHECK(f.ev.c_fail == 0);
    return true;
}

// Whether this host can use IPv6 loopback; the IPv6 tests are skipped otherwise.
bool HasIpv6()
{
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0)
        return false;
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_loopback;
    const bool ok = bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0;
    close(fd);
    return ok;
}

// Server on bind_address, client at url_host (a URL host, bracketed for IPv6): a session
// forms and a datagram round-trips.
bool ConnectOver(const std::string &bind_address, const std::string &url_host)
{
    if (!HasIpv6())
    {
        std::fprintf(stderr, "  IPv6 unavailable; skipped\n");
        return true;
    }
    Fixture f;
    f.bind_address = bind_address;
    CHECK(f.StartServer());
    auto config = f.MakeConfig(f.port);
    config.url = "https://" + url_host + ":" + std::to_string(f.port) + "/chat/room";
    CHECK(f.Connect(std::move(config)));
    CHECK(WaitUntil(f.ev, [&] { return f.ev.c_session == 1 && f.ev.s_session == 1; }));
    SessionPtr s;
    {
        std::lock_guard<std::mutex> lock(f.ev.m);
        s = f.ev.client_session;
        CHECK(s->GetRequest().authority == url_host + ":" + std::to_string(f.port));
    }
    bool got = false;
    for (int i = 0; i < 5 && !got; ++i)
    {
        CHECK(s->SendDatagram("ping", 4) == SendResult::Accepted);
        got = WaitUntil(f.ev, [&] { return !f.ev.client_datagrams.empty(); }, 1000);
    }
    CHECK(got);
    return true;
}

bool TestIpv6Loopback()
{
    return ConnectOver("::1", "[::1]");
}

bool TestIpv6DualStack()
{
    return ConnectOver("::", "127.0.0.1");
}

bool TestLogLevels()
{
    const auto count = [](Fixture &f, LogLevel level)
    {
        std::lock_guard<std::mutex> lock(f.ev.m);
        size_t n = 0;
        for (const auto &r : f.server_logs)
            n += r.level == level;
        return n;
    };
    {
        Fixture f; // The default threshold, Warning, hides Info and Debug.
        CHECK(f.Up());
        f.client->Close();
        CHECK(WaitUntil(f.ev, [&] { return f.ev.s_close == 1; }));
        CHECK(count(f, LogLevel::Info) == 0 && count(f, LogLevel::Debug) == 0);
    }
    Fixture f;
    f.server_log_level = LogLevel::Debug;
    CHECK(f.Up());
    f.client->Close();
    CHECK(WaitUntil(f.ev, [&] { return f.ev.s_close == 1; }));
    f.server->Stop();
    CHECK(count(f, LogLevel::Info) >= 3); // Listener start and stop, CONNECT accepted.
    CHECK(count(f, LogLevel::Debug) >= 2); // Peer SETTINGS, datagram limit.
    return true;
}

bool TestDatagramEcho()
{
    Fixture f;
    CHECK(f.Up());
    SessionPtr s;
    {
        std::lock_guard<std::mutex> lock(f.ev.m);
        s = f.ev.client_session;
    }
    // Datagrams are unreliable: retry a few times, accept the first echo.
    bool got = false;
    for (int i = 0; i < 5 && !got; ++i)
    {
        CHECK(s->SendDatagram("ping", 4) == SendResult::Accepted);
        got = WaitUntil(f.ev, [&] { return !f.ev.client_datagrams.empty(); }, 1000);
    }
    CHECK(got);
    {
        std::lock_guard<std::mutex> lock(f.ev.m);
        CHECK(f.ev.client_datagrams[0] == "ping");
    }
    const size_t max = s->MaxDatagramSize();
    CHECK(max > 0);
    std::vector<uint8_t> payload(max + 1);
    CHECK(s->SendDatagram(payload.data(), max) == SendResult::Accepted);
    CHECK(s->SendDatagram(payload.data(), max + 1) == SendResult::TooLarge);
    s->Close();
    CHECK(s->MaxDatagramSize() == 0);
    return true;
}

bool TestClientBidiStream()
{
    Fixture f;
    CHECK(f.Up());
    SessionPtr s;
    {
        std::lock_guard<std::mutex> lock(f.ev.m);
        s = f.ev.client_session;
    }
    auto rec = std::make_shared<StreamRec>();
    Events *e = &f.ev;
    StreamPtr st = s->OpenBidirectionalStream();
    CHECK(st);
    CHECK(st->IsLocal());
    CHECK(st->IsBidirectional());
    st->SetDataHandler([e, rec](Stream &, const uint8_t *d, size_t n) {
        Update(*e, [&] { rec->data.append(reinterpret_cast<const char *>(d), n); });
    });
    st->SetEventHandler([e, rec](Stream &, const StreamEvent &ev) {
        Update(*e, [&] {
            if (ev.type == StreamEventType::Finished)
                rec->finished = true;
        });
    });
    CHECK(st->Send("hello", 5, true) == SendResult::Accepted);
    CHECK(WaitUntil(f.ev, [&] { return rec->finished; }));
    std::lock_guard<std::mutex> lock(f.ev.m);
    CHECK(rec->data == "hello");
    CHECK(f.ev.server_stream_data == "hello");
    return true;
}

bool TestStreamPriority()
{
    Fixture f;
    CHECK(f.Up());
    SessionPtr s;
    {
        std::lock_guard<std::mutex> lock(f.ev.m);
        s = f.ev.client_session;
    }
    auto probe = s->OpenBidirectionalStream();
    CHECK(probe->GetPriority() == 0x7FFF);
    CHECK(probe->SetPriority(1234));
    CHECK(probe->GetPriority() == 1234);
    CHECK(probe->SetPriority(0xFFFF) && probe->GetPriority() == 0xFFFF);
    probe->Reset();
    // Two bulk streams compete on one connection; the high one is queued second.
    const std::string bulk(2 << 20, 'x');
    constexpr int kTrials = 10;
    int high_first = 0;
    for (int i = 0; i < kTrials; ++i)
    {
        Update(f.ev, [&] { f.ev.server_uni_finished.clear(); });
        auto low = s->OpenUnidirectionalStream();
        auto high = s->OpenUnidirectionalStream();
        CHECK(low && high && low->SetPriority(100) && high->SetPriority(60000));
        CHECK(low->Send(bulk.data(), bulk.size(), true) == SendResult::Accepted);
        CHECK(high->Send(bulk.data(), bulk.size(), true) == SendResult::Accepted);
        CHECK(WaitUntil(f.ev, [&] { return f.ev.server_uni_finished.size() == 2; }));
        std::lock_guard<std::mutex> lock(f.ev.m);
        // The high stream was opened second, so it has the larger id.
        high_first += f.ev.server_uni_finished[0] > f.ev.server_uni_finished[1];
    }
    CHECK(high_first >= 7);
    // SetPriority uses the MsQuic handle outside the stream mutex: race it with the session
    // closing (which closes the stream's handle) so the sanitizers see any use after close.
    for (int i = 0; i < 5; ++i)
    {
        Fixture r;
        CHECK(r.Up());
        SessionPtr rs;
        {
            std::lock_guard<std::mutex> lock(r.ev.m);
            rs = r.ev.client_session;
        }
        auto racing = rs->OpenBidirectionalStream();
        CHECK(racing);
        std::atomic<bool> stop{false};
        std::thread setter([&] {
            for (uint16_t p = 0; !stop; ++p)
                racing->SetPriority(p);
        });
        rs->Close();
        bool closed = false; // Polled without the fixture lock: SetPriority waits for MsQuic.
        for (int t = 0; t < 500 && !(closed = !racing->SetPriority(1)); ++t)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(closed);
        stop = true;
        setter.join();
    }
    return true;
}

bool TestServerOpenedStreams()
{
    Fixture f;
    CHECK(f.Up());
    SessionPtr ss;
    {
        std::lock_guard<std::mutex> lock(f.ev.m);
        ss = f.ev.server_session;
    }
    Events *e = &f.ev;
    StreamPtr uni = ss->OpenUnidirectionalStream();
    CHECK(uni);
    CHECK(uni->Send("uni-data", 8, true) == SendResult::Accepted);
    StreamPtr bidi = ss->OpenBidirectionalStream();
    CHECK(bidi);
    bidi->SetDataHandler([e](Stream &, const uint8_t *d, size_t n) {
        Update(*e, [&] { e->server_bidi_received.append(reinterpret_cast<const char *>(d), n); });
    });
    CHECK(bidi->Send("bidi-data", 9) == SendResult::Accepted);
    CHECK(WaitUntil(f.ev, [&] {
        if (f.ev.client_streams.size() != 2)
            return false;
        for (auto &r : f.ev.client_streams)
            if (r->data.size() < (r->bidi ? 9u : 8u))
                return false;
        return true;
    }));
    CHECK(WaitUntil(f.ev, [&] { return f.ev.server_bidi_received == "reply"; }));
    std::lock_guard<std::mutex> lock(f.ev.m);
    int unis = 0, bidis = 0;
    for (auto &r : f.ev.client_streams)
    {
        CHECK(!r->local);
        if (r->bidi)
        {
            ++bidis;
            CHECK(r->data == "bidi-data");
        }
        else
        {
            ++unis;
            CHECK(r->data == "uni-data");
        }
    }
    CHECK(unis == 1 && bidis == 1);
    return true;
}

bool TestClose()
{
    {
        Fixture f;
        CHECK(f.Up());
        f.client->Close();
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_close == 1 && f.ev.s_close == 1; }));
    }
    {
        Fixture f;
        CHECK(f.Up());
        SessionPtr ss;
        {
            std::lock_guard<std::mutex> lock(f.ev.m);
            ss = f.ev.server_session;
        }
        ss->Close();
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_close == 1 && f.ev.s_close == 1; }));
    }
    return true;
}

bool Is(const std::optional<SessionCloseInfo> &info, SessionCloseCause cause, uint32_t code = 0,
        const std::string &reason = {})
{
    return info && info->cause == cause && info->code == code && info->reason == reason;
}

bool TestCloseInfo()
{
    for (bool by_client : {true, false})
    {
        Fixture f;
        CHECK(f.Up());
        SessionPtr closer, other;
        {
            std::lock_guard<std::mutex> lock(f.ev.m);
            closer = by_client ? f.ev.client_session : f.ev.server_session;
            other = by_client ? f.ev.server_session : f.ev.client_session;
        }
        CHECK(!closer->GetCloseInfo() && !other->GetCloseInfo());
        closer->Close(7, "bye");
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_close == 1 && f.ev.s_close == 1; }));
        std::lock_guard<std::mutex> lock(f.ev.m);
        const auto &local = by_client ? f.ev.c_info : f.ev.s_info;
        const auto &peer = by_client ? f.ev.s_info : f.ev.c_info;
        CHECK(Is(local, SessionCloseCause::LocalClose, 7, "bye"));
        CHECK(Is(peer, SessionCloseCause::PeerClose, 7, "bye"));
        CHECK(closer->GetCloseInfo()->cause == SessionCloseCause::LocalClose);
        CHECK(other->GetCloseInfo()->reason == "bye");
        closer->Close(8, "again"); // Ignored.
    }
    {
        // A reason over 1024 bytes is cut at a character boundary: 511 x U+00E9 + 'a'.
        Fixture f;
        CHECK(f.Up());
        std::string reason;
        for (int i = 0; i < 513; ++i)
            reason += "\xc3\xa9";
        SessionPtr s;
        {
            std::lock_guard<std::mutex> lock(f.ev.m);
            s = f.ev.client_session;
        }
        s->Close(0xffffffff, reason);
        CHECK(WaitUntil(f.ev, [&] { return f.ev.s_close == 1; }));
        std::lock_guard<std::mutex> lock(f.ev.m);
        CHECK(Is(f.ev.s_info, SessionCloseCause::PeerClose, 0xffffffff, reason.substr(0, 1024)));
    }
    {
        Fixture f;
        f.idle_ms = 500;
        CHECK(f.Up());
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_close == 1 && f.ev.s_close == 1; }, 5000));
        std::lock_guard<std::mutex> lock(f.ev.m);
        CHECK(Is(f.ev.c_info, SessionCloseCause::IdleTimeout));
        CHECK(Is(f.ev.s_info, SessionCloseCause::IdleTimeout));
    }
    {
        Fixture f;
        CHECK(f.Up());
        f.server->Stop();
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_close == 1 && f.ev.s_close == 1; }));
        std::lock_guard<std::mutex> lock(f.ev.m);
        CHECK(Is(f.ev.s_info, SessionCloseCause::EndpointStopped));
        CHECK(f.ev.c_info->cause == SessionCloseCause::ConnectionLost);
        CHECK(f.ev.c_info->transport_error == 0x100);
    }
    {
        Fixture f;
        CHECK(f.Up());
        f.client->Close();
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_close == 1 && f.ev.s_close == 1; }));
        std::lock_guard<std::mutex> lock(f.ev.m);
        CHECK(Is(f.ev.c_info, SessionCloseCause::EndpointStopped));
        CHECK(f.ev.s_info->cause == SessionCloseCause::ConnectionLost);
    }
    return true;
}

using Ms = std::chrono::milliseconds;

bool TestShutdown()
{
    {
        Fixture f; // The client closes on drain: the session ends well before the timeout.
        f.close_on_drain = true;
        CHECK(f.Up());
        const auto start = Clock::now();
        f.server->Shutdown(3000, 9, "restart");
        CHECK(Clock::now() - start < Ms(2000));
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_close == 1 && f.ev.s_close == 1; }));
        std::lock_guard<std::mutex> lock(f.ev.m);
        CHECK(f.ev.c_drain == 1 && f.ev.s_drain == 0);
        CHECK(Is(f.ev.c_info, SessionCloseCause::LocalClose, 3, "done"));
        CHECK(Is(f.ev.s_info, SessionCloseCause::PeerClose, 3, "done"));
        CHECK(f.ev.client_session->IsDraining());
    }
    {
        Fixture f; // The client ignores the drain: closed after the timeout with the code.
        CHECK(f.Up());
        const auto start = Clock::now();
        f.server->Shutdown(500, 9, "restart");
        const auto elapsed = Clock::now() - start;
        CHECK(elapsed >= Ms(450) && elapsed < Ms(3000));
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_close == 1 && f.ev.s_close == 1; }));
        std::lock_guard<std::mutex> lock(f.ev.m);
        CHECK(f.ev.c_drain == 1);
        CHECK(Is(f.ev.c_info, SessionCloseCause::PeerClose, 9, "restart"));
        CHECK(Is(f.ev.s_info, SessionCloseCause::EndpointStopped, 9, "restart"));
    }
    {
        Fixture f; // A connection started during Shutdown is refused.
        CHECK(f.Up());
        std::thread shutdown([&] { f.server->Shutdown(1000); });
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_drain == 1; }));
        Fixture late;
        CHECK(late.Connect(late.MakeConfig(f.port)));
        const bool refused = WaitUntil(late.ev, [&] { return late.ev.c_fail == 1; });
        shutdown.join();
        CHECK(refused && late.ev.c_session == 0);
    }
    return true;
}

bool TestDrain()
{
    for (bool by_client : {true, false})
    {
        Fixture f;
        CHECK(f.Up());
        SessionPtr asker, asked;
        {
            std::lock_guard<std::mutex> lock(f.ev.m);
            asker = by_client ? f.ev.client_session : f.ev.server_session;
            asked = by_client ? f.ev.server_session : f.ev.client_session;
        }
        CHECK(!asked->IsDraining());
        asker->Drain();
        CHECK(WaitUntil(f.ev, [&] { return (by_client ? f.ev.s_drain : f.ev.c_drain) == 1; }));
        CHECK(asked->IsDraining() && !asker->IsDraining());
        asker->Drain(); // The handler runs once.
        std::this_thread::sleep_for(Ms(200));
        std::lock_guard<std::mutex> lock(f.ev.m);
        CHECK(f.ev.s_drain + f.ev.c_drain == 1 && f.ev.c_close == 0 && f.ev.s_close == 0);
    }
    return true;
}

bool TestReject()
{
    Fixture f;
    f.accept = false;
    CHECK(f.StartServer());
    CHECK(f.Connect(f.MakeConfig(f.port)));
    CHECK(WaitUntil(f.ev, [&] { return f.ev.c_fail >= 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::lock_guard<std::mutex> lock(f.ev.m);
    CHECK(f.ev.fail_reason.find("403") != std::string::npos);
    CHECK(f.ev.c_fail == 1);
    CHECK(f.ev.c_session == 0 && f.ev.c_close == 0);
    CHECK(f.ev.s_session == 0);
    return true;
}

bool TestVerifyCertificate()
{
    const std::string expected = ReadFile(g_cert_der);
    CHECK(!expected.empty());
    {
        Fixture f;
        CHECK(f.StartServer());
        std::mutex m;
        std::string der;
        auto cfg = f.MakeConfig(f.port);
        cfg.verify_certificate = [&](const uint8_t *d, size_t n) {
            std::lock_guard<std::mutex> lock(m);
            der.assign(reinterpret_cast<const char *>(d), n);
            return true;
        };
        CHECK(f.Connect(std::move(cfg)));
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_session == 1; }));
        std::lock_guard<std::mutex> lock(m);
        CHECK(!der.empty());
        CHECK(der == expected);
    }
    {
        Fixture f;
        CHECK(f.StartServer());
        std::atomic<int> calls{0};
        auto cfg = f.MakeConfig(f.port);
        cfg.verify_certificate = [&](const uint8_t *, size_t) {
            ++calls;
            return false;
        };
        CHECK(f.Connect(std::move(cfg)));
        CHECK(WaitUntil(f.ev, [&] { return f.ev.c_fail >= 1; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::lock_guard<std::mutex> lock(f.ev.m);
        CHECK(calls >= 1);
        CHECK(f.ev.c_session == 0 && f.ev.c_close == 0 && f.ev.s_session == 0);
    }
    return true;
}

bool TestSystemTrustFails()
{
    Fixture f;
    CHECK(f.StartServer());
    CHECK(f.Connect(f.MakeConfig(f.port, true)));
    CHECK(WaitUntil(f.ev, [&] { return f.ev.c_fail >= 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::lock_guard<std::mutex> lock(f.ev.m);
    CHECK(f.ev.c_session == 0 && f.ev.c_close == 0);
    return true;
}

bool TestHandshakeTimeout()
{
    Fixture f;
    uint16_t dead = FreePort();
    CHECK(dead);
    auto cfg = f.MakeConfig(dead);
    cfg.handshake_timeout_ms = 500;
    const auto start = Clock::now();
    CHECK(f.Connect(std::move(cfg)));
    CHECK(WaitUntil(f.ev, [&] { return f.ev.c_fail >= 1; }, 8000));
    CHECK(Clock::now() - start < std::chrono::seconds(5));
    std::lock_guard<std::mutex> lock(f.ev.m);
    CHECK(f.ev.c_session == 0 && f.ev.c_close == 0);
    return true;
}

bool TestConnectTwiceAndInvalid()
{
    Fixture f;
    CHECK(f.Up());
    std::string err;
    CHECK(!f.client->Connect(err));
    CHECK(!err.empty());
    f.client->Close();
    CHECK(WaitUntil(f.ev, [&] { return f.ev.c_close == 1 && f.ev.s_close == 1; }));
    err.clear();
    CHECK(f.client->Connect(err));
    CHECK(WaitUntil(f.ev, [&] { return f.ev.c_session == 2 && f.ev.s_session == 2; }));
    {
        std::lock_guard<std::mutex> lock(f.ev.m);
        CHECK(f.ev.c_fail == 0);
    }

    for (const char *url : {"http://x/", "https:///p", "https://host:99999/"})
    {
        ClientConfig cfg = f.MakeConfig(f.port);
        cfg.url = url;
        Client bad(std::move(cfg));
        std::string e2;
        if (bad.Connect(e2))
        {
            std::fprintf(stderr, "  Connect accepted invalid url %s\n", url);
            return false;
        }
        CHECK(!e2.empty());
    }
    return true;
}

bool TestDestroyWhileOpen()
{
    Fixture f;
    CHECK(f.Up());
    f.client.reset();
    CHECK(WaitUntil(f.ev, [&] { return f.ev.s_close == 1; }));
    return true;
}

// Closing a client that is still handshaking must not wait for a handshake timeout.
bool TestCloseWhileConnecting()
{
    Fixture f;
    CHECK(f.StartServer());
    CHECK(f.Connect(f.MakeConfig(f.port)));
    const auto start = std::chrono::steady_clock::now();
    f.client->Close();
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
    return true;
}

// Clients with equal MsQuic settings share one registration and configuration; creating,
// connecting and closing them from several threads must work, and each connection must
// still be verified.
bool TestSharedClients()
{
    Fixture f;
    CHECK(f.StartServer());
    constexpr int kClients = 6; // The last one differs in idle timeout: a separate bundle.
    std::atomic<int> verified{0}, echoed{0}, failed{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < kClients; ++i)
        threads.emplace_back([&, i] {
            auto config = f.MakeConfig(f.port);
            if (i == kClients - 1)
                config.idle_timeout_ms = 20000;
            config.verify_certificate = [&](const uint8_t *, size_t) {
                ++verified;
                return true;
            };
            std::mutex m;
            std::condition_variable cv;
            SessionPtr session;
            config.on_session = [&](const SessionPtr &s) {
                s->SetDatagramHandler([&](Session &, const uint8_t *, size_t) {
                    ++echoed;
                    std::lock_guard<std::mutex> lock(m);
                    cv.notify_all();
                });
                std::lock_guard<std::mutex> lock(m);
                session = s;
                cv.notify_all();
            };
            Client client(std::move(config));
            std::string error;
            std::unique_lock<std::mutex> lock(m);
            if (!client.Connect(error) ||
                !cv.wait_for(lock, std::chrono::milliseconds(kWaitMs), [&] { return !!session; }))
            {
                ++failed;
                return;
            }
            lock.unlock();
            session->SendDatagram("hi", 2);
            lock.lock();
            if (!cv.wait_for(lock, std::chrono::milliseconds(kWaitMs), [&] { return echoed >= 1; }))
                ++failed;
            lock.unlock();
            client.Close();
        });
    for (auto &thread : threads)
        thread.join();
    CHECK(failed == 0);
    CHECK(verified == kClients);
    // The bundle is released with the last client; a new one starts afresh.
    CHECK(f.Connect(f.MakeConfig(f.port)));
    CHECK(WaitUntil(f.ev, [&] { return f.ev.c_session == 1; }));
    return true;
}
} // namespace

int main()
{
    if (!MakeCertificate())
    {
        std::fprintf(stderr, "cannot generate certificate (is openssl installed?)\n");
        return EXIT_FAILURE;
    }
    struct Test
    {
        const char *name;
        bool (*fn)();
    };
    const Test tests[] = {
        {"connect", TestConnect},
        {"ipv6 loopback", TestIpv6Loopback},
        {"ipv6 dual-stack", TestIpv6DualStack},
        {"log levels", TestLogLevels},
        {"datagram echo", TestDatagramEcho},
        {"client bidi stream", TestClientBidiStream},
        {"stream priority", TestStreamPriority},
        {"server-opened streams", TestServerOpenedStreams},
        {"close", TestClose},
        {"close info", TestCloseInfo},
        {"shutdown", TestShutdown},
        {"drain", TestDrain},
        {"reject 403", TestReject},
        {"verify_certificate", TestVerifyCertificate},
        {"system trust fails", TestSystemTrustFails},
        {"handshake timeout", TestHandshakeTimeout},
        {"connect twice / invalid url", TestConnectTwiceAndInvalid},
        {"destroy while open", TestDestroyWhileOpen},
        {"close while connecting", TestCloseWhileConnecting},
        {"shared clients", TestSharedClients},
    };
    int failed = 0;
    for (const Test &t : tests)
    {
        if (!t.fn())
        {
            std::fprintf(stderr, "FAILED: %s\n", t.name);
            ++failed;
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(g_dir, ec);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
