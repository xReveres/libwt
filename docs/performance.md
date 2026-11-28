# Performance

`wt_bench` measures libwt on loopback. It is built with `-DLIBWT_BUILD_BENCH=ON` (off by default)
and should be built with `-DCMAKE_BUILD_TYPE=Release`.

## Running

```sh
cmake -S . -B build/bench -DCMAKE_BUILD_TYPE=Release -DLIBWT_BUILD_BENCH=ON
cmake --build build/bench --target wt_bench
build/bench/wt_bench local                 # server child process + client, JSON on stdout
build/bench/wt_bench server --port 4600    # or: server and client in separate shells/hosts
build/bench/wt_bench client --port 4600 --host 192.0.2.1
```

Options: `--port N` (default 4600), `--host H`, `--duration S` (seconds per measurement, default 3),
`--scenario all|datagram|echo|bulk|short|setup|idle`, `--sessions N` (idle sessions, default 1000;
10000 works but takes about 100 s). The server generates a self-signed certificate with `openssl`
(or reads `cert.pem` and `key.pem` from `--dir`); the client accepts any certificate. A nightly
GitHub Actions job (`.github/workflows/bench.yml`) runs `wt_bench local` and uploads the JSON as an
artifact; it does not gate pull requests because shared runners are noisy.

## Scenarios

| Scenario (JSON `scenario`) | What is measured                                                                                                                                                                                      |
| -------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `datagram_throughput`      | One session, one thread sending `payload`-byte datagrams as fast as `SendDatagram` accepts them (sleeping 20 us on `QueueFull`). Rate received by the server; loss from the server's session counter. |
| `datagram_echo`            | Closed-loop ping-pong: each session keeps one 64-byte datagram in flight; RTT percentiles of all echoes, for 1 and 100 concurrent sessions.                                                           |
| `stream_bulk`              | 64 KB `Send` calls on 1 or 16 bidirectional streams of one session for `duration`, then FIN; waits until the server has received everything (it answers on FIN). Gbit/s of payload.                   |
| `stream_short`             | Open a bidirectional stream, send 1 KB with FIN, wait for the server's answer and FIN, repeat; concurrency 1 or 16 on one session.                                                                    |
| `session_setup`            | New `Client` per iteration: time from `Connect` to `on_session` (QUIC and TLS handshake, HTTP/3 SETTINGS, CONNECT, 200), with 1 or 8 concurrent workers.                                              |
| `idle_sessions`            | RSS growth of the server process and of the client process per established idle session (`VmRSS` before and after, 1000 sessions).                                                                    |

Backpressure is respected: datagram senders back off on `QueueFull`, stream senders continue from
the `Drained` event. Consequently `datagram_throughput` reports the rate the sender is allowed to
sustain; the loss column counts only datagrams MsQuic accepted and the peer never delivered, which
on loopback is normally zero. `datagram_echo` with 100 sessions measures latency with 100
datagrams in flight at once, not the unloaded RTT.

## Results

| Item   | Value                                                                   |
| ------ | ----------------------------------------------------------------------- |
| CPU    | AMD Ryzen 9 7900 12-Core Processor (24 logical cores)                   |
| Kernel | 6.18.58.1-microsoft-standard-WSL2 (WSL2; loopback goes through it)      |
| Build  | Release, shared libwt, bundled MsQuic with OpenSSL                      |
| Method | `wt_bench local`, `--duration 3`, 3 runs; other work ran on the machine |

Median of 3 runs (range in parentheses). The machine was shared with other builds and test runs, so
the first run is the noisiest.

| Scenario                        | Result                                                                                                       |
| ------------------------------- | ------------------------------------------------------------------------------------------------------------ |
| Datagram throughput, 64 B       | 269k datagrams/s (239k-276k), 0 % loss                                                                       |
| Datagram throughput, 512 B      | 168k datagrams/s (159k-179k), 0 % loss                                                                       |
| Datagram throughput, 1200 B     | 103k datagrams/s (102k-103k), 0 % loss                                                                       |
| Datagram echo RTT, 1 session    | p50 131 us (131-134), p99 230 us (204-247), p99.9 340 us (314-368)                                           |
| Datagram echo RTT, 100 sessions | p50 1.12 ms (1.07-1.30), p99 2.38 ms (2.11-3.40), p99.9 3.98 ms (2.68-5.62)                                  |
| Stream bulk, 1 stream           | 9.17 Gbit/s (8.86-9.29)                                                                                      |
| Stream bulk, 16 streams         | 7.83 Gbit/s (7.83-9.54)                                                                                      |
| Short streams, concurrency 1    | 6.4k streams/s (6.4k-6.8k)                                                                                   |
| Short streams, concurrency 16   | 66.9k streams/s (55.9k-69.7k)                                                                                |
| Session setup, 1 worker         | 95 sessions/s (49-98); p50 6.5 ms, p99 8.5 ms (first run: 10.4 / 21.4 ms)                                    |
| Session setup, 8 workers        | 846 sessions/s (309-918); p50 6.1 ms, p99 9.4 ms (first run: 13.0 / 33.2 ms)                                 |
| Idle sessions, 1000             | server 83-103 KB/session; client 114-145 KB/session; 27 threads (was server 36-41, client 797, 1027 threads) |
| Idle sessions, 10000 (one run)  | server 32 KB/session; client 796 KB/session                                                                  |

Loopback on WSL2 is not a network: there is no loss, no reordering and no realistic RTT, so the
numbers serve for comparison between libwt versions on the same hardware, not as a prediction for
production links. The client RSS per session is the cost of one `Client` object per connection
(each owns its own MsQuic connection and UDP socket), not of a session on a server.
