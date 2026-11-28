"""WebTransport stream lifecycle against the native wt_stream_server fixture.

The fixture prints "TAG key=value ..." lines; this client (aioquic) drives it and asserts on
both sides. Run from any directory: python3 tests/StreamTest.py [--build-dir build] [--server PATH].
"""

import argparse
import asyncio
from pathlib import Path
import signal
import socket
import ssl
import subprocess
import tempfile
import time

from aioquic.asyncio import QuicConnectionProtocol, connect
from aioquic.h3.connection import H3Connection
from aioquic.h3.events import (
    HeadersReceived,
    WebTransportStreamDataReceived,
)
from aioquic.quic.configuration import QuicConfiguration
from aioquic.quic.events import (
    ConnectionTerminated,
    StopSendingReceived,
    StreamDataReceived,
    StreamReset,
)

from InteropTest import Client, certificate, wait_log

APP_ERROR_BASE = 0x52E4A40FA8DB
SESSION_GONE = 0x170D7B68
REQUEST_REJECTED = 0x10B
CLOSE_CAPSULE = b"\x80\x00\x28\x43\x04\x00\x00\x00\x00"
# The same capsule the server sends for Session::Close(): a DATA frame (type 0, length 7).
CLOSE_CAPSULE_FRAME = b"\x00\x07\x68\x43\x04\x00\x00\x00\x00"


def mapped(code):
    return APP_ERROR_BASE + code + code // 0x1E


class Draft07H3(H3Connection):
    """Advertises only SETTINGS_WEBTRANSPORT_MAX_SESSIONS of draft-07 (0xc671706a)."""

    setting = 0xC671706A

    def _get_local_settings(self):
        settings = super()._get_local_settings()
        settings[self.setting] = settings.pop(0x2B603742)
        return settings


class Draft14H3(Draft07H3):
    """Advertises only SETTINGS_WT_MAX_SESSIONS of draft-14 (0x14e9cd29)."""

    setting = 0x14E9CD29


class StreamClient(Client):
    h3_class = H3Connection

    def __init__(self, *args, **kwargs):
        QuicConnectionProtocol.__init__(self, *args, **kwargs)
        self.http = self.h3_class(self._quic, enable_webtransport=True)
        self.events = asyncio.Queue()
        self.raw = {}
        self.data = {}
        self.ended = set()
        self.fin = set()  # Any stream, including the CONNECT stream, that received FIN.
        self.resets = {}
        self.stops = {}
        self.terminated = None

    def quic_event_received(self, event):
        if isinstance(event, StreamDataReceived):
            self.raw.setdefault(event.stream_id, bytearray()).extend(event.data)
            if event.end_stream:
                self.fin.add(event.stream_id)
        elif isinstance(event, StreamReset):
            self.resets[event.stream_id] = event.error_code
        elif isinstance(event, StopSendingReceived):
            self.stops[event.stream_id] = event.error_code
        elif isinstance(event, ConnectionTerminated):
            self.terminated = event
            self.events.put_nowait(event)
        for http_event in self.http.handle_event(event):
            if isinstance(http_event, HeadersReceived):
                self.events.put_nowait(http_event)
            elif isinstance(http_event, WebTransportStreamDataReceived):
                self.data.setdefault(http_event.stream_id, bytearray()).extend(http_event.data)
                if http_event.stream_ended:
                    self.ended.add(http_event.stream_id)

    async def session(self, path):
        stream, response = await self.open_session(path.encode())
        assert isinstance(response, HeadersReceived), response
        assert (b":status", b"200") in response.headers, response.headers
        return stream

    def command(self, session_id, text):
        self.http.send_datagram(session_id, text.encode())
        self.transmit()

    def server_streams(self, bidirectional):
        wanted = 1 if bidirectional else 3
        return sorted(s for s in set(self.data) | set(self.resets) if s % 4 == wanted)

    def received(self, stream):
        return bytes(self.data.get(stream, b""))


