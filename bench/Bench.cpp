// wt_bench: libwt benchmarks. `server` and `client` run in separate processes; `local`
// starts a server child process and runs the client scenarios against it. JSON on stdout.
#include <libwt/Client.hpp>
#include <libwt/Server.hpp>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace libwt;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

std::map<std::string, std::string> g_args;
uint16_t g_port = 4600;
double g_duration = 3;

std::string Arg(const std::string &name, const std::string &fallback)
{
    auto it = g_args.find(name);
    return it == g_args.end() ? fallback : it->second;
}

int64_t NowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
        .count();
}

double Seconds(Clock::time_point from)
{
    return std::chrono::duration<double>(Clock::now() - from).count();
}

uint64_t RssKb()
{
    std::ifstream in("/proc/self/status");
    for (std::string line; std::getline(in, line);)
        if (line.rfind("VmRSS:", 0) == 0)
            return std::stoull(line.substr(6));
    return 0;
}

double Percentile(std::vector<double> &v, double p)
{
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<size_t>(p * v.size()))];
}

// One JSON object per measurement.
struct Result
{
    std::string json;
    explicit Result(const std::string &scenario) : json("{\"scenario\":\"" + scenario + "\"") {}
    Result &Add(const char *key, double value)
    {
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.6g", value);
        json += std::string(",\"") + key + "\":" + buf;
        return *this;
    }
};
std::vector<Result> g_results;

// ---------------------------------------------------------------- server

// The first byte of a stream decides the answer sent when its FIN arrives: 'R' replies with the
// server's RSS in kB, anything else with the datagrams the session has received.
int RunServer()
{
    std::string dir = Arg("dir", "");
    const bool own_dir = dir.empty();
    if (own_dir)
    {
        char pattern[] = "/tmp/wt-bench-XXXXXX";
        if (!mkdtemp(pattern))
            return 1;
        dir = pattern;
    }
    const std::string cert = dir + "/cert.pem", key = dir + "/key.pem";
    if (own_dir &&
        std::system(("openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes "
                     "-days 2 -subj /CN=localhost "
                     "-addext subjectAltName=DNS:localhost,IP:127.0.0.1 "
                     "-keyout " +
                     key + " -out " + cert + " >/dev/null 2>&1")
                        .c_str()))
        return 1;
    ServerConfig config;
    config.bind_address = Arg("host", "127.0.0.1");
    config.port = g_port;
    config.certificate_file = cert;
    config.private_key_file = key;
    config.max_connections = 100000;
    config.idle_timeout_ms = 120000;
    config.max_incoming_bidirectional_streams = 64;
    config.on_request = [](const Request &) { return true; };
    config.on_session = [](const SessionPtr &session)
    {
        if (session->GetRequest().path == "/echo")
            session->SetDatagramHandler([](Session &self, const uint8_t *d, size_t n)
                                        { self.SendDatagram(d, n); });
        else
            session->SetDatagramHandler([](Session &, const uint8_t *, size_t) {});
        session->SetStreamHandler(
            [weak = std::weak_ptr<Session>(session)](Session &, const StreamPtr &stream)
            {
                auto first = std::make_shared<char>(0);
                stream->SetDataHandler(
                    [first](Stream &, const uint8_t *d, size_t n)
                    {
                        if (!*first && n)
                            *first = static_cast<char>(d[0]);
                    });
                stream->SetEventHandler(
                    [first, weak](Stream &s, const StreamEvent &event)
                    {
                        if (event.type != StreamEventType::Finished)
                            return;
                        auto session = weak.lock();
                        const uint64_t value =
                            *first == 'R'
                                ? RssKb()
                                : (session ? session->GetStatistics().datagrams_received : 0);
                        const std::string text = std::to_string(value);
                        s.Send(text.data(), text.size(), true);
                    });
            });
    };
    Server server(config);
    std::string error;
    if (!server.Start(error))
    {
        std::fprintf(stderr, "server: %s\n", error.c_str());
        return 1;
    }
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
    std::printf("READY\n");
    std::fflush(stdout);
    int signal_number = 0;
    sigwait(&set, &signal_number);
    server.Stop();
    if (own_dir)
        std::filesystem::remove_all(dir);
    return 0;
}

