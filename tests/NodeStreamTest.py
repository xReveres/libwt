"""Exercise WebTransport streams through the Node bindings with an aioquic client."""

import asyncio
import hashlib
import os
from pathlib import Path
import signal
import socket
import ssl
import subprocess
import tempfile

from aioquic.asyncio import connect
from aioquic.h3.events import DatagramReceived, HeadersReceived, WebTransportStreamDataReceived
from aioquic.quic.configuration import QuicConfiguration
from aioquic.quic.events import ConnectionTerminated, StreamReset

from InteropTest import Client, certificate, wait_log


def http3_code(code):
    """WebTransport application error code to HTTP/3 error code."""
    return 0x52E4A40FA8DB + code + code // 0x1E


class StreamClient(Client):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.data = {}
        self.ended = set()
        self.resets = {}
        self.changed = asyncio.Event()

    def quic_event_received(self, event):
        if isinstance(event, StreamReset):
            self.resets[event.stream_id] = event.error_code
            self.changed.set()
        elif isinstance(event, ConnectionTerminated):
            self.events.put_nowait(event)
        for http_event in self.http.handle_event(event):
            if isinstance(http_event, (HeadersReceived, DatagramReceived)):
                self.events.put_nowait(http_event)
            elif isinstance(http_event, WebTransportStreamDataReceived):
                self.data[http_event.stream_id] = (
                    self.data.get(http_event.stream_id, b"") + http_event.data
                )
                if http_event.stream_ended:
                    self.ended.add(http_event.stream_id)
                self.changed.set()

    async def wait_for(self, predicate, what):
        for _ in range(500):
            if predicate():
                return
            self.changed.clear()
            try:
                await asyncio.wait_for(self.changed.wait(), 0.02)
            except asyncio.TimeoutError:
                pass
        raise AssertionError(f"Timeout waiting for {what}: {self.data} {self.ended} {self.resets}")

    def open_stream(self, session_id, unidirectional=False):
        stream_id = self.http.create_webtransport_stream(
            session_id, is_unidirectional=unidirectional
        )
        if not unidirectional:
            # aioquic does not tag its own bidirectional WebTransport streams, so the
            # server's raw replies would be parsed as HTTP/3 frames.
            with self.http._get_or_create_stream(stream_id) as stream:
                stream.frame_type = 0x41
                stream.session_id = session_id
        return stream_id

    def write(self, stream_id, data, end=False):
        self._quic.send_stream_data(stream_id, data, end_stream=end)
        self.transmit()

    def server_streams(self, unidirectional):
        wanted = 3 if unidirectional else 1
        return sorted(s for s in self.data if s % 4 == wanted)


async def run():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(dir=root / "build") as temp:
        directory = Path(temp)
        certificate(directory)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        config = QuicConfiguration(
            is_client=True, alpn_protocols=["h3"], max_datagram_frame_size=65536
        )
        config.verify_mode = ssl.CERT_NONE
        log = directory / "server.log"
        with log.open("w") as output:
            process = subprocess.Popen(
                [
                    "node",
                    "tests/node-stream-server.js",
                    str(port),
                    str(directory / "cert.pem"),
                    str(directory / "key.pem"),
                ],
                cwd=root,
                stdout=output,
                stderr=output,
            )
            try:
                await wait_log(log, "READY", process)
                async with connect(
                    "127.0.0.1", port, configuration=config, create_protocol=StreamClient
                ) as client:
                    session, response = await client.open_session()
                    assert isinstance(response, HeadersReceived)
                    assert (b":status", b"200") in response.headers

                    # Bidirectional echo with FIN, in two chunks.
                    sid = client.open_stream(session)
                    client.write(sid, b"hello ")
                    client.write(sid, b"world", end=True)
                    await client.wait_for(lambda: sid in client.ended, "bidi echo")
                    assert client.data[sid] == b"hello world", client.data

                    # Unidirectional echo arrives on a server-opened unidirectional stream.
                    uid = client.open_stream(session, unidirectional=True)
                    client.write(uid, b"uni-data", end=True)
                    await client.wait_for(lambda: client.server_streams(True), "uni echo")
                    server_uni = client.server_streams(True)[0]
                    await client.wait_for(lambda: server_uni in client.ended, "uni echo FIN")
                    assert client.data[server_uni] == b"uni-data"

                    # Server-opened streams (id known, local, correct kind).
                    sid = client.open_stream(session)
                    client.write(sid, b"open-uni", end=True)
                    await client.wait_for(lambda: sid in client.ended, "open-uni reply FIN")
                    await client.wait_for(
                        lambda: (
                            len(client.server_streams(True)) == 2
                            and client.server_streams(True)[1] in client.ended
                        ),
                        "server uni",
                    )
                    assert client.data[client.server_streams(True)[1]] == b"server-uni"

                    sid = client.open_stream(session)
                    client.write(sid, b"open-bidi", end=True)
                    await client.wait_for(lambda: client.server_streams(False), "server bidi")
                    bidi = client.server_streams(False)[0]
                    await client.wait_for(lambda: client.data[bidi] == b"server-bidi", "data")
                    client.write(bidi, b"back", end=True)
                    await client.wait_for(
                        lambda: bidi in client.ended and client.data[bidi].endswith(b"back"),
                        "server bidi echo",
                    )

                    # Server reset maps the WebTransport code onto HTTP/3.
                    sid = client.open_stream(session)
                    client.write(sid, b"reset-me", end=True)
                    await client.wait_for(lambda: sid in client.resets, "reset")
                    assert client.resets[sid] == http3_code(7), client.resets

                    # Client reset reaches the server as a 'reset' event with its code.
                    sid = client.open_stream(session)
                    client.write(sid, b"abc")
                    await asyncio.sleep(0.1)
                    client._quic.reset_stream(sid, http3_code(5))
                    client.transmit()
                    await wait_log(log, f"RESET {sid} 5", process)

                    # Per-stream statistics.
                    sid = client.open_stream(session)
                    client.write(sid, b"stats", end=True)
                    await client.wait_for(lambda: sid in client.ended, "stats")
                    assert client.data[sid] == b"5"

                    # A large upload crosses the bridge's receive backpressure intact.
                    blob = b"count:" + os.urandom(6 * 1024 * 1024)
                    sid = client.open_stream(session)
                    for offset in range(0, len(blob), 65536):
                        client.write(sid, blob[offset : offset + 65536])
                        await asyncio.sleep(0)
                    client.write(sid, b"", end=True)
                    await client.wait_for(lambda: sid in client.ended, "large upload")
                    digest = hashlib.sha256(blob).hexdigest()
                    assert client.data[sid] == f"{len(blob)}:{digest}".encode(), client.data[sid]

                    # Closing the session closes streams that are still open.
                    open_id = client.open_stream(session)
                    client.write(open_id, b"pending")
                    await wait_log(log, f"STREAM bidi {open_id} false", process)
                    client._quic.close()
                    client.transmit()
                await wait_log(log, "SESSION_CLOSED", process)
                await wait_log(log, f"STREAM_CLOSED {open_id}", process)
                process.send_signal(signal.SIGTERM)
                assert process.wait(timeout=10) == 0, log.read_text()
                text = log.read_text()
                assert "LOG error" not in text, text
                print("PASS Node streams: bidi/uni echo, server-opened, reset, close")
            except BaseException:
                print(log.read_text())
                raise
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)


if __name__ == "__main__":
    asyncio.run(run())