async def until(predicate, what, timeout=8.0):
    deadline = time.monotonic() + timeout
    while not predicate():
        if time.monotonic() > deadline:
            raise AssertionError(f"timeout waiting for {what}")
        await asyncio.sleep(0.01)


async def stays(predicate, duration, what):
    deadline = time.monotonic() + duration
    while time.monotonic() < deadline:
        assert not predicate(), what
        await asyncio.sleep(0.01)


class Fixture:
    def __init__(self, root, binary, variant, directory, config):
        self.variant = variant
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.bind(("127.0.0.1", 0))
            self.port = probe.getsockname()[1]
        self.log = directory / f"{variant}.log"
        self.output = self.log.open("w")
        self.process = subprocess.Popen(
            [str(binary), str(self.port), str(directory / "cert.pem"), str(directory / "key.pem")]
            + ([variant] if variant != "default" else []),
            stdout=self.output,
            stderr=self.output,
        )
        self.config = config

    base = 0  # Log lines before the current session are ignored unless everything=True.

    def lines(self, tag, everything=False, **match):
        found = []
        for line in self.log.read_text().splitlines()[0 if everything else self.base :]:
            parts = line.split()
            if not parts or parts[0] != tag:
                continue
            fields = dict(part.split("=", 1) for part in parts[1:] if "=" in part)
            if all(fields.get(k) == str(v) for k, v in match.items()):
                found.append(fields)
        return found

    def index(self, tag, **match):
        """Position of the first matching line in the log, for ordering assertions."""
        for number, line in enumerate(self.log.read_text().splitlines()):
            if number < self.base:
                continue
            parts = line.split()
            fields = dict(part.split("=", 1) for part in parts[1:] if "=" in part)
            if parts and parts[0] == tag and all(fields.get(k) == str(v) for k, v in match.items()):
                return number
        raise AssertionError(f"no {tag} {match} in log")

    async def server_session(self):
        """Library session id of the next session (sessions are opened one at a time)."""
        self.seen = getattr(self, "seen", 0) + 1
        self.base = 0
        session = (await self.wait("SESSION", count=self.seen))[self.seen - 1]["id"]
        text = self.log.read_text().splitlines()
        self.base = next(
            i for i, line in enumerate(text) if line.startswith(f"SESSION id={session} ")
        )
        return session

    async def wait(self, tag, count=1, **match):
        await until(
            lambda: len(self.lines(tag, **match)) >= count,
            f"{tag} {match} x{count}\n{self.log.read_text()}",
        )
        return self.lines(tag, **match)

    def connect(self, protocol=StreamClient):
        return connect("127.0.0.1", self.port, configuration=self.config, create_protocol=protocol)

    async def closed(self, session):
        """Wait for the server to finish tearing down a session; return its stats."""
        stats = (await self.wait("ON_CLOSE", session=session))[0]
        return stats, self.lines("ON_CLOSE_STATS", session=session)[0]

    def stop(self):
        self.process.send_signal(signal.SIGTERM)
        assert self.process.wait(timeout=15) == 0, self.log.read_text()
        self.output.close()
        assert not self.lines("LOG", everything=True), self.lines("LOG", everything=True)
        stats = self.lines("SERVER_STATS", everything=True)[0]
        weak = self.lines("WEAK", everything=True)[0]
        assert weak["expired"] == weak["total"], f"stream handles leaked: {weak}"
        return stats


def check_balanced(stats, expect_opened=None, expect_accepted=None):
    """streams_closed == opened + accepted and nothing left active or queued."""
    opened, accepted = int(stats["opened"]), int(stats["accepted"])
    assert int(stats["closed"]) == opened + accepted, stats
    assert stats["active"] == "0" and stats["queued"] == "0", stats
    assert stats["errors"] == "0" and stats["callback_errors"] == "0", stats
    if expect_opened is not None:
        assert opened == expect_opened, stats
    if expect_accepted is not None:
        assert accepted == expect_accepted, stats


