#pragma once
#include <libwt/Server.hpp>
#include <atomic>

namespace libwt::detail
{
enum class FinalSendOutcome
{
    Acknowledged,
    Lost,
    Canceled
};

struct DatagramCounters
{
    std::atomic<uint64_t> datagrams_received{0};
    std::atomic<uint64_t> bytes_received{0};
    std::atomic<uint64_t> datagrams_sent{0};
    std::atomic<uint64_t> bytes_sent{0};
    std::atomic<uint64_t> send_rejected_too_large{0};
    std::atomic<uint64_t> send_rejected_queue_full{0};
    std::atomic<uint64_t> send_rejected_closed{0};
    std::atomic<uint64_t> send_errors{0};
    std::atomic<uint64_t> datagrams_acknowledged{0};
    std::atomic<uint64_t> datagrams_lost{0};
    std::atomic<uint64_t> datagrams_canceled{0};
    std::atomic<uint64_t> callback_errors{0};

    void RecordReceive(size_t size)
    {
        ++datagrams_received;
        bytes_received += size;
    }

    void RecordSend(SendResult result, size_t size)
    {
        switch (result)
        {
        case SendResult::Accepted:
            ++datagrams_sent;
            bytes_sent += size;
            break;
        case SendResult::TooLarge:
            ++send_rejected_too_large;
            break;
        case SendResult::QueueFull:
            ++send_rejected_queue_full;
            break;
        case SendResult::Closed:
            ++send_rejected_closed;
            break;
        case SendResult::Error:
            ++send_errors;
            break;
        }
    }

    void RecordFinalSend(FinalSendOutcome outcome)
    {
        switch (outcome)
        {
        case FinalSendOutcome::Acknowledged:
            ++datagrams_acknowledged;
            break;
        case FinalSendOutcome::Lost:
            ++datagrams_lost;
            break;
        case FinalSendOutcome::Canceled:
            ++datagrams_canceled;
            break;
        }
    }

    void RecordCallbackError() { ++callback_errors; }

    template <typename Snapshot> void Fill(Snapshot &result) const
    {
        result.datagrams_received = datagrams_received.load(std::memory_order_relaxed);
        result.bytes_received = bytes_received.load(std::memory_order_relaxed);
        result.datagrams_sent = datagrams_sent.load(std::memory_order_relaxed);
        result.bytes_sent = bytes_sent.load(std::memory_order_relaxed);
        result.send_rejected_too_large = send_rejected_too_large.load(std::memory_order_relaxed);
        result.send_rejected_queue_full = send_rejected_queue_full.load(std::memory_order_relaxed);
        result.send_rejected_closed = send_rejected_closed.load(std::memory_order_relaxed);
        result.send_errors = send_errors.load(std::memory_order_relaxed);
        result.datagrams_acknowledged = datagrams_acknowledged.load(std::memory_order_relaxed);
        result.datagrams_lost = datagrams_lost.load(std::memory_order_relaxed);
        result.datagrams_canceled = datagrams_canceled.load(std::memory_order_relaxed);
        result.callback_errors = callback_errors.load(std::memory_order_relaxed);
    }
};

// Stream traffic counters. Prefix "" fills StreamStatistics, "stream_" the aggregates.
struct StreamTrafficCounters
{
    std::atomic<uint64_t> bytes_received{0};
    std::atomic<uint64_t> chunks_received{0};
    std::atomic<uint64_t> bytes_sent{0};
    std::atomic<uint64_t> sends{0};
    std::atomic<uint64_t> send_rejected_too_large{0};
    std::atomic<uint64_t> send_rejected_queue_full{0};
    std::atomic<uint64_t> send_rejected_closed{0};
    std::atomic<uint64_t> send_errors{0};
    std::atomic<uint64_t> queued_bytes{0};

    void RecordReceive(size_t size)
    {
        ++chunks_received;
        bytes_received += size;
    }
    void RecordSend(SendResult result, size_t size)
    {
        switch (result)
        {
        case SendResult::Accepted:
            ++sends;
            bytes_sent += size;
            break;
        case SendResult::TooLarge:
            ++send_rejected_too_large;
            break;
        case SendResult::QueueFull:
            ++send_rejected_queue_full;
            break;
        case SendResult::Closed:
            ++send_rejected_closed;
            break;
        case SendResult::Error:
            ++send_errors;
            break;
        }
    }
};

struct StreamTotals
{
    StreamTrafficCounters traffic;
    std::atomic<uint64_t> streams_opened{0};
    std::atomic<uint64_t> streams_accepted{0};
    std::atomic<uint64_t> streams_rejected{0};
    std::atomic<uint64_t> streams_closed{0};
    std::atomic<uint64_t> active_streams{0};

