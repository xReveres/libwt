# libwt

A C++17 WebTransport server and client library for Linux, built on MsQuic, with
optional Node.js bindings and TypeScript declarations.

libwt accepts WebTransport sessions over QUIC/HTTP/3 as a server, or opens them as a
client, and exchanges unreliable datagrams and reliable streams with the peer. Applications supply TLS credentials and admission rules,
then handle each accepted session through the C++ callback API or Node.js events.

## Features

- Datagram send and receive with copied outgoing payloads and explicit rejection reasons; `MaxDatagramSize()` reports the current payload limit.
- Bidirectional streams (client- or server-opened) and unidirectional streams (server-opened send-only, client-opened receive-only) on the same session, with bounded per-stream send queues, flow-controlled receive, and per-stream statistics.
- Per-stream send priorities: `Stream::SetPriority`, `EndpointConfig::default_stream_priority`, and `sendOrder` in Node.js.
- Session close codes and reasons: `Session::Close(code, reason)` sends the WebTransport CLOSE capsule, and `on_close` reports why every session ended.
- Graceful shutdown for rolling restarts: `Server::Shutdown` sends GOAWAY and DRAIN, and sessions get a drain handler (`Session::SetDrainHandler`, `Session::Drain`).
- Request metadata and admission checks before a session is exposed to the application.
- One accepted WebTransport session per QUIC connection.
- Native `Client` for one WebTransport session per QUIC connection, with a certificate callback that can replace trust-store validation (for example, SHA-256 pinning).
- TLS certificate rotation for new connections while existing sessions remain open.
- Server and session counters, live transport statistics, and structured error logs.
- Bounded native send queues and bounded Node.js event queues.
- CMake integration through `libwt::wt`, including installation and package discovery.
- Native, Node.js, and browser examples; protocol and interoperability tests.

The native library provides WebTransport **server and client** endpoints and does not provide a general HTTP/3 web
server. Streams are byte streams without message boundaries; applications frame
messages themselves (see the [C++ API guide](docs/api.md#streams)). Linux is the only
platform accepted by the build. The protocol implementation includes drafts 02,
07 and 14 WebTransport negotiation (Chrome, Firefox and Safari); see [architecture and limits](docs/architecture.md).

## Quick start

From a checkout, on Linux with a C/C++17 compiler, CMake 3.25+, Make, Git, and Perl:

```sh
cmake --preset default
cmake --build --preset default -j4
ctest --preset default
```

The first configure downloads the pinned MsQuic source and its OpenSSL submodule;
the first build compiles them. Node.js and Python are not required for the native
library and CTest suite. See [build and installation](docs/building.md) for dependency
alternatives, CMake 3.24 commands, installation, and all build options.

To build the optional Node.js addon (Node.js 22 is used by CI; development headers
are required):

```sh
cmake --preset node
cmake --build --preset node -j4
node --test bindings/node/test.js
```

Both presets use `build/`. The Node test command also needs the `openssl` executable.

## Usage

Link C++ applications to `libwt::wt` and include `<libwt/Server.hpp>`. Configure
`on_request` to admit sessions and install a datagram handler in `on_session`:

```cpp
libwt::ServerConfig config;
config.certificate_file = "cert.pem";
config.private_key_file = "key.pem";
config.on_request = [](const libwt::Request &request) {
    return request.path == "/echo";
};
config.on_session = [](const libwt::SessionPtr &session) {
    session->SetDatagramHandler([](libwt::Session &active, const uint8_t *data, size_t size) {
        active.SendDatagram(data, size);
    });
};
config.on_close = [](const libwt::SessionPtr &, const libwt::SessionCloseInfo &info) {
    // info.cause, info.code and info.reason say why the session ended.
};
```

This is the configuration portion of an echo server. The [C++ API guide](docs/api.md)
provides a complete program, lifecycle rules, and return-value semantics.

To open a session from C++, include `<libwt/Client.hpp>`. `Connect` returns at once, and the
result arrives in `on_session` or `on_failure`:

```cpp
libwt::ClientConfig config;
config.url = "https://127.0.0.1:4433/echo";
config.verify_certificate = [](const uint8_t *der, size_t size) {
    return IsPinnedCertificate(der, size); // Application-defined, for example a SHA-256 pin.
};
config.on_failure = [](const std::string &reason) { std::cerr << reason << '\n'; };
config.on_session = [](const libwt::SessionPtr &session) {
    const std::string text = "ping";
    session->SendDatagram(text.data(), text.size());
    if (auto stream = session->OpenBidirectionalStream())
        stream->Send(text.data(), text.size(), true); // Bidirectional; fin ends our send side.
};
libwt::Client client(config);
std::string error;
if (!client.Connect(error))
    std::cerr << error << '\n';
```

Call `client.Close()` when finished. The [C++ API guide](docs/api.md#client-configuration)
covers the fields and return values.

The local Node.js binding exposes `Server` and `Client`, with `Session` objects for both, modelled on the browser's WebTransport API (promises and WHATWG streams):

```js
const { Server } = require('./bindings/node');
const server = new Server({
  certificateFile: 'cert.pem',
  privateKeyFile: 'key.pem',
  path: '/echo',
});
server.on('session', (session) => {
  session.datagrams.readable.pipeTo(session.datagrams.writable);
});
server.start().then(() => console.log('listening'));
process.on('SIGINT', () => server.stop());
process.on('SIGTERM', () => server.stop());
```

See [Node.js API](docs/node.md) for configuration, sessions, streams, and the `Client`
example with certificate hashes, and
[running the examples](docs/building.md#running-the-examples) for local certificates
and the browser example. A successful send means queued, not delivered.

## Documentation

| Guide                                      | Contents                                                |
| ------------------------------------------ | ------------------------------------------------------- |
| [Build and installation](docs/building.md) | Requirements, CMake options, consumers, examples        |
| [Architecture](docs/architecture.md)       | Directory map, components, ownership, protocol limits   |
| [C++ API](docs/api.md)                     | Configuration, sessions, streams, callbacks, statistics |
| [Node.js API](docs/node.md)                | Server and Client APIs, queues, environment variable    |
| [Development](docs/development.md)         | Test suites, formatting, contribution workflow          |
| [Troubleshooting](docs/troubleshooting.md) | Build, TLS, admission, datagrams, streams, shutdown     |
| [Performance](docs/performance.md)         | Benchmarks (`wt_bench`), scenarios, results             |

## Roadmap

These are follow-up areas visible in the current repository, not promised releases:

- Add browser interoperability to CI; the Chromium test currently requires an explicit executable.
- Define a distributable Node.js package and native binary installation layout; the current package is private and loads an addon from the build tree.
- Establish compatibility coverage beyond the pinned MsQuic dependency and current Linux CI environment.

Multiple sessions on one connection, and other operating
systems would require implementation work and are outside the current API.

## Contributing

Use focused pull requests with a description of the behavior changed and the checks
run. Preserve API lifetime guarantees and add regression coverage for protocol,
lifecycle, or queue changes. See the [contributor guide](docs/development.md).

### Code style

The repository uses clang-format 20, Ruff, Prettier, and cmake-format. Install the
[formatting dependencies](docs/development.md#code-style), then run:

```sh
npm run format:check
```

## License

libwt is licensed under the [BSD 3-Clause License](LICENSE).
Redistributions must retain the copyright notice, license conditions, and disclaimer.
For binary distributions, include them in the documentation or other accompanying materials.

Third-party dependencies retain their own licenses. Attribution and license notices are documented in
[third_party/README.md](third_party/README.md).