async def case_echo(fx, protocol, label):
    async with fx.connect(protocol) as client:
        session = await client.session("/echo")
        sid = await fx.server_session()
        bidi = client.open_bidi(session)
        client.send(bidi, b"hello")
        await until(lambda: client.received(bidi) == b"hello", "first echo")
        client.send(bidi, b" world", fin=True)
        await until(lambda: bidi in client.ended, "echo FIN")
        assert client.received(bidi) == b"hello world"
        # Several concurrent streams stay isolated.
        streams = [client.open_bidi(session) for _ in range(3)]
        for index, stream in enumerate(streams):
            client.send(stream, bytes([65 + index]) * (1000 * (index + 1)), fin=True)
        await until(lambda: all(s in client.ended for s in streams), "parallel echo")
        for index, stream in enumerate(streams):
            assert client.received(stream) == bytes([65 + index]) * (1000 * (index + 1))
        uni = client.open_uni(session)
        client.send(uni, b"uni-", fin=False)
        client.send(uni, b"payload", fin=True)
        await fx.wait("UNI", id=uni)
        assert fx.lines("UNI", id=uni)[0]["data"] == b"uni-payload".hex()
        for stream in [bidi] + streams:
            await fx.wait("STREAM_CLOSED", id=stream, session=sid)
        await fx.wait("STREAM_CLOSED", id=uni, session=sid)
        # Finished precedes Closed and is delivered after all data.
        assert fx.index("EVENT", id=bidi, type="Finished") < fx.index(
            "EVENT", id=bidi, type="Closed"
        )
        closed = fx.lines("STREAM_CLOSED", id=bidi)[0]
        assert closed["rx"] == "11" and closed["tx"] == "11" and int(closed["chunks"]) >= 1, closed
        assert closed["queued"] == "0" and int(closed["sends"]) >= 1, closed
        client.command(session, "stats")
        mid = (await fx.wait("SESSION_STATS", session=sid))[0]
        assert mid["accepted"] == "5" and mid["rejected"] == "0", mid
        client.command(session, "close")
        stats, session_stats = await fx.closed(sid)
        total = 11 + sum(1000 * (i + 1) for i in range(3))
        assert session_stats["rx"] == str(total + 11), session_stats  # + uni-payload
        assert session_stats["tx"] == str(total), session_stats
        check_balanced(session_stats, expect_opened=0, expect_accepted=5)
        assert stats["closed_events"] == "5", stats
    print(f"PASS {label}: bidi echo with FIN, parallel streams, uni receive, statistics")


async def case_server_opened(fx, protocol, label):
    async with fx.connect(protocol) as client:
        session = await client.session("/open")
        sid = await fx.server_session()
        opened = (await fx.wait("OPENED"))[-1]
        assert opened["bidi_local"] == "1" and opened["uni_bidi"] == "0", opened
        for key in ("bidi_id", "uni_id"):
            assert opened[key] == "none" or opened[key].isdigit(), opened
        await until(
            lambda: (
                len(client.server_streams(True)) == 1 and len(client.server_streams(False)) == 1
            ),
            "server-opened streams",
        )
        (bidi,), (uni,) = client.server_streams(True), client.server_streams(False)
        await until(lambda: {bidi, uni} <= client.ended, "server FINs")
        assert client.received(bidi) == b"server-bidi" and client.received(uni) == b"server-uni"
        # Raw framing: signal 0x41 / type 0x54 and then the session id, as QUIC varints.
        assert bytes(client.raw[bidi]).startswith(b"\x40\x41" + bytes([session])), client.raw[bidi]
        assert bytes(client.raw[uni]).startswith(b"\x40\x54" + bytes([session])), client.raw[uni]
        client.send(bidi, b"reply", fin=True)
        reply = (await fx.wait("RX", id=bidi))[0]
        assert reply["data"] == b"reply".hex() and reply["local"] == "1", reply
        client.command(session, "ids")
        await fx.wait("IDS_DONE")
        ids = {line["id"]: line for line in fx.lines("IDS")}
        assert str(bidi) in ids and str(uni) in ids, ids  # Id() is the real QUIC id once started
        assert ids[str(bidi)]["bidi"] == "1" and ids[str(uni)]["bidi"] == "0", ids
        assert all(line["local"] == "1" and line["session"] == sid for line in ids.values())
        for stream in (bidi, uni):
            await fx.wait("STREAM_CLOSED", id=stream)
        client.command(session, "close")
        _, session_stats = await fx.closed(sid)
        check_balanced(session_stats, expect_opened=2, expect_accepted=0)
        assert session_stats["tx"] == "21" and session_stats["rx"] == "5", session_stats
    print(f"PASS {label}: server-opened bidi/uni streams, framing, real ids")