    template <typename Snapshot> void FillStreams(Snapshot &r) const
    {
        constexpr auto o = std::memory_order_relaxed;
        r.streams_opened = streams_opened.load(o);
        r.streams_accepted = streams_accepted.load(o);
        r.streams_rejected = streams_rejected.load(o);
        r.streams_closed = streams_closed.load(o);
        r.active_streams = active_streams.load(o);
        r.stream_bytes_received = traffic.bytes_received.load(o);
        r.stream_chunks_received = traffic.chunks_received.load(o);
        r.stream_bytes_sent = traffic.bytes_sent.load(o);
        r.stream_sends = traffic.sends.load(o);
        r.stream_send_rejected_too_large = traffic.send_rejected_too_large.load(o);
        r.stream_send_rejected_queue_full = traffic.send_rejected_queue_full.load(o);
        r.stream_send_rejected_closed = traffic.send_rejected_closed.load(o);
        r.stream_send_errors = traffic.send_errors.load(o);
        r.stream_queued_bytes = traffic.queued_bytes.load(o);
    }
};

struct StreamCounters : StreamTrafficCounters
{
    std::atomic<uint64_t> callback_errors{0};
    StreamStatistics Snapshot() const
    {
        constexpr auto o = std::memory_order_relaxed;
        StreamStatistics r;
        r.bytes_received = bytes_received.load(o);
        r.chunks_received = chunks_received.load(o);
        r.bytes_sent = bytes_sent.load(o);
        r.sends = sends.load(o);
        r.send_rejected_too_large = send_rejected_too_large.load(o);
        r.send_rejected_queue_full = send_rejected_queue_full.load(o);
        r.send_rejected_closed = send_rejected_closed.load(o);
        r.send_errors = send_errors.load(o);
        r.queued_bytes = queued_bytes.load(o);
        r.callback_errors = callback_errors.load(o);
        return r;
    }
};

struct ServerCounters : DatagramCounters, StreamTotals
{
    std::atomic<uint64_t> connections_accepted{0};
    std::atomic<uint64_t> connections_rejected{0};
    std::atomic<uint64_t> connections_connected{0};
    std::atomic<uint64_t> connections_closed{0};
    std::atomic<uint64_t> active_connections{0};
    std::atomic<uint64_t> sessions_accepted{0};
    std::atomic<uint64_t> sessions_rejected{0};
    std::atomic<uint64_t> sessions_closed{0};
    std::atomic<uint64_t> active_sessions{0};
    std::atomic<uint64_t> datagrams_ignored{0};
    std::atomic<uint64_t> protocol_errors{0};
    std::atomic<uint64_t> certificate_reloads{0};
    std::atomic<uint64_t> certificate_reload_errors{0};

    EndpointStatistics Snapshot() const
    {
        EndpointStatistics result;
        result.connections_accepted = connections_accepted.load(std::memory_order_relaxed);
        result.connections_rejected = connections_rejected.load(std::memory_order_relaxed);
        result.connections_connected = connections_connected.load(std::memory_order_relaxed);
        result.connections_closed = connections_closed.load(std::memory_order_relaxed);
        result.active_connections = active_connections.load(std::memory_order_relaxed);
        result.sessions_accepted = sessions_accepted.load(std::memory_order_relaxed);
        result.sessions_rejected = sessions_rejected.load(std::memory_order_relaxed);
        result.sessions_closed = sessions_closed.load(std::memory_order_relaxed);
        result.active_sessions = active_sessions.load(std::memory_order_relaxed);
        result.datagrams_ignored = datagrams_ignored.load(std::memory_order_relaxed);
        result.protocol_errors = protocol_errors.load(std::memory_order_relaxed);
        result.certificate_reloads = certificate_reloads.load(std::memory_order_relaxed);
        result.certificate_reload_errors =
            certificate_reload_errors.load(std::memory_order_relaxed);
        Fill(result);
        FillStreams(result);
        return result;
    }
};

struct SessionCounters : DatagramCounters, StreamTotals
{
    SessionStatistics Snapshot() const
    {
        SessionStatistics result;
        Fill(result);
        FillStreams(result);
        return result;
    }
};

inline void RecordReceive(ServerCounters &total, SessionCounters &session, size_t size)
{
    total.RecordReceive(size);
    session.RecordReceive(size);
}

inline void RecordFinalSend(ServerCounters &total, SessionCounters &session,
                            FinalSendOutcome outcome)
{
    total.RecordFinalSend(outcome);
    session.RecordFinalSend(outcome);
}

inline void RecordCallbackError(ServerCounters &total, SessionCounters &session)
{
    total.RecordCallbackError();
    session.RecordCallbackError();
}
} // namespace libwt::detail
