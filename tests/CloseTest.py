"""CLOSE_WEBTRANSPORT_SESSION against the native wt_stream_server fixture.

The server closes with a code and reason, an aioquic client sends its own capsule, and a client
that never sends FIN is cut off after close_timeout_ms. Session::Drain and Server::Shutdown
(GOAWAY, DRAIN, then CLOSE) are checked on the client side. Run from any directory:
python3 tests/CloseTest.py [--build-dir build] [--server PATH].
"""

import argparse
import asyncio
from pathlib import Path
import ssl
import tempfile
import time

from aioquic.buffer import Buffer
from aioquic.quic.configuration import QuicConfiguration

from InteropTest import certificate, wait_log
from StreamTest import Fixture, StreamClient, until

CLOSE_CAPSULE = 0x2843
DRAIN_CAPSULE = 0x78AE
GOAWAY = 7
CLOSE_TIMEOUT_S = 1.0  # close_timeout_ms default of the fixture.


def varint(value):
    buffer = Buffer(capacity=8)
    buffer.push_uint_var(value)
    return buffer.data


def capsule(code, reason):
    body = code.to_bytes(4, "big") + reason
    return varint(CLOSE_CAPSULE) + varint(len(body)) + body


def frames(raw):
    """(type, payload) of every HTTP/3 frame in raw."""
    buffer = Buffer(data=bytes(raw))
    found = []
    while not buffer.eof():
        frame_type = buffer.pull_uint_var()
        found.append((frame_type, buffer.pull_bytes(buffer.pull_uint_var())))
    return found


def capsules(raw, wanted):
    """Bodies of the capsules of type wanted in the DATA frames of an HTTP/3 stream."""
    found = []
    for frame_type, data in frames(raw):
        payload = Buffer(data=data)
        while frame_type == 0 and not payload.eof():
            kind = payload.pull_uint_var()
            body = payload.pull_bytes(payload.pull_uint_var())
            if kind == wanted:
                found.append(body)
    return found


def close_capsules(raw):
    """(code, reason) of every CLOSE capsule in the DATA frames of an HTTP/3 stream."""
    return [(int.from_bytes(b[:4], "big"), b[4:]) for b in capsules(raw, CLOSE_CAPSULE)]


def goaways(client):
    """IDs of the GOAWAY frames on the server's control stream (unidirectional, type 0)."""
    for stream, raw in client.raw.items():
        if stream % 4 == 3 and raw[:1] == b"\x00":
            return [Buffer(data=p).pull_uint_var() for t, p in frames(raw[1:]) if t == GOAWAY]
    return []


async def case_server_close(fx):
    async with fx.connect() as client:
        session = await client.session("/close")
        sid = await fx.server_session()
        client.command(session, "close 7 bye_bye")
        await until(lambda: session in client.fin, "CONNECT stream FIN")
        assert close_capsules(client.raw[session]) == [(7, b"bye_bye")], client.raw[session]
        # The client answers with FIN; the server then closes the connection with H3_NO_ERROR.
        client.http.send_data(session, b"", end_stream=True)
        client.transmit()
        await until(lambda: client.terminated is not None, "connection termination")
        assert client.terminated.error_code == 0x100, client.terminated
        info, _ = await fx.closed(sid)
        assert (info["cause"], info["code"], info["reason"]) == ("LocalClose", "7", "bye_bye")
        assert info["same_info"] == "1", info
    print("PASS server Close(7, reason): capsule with code and reason, FIN answered")


async def case_peer_close(fx):
    async with fx.connect() as client:
        session = await client.session("/close")
        sid = await fx.server_session()
        client.http.send_data(session, capsule(0xFFFFFFFF, "héllo".encode()), end_stream=False)
        client.transmit()
        await until(lambda: session in client.fin, "CONNECT stream FIN")
        info, _ = await fx.closed(sid)
        assert (info["cause"], info["code"], info["reason"]) == ("PeerClose", "4294967295", "héllo")
        assert info["same_info"] == "1", info
    print("PASS client CLOSE capsule: server reports PeerClose with code and reason")


async def case_peer_stream_ended(fx):
    async with fx.connect() as client:
        session = await client.session("/close")
        sid = await fx.server_session()
        client.http.send_data(session, b"", end_stream=True)
        client.transmit()
        info, _ = await fx.closed(sid)
        assert (info["cause"], info["code"], info["reason"]) == ("PeerStreamEnded", "0", "")
    print("PASS CONNECT stream FIN without capsule: PeerStreamEnded")


async def case_no_fin(fx):
    async with fx.connect() as client:
        session = await client.session("/close")
        sid = await fx.server_session()
        start = time.monotonic()
        client.command(session, "close 3 stuck")
        await until(lambda: session in client.fin, "CONNECT stream FIN")
        assert close_capsules(client.raw[session]) == [(3, b"stuck")]
        # The client never answers with FIN: the server gives up after close_timeout_ms.
        info, _ = await fx.closed(sid)
        elapsed = time.monotonic() - start
        assert CLOSE_TIMEOUT_S * 0.5 < elapsed < CLOSE_TIMEOUT_S + 4, elapsed
        assert (info["cause"], info["code"], info["reason"]) == ("LocalClose", "3", "stuck")
        assert client.terminated is None or client.terminated.error_code == 0x100
    print(f"PASS no FIN from the client: session ended after {elapsed:.2f}s")


async def case_drain(fx):
    async with fx.connect() as client:
        session = await client.session("/close")
        client.command(session, "drain")
        await until(lambda: capsules(client.raw.get(session, b""), DRAIN_CAPSULE), "DRAIN")
        assert capsules(client.raw[session], DRAIN_CAPSULE) == [b""]
    print("PASS Session::Drain(): DRAIN_WEBTRANSPORT_SESSION capsule with empty body")


async def case_shutdown(fx):
    async with fx.connect() as client:
        session = await client.session("/close")
        sid = await fx.server_session()
        client.command(session, "shutdown")  # Server::Shutdown(1500, 5, "deploy").
        await until(lambda: goaways(client), "GOAWAY")
        assert goaways(client) == [session + 4], goaways(client)
        await until(lambda: capsules(client.raw[session], DRAIN_CAPSULE), "DRAIN")
        # The client ignores the drain: CLOSE with the shutdown code follows the timeout.
        await until(lambda: session in client.fin, "CONNECT stream FIN")
        assert close_capsules(client.raw[session]) == [(5, b"deploy")], client.raw[session]
        info, _ = await fx.closed(sid)
        assert (info["cause"], info["code"], info["reason"]) == ("EndpointStopped", "5", "deploy")
    print("PASS Server::Shutdown: GOAWAY, DRAIN, then CLOSE(5, deploy) after the timeout")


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
        fx = Fixture(root, binary, "default", directory, config)
        try:
            await wait_log(fx.log, "READY", fx.process)
            await case_server_close(fx)
            await case_peer_close(fx)
            await case_peer_stream_ended(fx)
            await case_no_fin(fx)
            await case_drain(fx)
            await case_shutdown(fx)  # Last: it stops the listener.
            fx.stop()
        except BaseException:
            print(fx.log.read_text())
            raise
        finally:
            if fx.process.poll() is None:
                fx.process.kill()
                fx.process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", help="CMake build directory (default: build)")
    parser.add_argument("--server", help="Path to wt_stream_server")
    asyncio.run(run(parser.parse_args()))
