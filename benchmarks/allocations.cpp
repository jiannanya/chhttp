// Count ordinary C++ allocations across both endpoints of a warm loopback
// connection. Link these replacement operators only into this executable.
#include <chhttp/chhttp.hpp>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <new>
#include <stdexcept>
#include <string>

namespace {

std::atomic_bool measuring{false};
std::atomic_size_t calls{0};
std::atomic_size_t bytes{0};

void *allocate(std::size_t size) {
  if (measuring.load(std::memory_order_relaxed)) {
    calls.fetch_add(1, std::memory_order_relaxed);
    bytes.fetch_add(size, std::memory_order_relaxed);
  }
  if (auto *storage = std::malloc(size ? size : 1)) return storage;
  throw std::bad_alloc();
}

void require(bool valid) {
  if (!valid) throw std::runtime_error("Loopback allocation check failed");
}

template <class Run>
void measure(const char *name, unsigned iterations, Run run, unsigned blocks = 1) {
  for (unsigned i = 0; i < 10; ++i) run();
  calls = 0;
  bytes = 0;
  measuring = true;
  for (unsigned i = 0; i < iterations; ++i) run();
  measuring = false;
  const auto units = static_cast<double>(iterations) * blocks;
  std::printf("%-25s %8.3f calls %12.1f requested bytes per %s\n", name,
              calls.load() / units, bytes.load() / units, blocks == 1 ? "round trip" : "block");
}

} // namespace

void *operator new(std::size_t size) { return allocate(size); }
void *operator new[](std::size_t size) { return allocate(size); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }

int main(int argc, char **argv) try {
  const bool tls = argc == 2;
  if (argc > 2) throw std::runtime_error("Usage: chhttp_allocations [certificate-directory]");
  chhttp::ServerOptions server_options;
  server_options.auto_compress_response = false;
  server_options.keep_alive_max_requests = 100000;
  chhttp::ClientOptions client_options;
  if (tls) {
#ifdef CHHTTP_HAS_TLS
    const std::filesystem::path directory(argv[1]);
    server_options.tls = chhttp::TlsServerOptions{.certificate_file = directory / "cert.pem",
                                                  .private_key_file = directory / "key.pem"};
    client_options.tls.ca_file = directory / "cert.pem";
    client_options.tls.use_system_certificates = false;
#else
    throw std::runtime_error("This build has TLS disabled");
#endif
  }
  constexpr unsigned blocks = 2048;
  const std::string block(64, 's');
  const std::string streamed(blocks * block.size(), 's');
  const std::string payload(512 * 1024, 'x');
  chhttp::Server server(server_options);
  server.get("/", [](const auto &, auto &response) { response.body = "pong"; });
  server.post_async("/", [](const auto &request, auto &response) -> chhttp::Task<void> {
    response.body = request.body;
    co_return;
  });
  server.get_async("/stream", [&](const auto &, auto &response) -> chhttp::Task<void> {
    response.set_stream("application/octet-stream", [&](auto &writer) -> chhttp::Task<void> {
      for (unsigned i = 0; i < blocks; ++i) require(co_await writer.write(block));
    });
    co_return;
  });
  server.post_stream("/upload", [&](auto &, auto &body, auto &response) -> chhttp::Task<void> {
    std::size_t offset = 0;
    const auto error = co_await body.consume([&](std::string_view data) {
      if (data != std::string_view(streamed).substr(offset, data.size())) return false;
      offset += data.size();
      return true;
    });
    response.status = !error && offset == streamed.size() ? 204 : 400;
  });
  server.post_stream("/multipart", [&](auto &request, auto &body, auto &response) -> chhttp::Task<void> {
    std::size_t offset = 0;
    chhttp::MultipartCallbacks callbacks;
    callbacks.on_part_data = [&](std::string_view data) -> chhttp::Task<bool> {
      if (data != std::string_view(payload).substr(offset, data.size())) co_return false;
      offset += data.size();
      co_return true;
    };
    const auto error = co_await chhttp::consume_multipart(
        body, request.get_header("Content-Type"), std::move(callbacks));
    response.status = !error && offset == payload.size() ? 204 : 400;
  });
  server.websocket("/echo", [](const auto &, auto &socket) -> chhttp::Task<void> {
    while (auto message = co_await socket.read()) {
      if (!(co_await socket.send_text(message->data))) break;
    }
  });
  require(server.start("127.0.0.1", 0));
  const std::string host = "127.0.0.1:" + std::to_string(server.port());
  chhttp::Client client((tls ? "https://" : "http://") + host, client_options);
  measure("GET 4 B", 4000, [&] {
    auto result = client.get("/");
    require(result && result->status == 200 && result->body == "pong");
  });
  chhttp::RequestOptions timed;
  timed.total_timeout = std::chrono::seconds(10);
  timed.header_timeout = std::chrono::seconds(2);
  timed.first_body_byte_timeout = std::chrono::seconds(2);
  timed.idle_timeout = std::chrono::seconds(2);
  measure("Timed GET 4 B", 4000, [&] {
    auto result = client.get("/", {}, timed);
    require(result && result->status == 200 && result->body == "pong");
  });
  measure("Awaited GET 4 B", 2000, [&] {
    std::string received;
    auto result = client.get("/", {}, {
        .on_data_async = [&](std::string_view data) -> chhttp::Task<bool> {
          received.append(data);
          co_return true;
        }});
    require(result && result->status == 200 && result->body.empty() && received == "pong");
  });
  const std::string medium(4096, 'x');
  measure("Echo 4 KiB", 1500, [&] {
    auto result = client.post("/", medium, "application/octet-stream");
    require(result && result->status == 200 && result->body == medium);
  });
  const std::string queued(65536, 'x');
  measure("Echo 64 KiB", 400, [&] {
    auto result = client.post("/", queued, "application/octet-stream");
    require(result && result->status == 200 && result->body == queued);
  });
  measure("Echo 512 KiB", 150, [&] {
    auto result = client.post("/", payload, "application/octet-stream");
    require(result && result->status == 200 && result->body == payload);
  });
  measure("Timed echo 512 KiB", 150, [&] {
    auto result = client.post("/", payload, "application/octet-stream", {}, timed);
    require(result && result->status == 200 && result->body == payload);
  });
  measure("Stream 64 B", 30, [&] {
    auto result = client.get("/stream");
    require(result && result->status == 200 && result->body == streamed);
  }, blocks);
  for (bool fixed : {false, true}) {
    measure(fixed ? "Fixed upload 64 B" : "Chunked upload 64 B", 30, [&] {
      chhttp::Request request;
      request.method = "POST";
      request.target = "/upload";
      request.set_stream_body([&](auto &writer) -> chhttp::Task<void> {
        for (unsigned i = 0; i < blocks; ++i) require(co_await writer.write(block));
      }, fixed ? std::optional<std::uint64_t>(streamed.size()) : std::nullopt);
      auto result = client.request(std::move(request));
      require(result && result->status == 204);
    }, blocks);
  }
  const auto [type, wire] = chhttp::make_multipart(
      {{.name = "file", .filename = "input.bin", .content = payload}}, "chhttp-allocations");
  measure("Multipart upload 512 KiB", 150, [&] {
    auto result = client.post("/multipart", wire, type);
    require(result && result->status == 204);
  });
  auto socket = chhttp::AsyncWebSocketClient::connect(
      (tls ? "wss://" : "ws://") + host + "/echo", {}, client_options).get();
  require(socket.has_value());
  for (auto size : {32u, 4096u, 65535u, 65536u, 65537u, 81920u, 307200u, 524288u, 525312u}) {
    const std::string text(size, 'a');
    const auto label = size % 1024 ? "WebSocket " + std::to_string(size) + " B"
                                   : "WebSocket " + std::to_string(size / 1024) + " KiB";
    measure(label.c_str(), size <= 4096 ? 2000 : 16 * 1024 * 1024 / size, [&] {
      require((*socket)->send_text(text).get());
      auto message = (*socket)->read().get();
      require(message && message->data == text);
    });
  }
  (*socket)->close().get();
} catch (const std::exception &error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