// ---------------------------------------------------------------- client helpers

// One client connection; the result of Connect is waited for with Wait.
struct Conn
{
    std::mutex m;
    std::condition_variable cv;
    int state = 0; // 1: session, 2: failed.
    SessionPtr session;
    Clock::time_point started, established;
    std::unique_ptr<Client> client; // Last member: destroyed (and callbacks quiesced) first.

    bool Start(const std::string &path)
    {
        ClientConfig config;
        config.url = "https://" + Arg("host", "127.0.0.1") + ":" + std::to_string(g_port) + path;
        config.idle_timeout_ms = 120000;
        config.verify_certificate = [](const uint8_t *, size_t) { return true; };
        config.on_session = [this](const SessionPtr &s)
        {
            {
                std::lock_guard<std::mutex> lock(m);
                session = s;
                established = Clock::now();
                state = 1;
            }
            cv.notify_all();
        };
        config.on_failure = [this](const std::string &reason)
        {
            std::fprintf(stderr, "connect failed: %s\n", reason.c_str());
            {
                std::lock_guard<std::mutex> lock(m);
                state = 2;
            }
            cv.notify_all();
        };
        client = std::make_unique<Client>(std::move(config));
        std::string error;
        started = Clock::now();
        if (client->Connect(error))
            return true;
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return false;
    }
    bool Wait()
    {
        std::unique_lock<std::mutex> lock(m);
        return cv.wait_for(lock, 10s, [this] { return state != 0; }) && state == 1;
    }
};

// Connects n more sessions, in parallel batches.
bool ConnectMany(std::vector<std::unique_ptr<Conn>> &conns, size_t n, const std::string &path)
{
    const size_t first = conns.size();
    for (size_t i = 0; i < n; i += 100)
    {
        const size_t begin = conns.size();
        for (size_t j = i; j < std::min(n, i + 100); ++j)
        {
            conns.push_back(std::make_unique<Conn>());
            if (!conns.back()->Start(path))
                return false;
        }
        for (size_t j = begin; j < conns.size(); ++j)
            if (!conns[j]->Wait())
                return false;
    }
    return conns.size() == first + n;
}

// Opens a stream, sends one byte and FIN, and returns the number the server answers with.
bool Query(Session &session, char what, uint64_t &value)
{
    struct State
    {
        std::mutex m;
        std::condition_variable cv;
        std::string data;
        bool done = false;
    };
    auto state = std::make_shared<State>();
    auto stream = session.OpenBidirectionalStream();
    if (!stream)
        return false;
    stream->SetDataHandler(
        [state](Stream &, const uint8_t *d, size_t n)
        {
            std::lock_guard<std::mutex> lock(state->m);
            state->data.append(reinterpret_cast<const char *>(d), n);
        });
    stream->SetEventHandler(
        [state](Stream &, const StreamEvent &event)
        {
            if (event.type != StreamEventType::Finished && event.type != StreamEventType::Closed)
                return;
            {
                std::lock_guard<std::mutex> lock(state->m);
                state->done = true;
            }
            state->cv.notify_all();
        });
    if (stream->Send(&what, 1, true) != SendResult::Accepted)
        return false;
    std::unique_lock<std::mutex> lock(state->m);
    if (!state->cv.wait_for(lock, 5s, [&] { return state->done; }) || state->data.empty())
        return false;
    value = std::stoull(state->data);
    return true;
}

// ---------------------------------------------------------------- scenarios