async def case_draft02_header(fx):
    # The server answers sec-webtransport-http3-draft only to a client that sent the draft02 header.
    for extra, expected in (((), False), (((b"sec-webtransport-http3-draft02", b"1"),), True)):
        async with fx.connect() as client:
            _, response = await client.open_session(b"/echo", extra_headers=extra)
            assert (b":status", b"200") in response.headers, response.headers
            answered = (b"sec-webtransport-http3-draft", b"draft02") in response.headers
            assert answered == expected, response.headers


async def case_codes(fx):
    async with fx.connect() as client:
        session = await client.session("/reset")
        sid = await fx.server_session()
        # Server Reset(5) on a client bidi stream; client sees the mapped HTTP/3 code.
        a = client.open_bidi(session)
        client.send(a, b"reset 5")
        await until(lambda: a in client.resets, "reset from server")
        assert client.resets[a] == mapped(5), hex(client.resets[a])
        client.send(a, b"", fin=True)
        # Server StopSending(30): code 30 skips a reserved codepoint (mapped(30) = base + 31).
        b = client.open_bidi(session)
        client.send(b, b"stop 30")
        await until(lambda: b in client.stops, "stop sending from server")
        assert client.stops[b] == mapped(30) == APP_ERROR_BASE + 31, hex(client.stops[b])
        # Server StopSending on a client unidirectional stream.
        u = client.open_uni(session)
        client.send(u, b"stop 7")
        await until(lambda: u in client.stops, "stop sending on uni")
        assert client.stops[u] == mapped(7)
        # Client RESET_STREAM with an application code: the server decodes it.
        c = client.open_bidi(session)
        client.send(c, b"noop 0")
        await fx.wait("STREAM", id=c)
        client._quic.reset_stream(c, mapped(9))
        client.transmit()
        event = (await fx.wait("EVENT", id=c, type="Reset"))[0]
        assert event["code"] == "9", event
        # A code outside the WebTransport range is reported without an application code.
        d = client.open_bidi(session)
        client.send(d, b"noop 0")
        await fx.wait("STREAM", id=d)
        client._quic.reset_stream(d, 0x1234)
        client.transmit()
        assert (await fx.wait("EVENT", id=d, type="Reset"))[0]["code"] == "none"
        # Client STOP_SENDING on a stream the server is sending on: event plus Closed sends.
        e = client.open_bidi(session)
        client.send(e, b"noop 0")
        await fx.wait("STREAM", id=e)
        client._quic.stop_stream(e, mapped(11))
        client.transmit()
        event = (await fx.wait("EVENT", id=e, type="StopSending"))[0]
        assert event["code"] == "11", event
        assert (await fx.wait("SEND_AFTER_STOP", id=e))[0]["result"] == "Closed"
        # Client reset of a unidirectional stream.
        f = client.open_uni(session)
        client.send(f, b"noop 0")
        await fx.wait("STREAM", id=f)
        client._quic.reset_stream(f, mapped(0x1E))
        client.transmit()
        assert (await fx.wait("EVENT", id=f, type="Reset"))[0]["code"] == str(0x1E)
        # Server-opened unidirectional stream reset right after a send.
        client.command(session, "uni-reset 4")
        await until(
            lambda: any(s in client.resets for s in client.server_streams(False)), "uni reset"
        )
        (server_uni,) = [s for s in client.server_streams(False) if s in client.resets]
        assert client.resets[server_uni] == mapped(4)
        # Finish whatever the client still holds open so every stream can close.
        for stream in (a, e):
            client.send(stream, b"", fin=True)
        client.command(session, "close")
        _, stats = await fx.closed(sid)
        check_balanced(stats, expect_opened=1, expect_accepted=7)
    print("PASS Reset/StopSending in both directions with mapped codes")


