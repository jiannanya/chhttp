# chhttp

`chhttp` is a compiled static C++20 HTTP/HTTPS library for agent runtimes and other
long-running services. Its synchronous and asynchronous APIs share one
[chtcp](https://github.com/jiannanya/chtcp) transport. Asynchronous operations use the small
`Task<T>` C++20 coroutine type, while `Client` is a blocking adapter over
`AsyncClient`.

By default chhttp selects the libuv backend of chtcp. The optional native
backend uses IOCP on Windows, epoll on Linux and kqueue on macOS/FreeBSD.
Connections share an event loop, so idle SSE and WebSocket connections
do not need a dedicated operating-system thread.

The HTTP/1.x protocol layer is implemented by chhttp itself. It includes the
incremental request/response parser, serializer, message framing, Chunked and
Trailer handling, Keep-Alive state, `Expect: 100-continue`, pipelining buffers,
proxy forms and the RFC 6455 WebSocket handshake/frame state machine.
The transport supplies TCP, DNS, timers, background work and event dispatch.
Protocol buffers and connection pool policies stay in chhttp.

## Capabilities

- HTTP/1.0 and HTTP/1.1 client and server; GET, HEAD, POST, PUT, PATCH, DELETE,
  OPTIONS and arbitrary extension methods
- Synchronous client and non-blocking coroutine client/server APIs
- Concurrent server sessions, configurable handler worker pool, timeouts, payload
  and header limits, keep-alive, TCP_NODELAY, cancellation and graceful stop
- Per-origin HTTP/HTTPS/CONNECT connection pools with independent active and
  idle limits, asynchronous queueing, exclusive checkout and safe stale retry
- Every resolved address of a host name is attempted in order, so a host whose
  first address is unreachable (an unroutable IPv6 record, for example) still
  connects over a later one within the caller's original timeout
- HTTPS/WSS through OpenSSL 3, SNI, hostname verification, custom CAs, Windows
  root-store import, client certificates and optional server-side mTLS
- Ordered duplicate headers, ordered duplicate query/form fields, URL encoding,
  path parameters, regex routes, wildcard routes and routing middleware
- Buffered and callback-streamed downloads, response-head callbacks, awaited
  consumers with backpressure, progress and exact per-request cancellation
- Fixed-length and HTTP/1.1 chunked request-body producers with awaited
  transport backpressure, avoiding complete upload buffers in the client
- File-slice request bodies, independent upload/download progress, transfer
  failure context, strict Content-Range helpers and ordered asynchronous file
  sinks for application-managed resumable transfers
- Server request-body stream routes with per-route size/deadline/idle limits,
  awaited consumer backpressure, active cancellation and temporary-file spooling
- Public incremental WHATWG SSE parser plus GET/POST/arbitrary-method SSE
  client, event IDs, named events, retry delays, reconnect and `Last-Event-ID`
- RFC 6455 WebSocket client/server, text/binary messages, ping, close and
  subprotocol negotiation; connections remain asynchronous at scale
- Buffered and incremental `multipart/form-data` parsing plus a high-level
  field/file/file-slice/custom-stream writer with automatic fixed-length or
  chunked framing
- Incremental Base64 and streamed JSON-string production for vision/audio model
  inputs without constructing the encoded payload in memory
- Incremental gzip, deflate, Brotli and Zstandard response decoding, including
  genuinely streamed compressed responses
- Static file mounts, index files, MIME types, byte ranges, HEAD, traversal
  prevention and custom mount headers
- Redirects with method rewriting and cross-origin credential stripping
- Forward HTTP proxy and HTTPS `CONNECT` tunnel with Basic proxy auth
- Basic/Bearer authentication plus RFC 7616 Digest challenge/retry (MD5,
  SHA-256, SHA-512-256 and session variants), custom logging, error and
  exception handlers, generated CMake package exports and a vcpkg manifest

The public protocol target is HTTP/1.1. HTTP/2 and HTTP/3 require different
wire engines (HPACK/QPACK, multiplexed streams and QUIC) and are intentionally
not disguised as HTTP/1 features.

## Build

CMake fetches a pinned revision of chtcp by default and installs both
packages together. Existing consumers continue to link `chhttp::chhttp`.
For an offline build, set `-DFETCHCONTENT_SOURCE_DIR_CHTCP=/absolute/path/to/chtcp`
to a local checkout of the pinned revision. For a separately installed
package, set `-DCHHTTP_USE_SYSTEM_CHTCP=ON` and add its prefix to
`CMAKE_PREFIX_PATH`. Build that package with `-DCHTCP_ENABLE_TLS=ON`
when enabling TLS in chhttp.

To build without libuv on Linux, macOS, FreeBSD or Windows, configure
a fresh build directory with `-DCHTCP_BACKEND=native`. With the bundled
revision, chhttp defaults to `-DCHTCP_BACKEND=libuv`. A separately
installed chtcp package (0.2.x) uses the backend selected when it was
built. Standalone chtcp 0.2.1 defaults to native on these platforms.
Both backends expose the same chhttp API and support TLS and compression.

The checked-in manifest pins dependency resolution to vcpkg. On the configured
Windows environment:

```powershell
cmake --preset windows-msvc
cmake --build --preset windows-msvc
ctest --preset windows-msvc
```

The matching `windows-clang` configure, build and test presets provide an
independent Clang 17/MSVC-ABI verification on Windows, and `asan` adds
AddressSanitizer plus UndefinedBehaviorSanitizer on any host.

`macos` and `linux` presets build against system packages (Homebrew or the
distribution) with no vcpkg involvement:

```sh
cmake --preset macos     # or: cmake --preset linux
cmake --build --preset macos
ctest --preset macos
```

For another generator, point CMake at vcpkg or provide libuv 1.x, OpenSSL 3,
zlib, Brotli and Zstd packages yourself:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Brotli is discovered through the vcpkg `unofficial-brotli` package when it is
present, then through `pkg-config`, then through a plain header/library search.
Distribution packages that ship Brotli without the vcpkg naming therefore build
without extra configuration; `CHHTTP_ENABLE_COMPRESSION=OFF` removes the
dependency entirely.

`CHHTTP_ENABLE_LTO=ON` applies link-time optimization through CMake's portable
`INTERPROCEDURAL_OPTIMIZATION`, which maps to `/GL` and `/LTCG` on MSVC and to
`-flto` on GCC and Clang. The optimized build stays free of architecture-specific
instruction set extensions; no CPU-specific flags are required or used.

`CHHTTP_BUILD_BENCHMARKS=ON` builds `chhttp_benchmarks`, which reports wall-clock
and per-operation user/system CPU cost for parsing, request round trips,
connection scaling, static-file delivery, body transfer and route matching. Two
memory cases measure the resident set of idle keep-alive connections and of
streamed uploads held in flight, so connection and buffer costs are visible
alongside throughput.

The harness also covers small chunked bodies, streamed TCP writes, masked
WebSocket frames, SSE events and incremental Base64 encoding/decoding. See
[performance benchmarks](benchmarks/README.md) for repeatable before/after
comparisons and measured results. The comparison runner alternates both builds
and reports medians; parser throughput is measured separately from network
round trips.

The test executable separates protocol/feature checks, load/lifecycle checks,
and deterministic randomized properties. Run a group independently, or repeat
the stress group until the first failure:

```sh
ctest --test-dir build -L functional --output-on-failure
ctest --test-dir build -L stress --output-on-failure
ctest --test-dir build -L property --output-on-failure
ctest --test-dir build -L stress --repeat until-fail:30 --output-on-failure
```

Running `chhttp_tests` without an argument executes all enabled test groups.
Tests cover HTTP, TLS, SSE, WebSocket, multipart, file transfers, cancellation,
timeouts, connection reuse, concurrent requests and graceful shutdown. TLS and
compression tests depend on the corresponding build options.

Randomized tests cover URL/query and Base64 binary round trips, an ordered
header reference model, receive-buffer moves, SSE and multipart fragmentation,
HTTP chunk extensions/trailers/pipelining, compressed binary responses and
WebSocket frame-length boundaries. Failures print the seed and case index.
Pass an unsigned decimal seed as the second argument to reproduce a run:

```powershell
.\build-msvc\tests\chhttp_tests.exe --property 13
.\build-msvc\tests\chhttp_tests.exe property_multipart 13
```

Consumers link the installed package as follows:

```cmake
find_package(chhttp CONFIG REQUIRED)
target_link_libraries(my_agent PRIVATE chhttp::chhttp)
target_compile_features(my_agent PRIVATE cxx_std_20)
```

## Quick start

```cpp
#include <chhttp/chhttp.hpp>

int main() {
  chhttp::Server server;
  server.get("/v1/agents/{id}",
    [](const chhttp::Request& req, chhttp::Response& res) {
      res.set_content(R"({"id":")" + req.path_params.at("id") + "\"}",
                      "application/json");
    });

  server.start("127.0.0.1", 8080); // non-blocking; server owns its I/O loop

  chhttp::Client client("http://127.0.0.1:8080");
  auto response = client.get("/v1/agents/demo");
  if (!response) return 1;

  server.stop();
}
```

Use `listen` instead of `start` when the calling thread should remain blocked.
Passing port `0` asks the operating system for a free port; retrieve it with
`server.port()`.

## Examples

With `CHHTTP_BUILD_EXAMPLES=ON` (the default), CMake builds the following
independent programs. Each source file contains comments about ownership,
backpressure, cancellation, verification, and other behavior that matters in
long-running agent processes.

| Target | Source | Demonstrates |
|---|---|---|
| `chhttp_example` | `examples/example.cpp` | Minimal local server and client |
| `chhttp_sync_client` | `examples/sync_client.cpp` | Blocking requests, options, headers, queries, and errors |
| `chhttp_async_concurrency` | `examples/async_concurrency.cpp` | Concurrent requests through one asynchronous client |
| `chhttp_rest_server` | `examples/rest_server.cpp` | Long-running REST routes and graceful stop |
| `chhttp_streaming` | `examples/streaming.cpp` | Chunked producer backpressure and download callbacks |
| `chhttp_sse` | `examples/sse.cpp` | SSE server, client, named events, IDs, and retry values |
| `chhttp_websocket` | `examples/websocket.cpp` | Subprotocols, ping/pong, text echo, and close |
| `chhttp_multipart` | `examples/multipart.cpp` | Binary multipart upload and automatic server parsing |
| `chhttp_static_files` | `examples/static_files.cpp` | Static mounts, index files, MIME types, and byte ranges |
| `chhttp_middleware` | `examples/middleware.cpp` | Authentication middleware, logging, and error hooks |
| `chhttp_proxy` | `examples/proxy.cpp` | Forward-proxy absolute targets and Basic proxy auth |
| `chhttp_https` | `examples/https.cpp` | HTTPS server/client trust configuration |
| `chhttp_cancellation` | `examples/cancellation.cpp` | Active cancellation and safe client reuse |
| `chhttp_post_json_sse` | `examples/post_json_sse.cpp` | OpenAI-compatible POST JSON to validated SSE streaming |
| `chhttp_agent_tool_loop` | `examples/agent_tool_loop.cpp` | Streamed tool request, local execution, and follow-up turn |
| `chhttp_agent_parallel_fanout` | `examples/agent_parallel_fanout.cpp` | Many agent streams through a bounded per-origin pool |
| `chhttp_agent_stream_recovery` | `examples/agent_stream_recovery.cpp` | Retry before visible output and explicit interruption afterward |
| `chhttp_agent_backpressure` | `examples/agent_backpressure.cpp` | Public SSE parser with awaited durable-consumer backpressure |
| `chhttp_agent_stream_upload` | `examples/agent_stream_upload.cpp` | Memory-bounded client and server attachment streaming |
| `chhttp_agent_vision_json` | `examples/agent_vision_json.cpp` | Incremental Base64-in-JSON vision input from a file |
| `chhttp_agent_multipart_stream` | `examples/agent_multipart_stream.cpp` | Agent metadata/file multipart writer and incremental gateway parser |

For example:

```powershell
cmake --build --preset windows-msvc --target chhttp_sse
.\build-msvc\examples\chhttp_sse.exe
```

`chhttp_https` is the only example that needs external files. Pass a PEM
certificate and private key; optionally pass a trusted CA file to keep peer and
hostname verification enabled.

## Async client and high concurrency

`AsyncClient` owns one I/O event-loop thread. The same client can have many
independent requests in flight; each operation owns its parser and transport
state and does not block the loop. A returned `Task<T>` can be awaited or
consumed with `.get()` by a blocking caller.

```cpp
chhttp::Task<void> invoke(chhttp::AsyncClient& client) {
  chhttp::Request request;
  request.method = "POST";
  request.target = "/v1/chat/completions";
  request.headers.set("Authorization", chhttp::bearer_auth(token));
  request.headers.set("Content-Type", "application/json");
  request.body = payload;

  auto response = co_await client.request(std::move(request));
  if (!response) throw std::runtime_error(response.error().message);
}
```

For a streamed model response, validate status and content type in
`on_response_head`, then consume bytes with `on_data` or the awaited
`on_data_async`. Returning `false` cancels only that request. Synchronous
callbacks execute on the client's I/O thread; use the asynchronous form when
the consumer must wait for queue capacity or durable storage.

```cpp
auto response = co_await client.get("/stream", {}, {
  .on_response_head = [](const chhttp::ResponseHead& head) {
    return head.status == 200;
  },
  .on_data = [](std::string_view bytes) {
    consume(bytes);
    return true;
  },
  .on_download_progress = [](const chhttp::TransferProgress& progress) {
    return true;
  }
});
```

`RequestOptions` also provides an active `std::stop_token`, an absolute
deadline or relative total timeout, independent connect/read/write/header/first-body
byte/idle timeouts, a per-request response limit and a decompression override.
The legacy shared atomic cancellation flag remains source-compatible but cannot
wake a blocked socket; new code should use `stop_token`.

## Async handlers and streaming responses

Synchronous route handlers run on the configured worker pool. Network waits and
timers can remain directly in an async handler:

```cpp
server.get_async("/events",
  [](const chhttp::Request&, chhttp::Response& response)
      -> chhttp::Task<void> {
    response.set_sse([](chhttp::SseWriter& writer)
        -> chhttp::Task<void> {
      for (std::uint64_t sequence = 0; writer.open(); ++sequence) {
        if (!co_await writer.send({
              .data = make_delta(sequence),
              .event = "delta",
              .id = std::to_string(sequence)})) break;
      }
    });
    co_return;
  });
```

`Response::set_stream` exposes the same streamed writer for arbitrary content
(chunked in HTTP/1.1 and connection-delimited in HTTP/1.0).
The writer applies backpressure: each `co_await write` completes only after the
transport accepted that chunk.

Client request bodies use the same writer. Supply a content length for fixed
framing or omit it to use HTTP/1.1 chunked transfer coding:

```cpp
chhttp::Request upload;
upload.method = "POST";
upload.target = "/v1/files";
upload.set_stream_body([](chhttp::StreamWriter& writer)
    -> chhttp::Task<void> {
  while (auto block = co_await next_block()) {
    if (!co_await writer.write(*block)) co_return;
  }
});
auto response = co_await client.request(std::move(upload));
```

## Application-managed resumable transfers

`chhttp` exposes the stateless building blocks for resume logic. It does not
store checkpoints, infer a server-committed upload offset, retry side-effecting
requests, or implement provider-specific upload sessions.

Send an exact interval from a file without buffering it:

```cpp
chhttp::Request part;
part.method = "PUT";
part.target = "/uploads/session/chunk";
part.headers.set("Content-Range", "bytes 8388608-12582911/67108864");
auto configured = part.set_file_body(
    source, {.offset = 8388608, .length = 4 * 1024 * 1024});
if (!configured) co_return configured.error();

auto response = co_await client.request(std::move(part), {
  .on_upload_progress = [](const chhttp::TransferProgress& progress) {
    update_upload_ui(progress.transferred, progress.total);
    return true;
  }
});
```

Compose validated Range responses with an asynchronous file sink:

```cpp
auto sink_result = chhttp::AsyncFileSink::open(
    partial_path, {.mode = chhttp::FileSinkMode::append});
if (!sink_result) co_return sink_result.error();
auto sink = std::move(*sink_result);

chhttp::Headers headers;
auto ranged = chhttp::set_byte_range(headers, durable_size,
                                     std::nullopt, saved_etag);
if (!ranged) co_return ranged.error();
headers.set("Accept-Encoding", "identity");

auto response = co_await client.get(target, std::move(headers), {
  .on_response_head = [&](const chhttp::ResponseHead& head) {
    auto range = chhttp::parse_content_range(
        head.headers.get("Content-Range"));
    return head.status == 206 && range && range->unit == "bytes" &&
           range->first == durable_size;
  },
  .on_data_async = [&](std::string_view bytes) -> chhttp::Task<bool> {
    co_return !(co_await sink.write(bytes));
  },
  .auto_decompress = false
});
```

After a failure, `ErrorInfo::transfer` identifies the phase, uploaded and
downloaded payload counts, and whether a final response head was received.
These counters are observability data—not proof that the server durably
accepted the same upload offset.

## Server request-body streaming

Use a stream route when the service must not allocate the complete upload.
Routing happens after the request head and before the body is read. The awaited
consumer is the backpressure boundary: chhttp does not issue another socket read
while the callback is suspended.

```cpp
server.post_stream("/v1/files/{kind}",
  [](chhttp::Request& request, chhttp::RequestBodyStream& body,
     chhttp::Response& response) -> chhttp::Task<void> {
    std::uint64_t bytes = 0;
    auto error = co_await body.consume(
      [&](std::string_view chunk) -> chhttp::Task<bool> {
        co_await bounded_storage_queue.push(chunk); // copy before returning
        bytes += chunk.size();
        co_return true;
      });
    if (error) {
      response.status = error.code == chhttp::Error::body_too_large ? 413 : 400;
      response.set_content(error.message);
      co_return;
    }
    response.set_content(std::to_string(bytes));
  },
  {.max_body_size = 128 * 1024 * 1024,
   .first_body_byte_timeout = 10s,
   .idle_timeout = 30s,
   .total_timeout = 5min});
```

`discard()`, `save_to_file()`, and `save_to_temp()` are convenience consumers.
`save_to_temp()` creates a unique owned directory and removes it on failure; on
success the caller owns the returned file and its parent directory. Calling
`cancel()` actively closes only that request's connection. A callback returning
`false` stops parsing and makes the connection non-reusable because unread body
bytes remain. The server attempts to send the handler's response before closing,
but a client that is still uploading and does not read concurrently may observe
a transport error instead; consume/discard the body when a delivered error
response must be reliable.

Stream routes run on the server I/O thread. Do not perform long blocking file
or database operations in callbacks. Await an asynchronous sink or a bounded
queue instead. The `string_view` is valid only until its callback returns.
`save_to_file()` and `save_to_temp()` perform file I/O asynchronously and resume
on the originating I/O loop.

## Streaming multipart and model payloads

`MultipartWriter` accepts buffered fields, regular files and custom streamed
parts. Regular-file chunks are read through a small shared worker pool so disk
reads do not block the client's I/O thread. If every size is known, `apply()`
declares an exact `Content-Length`; otherwise it selects HTTP/1.1 chunked
transfer coding.

```cpp
chhttp::MultipartWriter form;
form.add_field("metadata", metadata_json, "application/json")
    .add_file("image", image_path, "image/png");
chhttp::Request request;
request.method = "POST";
request.target = "/v1/artifacts";
form.apply(request);
auto response = co_await client.request(std::move(request));
```

On the server, `MultipartParser::feed()` exposes owned `part_begin`, `part_data`
and `part_end` events and retains only delimiter/header look-behind. The
`consume_multipart()` convenience function dispatches those events to awaited
callbacks and enforces independent part count, header, per-part and total-data
limits. The `string_view` passed to `on_part_data` can refer directly to the
incoming body. It remains valid until the callback finishes, including across
suspension. Chunk boundaries may vary. Copy any bytes you need to keep after
the callback returns.

For providers that require Base64 embedded in JSON, `JsonStreamWriter` combines
JSON escaping with `Base64Encoder`'s two-byte carry buffer:

```cpp
request.set_stream_body([path](chhttp::StreamWriter& output)
    -> chhttp::Task<void> {
  chhttp::JsonStreamWriter json(output);
  if (!co_await json.raw(R"({"image":)")) co_return;
  if (!co_await json.begin_base64_string("data:image/png;base64,")) co_return;
  while (auto bytes = next_file_block(path))
    if (!co_await json.base64(*bytes)) co_return;
  if (!co_await json.end_base64_string()) co_return;
  co_await json.raw("}");
});
```

## SSE client

```cpp
chhttp::SseClient stream(client, "/events", auth_headers);
stream.on_event("delta", [](const chhttp::SseEvent& event) {
  consume(event.data);
});
auto final_error = co_await stream.connect();
```

The parser handles CRLF, split input chunks, multi-line `data`, comments, BOM,
event IDs and server-provided retry delays. Reconnect is enabled by default for
the GET convenience constructor.

Events with no explicit event type use `"message"`, including dispatch through
`on_event("message", ...)`. Repeated `id` and `event` fields replace their previous
values when enforcing the aggregate event-size limit.

POST-based model streams use the method-agnostic `Request` constructor and
normally disable replay:

```cpp
chhttp::Request request;
request.method = "POST";
request.target = "/v1/chat/completions";
request.headers.set("Content-Type", "application/json");
request.body = payload;

chhttp::SseClient model_stream(client, std::move(request),
                               {.reconnect = false});
model_stream.on_event("delta", consume_delta);
auto final_error = co_await model_stream.connect();
```

`SseParser` is separately reusable with `feed()` and `finish()` for MCP
Streamable HTTP, recorded fixtures and provider-specific POST transports.

## WebSocket

```cpp
server.websocket("/ws",
  [](const chhttp::Request&, chhttp::WebSocket& ws)
      -> chhttp::Task<void> {
    while (auto message = co_await ws.read()) {
      if (!co_await ws.send_text(message->data)) break;
    }
  });

auto ws = co_await chhttp::AsyncWebSocketClient::connect(
    "wss://example.test/ws");
```

All operations on a single WebSocket must be serialized by the application;
many different WebSockets can operate concurrently on their I/O runtimes.

## TLS

```cpp
chhttp::ServerOptions server_options;
server_options.tls = chhttp::TlsServerOptions{
  .certificate_file = "server.crt",
  .private_key_file = "server.key",
  .client_ca_file = "clients-ca.crt",
  .require_client_certificate = true
};
chhttp::Server secure_server(server_options);

chhttp::ClientOptions client_options;
client_options.tls.ca_file = "service-ca.crt";
client_options.tls.certificate_file = "agent.crt";
client_options.tls.private_key_file = "agent.key";
chhttp::Client secure_client("https://service.internal", client_options);
```

Peer and hostname verification are enabled by default. Disabling verification
is intended only for controlled tests.

## Resource and safety defaults

The defaults cap buffered request bodies at 64 MiB, response bodies at 128 MiB,
headers at 64 KiB, each client origin at 64 total connections and keep-alive
sessions at 1000 requests. A stream route can set its body limit independently.
Configure `ServerOptions` and `ClientOptions` for the expected payload sizes and
connection counts.

Requests waiting for a connection respect cancellation and deadlines.
Async body consumers may resume on another executor; protocol processing returns
to the owning I/O loop before continuing. Decoded responses respect the configured
body limit and consumer backpressure. Concatenated gzip members and Zstd frames
are supported.

Events returned by `MultipartParser::feed()` own their data. Preamble and header
limits apply across input fragments.
`MultipartWriter::add_file()` sends at most the size recorded when the file was
added; missing or truncated files fail the producer instead of silently ending it.

`AsyncFileSink` preserves write order and resumes callers on their originating
I/O loop. Its `open()` and file-slice metadata validation are synchronous;
prepare them outside I/O callbacks. Pending filesystem calls finish before
runtime shutdown completes, so slow filesystem calls can extend shutdown beyond
the HTTP grace period.

File responses apply Range only to otherwise successful GETs. HEAD with Range
returns the full representation's length and status 200. Range units are
case-insensitive; unknown units are ignored. When If-Range is present, a partial
response requires a matching explicitly supplied strong ETag; stale, weak,
unrecognized and date validators fall back to a full response.

Static-file paths are canonicalized, credentials are removed on cross-origin
redirects, and trailer fields that can alter framing, routing, authentication
or response controls are rejected.

`worker_threads` controls the pool shared by synchronous route handlers and
automatic response compression. Network I/O runs on the server's I/O loop.

## Performance notes

The request path is allocation aware rather than micro-tuned to one CPU: the
transport hands a resolved candidate list a fresh connection per address, the
loop thread runs callbacks directly instead of crossing a queue, and the runtime
avoids type-erased closures and coroutine frames on paths that never suspend.

- Route dispatch is indexed by method at `start()`. Literal routes resolve
  through a hash lookup and only the parameterised routes registered ahead of a
  matched literal are evaluated, which preserves registration order without
  scanning the whole table.
- `{name}` and `:name` segments, plus a trailing `*`, are matched by a
  hand-written greedy matcher with backtracking that reproduces the equivalent
  regular expression. `regex:` and `^`-anchored patterns, and wildcards placed
  anywhere other than the end, still use `std::regex`.
- Buffered and synchronous body consumers are fed without a coroutine frame per
  block, and a received block is delivered straight from the read chunk whenever
  no pipelined bytes are pending, which removes one full copy from large bodies.
- Reads share five 32 KiB blocks across the process. At most one block can
  stay with a suspended body consumer, leaving four for short-lived reads.
  Readers that cannot borrow a block get independent storage without waiting.
  TLS reads feed ciphertext directly to OpenSSL and decrypt up to 16 KiB at a time.
- Idle HTTP connections can release empty parser buffers larger than 4 KiB and
  unused OpenSSL record buffers after 250 ms. Pipelined bytes stay available
  for the next request. Cleanup leaves the configured read timeout unchanged.
- Outgoing messages substitute framing fields while serializing the caller's
  field set in place, so a request or response no longer copies every header
  just to change `Connection`, `Content-Length` or `Transfer-Encoding`. A small
  buffered response body is coalesced with the head into one write.
- Stream producers on the I/O loop can send plain TCP data directly from the
  caller's buffer. Queued writes keep unsent bytes alive through completion.
  The loop limits consecutive immediate writes and uses smaller blocks when
  several sockets share it.
- The filesystem worker reads file responses of up to 4 KiB when it opens
  the file. For larger responses the server sends the headers before the
  first read, then reuses a buffer of up to 256 KiB after each write completes.
  Mount roots are canonicalised at registration, so each request only needs
  to canonicalise the candidate path.
- `Headers::reserve()` lets callers size a header set up front; the parser uses
  it internally so a request head is stored with a single allocation, and
  internal lookups borrow the stored value (`find_header`) instead of
  materialising a string for every inspected field.
- `Runtime::post()` invokes directly when the caller already owns the loop, so
  on-loop I/O never builds a `std::function` nor wakes the async handle.