void DatagramThroughput(size_t payload)
{
    std::vector<std::unique_ptr<Conn>> conns;
    if (!ConnectMany(conns, 1, "/sink"))
        return;
    Session &session = *conns[0]->session;
    const size_t max = session.MaxDatagramSize();
    if (payload > max)
    {
        std::fprintf(stderr, "payload %zu exceeds MaxDatagramSize %zu, skipped\n", payload, max);
        return;
    }
    std::vector<uint8_t> buffer(payload);
    uint64_t sent = 0, full = 0;
    const auto start = Clock::now();
    while (Seconds(start) < g_duration)
    {
        const auto result = session.SendDatagram(buffer.data(), buffer.size());
        if (result == SendResult::Accepted)
            ++sent;
        else if (result == SendResult::QueueFull)
        {
            ++full;
            std::this_thread::sleep_for(20us);
        }
        else
            break;
    }
    const double elapsed = Seconds(start);
    std::this_thread::sleep_for(500ms);
    uint64_t received = 0;
    if (!Query(session, 'C', received))
        return;
    g_results.push_back(
        Result("datagram_throughput")
            .Add("payload", payload)
            .Add("sent_per_s", sent / elapsed)
            .Add("received_per_s", received / elapsed)
            .Add("loss_percent", sent ? 100.0 * (sent - std::min(sent, received)) / sent : 0)
            .Add("queue_full", full));
}

void DatagramEcho(size_t sessions)
{
    constexpr size_t kPayload = 64;
    struct Pinger
    {
        Session *session = nullptr;
        std::atomic<int64_t> last_send{0};
    };
    std::atomic<bool> stop{false};
    std::mutex m;
    std::vector<double> rtt_us;
    std::vector<std::unique_ptr<Pinger>> pingers;
    std::vector<std::unique_ptr<Conn>> conns; // Destroyed first: no callbacks outlive the rest.
    if (!ConnectMany(conns, sessions, "/echo"))
        return;
    auto send = [](Pinger &p)
    {
        uint8_t buffer[kPayload] = {};
        const int64_t now = NowNs();
        std::memcpy(buffer, &now, sizeof now);
        p.last_send = now;
        p.session->SendDatagram(buffer, sizeof buffer);
    };
    for (auto &conn : conns)
    {
        pingers.push_back(std::make_unique<Pinger>());
        Pinger *p = pingers.back().get();
        p->session = conn->session.get();
        p->session->SetDatagramHandler(
            [&, p, send](Session &, const uint8_t *d, size_t n)
            {
                int64_t sent_at;
                if (n < sizeof sent_at)
                    return;
                std::memcpy(&sent_at, d, sizeof sent_at);
                {
                    std::lock_guard<std::mutex> lock(m);
                    rtt_us.push_back((NowNs() - sent_at) / 1000.0);
                }
                if (!stop)
                    send(*p);
            });
    }
    for (auto &p : pingers)
        send(*p);
    const auto start = Clock::now();
    uint64_t resent = 0;
    while (Seconds(start) < g_duration)
    {
        std::this_thread::sleep_for(50ms);
        for (auto &p : pingers) // A lost datagram or echo stalls its loop; restart it.
            if (NowNs() - p->last_send > 500'000'000)
            {
                send(*p);
                ++resent;
            }
    }
    stop = true;
    std::this_thread::sleep_for(200ms);
    std::lock_guard<std::mutex> lock(m);
    g_results.push_back(Result("datagram_echo")
                            .Add("sessions", sessions)
                            .Add("samples", rtt_us.size())
                            .Add("lost", resent)
                            .Add("rtt_p50_us", Percentile(rtt_us, 0.5))
                            .Add("rtt_p99_us", Percentile(rtt_us, 0.99))
                            .Add("rtt_p999_us", Percentile(rtt_us, 0.999)));
}

// Fills the stream's send queue until QueueFull; the Drained event calls it again.
void Fill(const StreamPtr &stream, Clock::time_point deadline, std::atomic<uint64_t> &bytes,
          std::atomic<bool> &finished)
{
    static const std::vector<uint8_t> chunk(64 * 1024);
    while (true)
    {
        if (Clock::now() >= deadline)
        {
            if (!finished.exchange(true))
                stream->Finish();
            return;
        }
        if (stream->Send(chunk.data(), chunk.size()) != SendResult::Accepted)
            return;
        bytes += chunk.size();
    }
}