async def case_send_results(fx):
    async with fx.connect() as client:
        session = await client.session("/queue")
        sid = await fx.server_session()
        stream = client.open_bidi(session)
        client.send(stream, b"queue")
        await until(lambda: stream in client.ended, "queue echo")
        line = (await fx.wait("QUEUE"))[0]
        assert (line["size"], line["first"], line["second"]) == ("TooLarge", "Accepted", "QueueFull"), line
        drained = (await fx.wait("DRAINED"))[0]
        assert drained["send"] == "Accepted" and drained["after_fin"] == "Closed", drained
        assert client.received(stream) == b"q" * 60000 + b"d" * 10000
        assert fx.index("QUEUE") < fx.index("EVENT", id=stream, type="Drained")
        client.send(stream, b"", fin=True)
        closed = (await fx.wait("STREAM_CLOSED", id=stream))[0]
        assert closed["tx"] == "70000" and closed["sends"] == "2", closed
        assert closed["rej_too_large"] == "1" and closed["rej_queue_full"] == "1", closed
        assert closed["rej_closed"] == "1" and closed["queued"] == "0", closed
        client.command(session, "close")
        _, stats = await fx.closed(sid)
        assert stats["rej_too_large"] == "1" and stats["rej_queue_full"] == "1", stats
        assert stats["rej_closed"] == "1" and stats["tx"] == "70000", stats
        check_balanced(stats, expect_opened=0, expect_accepted=1)
    print("PASS Send results TooLarge/QueueFull/Closed, Drained event, send statistics")


async def case_paused(fx):
    async with fx.connect() as client:
        session = await client.session("/pause")
        sid = await fx.server_session()
        stream = client.open_bidi(session)
        payload = bytes(range(256)) * 800  # 204800 bytes, far beyond the 32 KiB window
        client.send(stream, payload, fin=True)
        await asyncio.sleep(0.2)
        assert not fx.lines("PAUSE_FINISHED") and not client.received(stream)
        await fx.wait("PAUSE_SET")
        await until(lambda: stream in client.ended, "reply after handler set")
        expected = f"total={len(payload)} sum={sum(payload)}".encode()
        assert client.received(stream) == expected, client.received(stream)
        finished = fx.lines("PAUSE_FINISHED")[0]
        assert finished["bytes"] == str(len(payload)) and finished["sum"] == str(sum(payload))
        assert fx.index("PAUSE_SET") < fx.index("PAUSE_FINISHED")
        client.command(session, "close")
        _, stats = await fx.closed(sid)
        assert stats["rx"] == str(len(payload)), stats
        check_balanced(stats, expect_opened=0, expect_accepted=1)
    print("PASS stream without data handler pauses; no data lost when set from another thread")


