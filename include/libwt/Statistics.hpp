#pragma once
#include <cstdint>

namespace libwt
{
// Monotonic totals for one Server or Client lifetime, except active_* gauges.
// For a Client, connections_accepted and connections_rejected stay 0 (they count incoming
// connections); connections_connected counts completed handshakes, connections_closed ended
// connections, and active_connections is 0 or 1. sessions_* and streams_* count as usual.
// Byte totals count application payload only. Snapshots are race-free but are
// not atomic across fields. Accepted sends are not delivery confirmations.
struct EndpointStatistics
{
    uint64_t connections_accepted = 0;
    uint64_t connections_rejected = 0;
    uint64_t connections_connected = 0;
    uint64_t connections_closed = 0;
    uint64_t active_connections = 0;
    uint64_t sessions_accepted = 0;
    uint64_t sessions_rejected = 0;
    uint64_t sessions_closed = 0;
    uint64_t active_sessions = 0;
    uint64_t datagrams_received = 0;
    uint64_t bytes_received = 0;
    uint64_t datagrams_ignored = 0;
    uint64_t datagrams_sent = 0;
    uint64_t bytes_sent = 0;
    uint64_t send_rejected_too_large = 0;
    uint64_t send_rejected_queue_full = 0;
    uint64_t send_rejected_closed = 0;
    uint64_t send_errors = 0;
    uint64_t datagrams_acknowledged = 0;
    uint64_t datagrams_lost = 0;
    uint64_t datagrams_canceled = 0;
    uint64_t callback_errors = 0;
    uint64_t protocol_errors = 0;
    uint64_t certificate_reloads = 0;
    uint64_t certificate_reload_errors = 0;
    uint64_t streams_opened = 0;   // Server-opened.
    uint64_t streams_accepted = 0; // Client-opened and delivered to the stream handler.
    uint64_t streams_rejected = 0;
    uint64_t streams_closed = 0;
    uint64_t active_streams = 0;
    uint64_t stream_bytes_received = 0;
    uint64_t stream_chunks_received = 0;
    uint64_t stream_bytes_sent = 0;
    uint64_t stream_sends = 0; // Accepted Stream::Send calls (messages, if one per call).
    uint64_t stream_send_rejected_too_large = 0;
    uint64_t stream_send_rejected_queue_full = 0;
    uint64_t stream_send_rejected_closed = 0;
    uint64_t stream_send_errors = 0;
    uint64_t stream_queued_bytes = 0; // Gauge: accepted, not yet completed by MsQuic.
};

// Monotonic totals for one session, including pending send outcomes after close.
// Byte totals count application payload only. Snapshots are race-free but are
// not atomic across fields. Accepted sends are not delivery confirmations.
struct SessionStatistics
{
    uint64_t datagrams_received = 0;
    uint64_t bytes_received = 0;
    uint64_t datagrams_sent = 0;
    uint64_t bytes_sent = 0;
    uint64_t send_rejected_too_large = 0;
    uint64_t send_rejected_queue_full = 0;
    uint64_t send_rejected_closed = 0;
    uint64_t send_errors = 0;
    uint64_t datagrams_acknowledged = 0;
    uint64_t datagrams_lost = 0;
    uint64_t datagrams_canceled = 0;
    uint64_t callback_errors = 0;
    uint64_t streams_opened = 0;   // Server-opened.
    uint64_t streams_accepted = 0; // Client-opened and delivered to the stream handler.
    uint64_t streams_rejected = 0;
    uint64_t streams_closed = 0;
    uint64_t active_streams = 0;
    uint64_t stream_bytes_received = 0;
    uint64_t stream_chunks_received = 0;
    uint64_t stream_bytes_sent = 0;
    uint64_t stream_sends = 0; // Accepted Stream::Send calls (messages, if one per call).
    uint64_t stream_send_rejected_too_large = 0;
    uint64_t stream_send_rejected_queue_full = 0;
    uint64_t stream_send_rejected_closed = 0;
    uint64_t stream_send_errors = 0;
    uint64_t stream_queued_bytes = 0; // Gauge: accepted, not yet completed by MsQuic.
};
// Monotonic totals for one stream (queued_bytes is a gauge). Same caveats as above.
struct StreamStatistics
{
    uint64_t bytes_received = 0;
    uint64_t chunks_received = 0;
    uint64_t bytes_sent = 0;
    uint64_t sends = 0;
    uint64_t send_rejected_too_large = 0;
    uint64_t send_rejected_queue_full = 0;
    uint64_t send_rejected_closed = 0;
    uint64_t send_errors = 0;
    uint64_t queued_bytes = 0;
    uint64_t callback_errors = 0;
};
// Live MsQuic connection sample. Invalid after shutdown; not a cached final value.
struct TransportStatistics
{
    bool available = false;
    uint32_t rtt_us = 0;
    uint32_t min_rtt_us = 0;
    uint32_t max_rtt_us = 0;
    uint32_t congestion_window_bytes = 0;
    uint16_t path_mtu = 0;
    uint64_t packets_sent = 0;
    uint64_t packets_received = 0;
    uint64_t suspected_lost_packets = 0;
    uint64_t spurious_lost_packets = 0;
    uint64_t udp_bytes_sent = 0;
    uint64_t udp_bytes_received = 0;
    uint64_t receive_dropped_packets = 0;
    uint64_t receive_decryption_failures = 0;
};

} // namespace libwt