void StreamBulk(size_t streams)
{
    std::vector<std::unique_ptr<Conn>> conns;
    if (!ConnectMany(conns, 1, "/sink"))
        return;
    Session &session = *conns[0]->session;
    std::atomic<uint64_t> bytes{0};
    std::atomic<size_t> answered{0};
    std::vector<std::atomic<bool>> finished(streams);
    std::vector<StreamPtr> open;
    const auto start = Clock::now();
    const auto deadline = start + std::chrono::duration_cast<Clock::duration>(
                                      std::chrono::duration<double>(g_duration));
    for (size_t i = 0; i < streams; ++i)
    {
        finished[i] = false;
        open.push_back(session.OpenBidirectionalStream());
        if (!open.back())
            return;
    }
    for (size_t i = 0; i < streams; ++i)
    {
        open[i]->SetDataHandler([](Stream &, const uint8_t *, size_t) {});
        open[i]->SetEventHandler(
            [&, i, deadline](Stream &, const StreamEvent &event)
            {
                if (event.type == StreamEventType::Drained)
                    Fill(open[i], deadline, bytes, finished[i]);
                else if (event.type == StreamEventType::Finished)
                    ++answered;
            });
    }
    for (size_t i = 0; i < streams; ++i)
        Fill(open[i], deadline, bytes, finished[i]);
    while (answered < streams && Seconds(start) < g_duration + 10)
        std::this_thread::sleep_for(5ms);
    const double elapsed = Seconds(start);
    g_results.push_back(Result("stream_bulk")
                            .Add("streams", streams)
                            .Add("complete", answered == streams)
                            .Add("gbit_per_s", bytes * 8 / elapsed / 1e9));
}

void StreamShort(size_t concurrency)
{
    std::vector<std::unique_ptr<Conn>> conns;
    if (!ConnectMany(conns, 1, "/sink"))
        return;
    Session &session = *conns[0]->session;
    std::atomic<uint64_t> done{0}, failed{0};
    std::atomic<size_t> active{0};
    const auto start = Clock::now();
    std::function<void()> next = [&]
    {
        if (Seconds(start) >= g_duration)
            return;
        auto stream = session.OpenBidirectionalStream();
        if (!stream)
        {
            ++failed;
            return;
        }
        ++active;
        auto answered = std::make_shared<bool>(false);
        stream->SetDataHandler([](Stream &, const uint8_t *, size_t) {});
        stream->SetEventHandler(
            [&, answered](Stream &, const StreamEvent &event)
            {
                if (event.type == StreamEventType::Finished)
                    *answered = true;
                else if (event.type == StreamEventType::Closed)
                {
                    ++(*answered ? done : failed);
                    --active;
                    next();
                }
            });
        static const std::vector<uint8_t> payload(1024);
        stream->Send(payload.data(), payload.size(), true);
    };
    for (size_t i = 0; i < concurrency; ++i)
        next();
    while (Seconds(start) < g_duration + 5 && (Seconds(start) < g_duration || active))
        std::this_thread::sleep_for(5ms);
    g_results.push_back(Result("stream_short")
                            .Add("concurrency", concurrency)
                            .Add("streams_per_s", done / Seconds(start))
                            .Add("failed", failed));
}

void SessionSetup(size_t workers)
{
    std::mutex m;
    std::vector<double> ms;
    std::atomic<uint64_t> failed{0};
    const auto start = Clock::now();
    std::vector<std::thread> threads;
    for (size_t i = 0; i < workers; ++i)
        threads.emplace_back(
            [&]
            {
                while (Seconds(start) < g_duration)
                {
                    Conn conn;
                    if (!conn.Start("/sink") || !conn.Wait())
                    {
                        ++failed;
                        continue;
                    }
                    const double took =
                        std::chrono::duration<double, std::milli>(conn.established - conn.started)
                            .count();
                    std::lock_guard<std::mutex> lock(m);
                    ms.push_back(took);
                }
            });
    for (auto &t : threads)
        t.join();
    g_results.push_back(Result("session_setup")
                            .Add("concurrency", workers)
                            .Add("sessions_per_s", ms.size() / Seconds(start))
                            .Add("setup_p50_ms", Percentile(ms, 0.5))
                            .Add("setup_p99_ms", Percentile(ms, 0.99))
                            .Add("failed", failed));
}