async def case_session_close(fx, by_capsule):
    async with fx.connect() as client:
        session = await client.session("/close")
        sid = await fx.server_session()
        await until(
            lambda: client.server_streams(True) and client.server_streams(False), "server streams"
        )
        bidi = client.open_bidi(session)
        uni = client.open_uni(session)
        client.send(bidi, b"b")
        client.send(uni, b"u")
        await fx.wait("STREAM", id=uni)
        await fx.wait("STREAM", id=bidi)
        if by_capsule:
            client.http.send_data(session, CLOSE_CAPSULE, end_stream=False)
            client.transmit()
        else:
            client.command(session, "close")
        server_bidi, server_uni = client.server_streams(True)[0], client.server_streams(False)[0]
        on_close, stats = await fx.closed(sid)
        assert on_close["closed_events"] == "4", on_close
        assert on_close["send_after_close"] == "Closed", on_close
        assert on_close["open_after_close"] == "null" and on_close["open_uni_after_close"] == "null"
        check_balanced(stats, expect_opened=2, expect_accepted=2)
        events = fx.lines("EVENT", type="Closed", session=sid)
        assert len(events) == 4, events
        last_closed = max(
            fx.index("EVENT", id=s, type="Closed", session=sid)
            for s in (bidi, uni, server_bidi, server_uni)
        )
        assert last_closed < fx.index("ON_CLOSE", session=sid)
        await until(lambda: session in client.fin, "CONNECT stream FIN")
        if not by_capsule:
            assert CLOSE_CAPSULE_FRAME in client.raw[session], client.raw[session]
    kind = "client CLOSE capsule" if by_capsule else "Session::Close"
    print(f"PASS {kind}: Closed delivered to every stream before on_close, sends return Closed")


async def case_foreign_session(fx):
    async with fx.connect() as client:
        session = await client.session("/echo")
        sid = await fx.server_session()
        uni = client.open_uni(session + 4)  # No such session.
        bidi = client.open_bidi(session + 4)
        await until(lambda: uni in client.stops and bidi in client.resets, "rejections")
        assert client.stops[uni] == SESSION_GONE, hex(client.stops[uni])
        assert client.resets[bidi] == SESSION_GONE, hex(client.resets[bidi])
        client.command(session, "close")
        await fx.closed(sid)
    print("PASS streams for an unknown session are refused with WEBTRANSPORT_SESSION_GONE")


async def case_limits(fx):
    """Excess streams are held back by the QUIC stream limit rather than reset."""
    async with fx.connect() as client:
        session = await client.session("/echo")
        sid = await fx.server_session()
        first, second, third = (client.open_bidi(session) for _ in range(3))
        for index, stream in enumerate((first, second, third)):
            client.send(stream, f"s{index}".encode())
        await until(lambda: client.received(first) == b"s0", "first echo")
        await until(lambda: client.received(second) == b"s1", "second echo")
        await stays(
            lambda: (
                client.received(third) or third in client.resets or fx.lines("STREAM", id=third)
            ),
            0.5,
            "third concurrent bidirectional stream must wait for the stream limit",
        )
        assert len(fx.lines("STREAM")) == 2 and not fx.lines("SESSION_STATS")
        client.send(first, b"", fin=True)  # Frees a slot once the server finishes and closes.
        await until(lambda: client.received(third) == b"s2", "third admitted after a close")
        # Same for unidirectional streams.
        u1, u2, u3 = (client.open_uni(session) for _ in range(3))
        for stream in (u1, u2, u3):
            client.send(stream, b"u")
        await fx.wait("STREAM", count=2, bidi=0)
        await asyncio.sleep(0.4)
        assert len(fx.lines("STREAM", bidi=0)) == 2, fx.lines("STREAM", bidi=0)
        client.send(u1, b"", fin=True)
        await fx.wait("STREAM", count=3, bidi=0)
        for stream in (second, third, u2, u3):
            client.send(stream, b"", fin=True)
        client.command(session, "close")
        _, stats = await fx.closed(sid)
        # The limit was never exceeded at the application level, so nothing was reset.
        check_balanced(stats, expect_opened=0, expect_accepted=6)
        assert stats["rejected"] == "0", stats
    print("PASS incoming stream limits: excess streams wait for QUIC credit, none rejected")


async def case_no_handler(fx):
    async with fx.connect() as client:
        session = await client.session("/echo")
        sid = await fx.server_session()
        bidi = client.open_bidi(session)
        uni = client.open_uni(session)
        client.send(bidi, b"x")
        client.send(uni, b"x")
        await until(lambda: bidi in client.resets and uni in client.stops, "rejection")
        assert client.resets[bidi] == REQUEST_REJECTED, hex(client.resets[bidi])
        assert client.stops[uni] == REQUEST_REJECTED, hex(client.stops[uni])
        assert not fx.lines("STREAM")
        client.command(session, "close")
        _, stats = await fx.closed(sid)
        assert stats["rejected"] == "2" and stats["accepted"] == "0", stats
        check_balanced(stats, expect_opened=0, expect_accepted=0)
    print("PASS no stream handler: incoming streams rejected with H3_REQUEST_REJECTED and counted")


def check_server_totals(fx, stats):
    """Server-wide counters equal the sum of the per-session totals."""
    sessions = fx.lines("ON_CLOSE_STATS", everything=True)
    for key in (
        "opened",
        "accepted",
        "closed",
        "rx",
        "tx",
        "sends",
        "chunks",
        "rej_too_large",
        "rej_queue_full",
        "rej_closed",
    ):
        total = sum(int(s[key]) for s in sessions)
        assert int(stats[key]) == total, (key, stats, sessions)
    check_balanced(stats)


async def run(args):
    root = Path(__file__).resolve().parents[1]
    build = Path(args.build_dir).resolve() if args.build_dir else root / "build"
    binary = Path(args.server) if args.server else build / "wt_stream_server"
    with tempfile.TemporaryDirectory(dir=build) as temp:
        directory = Path(temp)
        certificate(directory)
        config = QuicConfiguration(
            is_client=True, alpn_protocols=["h3"], max_datagram_frame_size=65536
        )
        config.verify_mode = ssl.CERT_NONE  # Test certificates only.
        fixtures = []

        async def start(variant):
            fixture = Fixture(root, binary, variant, directory, config)
            fixtures.append(fixture)
            await wait_log(fixture.log, "READY", fixture.process)
            return fixture

        try:
            fx = await start("default")

            class Draft07Client(StreamClient):
                h3_class = Draft07H3

            class Draft14Client(StreamClient):
                h3_class = Draft14H3

            await case_echo(fx, StreamClient, "draft-02 setting")
            await case_echo(fx, Draft07Client, "draft-07 setting")
            await case_echo(fx, Draft14Client, "draft-14 setting")
            await case_server_opened(fx, StreamClient, "draft-02 setting")
            await case_server_opened(fx, Draft07Client, "draft-07 setting")
            await case_server_opened(fx, Draft14Client, "draft-14 setting")
            await case_draft02_header(fx)
            await case_codes(fx)
            await case_send_results(fx)
            await case_paused(fx)
            await case_session_close(fx, by_capsule=False)
            await case_session_close(fx, by_capsule=True)
            await case_foreign_session(fx)
            default_stats = fx.stop()
            check_server_totals(fx, default_stats)
            # The two streams for an unknown session are the only rejections.
            assert default_stats["rejected"] == "2", default_stats
            print("PASS server statistics: totals match sessions, active_streams back to 0")

            fx = await start("limits")
            await case_limits(fx)
            check_server_totals(fx, fx.stop())

            fx = await start("nohandler")
            await case_no_handler(fx)
            stats = fx.stop()
            check_server_totals(fx, stats)
            assert stats["rejected"] == "2", stats
        except BaseException:
            for fixture in fixtures:
                print(fixture.log.read_text())
            raise
        finally:
            for fixture in fixtures:
                if fixture.process.poll() is None:
                    fixture.process.kill()
                    fixture.process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", help="CMake build directory (default: build)")
    parser.add_argument("--server", help="Path to wt_stream_server")
    asyncio.run(run(parser.parse_args()))