void IdleSessions(size_t count)
{
    std::vector<std::unique_ptr<Conn>> conns;
    if (!ConnectMany(conns, 1, "/sink"))
        return;
    uint64_t server_before = 0, server_after = 0;
    if (!Query(*conns[0]->session, 'R', server_before))
        return;
    const uint64_t client_before = RssKb();
    if (!ConnectMany(conns, count, "/sink"))
        return;
    std::this_thread::sleep_for(1s);
    if (!Query(*conns[0]->session, 'R', server_after))
        return;
    g_results.push_back(
        Result("idle_sessions")
            .Add("sessions", count)
            .Add("server_rss_kb_per_session", double(server_after - server_before) / count)
            .Add("client_rss_kb_per_session", double(RssKb() - client_before) / count));
}

int RunClient()
{
    rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0)
    {
        limit.rlim_cur = limit.rlim_max;
        setrlimit(RLIMIT_NOFILE, &limit);
    }
    const std::string which = Arg("scenario", "all");
    auto wants = [&](const char *name) { return which == "all" || which == name; };
    if (wants("datagram"))
        for (size_t payload : {64, 512, 1200})
            DatagramThroughput(payload);
    if (wants("echo"))
        for (size_t sessions : {1, 100})
            DatagramEcho(sessions);
    if (wants("bulk"))
        for (size_t streams : {1, 16})
            StreamBulk(streams);
    if (wants("short"))
        for (size_t concurrency : {1, 16})
            StreamShort(concurrency);
    if (wants("setup"))
        for (size_t workers : {1, 8})
            SessionSetup(workers);
    if (wants("idle"))
        IdleSessions(std::stoul(Arg("sessions", "1000")));
    std::printf("[\n");
    for (size_t i = 0; i < g_results.size(); ++i)
        std::printf("  %s}%s\n", g_results[i].json.c_str(), i + 1 < g_results.size() ? "," : "");
    std::printf("]\n");
    return g_results.empty() ? 1 : 0;
}

int RunLocal(const char *self)
{
    int fds[2];
    if (pipe(fds))
        return 1;
    const pid_t child = fork();
    if (child == 0)
    {
        dup2(fds[1], 1);
        close(fds[0]);
        const std::string port = std::to_string(g_port);
        execl(self, self, "server", "--port", port.c_str(), nullptr);
        _exit(127);
    }
    close(fds[1]);
    char line[8] = {};
    if (read(fds[0], line, 6) != 6 || std::strncmp(line, "READY", 5))
    {
        std::fprintf(stderr, "server did not start\n");
        kill(child, SIGTERM);
        return 1;
    }
    const int status = RunClient();
    kill(child, SIGTERM);
    waitpid(child, nullptr, 0);
    return status;
}
} // namespace

int main(int argc, char **argv)
{
    if (argc < 2 || (std::strcmp(argv[1], "server") && std::strcmp(argv[1], "client") &&
                     std::strcmp(argv[1], "local")))
    {
        std::fprintf(stderr,
                     "Usage: wt_bench server|client|local [--port N] [--host H] [--duration S]\n"
                     "       [--scenario all|datagram|echo|bulk|short|setup|idle] [--sessions N]\n"
                     "       (server: [--dir DIR containing cert.pem and key.pem])\n");
        return 2;
    }
    for (int i = 2; i + 1 < argc; i += 2)
        g_args[std::string(argv[i]).substr(2)] = argv[i + 1];
    g_port = static_cast<uint16_t>(std::stoi(Arg("port", "4600")));
    g_duration = std::stod(Arg("duration", "3"));
    if (!std::strcmp(argv[1], "server"))
        return RunServer();
    return std::strcmp(argv[1], "client") ? RunLocal(argv[0]) : RunClient();
}
