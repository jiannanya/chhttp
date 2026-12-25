// Exercise transport fallback paths with bounded socket buffers, through libuv
// on all platforms. Peers deliberately do not read until a write is pending.
struct TransportPair {
  std::shared_ptr<chhttp::detail::Runtime> runtime =
      std::make_shared<chhttp::detail::Runtime>();
  std::shared_ptr<chhttp::detail::Listener> listener;
  std::shared_ptr<chhttp::detail::Connection> sender;
  std::shared_ptr<chhttp::detail::Connection> receiver;

  void connect() {
    std::promise<std::shared_ptr<chhttp::detail::Connection>> accepted;
    auto created = chhttp::detail::Listener::create(
        runtime, "127.0.0.1", 0, 16,
        [&](auto connection) { accepted.set_value(std::move(connection)); }, false);
    CHECK(created);
    listener = *created;
    auto connected = chhttp::detail::Connection::connect(
        runtime, "127.0.0.1", listener->port(), std::chrono::seconds(5)).get();
    CHECK(connected);
    sender = *connected;
    receiver = accepted.get_future().get();
  }

  // Called on the loop so no TCP handle is accessed across threads.
  void limit_buffers() {
    int size = 4096;
    CHECK(uv_send_buffer_size(reinterpret_cast<uv_handle_t *>(&sender->tcp_), &size) == 0);
    size = 4096;
    CHECK(uv_recv_buffer_size(reinterpret_cast<uv_handle_t *>(&receiver->tcp_), &size) == 0);
  }

  ~TransportPair() {
    if (sender) sender->close();
    if (receiver) receiver->close();
    if (listener) listener->close();
    runtime->stop();
  }
};

TEST(http_head_terminator_preserves_pipelined_bytes_at_scan_boundaries) {
  const std::string next = "GET /next HTTP/1.1\r\nHost: local\r\n\r\n";
  for (const auto prefix : {0u, 4032u}) {
    for (std::size_t padding = prefix; padding < prefix + 65; ++padding) {
      const std::string value(padding, 'x');
      const std::string wire = "GET / HTTP/1.1\r\nHost: local\r\nX-Pad: " + value + "\r\n\r\n" + next;
      chhttp::detail::ReadBuffer buffer;
      buffer.append_view(wire);
      auto parsed = chhttp::detail::read_request_head({}, buffer, {}).get();
      CHECK(parsed && parsed->request.headers.get("X-Pad") == value);
      CHECK(buffer.view() == next);

      // An LF/CR pair alone does not terminate the head. No connection is
      // needed because the size limit is reached before another read.
      const std::string incomplete = "GET / HTTP/1.1\r\nX-Pad: " + value + "\n\rxx";
      chhttp::detail::ReadBuffer partial;
      partial.append_view(incomplete);
      chhttp::detail::HttpReadOptions options;
      options.max_header_size = incomplete.size();
      auto error = chhttp::detail::read_request_head({}, partial, options).get();
      CHECK(!error && error.error().message == "HTTP headers exceed configured limit");
    }
  }
}

TEST(owned_request_target_preserves_url_resolution_and_errors) {
  for (const auto &[suffix, expected] : {
           std::pair{"", "/"}, std::pair{"#@", "/"},
           std::pair{"?q=@#fragment", "/?q=@"},
           std::pair{"/@user?q=@#@", "/@user?q=@"}}) {
    auto parsed = chhttp::detail::parse_url(std::string("https://[::1]:8443") + suffix);
    CHECK(parsed && parsed->host == "::1" && parsed->port == 8443);
    CHECK(parsed->target == expected);
  }
  for (const auto *url : {"http://", "http://?x", "http://@", "http://user@host/",
                          "http://host:42@other?target", "http://[::1]@host#"}) {
    const auto parsed = chhttp::detail::parse_url(url);
    CHECK(!parsed && parsed.error().message == "URL has an invalid authority");
  }
  for (const auto *origin : {"https://example.com/base/item?q", "http://[[abc]/base"}) {
    auto base = chhttp::detail::parse_url(origin);
    CHECK(base);
    for (const auto &target : {"/" + std::string(120, 'x') + "?query#fragment",
                               std::string("../relative"), std::string("#fragment"),
                               std::string("//other.test/?query#fragment"),
                               std::string("https://other.test/path"), std::string("/with space")}) {
      auto view = chhttp::detail::parse_url_from_base(target, *base);
      auto owned = chhttp::detail::parse_owned_url_from_base(target, *base);
      CHECK(static_cast<bool>(view) == static_cast<bool>(owned));
      if (view) {
        CHECK(view->target == owned->target && view->same_origin(*owned));
      } else {
        CHECK(view.error().code == owned.error().code && view.error().message == owned.error().message);
      }
    }
  }
}

TEST(idle_request_head_preserves_socket_and_phase_timeout_errors) {
  for (bool phase_timeout : {false, true}) {
    TransportPair pair;
    pair.connect();
    auto run = [&]() -> chhttp::Task<void> {
      co_await chhttp::detail::resume_on(pair.runtime);
      chhttp::detail::ReadBuffer buffer;
      chhttp::detail::HttpReadOptions options;
      options.read_timeout = phase_timeout ? std::chrono::seconds(5)
                                           : std::chrono::milliseconds(20);
      if (phase_timeout) options.header_timeout = std::chrono::milliseconds(20);
      auto head = co_await chhttp::detail::read_request_head(pair.receiver, buffer, options);
      CHECK(!head && head.error().code == chhttp::Error::timeout);
      CHECK(head.error().system_code == UV_ETIMEDOUT);
      CHECK(head.error().message == (phase_timeout ? "Response header timed out"
                                                  : "Socket read timed out"));
    };
    run().get();
  }
}

TEST(timed_reads_distinguish_control_lines_and_awaited_body_storage) {
  TransportPair pair;
  pair.connect();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    constexpr auto timeout = std::chrono::seconds(5);
    chhttp::detail::ReadBuffer buffer;
    for (bool awaited : {false, true}) {
      chhttp::detail::HttpReadOptions options;
      options.deadline = std::chrono::steady_clock::now() + timeout;
      options.header_timeout = options.first_body_byte_timeout = options.idle_timeout = timeout;
      std::string delivered;
      if (awaited) {
        options.on_data_async = [&](std::string_view data) -> chhttp::Task<bool> {
          co_await chhttp::sleep_for(std::chrono::milliseconds(1));
          delivered.append(data);
          co_return true;
        };
      }
      auto head = chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
      CHECK(pair.receiver->pending_read_ && pair.receiver->pending_read_->short_lived);
      CHECK(!(co_await pair.sender->write("HTTP/1.1 204 No Content\r\n\r\n", timeout)));
      CHECK(co_await std::move(head));

      // Preload the head and size line so the next pending read is for data.
      buffer.append("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\n");
      auto response = chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
      CHECK(pair.receiver->pending_read_ && pair.receiver->pending_read_->short_lived != awaited);
      CHECK(!(co_await pair.sender->write("data\r\n0\r\n\r\n", timeout)));
      auto result = co_await std::move(response);
      CHECK(result && (awaited ? delivered : result->body) == "data");
      CHECK(buffer.empty());
    }
  };
  run().get();
}

TEST(pending_transport_read_survives_dropped_task_and_unlinks_on_close) {
  TransportPair pair;
  pair.connect();
  constexpr auto timeout = std::chrono::seconds(5);
  auto pending = pair.receiver->raw_read(timeout);
  const auto concurrent = pair.receiver->read(timeout).get();
  CHECK(!concurrent && concurrent.error().message == "Concurrent reads are not supported");
  CHECK(!pair.sender->write("x", timeout).get());
  auto chunk = pending.get();
  CHECK(chunk && chunk->view() == "x");

  { auto abandoned = pair.receiver->read(timeout); }
  const auto active = pair.receiver->raw_read(timeout).get();
  CHECK(!active && active.error().message == "Concurrent reads are not supported");
  pair.receiver->close();
  const auto closed = pair.receiver->raw_read(timeout).get();
  CHECK(closed && closed->eof);
}

TEST(immediate_read_checks_cancellation_before_consuming_bytes) {
  TransportPair pair;
  pair.connect();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    constexpr auto timeout = std::chrono::seconds(2);
    chhttp::detail::ReadBuffer buffer;
    buffer.append("prefix");
    bool cancel = true;
    const std::function<bool()> cancelled = [&] { return cancel; };
    auto early = co_await pair.receiver->read_into(buffer, timeout, &cancelled);
    CHECK(!early && early.error().code == chhttp::Error::cancelled);
    CHECK(!pair.receiver->pending_read_);
    cancel = false;
    const auto read = [&]() -> chhttp::Task<chhttp::Result<bool>> {
      co_return co_await pair.receiver->read_into(buffer, timeout, &cancelled);
    };
    auto pending = read();
    CHECK(!pending.ready());
    auto concurrent = co_await pair.receiver->read_into(buffer, timeout);
    CHECK(!concurrent && concurrent.error().code == chhttp::Error::read);
    cancel = true;
    CHECK(!(co_await pair.sender->write("a", timeout)));
    auto late = co_await std::move(pending);
    CHECK(!late && late.error().code == chhttp::Error::cancelled);
    CHECK(buffer.view() == "prefix");
    CHECK(!(co_await pair.sender->write("b", timeout)));
    auto next = co_await pair.receiver->read_into(buffer, timeout);
    CHECK(next && *next && buffer.view() == "prefixb");
    pair.receiver->close();
    auto closed = co_await pair.receiver->read_into(buffer, timeout);
    CHECK(closed && !*closed);
  };
  run().get();
}

TEST(immediate_read_isolates_overlapping_callbacks_on_independent_loops) {
  std::array<TransportPair, 4> pairs;
  for (auto &pair : pairs) pair.connect();
  std::atomic_size_t arrived{0};
  std::promise<void> release;
  const auto gate = release.get_future().share();
  const auto run = [&](TransportPair &pair, char marker) -> chhttp::Task<bool> {
    co_await chhttp::detail::resume_on(pair.runtime);
    constexpr auto timeout = std::chrono::seconds(5);
    if (co_await pair.sender->write(std::string(1, marker), timeout)) co_return false;
    // Hold both scratch blocks until further readers have taken the owned
    // fallback. Every callback must still see its own byte after the overlap.
    auto result = co_await pair.receiver->read_immediate(timeout, [&](std::string_view input) {
      if (++arrived == pairs.size()) release.set_value();
      return gate.wait_for(timeout) == std::future_status::ready &&
             input.size() == 1 && input.front() == marker;
    });
    co_return result && *result;
  };
  std::vector<chhttp::Task<bool>> reads;
  for (auto &pair : pairs) reads.push_back(run(pair, static_cast<char>('a' + reads.size())));
  bool valid = true;
  for (auto &read : reads) valid &= read.get();
  CHECK(valid);
}

TEST(immediate_read_preserves_awaited_body_across_another_read_on_the_loop) {
  TransportPair pair;
  pair.connect();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    constexpr auto timeout = std::chrono::seconds(5);
    for (bool chunked : {false, true}) {
      chhttp::detail::ReadBuffer buffer;
      buffer.append(chunked ? "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4000\r\n"
                            : "HTTP/1.1 200 OK\r\nContent-Length: 16384\r\n\r\n");
      const std::string payload(16384, 'p');
      const std::string next = "HTTP/1.1 204 No Content\r\n\r\n";
      auto writing = pair.sender->write(payload + (chunked ? "\r\n0\r\n\r\n" : "") + next,
                                        timeout);
      std::string received;
      chhttp::detail::HttpReadOptions options;
      options.on_data_async = [&](std::string_view part) -> chhttp::Task<bool> {
        const std::string snapshot(part);
        // Read in the opposite direction on the same loop while the
        // original consumer is suspended.
        chhttp::detail::ReadBuffer other;
        CHECK(!(co_await pair.receiver->write("different bytes", timeout)));
        while (other.size() < 15) {
          auto read = co_await pair.sender->read_into(other, timeout);
          CHECK(read && *read);
        }
        CHECK(other.view() == "different bytes" && part == snapshot);
        received.append(part);
        co_return true;
      };
      auto response = co_await chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
      CHECK(response && response->body.empty() && received == payload);
      CHECK(!(co_await std::move(writing)));
      auto followup = co_await chhttp::detail::read_response(pair.receiver, buffer, "GET", {});
      CHECK(followup && followup->status == 204 && buffer.empty());
    }
  };
  run().get();
}

TEST(redirect_chain_releases_request_inputs_before_result_collection) {
  chhttp::Server server({.auto_compress_response = false});
  const std::string payload(65537, 'r');
  std::atomic_uint hops{0};
  server.post("/", [&](const auto &request, auto &response) {
    CHECK(request.body == payload);
    if (++hops <= 12) {
      response.set_redirect("/", 307);
      response.body.assign(128 * 1024, 'a');
    } else {
      response.body = "done";
    }
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::ClientOptions options;
  options.max_redirects = 12;
  options.max_connections_per_origin = 1;
  chhttp::AsyncClient client("http://127.0.0.1:" + std::to_string(server.port()), options);
  auto state = std::make_shared<unsigned>(0);
  std::weak_ptr<unsigned> weak = state;
  auto task = client.post("/", payload, "application/octet-stream", {},
      {.on_upload_progress = [state](const auto &) { ++*state; return true; }});
  state.reset();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!task.ready() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(task.ready() && weak.expired());
  auto result = task.get();
  CHECK(result && result->body == "done" && hops == 13);
}

TEST(client_pool_preserves_origins_across_out_of_order_releases) {
  chhttp::Server first, second;
  const auto start = [](chhttp::Server &server, char id) {
    server.get_async("/", [id](const auto &request, auto &response) -> chhttp::Task<void> {
      const auto name = request.get_param("id");
      CHECK(!name.empty());
      if (name.back() % 2) co_await chhttp::sleep_for(std::chrono::milliseconds(2));
      response.body = id + name;
    });
    CHECK(server.start("127.0.0.1", 0));
    return "http://127.0.0.1:" + std::to_string(server.port());
  };
  const auto home = start(first, 'a');
  const auto other = start(second, 'b');
  chhttp::ClientOptions options;
  options.max_connections_per_origin = 8;
  options.connection_pool_size = 3;
  chhttp::AsyncClient client(home, options);
  for (int round = 0; round < 3; ++round) {
    std::vector<chhttp::Task<chhttp::ResponseResult>> requests;
    for (int i = 0; i < 64; ++i)
      requests.push_back(client.get((i & 2 ? other : "") + "/?id=" + std::to_string(i)));
    for (int i = 63; i >= 0; --i) {
      auto result = requests[i].get();
      CHECK(result && result->body == (i & 2 ? "b" : "a") + std::to_string(i));
    }
  }
}

TEST(buffered_post_respects_body_limit_and_pipeline_boundaries) {
  chhttp::Server server({.max_body_size = 4});
  server.post("/", [](const auto &request, auto &response) {
    response.body = request.body + "|" + request.get_header("X-ID");
  });
  CHECK(server.start("127.0.0.1", 0));
  const std::string prefix = "POST / HTTP/1.1\r\nHost: localhost\r\n";
  const auto replies = raw_http_exchange(
      server.port(), prefix + "Content-Length: 4\r\nX-ID: one\r\n\r\ndata" +
                         prefix + "Content-Length: 2\r\nX-ID: two\r\n"
                                  "Connection: close\r\n\r\nok");
  const auto first = replies.find("data|one");
  const auto second = replies.find("ok|two");
  CHECK(first < second && second != std::string::npos);
  const auto rejected = raw_http_exchange(
      server.port(), prefix + "Content-Length: 5\r\nConnection: close\r\n\r\nextra");
  CHECK(rejected.starts_with("HTTP/1.1 413 "));
}

TEST(server_sessions_survive_out_of_order_disconnects_and_restart) {
  chhttp::Server server;
  server.get_async("/", [](const auto &, auto &response) -> chhttp::Task<void> {
    response.body = "ok";
    co_return;
  });
  for (unsigned round = 0; round < 2; ++round) {
    CHECK(server.start("127.0.0.1", 0));
    std::vector<std::unique_ptr<chhttp::Client>> clients;
    const auto base = "http://127.0.0.1:" + std::to_string(server.port());
    for (unsigned i = 0; i < 12; ++i) {
      auto &client = clients.emplace_back(std::make_unique<chhttp::Client>(base));
      auto response = client->get("/");
      CHECK(response && response->body == "ok");
    }
    for (auto index : {2, 5, 10, 0, 11, 6, 3}) clients[index].reset();
    for (const auto &client : clients) {
      if (!client) continue;
      auto response = client->get("/");
      CHECK(response && response->body == "ok");
    }
    server.stop();
  }
}

TEST(stream_writes_own_queued_bytes_after_the_producer_reuses_its_buffer) {
  chhttp::Server server({.auto_compress_response = false});
  std::string expected;
  constexpr std::array sizes{23u, 31u, 32u, 64u, 255u, 256u, 1023u, 1024u, 1025u};
  for (unsigned i = 0; i < 640; ++i)
    expected.append(sizes[i % sizes.size()], static_cast<char>(i));
  server.get_async("/", [&](const auto &, auto &response) -> chhttp::Task<void> {
    response.set_stream("application/octet-stream",
        [&](chhttp::StreamWriter &writer) -> chhttp::Task<void> {
          std::string data;
          for (unsigned i = 0; i < 640; ++i) {
            data.assign(sizes[i % sizes.size()], static_cast<char>(i));
            auto pending = writer.write(data);
            data.assign(data.size(), '!');
            CHECK(co_await std::move(pending));
          }
        });
    co_return;
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  auto response = client.get("/");
  CHECK(response && response->body == expected);
}

TEST(stream_results_outlive_the_loop_and_other_completed_writes) {
  std::promise<std::vector<chhttp::Task<bool>>> saved;
  auto results = saved.get_future();
  {
    chhttp::Server server({.auto_compress_response = false});
    server.get_async("/", [&](const auto &, auto &response) -> chhttp::Task<void> {
      response.set_stream("application/octet-stream",
          [&](chhttp::StreamWriter &writer) -> chhttp::Task<void> {
            std::vector<chhttp::Task<bool>> completed;
            for (int i = 0; i < 200; ++i) {
              auto task = writer.write("a");
              if (!task.ready()) CHECK(co_await std::move(task));
              else if (i % 3 == 0) completed.push_back(std::move(task));
              else if (i % 3 == 1) CHECK(co_await std::move(task));
              // Drop the remaining results without awaiting.
            }
            saved.set_value(std::move(completed));
          });
      co_return;
    });
    CHECK(server.start("127.0.0.1", 0));
    chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
    auto response = client.get("/");
    CHECK(response && response->body == std::string(200, 'a'));
  }
  auto tasks = results.get();
  for (auto &task : tasks) CHECK(task.ready() && task.get());
}

TEST(websocket_frame_growth_defers_allocation_and_keeps_coalesced_bytes) {
  chhttp::detail::ReadBuffer buffer;
  std::string message;
  CHECK(!buffer.append_frame("x", 64 * 1024 * 1024, message));
  CHECK(buffer.view() == "x" && !buffer.large_for_idle());
  const std::string data(32 * 1024, 'x');
  const std::string next(512, 'y');
  for (const auto frame_size : {80 * 1024 + 10, 300 * 1024 + 14}) {
    buffer.clear();
    buffer.append_view("old" + data);
    buffer.consume(3);
    while (buffer.size() + data.size() < static_cast<std::size_t>(frame_size))
      CHECK(!buffer.append_frame(data, frame_size, message));
    const auto rest = frame_size - buffer.size();
    if (!buffer.append_frame(std::string(rest, 'x') + next, frame_size, message)) {
      CHECK(!buffer.detach_frame(message, frame_size));
      message.assign(buffer.data(), frame_size);
      buffer.consume(frame_size);
    }
    CHECK(message == std::string(frame_size, 'x'));
    CHECK(buffer.view() == next);
    std::string{}.swap(message);
  }
}

TEST(large_websocket_frame_ownership_masking_and_trailing_bytes) {
  constexpr std::array<unsigned char, 4> key{0x31, 0xee, 0xa5, 0x00};
  for (bool masked : {false, true}) {
    const auto frame = [&](unsigned char tag, std::string_view data) {
      std::string wire(1, static_cast<char>(tag));
      const unsigned length = data.size() < 126 ? static_cast<unsigned>(data.size())
                              : data.size() < 65536 ? 126 : 127;
      wire.push_back(static_cast<char>(length | (masked ? 128 : 0)));
      for (int n = length == 127 ? 8 : length == 126 ? 2 : 0; n > 0; --n)
        wire.push_back(static_cast<char>(std::uint64_t(data.size()) >> (8 * (n - 1))));
      if (masked) wire.append(reinterpret_cast<const char *>(key.data()), 4);
      for (std::size_t i = 0; i < data.size(); ++i)
        wire.push_back(static_cast<char>(data[i] ^ (masked ? key[i % 4] : 0)));
      return wire;
    };
    const auto reader = [&](std::string_view bytes) {
      chhttp::detail::ReadBuffer buffer;
      buffer.append_view(bytes);
      auto runtime = std::make_shared<chhttp::detail::Runtime>();
      auto connection = std::make_shared<chhttp::detail::Connection>(runtime);
      return chhttp::detail::make_websocket_channel(
          connection, std::move(buffer), !masked, {}, std::chrono::seconds(5));
    };
    for (auto size : {65535u, 65536u, 65537u, 131103u, 524288u}) {
      std::string payload(size, '\0');
      for (std::size_t i = 0; i < size; ++i)
        payload[i] = static_cast<char>(i * 73 + 3);
      const auto large = frame(0x82, payload);
      const auto small = frame(0x81, "next");
      for (bool first : {false, true}) {
        auto channel = reader(first ? large + small : small + large);
        auto a = channel->read().get();
        auto b = channel->read().get();
        CHECK(a && b && (first ? a : b)->data == payload && (first ? b : a)->data == "next");
      }
      auto fragments = reader(frame(0x02, "odd") + frame(0x80, payload));
      auto message = fragments->read().get();
      CHECK(message && message->data == "odd" + payload);
    }
    // Preload all but the last payload byte. A single transport read can
    // finish the large frame and bring in the following masked or plain one.
    {
      // The client channel stops its loop on destruction. Let the pair
      // close both sockets and its listener before releasing the channel.
      std::shared_ptr<chhttp::WebSocket::Channel> channel;
      TransportPair pair;
      pair.connect();
      const std::string payload(300 * 1024, 'z');
      const std::string next(512, 'q');
      const auto large = frame(0x82, payload);
      chhttp::detail::ReadBuffer buffer;
      buffer.append_view(std::string_view(large).substr(0, large.size() - 1));
      channel = chhttp::detail::make_websocket_channel(
          pair.receiver, std::move(buffer), !masked, {}, std::chrono::seconds(5));
      auto pending = channel->read();
      CHECK(!pair.sender->write(large.substr(large.size() - 1) + frame(0x81, next),
                                std::chrono::seconds(5)).get());
      auto first = pending.get();
      auto second = channel->read().get();
      CHECK(first && second && first->data == payload && second->data == next);
    }
    std::string broken(65537, 'x');
    broken.back() = static_cast<char>(0x80);
    auto invalid = reader(frame(0x81, broken));
    auto rejected = invalid->read().get();
    CHECK(!rejected && rejected.error().code == chhttp::Error::protocol);
  }
}

TEST(stream_write_can_complete_after_producer_returns) {
  std::promise<chhttp::Task<bool>> writing;
  auto pending = writing.get_future();
  chhttp::Server server({.auto_compress_response = false});
  server.get_async("/early", [&](const auto &, auto &response) -> chhttp::Task<void> {
    response.set_stream("application/octet-stream",
        [&](chhttp::StreamWriter &writer) -> chhttp::Task<void> {
          // A large chunk is queued even on an idle socket. Leave the
          // handler while libuv still owns the submitted buffers.
          writing.set_value(writer.write(std::string(65536, 'x')));
          co_return;
        });
    co_return;
  });
  server.get_async("/next", [](const auto &, auto &response) -> chhttp::Task<void> {
    response.body = "ok";
    co_return;
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  // Closing the unfinished response can either cancel or finish the write.
  (void)client.get("/early");
  CHECK(pending.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  (void)pending.get().get();
  auto next = client.get("/next");
  CHECK(next && next->body == "ok");
}

TEST(stream_sinks_preserve_plain_tcp_frames_and_upload_progress) {
  std::vector<std::string> parts;
  std::string expected;
  for (const auto size : {0u, 1u, 15u, 16u, 31u, 32u, 255u, 256u, 16384u,
                          65535u, 65536u, 65537u}) {
    auto &part = parts.emplace_back(size, '\0');
    for (std::size_t i = 0; i < size; ++i) part[i] = static_cast<char>(i);
    expected.append(part);
  }
  const auto produce = [&](chhttp::StreamWriter &writer) -> chhttp::Task<void> {
    for (const auto &part : parts) CHECK(co_await writer.write(part));
  };
  chhttp::Server server({.auto_compress_response = false});
  server.post_async("/", [&](const auto &request, auto &response) -> chhttp::Task<void> {
    if (request.body != expected) response.status = 400;
    response.set_stream("application/octet-stream", produce);
    co_return;
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::AsyncClient client("http://127.0.0.1:" + std::to_string(server.port()));
  for (bool fixed : {false, true}) {
    chhttp::Request request;
    request.method = "POST";
    request.set_stream_body(produce, fixed ? std::optional<std::uint64_t>(expected.size())
                                           : std::nullopt);
    std::uint64_t uploaded = 0;
    chhttp::RequestOptions options;
    options.on_upload_progress = [&](const auto &progress) {
      CHECK(progress.transferred >= uploaded && progress.transferred <= expected.size());
      CHECK(fixed ? progress.total == expected.size() : !progress.total);
      uploaded = progress.transferred;
      return true;
    };
    auto response = client.request(std::move(request), options).get();
    CHECK(response && response->status == 200 && response->body == expected);
    CHECK(uploaded == expected.size());
  }
}

chhttp::Task<chhttp::ErrorInfo> write_transport_chunks(
    std::shared_ptr<chhttp::detail::Connection> connection, std::string payload) {
  for (std::size_t offset = 0; offset < payload.size(); offset += 16 * 1024) {
    auto error = co_await connection->write(payload.substr(offset, 16 * 1024),
                                            std::chrono::seconds(10));
    if (error) co_return error;
  }
  co_return chhttp::ErrorInfo{};
}

TEST(transport_partial_writes_preserve_bytes_and_reject_concurrent_writers) {
  TransportPair pair;
  pair.connect();
  std::string payload(4 * 1024 * 1024, '\0');
  for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i);
  auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    pair.limit_buffers();
    auto writing = write_transport_chunks(pair.sender, payload);
    CHECK(!writing.ready());
    const auto concurrent = co_await pair.sender->write("must-not-appear", std::chrono::seconds(1));
    CHECK(concurrent.code == chhttp::Error::write);
    std::string received;
    while (received.size() < payload.size()) {
      auto chunk = co_await pair.receiver->read(std::chrono::seconds(10));
      CHECK(chunk && !chunk->eof);
      received.append(chunk->view());
    }
    CHECK(!(co_await std::move(writing)));
    CHECK(received == payload);
    CHECK(!(co_await pair.sender->write("next", std::chrono::seconds(1))));
    std::string next;
    while (next.size() < 4) {
      auto chunk = co_await pair.receiver->read(std::chrono::seconds(1));
      CHECK(chunk && !chunk->eof);
      next.append(chunk->view());
    }
    CHECK(next == "next");
  };
  run().get();
}

TEST(runtime_remote_batches_preserve_order_and_release_captures) {
  chhttp::detail::Runtime runtime;
  for (const auto size : {1u, 64u, 65u, 2048u, 1u}) {
    std::promise<void> entered, release, finished;
    auto gate = release.get_future().share();
    runtime.post([&entered, gate] {
      entered.set_value();
      gate.wait();
    });
    entered.get_future().wait();
    auto state = std::make_shared<unsigned>(0);
    std::weak_ptr<unsigned> weak = state;
    bool ordered = true;
    for (unsigned i = 0; i < size; ++i) {
      runtime.post([&, i, state] {
        if ((*state)++ != i || !runtime.on_loop_thread()) ordered = false;
      });
    }
    state.reset();
    runtime.post([&finished] { finished.set_value(); });
    release.set_value();
    finished.get_future().wait();
    // A callback in the next batch runs after destruction of the first.
    std::promise<void> drained;
    runtime.post([&drained] { drained.set_value(); });
    drained.get_future().wait();
    CHECK(ordered && weak.expired());
  }
}

TEST(transport_gather_writes_preserve_both_ranges_under_backpressure) {
  TransportPair pair;
  pair.connect();
  constexpr auto timeout = std::chrono::seconds(10);
  std::string payload(1024 * 1024, '\0');
  for (std::size_t i = 0; i < payload.size(); ++i)
    payload[i] = static_cast<char>(i % 251);
  const auto send = [&]() -> chhttp::Task<void> {
    const std::array<std::size_t, 4> splits{1, 8192, 16383, 127};
    for (std::size_t pos = 0; pos < payload.size(); pos += 16384) {
      const auto block = std::string_view(payload).substr(pos, 16384);
      const auto split = splits[pos / 16384 % splits.size()];
      chhttp::detail::WriteAwaiter write{
          pair.sender.get(), block.substr(0, split), block.substr(split), timeout};
      // The stream sink checks readiness before taking its lifetime
      // reference. A later co_await must preserve a partial write offset.
      if (write.await_ready()) {
        CHECK(!write.result);
      } else {
        const auto offset = write.offset;
        CHECK(!write.await_ready() && write.offset == offset);
        CHECK(!(co_await write));
      }
    }
  };
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    pair.limit_buffers();
    auto writing = send();
    CHECK(pair.sender->pending_write_);
    std::string received;
    while (received.size() < payload.size()) {
      auto block = co_await pair.receiver->read(timeout);
      CHECK(block && !block->eof);
      received.append(block->view());
    }
    co_await std::move(writing);
    CHECK(received == payload);
  };
  run().get();
}

TEST(transport_buffered_close_releases_bytes_before_resuming_owner) {
  for (const bool close : {false, true}) {
    TransportPair pair;
    pair.connect();
    const auto run = [&]() -> chhttp::Task<void> {
      co_await chhttp::detail::resume_on(pair.runtime);
      pair.limit_buffers();
      std::string payload(4 * 1024 * 1024, 'x');
      const auto bytes = std::string_view(payload).substr(17);
      auto write = pair.sender->write_buffered(bytes, std::chrono::milliseconds(30));
      CHECK(!write.ready() && pair.sender->pending_write_);
      CHECK(pair.sender->pending_write_->data.data() == bytes.data());
      if (close) pair.sender->close();
      const auto error = co_await std::move(write);
      std::string{}.swap(payload);
      CHECK(!pair.sender->pending_write_);
      CHECK(!pair.sender->open());
      CHECK(error.code == (close ? chhttp::Error::cancelled : chhttp::Error::timeout));
      if (!close) CHECK(error.system_code == UV_ETIMEDOUT);
    };
    run().get();
  }
}

#ifdef CHHTTP_HAS_TLS
TEST(tls_small_records_preserve_bytes_when_a_socket_write_queues) {
  auto certificate = make_certificate();
  chhttp::ErrorInfo error;
  std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> server_context(
      chhttp::detail::create_server_tls_context(
          {.certificate_file = certificate.certificate, .private_key_file = certificate.key}, error),
      &SSL_CTX_free);
  CHECK(server_context && !error);
  std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> client_context(
      chhttp::detail::create_client_tls_context(
          {.use_system_certificates = false, .ca_file = certificate.certificate}, error),
      &SSL_CTX_free);
  CHECK(client_context && !error);
  TransportPair pair;
  pair.connect();
  std::string payload(512 * 1024, '\0');
  for (std::size_t index = 0; index < payload.size(); ++index)
    payload[index] = static_cast<char>(index % 251);
  const auto timeout = std::chrono::seconds(10);
  auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    CHECK(!pair.sender->set_no_delay(true));
    CHECK(!pair.receiver->set_no_delay(true));
    CHECK(!pair.sender->enable_tls(server_context.get(), true));
    CHECK(!pair.receiver->enable_tls(client_context.get(), false, "127.0.0.1"));
    auto server_handshake = pair.sender->handshake(timeout);
    CHECK(!(co_await pair.receiver->handshake(timeout)));
    CHECK(!(co_await std::move(server_handshake)));
    pair.limit_buffers();
    const auto send_records = [&]() -> chhttp::Task<void> {
      for (std::size_t position = 0; position < payload.size(); position += 4096) {
        if ((position / 4096) % 2 == 0) {
          const auto bytes = std::string_view(payload).substr(position, 4096);
          CHECK(!(co_await pair.sender->start_write(bytes, timeout)));
        } else {
          CHECK(!(co_await pair.sender->write(payload.substr(position, 4096), timeout)));
        }
      }
    };
    auto writing = send_records();
    CHECK(!writing.ready() && pair.sender->pending_write_);
    std::string received;
    while (received.size() < payload.size()) {
      auto chunk = co_await pair.receiver->read(timeout);
      CHECK(chunk && !chunk->eof);
      received.append(chunk->view());
    }
    co_await std::move(writing);
    CHECK(received == payload);

    // Force SSL_write_ex to complete just one record at a time. The
    // remainder must begin at the first unaccepted plaintext byte.
    SSL_set_mode(pair.sender->ssl_, SSL_MODE_ENABLE_PARTIAL_WRITE);
    const auto partial = std::string_view(payload).substr(0, 48 * 1024 + 1);
    auto send_partial = [&]() -> chhttp::Task<chhttp::ErrorInfo> {
      co_return co_await pair.sender->start_write(partial, timeout);
    };
    auto pending_partial = send_partial();
    received.clear();
    while (received.size() < partial.size()) {
      auto chunk = co_await pair.receiver->read(timeout);
      CHECK(chunk && !chunk->eof);
      received.append(chunk->view());
    }
    CHECK(!(co_await std::move(pending_partial)));
    CHECK(received == partial);
    SSL_clear_mode(pair.sender->ssl_, SSL_MODE_ENABLE_PARTIAL_WRITE);

    // Hold the first three records across subsequent reads. Both shared
    // blocks and the independent fallback must retain their original bytes.
    auto large = pair.sender->write_buffered(payload, timeout);
    std::vector<chhttp::detail::Connection::ReadChunk> held;
    std::size_t retained = 0;
    while (held.size() < 3) {
      auto record = co_await pair.receiver->read(timeout, /*short_lived=*/true);
      CHECK(record && !record->eof && !record->empty());
      retained += record->size();
      held.emplace_back(std::move(*record));
    }
    received.clear();
    while (retained + received.size() < payload.size()) {
      auto record = co_await pair.receiver->read(timeout, /*short_lived=*/true);
      CHECK(record && !record->eof && !record->empty());
      received.append(record->view());
    }
    CHECK(!(co_await std::move(large)));
    std::string prefix;
    for (const auto &record : held) prefix.append(record.view());
    CHECK(prefix + received == payload);
    held.clear();

    // Cancellation is tested around a whole TLS read, even when the record
    // arrives after the request is cancelled. A socket timeout still wins.
    bool stop = false;
    const std::function<bool()> cancelled = [&] { return stop; };
    auto pending = pair.receiver->read(timeout, true, &cancelled);
    CHECK(!pending.ready());
    stop = true;
    CHECK(!(co_await pair.sender->write("cancel", timeout)));
    auto late = co_await std::move(pending);
    CHECK(!late && late.error().code == chhttp::Error::cancelled);
    auto early = co_await pair.receiver->read(timeout, true, &cancelled);
    CHECK(!early && early.error().code == chhttp::Error::cancelled);
    stop = false;
    auto timed = pair.receiver->read(std::chrono::milliseconds(30), true, &cancelled);
    stop = true;
    auto expired = co_await std::move(timed);
    CHECK(!expired && expired.error().code == chhttp::Error::timeout);
  };
  run().get();
}
#endif

TEST(http_idle_cleanup_releases_only_consumed_input_and_preserves_read_timeout) {
  TransportPair pair;
  pair.connect();
  auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    auto &input = pair.receiver->http_input;
    input.append(std::string(24 * 1024, 'x') + "next");
    input.consume(24 * 1024);
    pair.receiver->schedule_http_cleanup();
    CHECK(!pair.receiver->cleanup_scheduled_ && input.view() == "next");
    input.consume(4);
    CHECK(input.large_for_idle());
    pair.receiver->schedule_http_cleanup();
    CHECK(pair.receiver->cleanup_scheduled_);
    auto reading = pair.receiver->raw_read(std::chrono::seconds(2));
    CHECK(!(co_await pair.sender->write("a", std::chrono::seconds(2))));
    auto first = co_await std::move(reading);
    CHECK(first && first->view() == "a");
    CHECK(!pair.receiver->cleanup_scheduled_);
    input.append(std::string(24 * 1024, 'y'));
    input.clear();
    pair.receiver->schedule_http_cleanup();
    auto timeout = co_await pair.receiver->raw_read(std::chrono::milliseconds(450));
    CHECK(!timeout && timeout.error().code == chhttp::Error::timeout);
    CHECK(!input.large_for_idle() && input.empty());
  };
  run().get();
}

TEST(http_idle_cleanup_after_stream_producer_switches_threads) {
  auto other = std::make_shared<chhttp::detail::Runtime>();
  std::promise<bool> logged;
  auto restored = logged.get_future();
  std::atomic_bool switched{false};
  chhttp::Server server;
  server.post_async("/stream", [&](const auto &request, auto &response) -> chhttp::Task<void> {
    response.headers.set("X-Port", std::to_string(request.remote_port));
    response.set_stream("text/plain", [&](auto &writer) -> chhttp::Task<void> {
      CHECK(co_await writer.write("ok"));
      co_await chhttp::detail::resume_on(other);
      switched = other->on_loop_thread();
    });
    co_return;
  });
  server.get_async("/next", [](const auto &request, auto &response) -> chhttp::Task<void> {
    response.body = std::to_string(request.remote_port);
    co_return;
  });
  server.set_logger([&](const auto &request, const auto &) {
    if (request.method == "POST")
      logged.set_value(chhttp::detail::current_runtime() && !other->on_loop_thread());
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  auto first = client.post("/stream", std::string(24 * 1024, 'x'), "text/plain");
  CHECK(first && first->body == "ok" && switched);
  CHECK(restored.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK(restored.get());
  auto next = client.get("/next");
  CHECK(next && next->body == first->headers.get("X-Port"));
}

#ifdef CHHTTP_HAS_TLS
TEST(https_reuses_the_same_connection_after_idle_buffer_cleanup) {
  auto certificate = make_certificate();
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  options.tls = chhttp::TlsServerOptions{.certificate_file = certificate.certificate,
                                        .private_key_file = certificate.key};
  chhttp::Server server(options);
  server.post_async("/", [](const auto &request, auto &response) -> chhttp::Task<void> {
    response.headers.set("X-Peer-Port", std::to_string(request.remote_port));
    response.body = request.body;
    co_return;
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::ClientOptions client_options;
  client_options.tls.use_system_certificates = false;
  client_options.tls.ca_file = certificate.certificate;
  chhttp::Client client("https://127.0.0.1:" + std::to_string(server.port()), client_options);
  const std::string payload(48 * 1024, 'x');
  auto first = client.post("/", payload, "application/octet-stream");
  CHECK(first && first->body == payload);
  auto port = first->headers.get("X-Peer-Port");
  CHECK(!port.empty() && port != "0");
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  for (const auto size : {1u, 16384u, 49152u}) {
    const std::string body(size, 'y');
    auto next = client.post("/", body, "application/octet-stream");
    CHECK(next && next->body == body && next->headers.get("X-Peer-Port") == port);
  }
}
#endif

TEST(transport_pending_writes_keep_timeout_and_close_semantics) {
  for (bool close : {false, true}) {
    TransportPair pair;
    pair.connect();
    auto run = [&]() -> chhttp::Task<void> {
      co_await chhttp::detail::resume_on(pair.runtime);
      pair.limit_buffers();
      pair.sender->http_input.append(std::string(8192, 'x'));
      pair.sender->http_input.clear();
      pair.sender->schedule_http_cleanup();
      CHECK(pair.sender->cleanup_scheduled_);
      auto writing = pair.sender->write(std::string(4 * 1024 * 1024, 'x'),
                                         std::chrono::milliseconds(30));
      CHECK(!writing.ready());
      if (close) pair.sender->close();
      auto error = co_await std::move(writing);
      CHECK(error.code == (close ? chhttp::Error::cancelled : chhttp::Error::timeout));
    };
    run().get();
    // Synchronize after the timeout callback finishes closing its TCP handle.
    auto error = pair.sender->write("closed", std::chrono::seconds(1)).get();
    CHECK(error.code == chhttp::Error::write);
  }
}

TEST(transport_immediate_writes_yield_to_loop_timers) {
  for (bool chunked : {false, true}) {
    TransportPair pair;
    pair.connect();
    struct Probe {
      uv_timer_t timer{};
      std::shared_ptr<Probe> keep;
      std::size_t writes{0};
      std::optional<std::size_t> observed;
    };
    auto probe = std::make_shared<Probe>();
    auto run = [&]() -> chhttp::Task<void> {
      co_await chhttp::detail::resume_on(pair.runtime);
      CHECK(uv_timer_init(pair.runtime->loop(), &probe->timer) == 0);
      probe->keep = probe;
      probe->timer.data = probe.get();
      uv_timer_start(&probe->timer, [](uv_timer_t *timer) {
        auto *state = static_cast<Probe *>(timer->data);
        state->observed = state->writes;
        uv_close(reinterpret_cast<uv_handle_t *>(timer), [](uv_handle_t *handle) {
          static_cast<Probe *>(handle->data)->keep.reset();
        });
      }, 0, 0);
      // This small payload fits in the socket without any reader. A producer
      // must nevertheless return control to the loop before it finishes.
      while (probe->writes < 4096 && !probe->observed) {
        const auto error = chunked
            ? co_await chhttp::detail::write_chunk(pair.sender, "x", std::chrono::seconds(1))
            : co_await pair.sender->write("x", std::chrono::seconds(1));
        CHECK(!error);
        ++probe->writes;
      }
      CHECK(probe->observed && *probe->observed < 4096);
    };
    run().get();
  }
}

TEST(chunk_writes_own_frames_and_preserve_hex_boundaries_under_backpressure) {
  TransportPair pair;
  pair.connect();
  auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    pair.limit_buffers();
    // Empty writes must succeed without touching a connection or terminating
    // the message, including with a non-positive timeout.
    CHECK(!(co_await chhttp::detail::write_chunk({}, {}, std::chrono::milliseconds(0))));
    const std::pair<std::size_t, std::string_view> cases[] = {
        {0, ""}, {1, "1"}, {15, "f"}, {16, "10"}, {17, "11"},
        {255, "ff"}, {256, "100"}, {4095, "fff"}, {4096, "1000"},
        {65535, "ffff"}, {65536, "10000"}, {65537, ""}, {131073, ""}};
    for (bool reuse_storage : {false, true}) {
      for (const auto &[size, hex] : cases) {
        std::string payload(size, '\0');
        for (std::size_t i = 0; i < size; ++i) payload[i] = static_cast<char>(i);
        std::string expected;
        if (size > 65536) {
          // The large-write cases have full 64 KiB chunks and a one-byte tail.
          for (std::size_t offset = 0; offset + 65536 <= size; offset += 65536)
            expected += "10000\r\n" + payload.substr(offset, 65536) + "\r\n";
          expected += "1\r\n" + payload.substr(size - 1) + "\r\n";
        } else if (size != 0) {
          expected = std::string(hex) + "\r\n" + payload + "\r\n";
        }
        if (reuse_storage) payload.reserve(size + 16);
        auto writing = reuse_storage
            ? chhttp::detail::write_stream_chunk(pair.sender, payload, std::chrono::seconds(5))
            : chhttp::detail::write_chunk(pair.sender, payload, std::chrono::seconds(5));
        if (size <= 65536) {
          // The single-frame path must own its payload before it returns its
          // transport Task, even when the peer has not started reading yet.
          std::string{}.swap(payload);
        }
        if (size == 65536) {
          CHECK(!writing.ready());
          auto concurrent = co_await chhttp::detail::write_chunk(
              pair.sender, "must-not-appear", std::chrono::seconds(1));
          CHECK(concurrent.code == chhttp::Error::write);
        }
        std::string wire;
        while (wire.size() < expected.size()) {
          auto chunk = co_await pair.receiver->read(std::chrono::seconds(5));
          CHECK(chunk && !chunk->eof);
          wire.append(chunk->view());
        }
        CHECK(!(co_await std::move(writing)));
        CHECK(wire == expected);
      }
    }
    CHECK(!(co_await chhttp::detail::write_last_chunk(pair.sender, std::chrono::seconds(1))));
    std::string last;
    while (last.size() < 5) {
      auto chunk = co_await pair.receiver->read(std::chrono::seconds(1));
      CHECK(chunk && !chunk->eof);
      last.append(chunk->view());
    }
    CHECK(last == "0\r\n\r\n");
  };
  run().get();
}

TEST(chunk_writes_keep_timeout_and_close_errors_for_single_and_multiple_frames) {
  for (bool single_frame : {false, true}) {
    for (bool close : {false, true}) {
      TransportPair pair;
      pair.connect();
      auto run = [&]() -> chhttp::Task<void> {
        co_await chhttp::detail::resume_on(pair.runtime);
        pair.limit_buffers();
        const std::string payload(single_frame ? 65536 : 4 * 1024 * 1024, 'x');
        auto produce = [&]() -> chhttp::Task<chhttp::ErrorInfo> {
          // Fill the socket even on platforms that accept the first frame into
          // a kernel buffer. No peer reads, so a later frame must time out.
          for (unsigned i = 0; i < (single_frame ? 64u : 1u); ++i) {
            auto error = co_await chhttp::detail::write_chunk(
                pair.sender, payload, std::chrono::milliseconds(30));
            if (error) co_return error;
          }
          co_return chhttp::ErrorInfo{};
        };
        auto writing = produce();
        CHECK(!writing.ready());
        if (close) pair.sender->close();
        const auto error = co_await std::move(writing);
        CHECK(error.code == (close ? chhttp::Error::cancelled : chhttp::Error::timeout));
      };
      run().get();
      auto error = chhttp::detail::write_chunk(pair.sender, "closed", std::chrono::seconds(1)).get();
      CHECK(error.code == chhttp::Error::write);
    }
  }
}

TEST(base64_known_vectors_and_all_invalid_octets) {
  const std::array<std::pair<std::string_view, std::string_view>, 7> vectors{{
      {"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"},
      {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"}}};
  for (auto [plain, encoded] : vectors) {
    CHECK(chhttp::detail::base64_encode(plain) == encoded);
    auto decoded = chhttp::detail::base64_decode(encoded);
    CHECK(decoded && *decoded == plain);
    for (std::size_t split = 0; split <= plain.size(); ++split) {
      chhttp::Base64Encoder encoder;
      const auto bytes = std::as_bytes(std::span(plain.data(), plain.size()));
      auto result = encoder.update(bytes.first(split));
      CHECK(encoder.update({}).empty());
      result += encoder.update(bytes.subspan(split));
      result += encoder.finish();
      CHECK(result == encoded);
    }
  }
  constexpr std::string_view alphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  for (unsigned byte = 0; byte < 256; ++byte) {
    if (alphabet.find(static_cast<char>(byte)) != std::string_view::npos) continue;
    for (std::size_t position = 0; position < 8; ++position) {
      std::string invalid = "AAAAAAAA";
      invalid[position] = static_cast<char>(byte);
      // '=' may terminate the last quartet, but is forbidden everywhere else.
      if (byte == '=' && position == 7) continue;
      CHECK(!chhttp::detail::base64_decode(invalid));
    }
  }
  for (const auto invalid : {"A", "AA", "AAA", "====", "A===", "AA=A", "AA==AAAA"})
    CHECK(!chhttp::detail::base64_decode(invalid));
}

TEST(buffered_chunk_size_fast_path_preserves_limits_and_pipeline) {
  TransportPair pair;
  pair.connect();
  auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    for (const std::string_view digits : {"f", "F", "0000000000000000000F"}) {
      chhttp::detail::ReadBuffer input;
      const std::string payload(15, 'a');
      input.append("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" +
                   std::string(digits) + ";x=1\r\n" + payload + "\r\n0\r\n\r\nnext");
      auto response = co_await chhttp::detail::read_response(pair.receiver, input, "GET", {});
      CHECK(response && response->body == payload && input.view() == "next");
    }
    // Repeated size lines may be shared only while all framing bytes
    // match. A different extension, a split payload or a failing limit
    // must leave the reader at the same boundary as individual chunks.
    const std::string head = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    const std::string run = "3;x=y\r\nabc\r\n3;x=y\r\ndef\r\n3;x=y\r\nghi\r\n";
    for (const std::string_view line : {"3", "003", "3;x=y"}) {
      chhttp::detail::ReadBuffer input;
      std::string wire = head;
      for (const std::string_view part : {"abc", "def", "ghi"})
        wire.append(line).append("\r\n").append(part).append("\r\n");
      input.append(wire + "0\r\nX-End: ok\r\n\r\nnext");
      auto result = co_await chhttp::detail::read_response(
          pair.receiver, input, "GET", {.max_body_size = 9});
      CHECK(result && result->body == "abcdefghi" && input.view() == "next");
      CHECK(result->headers.get("X-End") == "ok");
    }
    {
      chhttp::detail::ReadBuffer input;
      input.append(head + run + "3;x=z\r\njkl\r\n0\r\nX-End: ok\r\n\r\nnext");
      auto result = co_await chhttp::detail::read_response(
          pair.receiver, input, "GET", {.max_body_size = 12});
      CHECK(result && result->body == "abcdefghijkl" && input.view() == "next");
      CHECK(result->headers.get("X-End") == "ok");
    }
    {
      chhttp::detail::ReadBuffer input;
      input.append(head + run + "0\r\n\r\n");
      auto result = co_await chhttp::detail::read_response(
          pair.receiver, input, "GET", {.max_body_size = 8});
      CHECK(!result && result.error().code == chhttp::Error::body_too_large);
      CHECK(input.view() == "ghi\r\n0\r\n\r\n");
    }
    {
      chhttp::detail::ReadBuffer input;
      input.append(head + run + "3;x=y\r\njkl!!0\r\n\r\n");
      auto result = co_await chhttp::detail::read_response(pair.receiver, input, "GET", {});
      CHECK(!result && result.error().code == chhttp::Error::protocol);
      CHECK(input.view() == "!!0\r\n\r\n");
    }
    {
      chhttp::detail::ReadBuffer input;
      input.append(head + run + "3;x=y\r\nj");
      auto writing = pair.sender->write("kl\r\n0\r\n\r\n", std::chrono::seconds(5));
      auto result = co_await chhttp::detail::read_response(pair.receiver, input, "GET", {});
      CHECK(result && result->body == "abcdefghijkl" && input.empty());
      CHECK(!(co_await std::move(writing)));
    }
    for (const auto &size_line : {std::string("1;v=" + std::string(16380, 'x')),
                                std::string("1;v=" + std::string(16381, 'x')),
                                std::string(16383, '0') + "1",
                                std::string(16384, '0') + "1",
                                std::string("fffffffffffffffff"),
                                std::string("fffffffffffffffff;x=y"),
                                std::string(""), std::string(";x=y"),
                                std::string("1x;x=y"), std::string("0x1"),
                                std::string("-1"), std::string("+1"),
                                std::string(" 1"), std::string("1 ;x=y"),
                                std::string("1;"), std::string("1;bad\nvalue")}) {
      chhttp::detail::ReadBuffer buffer;
      buffer.append("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" +
                    size_line + "\r\nx\r\n0\r\nX-End: yes\r\n\r\nnext");
      auto response = co_await chhttp::detail::read_response(pair.receiver, buffer, "GET", {});
      if (size_line.size() == 16384) {
        CHECK(response && response->body == "x" && response->headers.get("X-End") == "yes");
        CHECK(buffer.view() == "next");
      } else {
        CHECK(!response && response.error().code == chhttp::Error::protocol);
      }
    }
  };
  run().get();
}

TEST(stress_shutdown_completion_does_not_lose_wakeups) {
  for (int round = 0; round < 32; ++round) {
    chhttp::ServerOptions options;
    options.shutdown_timeout = std::chrono::seconds(3);
    chhttp::Server server(options);
    server.get_async("/", [](const auto &, auto &response) -> chhttp::Task<void> {
      response.body = "ok";
      co_return;
    });
    CHECK(server.start("127.0.0.1", 0));
    chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
    CHECK(client.get("/"));
    // Race idle-session completion against stop's condition-variable wait.
    // There is no handler work to drain; a full grace-period wait is a bug.
    auto stopping = std::async(std::launch::async, [&] { server.stop(); });
    const bool prompt = stopping.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
    stopping.get();
    CHECK(prompt);
  }
}

TEST(buffered_http_headers_enforce_exact_limits_and_own_their_fields) {
  const std::string value(70 * 1024, 'x');
  for (bool request : {false, true}) {
    const std::string head = std::string(request ? "GET / HTTP/1.1\r\nHost: localhost\r\n"
                                               : "HTTP/1.1 204 No Content\r\n") +
                             "X-Large: " + value + "\r\n\r\n";
    for (bool valid : {false, true}) {
      chhttp::detail::ReadBuffer buffer;
      buffer.append_view(head);
      chhttp::detail::HttpReadOptions options;
      options.max_header_size = head.size() - (valid ? 0 : 1);
      if (request) {
        auto result = chhttp::detail::read_request_head({}, buffer, options).get();
        CHECK(static_cast<bool>(result) == valid);
        if (valid) CHECK(result->request.get_header("X-Large") == value && buffer.empty());
        else CHECK(result.error().code == chhttp::Error::protocol);
      } else {
        auto result = chhttp::detail::read_response({}, buffer, "GET", options).get();
        CHECK(static_cast<bool>(result) == valid);
        if (valid) CHECK(result->headers.get("X-Large") == value && buffer.empty());
        else CHECK(result.error().code == chhttp::Error::protocol);
      }
    }
  }
}

TEST(parsed_request_controls_preserve_duplicates_case_and_field_order) {
  // Each extension deliberately shares a length with a protocol control name.
  const std::string extensions =
      "Xxxx: extension\r\nXxxxxx: extension\r\nXxxxxxxxxx: extension\r\n"
      "Xxxxxxxxxxxxxx: extension\r\nXxxxxxxxxxxxxxxxx: extension\r\n";
  for (unsigned version : {10u, 11u}) {
    for (bool reversed : {false, true}) {
      for (bool duplicate : {false, true}) {
        for (bool close : {false, true}) {
          std::vector<std::string> fields{
              "hOsT: localhost\r\n", "cOnTeNt-LeNgTh: 4, 4\r\n",
              "CONTENT-LENGTH: 4\r\n", "eXpEcT: extension\r\n",
              "EXPECT: \t100-CoNtInUe, extension\t\r\n",
              "cOnNeCtIoN: upgrade, KEEP-ALIVE\r\n"};
          if (close) fields.push_back("CONNECTION: extension, cLoSe\r\n");
          if (reversed) std::reverse(fields.begin(), fields.end());
          std::string wire = "POST / HTTP/1." + std::to_string(version - 10) + "\r\n";
          for (const auto &field : fields) wire += field;
          wire += extensions + "\r\nbodyNEXT";
          chhttp::detail::ReadBuffer buffer;
          buffer.append(std::move(wire));
          auto parsed = chhttp::detail::read_request_head({}, buffer, {}, duplicate).get();
          CHECK(parsed);
          CHECK(parsed->request.keep_alive == !close);
          CHECK(parsed->body.content_length == 4 && !parsed->body.chunked);
          CHECK(parsed->body.expect_continue);
          CHECK(parsed->body.headers.size() == fields.size() + 5);
          CHECK(parsed->body.headers.get_all("Content-Length").size() == 2);
          CHECK(parsed->request.headers.size() == (duplicate ? fields.size() + 5 : 0));
          CHECK(buffer.view() == "bodyNEXT");
        }
      }
    }
  }
  for (const auto &fields : {
           std::string(""), std::string("Host: a\r\nhOsT: b\r\n"),
           std::string("Host: a,b\r\n"), std::string("Host:\r\n"),
           std::string("Host: a\r\nExpect: extension\r\n"),
           std::string("Host: a\r\nTransfer-Encoding: chunked\r\nContent-Length: 0\r\n"),
           std::string("Host: a\r\nContent-Length: 0\r\nTransfer-Encoding: chunked\r\n"),
           std::string("Host: a\r\nTransfer-Encoding: chunked\r\ntRaNsFeR-EnCoDiNg: chunked\r\n"),
           std::string("Host: a\r\nContent-Length: 4\r\nCONTENT-LENGTH: 5\r\n")}) {
    chhttp::detail::ReadBuffer buffer;
    buffer.append("POST / HTTP/1.1\r\n" + fields + "\r\n");
    auto parsed = chhttp::detail::read_request_head({}, buffer, {}).get();
    CHECK(!parsed && parsed.error().code == chhttp::Error::protocol);
  }
  chhttp::detail::ReadBuffer chunked;
  chunked.append("POST / HTTP/1.1\r\nhost: a\r\ntRaNsFeR-EnCoDiNg: ChUnKeD\r\n\r\n");
  auto parsed = chhttp::detail::read_request_head({}, chunked, {}).get();
  CHECK(parsed && parsed->body.chunked && !parsed->body.content_length);
}

TEST(parsed_response_controls_preserve_connection_tokens_and_host_scope) {
  for (unsigned version : {10u, 11u}) {
    for (const auto &connection : {std::string(""),
                                  std::string("Connection: extension\r\n"),
                                  std::string("CONNECTION: KeEp-AlIvE\r\n"),
                                  std::string("Connection: keep-alive\r\ncOnNeCtIoN: cLoSe\r\n"),
                                  std::string("Connection: close\r\ncOnNeCtIoN: keep-alive\r\n")}) {
      chhttp::detail::ReadBuffer buffer;
      buffer.append("HTTP/1." + std::to_string(version - 10) +
                    " 204 No Content\r\nHost:\r\nhOsT: a,b\r\n" + connection + "\r\nNEXT");
      auto parsed = chhttp::detail::read_response({}, buffer, "GET", {}).get();
      CHECK(parsed);
      CHECK(parsed->keep_alive ==
            (!chhttp::detail::has_token(parsed->headers, "Connection", "close") &&
             (version == 11 || chhttp::detail::has_token(parsed->headers, "Connection", "keep-alive"))));
      CHECK(parsed->headers.get_all("Host").size() == 2);
      CHECK(buffer.view() == "NEXT");
    }
  }
}

TEST(buffered_body_growth_preserves_fragmented_bytes_limits_and_pipeline) {
  TransportPair pair;
  pair.connect();
  auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    for (const std::size_t size : {65535u, 65536u, 65537u, 65600u, 65601u, 98304u,
                                   307200u, 524287u, 524288u, 524289u, 525312u}) {
      std::string payload(size, '\0');
      for (std::size_t i = 0; i < size; ++i) payload[i] = static_cast<char>(i);
      for (bool streaming : {false, true}) {
        for (bool request : {false, true}) {
          const std::string next = request ? "GET /next HTTP/1.1\r\nHost: a\r\n\r\n"
                                           : "HTTP/1.1 204 No Content\r\n\r\n";
          const std::string head = request ? "POST / HTTP/1.1\r\nHost: a\r\n"
                                           : "HTTP/1.1 200 OK\r\n";
          chhttp::detail::ReadBuffer buffer;
          // One body byte follows the head; the rest arrives via TCP. This
          // exercises growth independently of how the OS splits read blocks.
          buffer.append(head + "Content-Length: " + std::to_string(size) + "\r\n\r\n" + payload.substr(0, 1));
          auto writing = pair.sender->write(payload.substr(1) + next, std::chrono::seconds(5));
          chhttp::detail::HttpReadOptions options;
          options.max_body_size = size;
          std::string delivered;
          if (streaming) options.on_data = [&](std::string_view data) {
            delivered.append(data);
            return true;
          };
          std::uint64_t progress = 0;
          options.on_progress = [&](const chhttp::TransferProgress &value) {
            CHECK(value.transferred > progress && value.transferred <= size);
            CHECK(value.total == size);
            progress = value.transferred;
            return true;
          };
          std::string body;
          if (request) {
            auto result = co_await chhttp::detail::read_request(pair.receiver, buffer, options);
            CHECK(result);
            body = std::move(result->body);
          } else {
            auto result = co_await chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
            CHECK(result);
            body = std::move(result->body);
          }
          CHECK(progress == size);
          CHECK(streaming ? body.empty() && delivered == payload : body == payload);
          CHECK(!(co_await std::move(writing)));
          if (request) {
            auto result = co_await chhttp::detail::read_request_head(pair.receiver, buffer, {});
            CHECK(result && result->request.path == "/next");
          } else {
            auto result = co_await chhttp::detail::read_response(pair.receiver, buffer, "GET", {});
            CHECK(result && result->status == 204 && result->body.empty());
          }
          CHECK(buffer.empty());
        }
      }
    }
    for (bool cancelled : {false, true}) {
      chhttp::detail::ReadBuffer buffer;
      buffer.append("HTTP/1.1 200 OK\r\nContent-Length: 65537\r\n\r\nx");
      chhttp::detail::HttpReadOptions options;
      options.max_body_size = cancelled ? 65537 : 65536;
      options.cancelled = [cancelled] { return cancelled; };
      auto result = co_await chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
      CHECK(!result && result.error().code ==
            (cancelled ? chhttp::Error::cancelled : chhttp::Error::body_too_large));
      CHECK(buffer.view() == "x");
    }
  };
  run().get();
}

TEST(fully_buffered_body_preserves_progress_rejection_and_pipeline) {
  auto runtime = std::make_shared<chhttp::detail::Runtime>();
  auto connection = std::make_shared<chhttp::detail::Connection>(runtime);
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(runtime);
    for (bool awaited : {false, true}) {
      for (bool accept : {true, false}) {
        chhttp::detail::ReadBuffer buffer;
        buffer.append_view("HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nbodyNEXT");
        chhttp::detail::HttpReadOptions options;
        options.max_body_size = 4;
        unsigned delivered = 0;
        const auto consume = [&](std::string_view data) {
          CHECK(data == "body");
          ++delivered;
          return true;
        };
        if (awaited) {
          options.on_data_async = [&](std::string_view data) -> chhttp::Task<bool> {
            co_await chhttp::sleep_for(std::chrono::milliseconds(1));
            co_return consume(data);
          };
        } else {
          options.on_data = consume;
        }
        options.on_progress = [&](const chhttp::TransferProgress &progress) {
          CHECK(progress.total == 4 && progress.transferred == 4);
          return accept;
        };
        auto result = co_await chhttp::detail::read_response(connection, buffer, "GET", options);
        CHECK(delivered == 1);
        if (accept) {
          CHECK(result && result->body.empty() && buffer.view() == "NEXT");
        } else {
          CHECK(!result && result.error().message == "HTTP progress callback cancelled the transfer");
          CHECK(buffer.view() == "bodyNEXT");
        }
      }
    }
  };
  run().get();
}

TEST(ascii_case_comparison_preserves_all_byte_pairs) {
  const auto fold = [](unsigned char ch) {
    return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
  };
  for (unsigned left = 0; left < 256; ++left) {
    for (unsigned right = 0; right < 256; ++right) {
      const std::string lhs(1, static_cast<char>(left));
      const std::string rhs(1, static_cast<char>(right));
      const bool expected = fold(left) == fold(right);
      CHECK(chhttp::detail::iequals(lhs, rhs) == expected);
      CHECK(chhttp::detail::istarts_with(lhs + "tail", rhs) == expected);
    }
  }
  CHECK(chhttp::detail::iequals("", ""));
  CHECK(!chhttp::detail::iequals("a", "aa"));
  CHECK(!chhttp::detail::istarts_with("a", "aa"));
  CHECK(chhttp::detail::istarts_with("anything", ""));
}

TEST(websocket_forwarding_preserves_disconnected_and_throwing_channels) {
  chhttp::WebSocket disconnected(nullptr);
  auto closed = disconnected.read().get();
  CHECK(!closed && closed.error().code == chhttp::Error::websocket_closed);
  CHECK(!disconnected.send_text("test").get());
  CHECK(!disconnected.send_binary({}).get());

  struct Channel final : chhttp::WebSocket::Channel {
    chhttp::Task<chhttp::Result<chhttp::WebSocket::Message>> read() override {
      throw std::runtime_error("read");
    }
    chhttp::Task<bool> send(std::string, bool binary) override {
      throw std::runtime_error(binary ? "binary" : "text");
    }
    chhttp::Task<void> ping(std::string) override { co_return; }
    chhttp::Task<void> close(std::uint16_t, std::string) override { co_return; }
    bool open() const noexcept override { return true; }
    std::string subprotocol() const override { return {}; }
  };
  chhttp::WebSocket socket(std::make_shared<Channel>());
  const auto check_error = [](auto task, std::string_view expected) {
    try {
      (void)task.get();
    } catch (const std::runtime_error &error) {
      CHECK(error.what() == expected);
      return;
    }
    CHECK(false);
  };
  check_error(socket.read(), "read");
  check_error(socket.send_text("test"), "text");
  check_error(socket.send_binary({}), "binary");
}

TEST(websocket_mask_word_tails_and_unaligned_frames) {
  for (std::size_t length = 0; length < 272; ++length) {
    std::string payload(length, '\0');
    for (std::size_t i = 0; i < length; ++i)
      payload[i] = static_cast<char>(i * 31 + length);
    for (const auto mask : {std::array<unsigned char, 4>{0, 0, 0, 0},
                           std::array<unsigned char, 4>{0xff, 0x80, 1, 0x7f}}) {
      std::string frame(1, static_cast<char>(0x82));
      if (length < 126) frame.push_back(static_cast<char>(0x80 | length));
      else {
        frame.push_back(static_cast<char>(0xfe));
        frame.push_back(static_cast<char>(length >> 8));
        frame.push_back(static_cast<char>(length));
      }
      frame.append(reinterpret_cast<const char *>(mask.data()), mask.size());
      for (std::size_t i = 0; i < length; ++i)
        frame.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^ mask[i % 4]));
      // Two frames exercise both the initial alignment and a shifted cursor.
      chhttp::detail::ReadBuffer buffer;
      buffer.append_view(frame + frame);
      auto channel = chhttp::detail::make_websocket_channel(
          {}, std::move(buffer), false, {}, std::chrono::seconds(5));
      for (int i = 0; i < 2; ++i) {
        auto message = channel->read().get();
        CHECK(message && message->data == payload &&
              message->type == chhttp::WebSocket::MessageType::binary);
      }
      // Three coalesced fragments followed by an independent message.
      // Exercise both sides of the extended-length boundary.
      std::string sequence;
      for (unsigned tag : {0x02u, 0x00u, 0x80u, 0x82u}) {
        frame[0] = static_cast<char>(tag);
        sequence += frame;
      }
      chhttp::detail::ReadBuffer fragments;
      fragments.append_view(sequence);
      auto reader = chhttp::detail::make_websocket_channel(
          {}, std::move(fragments), false, {}, std::chrono::seconds(5));
      auto combined = reader->read().get();
      CHECK(combined && combined->data == payload + payload + payload);
      auto next = reader->read().get();
      CHECK(next && next->data == payload);
    }
  }
}

TEST(url_decode_preserves_binary_output_and_escape_errors) {
  constexpr char hex[] = "0123456789ABCDEF";
  std::string escaped = "prefix+";
  std::string expected = "prefix ";
  for (unsigned byte = 0; byte < 256; ++byte) {
    escaped += '%'; escaped += hex[byte >> 4]; escaped += hex[byte & 15];
    expected += static_cast<char>(byte);
  }
  escaped += "+tail%2b%2F";
  expected += " tail+/";
  CHECK(chhttp::url_decode(escaped, true).value() == expected);
  expected[6] = '+';
  expected[263] = '+';
  CHECK(chhttp::url_decode(escaped, false).value() == expected);
  for (const auto input : {"%", "%0", "ok%GG", "ok%0g", "ok%g0", "%00%", "%ff%1"}) {
    auto result = chhttp::url_decode(input, true);
    CHECK(!result && result.error().code == chhttp::Error::invalid_url);
  }
  for (unsigned byte = 0; byte < 256; ++byte) {
    const bool hex_digit = (byte >= '0' && byte <= '9') ||
        (byte >= 'a' && byte <= 'f') || (byte >= 'A' && byte <= 'F');
    for (unsigned position : {1, 2}) {
      std::string escape = "%00";
      escape[position] = static_cast<char>(byte);
      CHECK(static_cast<bool>(chhttp::url_decode(escape)) == hex_digit);
    }
  }
  CHECK(chhttp::url_decode(std::string("a\0b", 3), true).value() == std::string("a\0b", 3));
}

TEST(sse_format_preserves_multiline_binary_and_optional_fields) {
  CHECK(chhttp::format_sse({.data = "a\nb\n", .event = "update", .id = "42",
                           .retry = std::chrono::milliseconds(-1)}) ==
        "event: update\nid: 42\nretry: -1\ndata: a\ndata: b\ndata: \n\n");
  CHECK(chhttp::format_sse({.data = std::string("a\0b", 3)}) ==
        std::string("data: a\0b\n\n", 11));
  CHECK(chhttp::format_sse({.data = "", .retry = std::chrono::milliseconds(0)}) ==
        "retry: 0\ndata: \n\n");
  CHECK(chhttp::format_sse({.data = std::string(10000, '\n')}).size() == 70008);
}

TEST(stream_writer_forwarding_owns_data_and_preserves_task_errors) {
  struct Sink final : chhttp::StreamWriter::Sink {
    int failure = 0;
    std::string received;
    chhttp::Task<bool> store(std::string data) {
      if (failure == 2) throw std::runtime_error("sink failure");
      co_await chhttp::sleep_for(std::chrono::milliseconds(1));
      received = std::move(data);
      co_return true;
    }
    chhttp::Task<bool> write(std::string data) override {
      if (failure == 1) throw std::runtime_error("sink failure");
      return store(std::move(data));
    }
    chhttp::Task<bool> flush() override { return write(""); }
    bool open() const noexcept override { return true; }
  };
  chhttp::StreamWriter empty;
  CHECK(!empty.write("x").get());
  CHECK(!empty.flush().get());
  auto sink = std::make_shared<Sink>();
  chhttp::StreamWriter writer(sink);
  for (bool bytes : {false, true}) {
    std::string data(1024, 'x');
    auto task = bytes ? writer.write(std::as_bytes(std::span(data))) : writer.write(data);
    data.assign(1024, 'y');
    CHECK(task.get());
    CHECK(sink->received == std::string(1024, 'x'));
  }
  chhttp::SseWriter sse(writer);
  chhttp::SseEvent event{.data = std::string(256, 'x') + "\na", .id = "42"};
  const auto expected = chhttp::format_sse(event);
  auto sending = sse.send(event);
  event = {};
  CHECK(sending.get() && sink->received == expected);
  CHECK(writer.flush().get());
  for (int failure : {1, 2}) {
    sink->failure = failure;
    // Calling the API must return a task even for a synchronous sink error.
    const auto check_failure = [](chhttp::Task<bool> task) {
      bool caught = false;
      try { (void)task.get(); }
      catch (const std::runtime_error &error) { caught = std::string_view(error.what()) == "sink failure"; }
      CHECK(caught);
    };
    check_failure(writer.flush());
    check_failure(writer.write("x"));
    check_failure(sse.send(event));
    check_failure(sse.data("x"));
  }
}

TEST(header_value_vector_validation_checks_all_bytes_and_tails) {
  for (unsigned byte = 0; byte < 256; ++byte) {
    for (std::size_t length : {1, 15, 16, 17, 31, 32, 33, 127, 128, 129}) {
      for (std::size_t position : {std::size_t(0), length / 2, length - 1}) {
        std::string value(length, 'x');
        value[position] = static_cast<char>(byte);
        const bool valid = byte == '\t' || (byte >= 0x20 && byte != 0x7f);
        CHECK(chhttp::detail::valid_header_value(value) == valid);
      }
    }
  }
  CHECK(chhttp::detail::valid_header_value(""));
}

TEST(sse_word_scanner_preserves_delimiters_limits_and_fragments) {
  // A bare data field adds an empty line, and only one leading space
  // after the colon is optional. Similar field names stay unrecognized.
  for (const std::string ending : {"\n", "\r", "\r\n"}) {
    const auto wire = "data" + ending + "database: ignored" + ending +
                      "data:  a:b" + ending + "data:" + ending + ending;
    for (std::size_t split = 0; split <= wire.size(); ++split) {
      chhttp::SseParser fields({.max_event_size = 7});
      unsigned received = 0;
      fields.on_message([&](const auto &event) {
        CHECK(event.data == "\n a:b\n");
        ++received;
      });
      CHECK(!fields.feed(std::string_view(wire).substr(0, split)));
      CHECK(!fields.feed(std::string_view(wire).substr(split)));
      CHECK(!fields.finish() && received == 1);
    }
  }
  for (const std::string ending : {"\n", "\r", "\r\n"}) {
    for (std::size_t length : {0, 1, 2, 3, 7, 8, 9, 120, 121, 122, 123, 127, 128, 129, 255, 256, 4096}) {
      const std::string payload(length, 'x');
      const std::string wire = "data: " + payload + ending + ending;
      for (std::size_t split : {1, 31, 127, 128, 129, 8192}) {
        chhttp::SseParser parser({.max_line_size = length + 6});
        unsigned count = 0;
        parser.on_message([&](const auto &event) { CHECK(event.data == payload); ++count; });
        for (std::size_t offset = 0; offset < wire.size(); offset += split)
          CHECK(!parser.feed(std::string_view(wire).substr(offset, split)));
        CHECK(!parser.finish() && count == 1);
        chhttp::SseParser limited({.max_line_size = length + 5});
        CHECK(limited.feed(wire).code == chhttp::Error::body_too_large);
      }
    }
  }
  chhttp::SseParser parser;
  unsigned count = 0;
  parser.on_message([&](const auto &event) { CHECK(event.data == "x"); ++count; });
  std::string batch;
  for (unsigned i = 0; i < 10000; ++i) batch += "data: x\r\r";
  CHECK(!parser.feed(batch) && count == 10000);
  for (unsigned byte = 0; byte < 256; ++byte) {
    if (byte == '\r' || byte == '\n') continue;
    const std::string payload(40, static_cast<char>(byte));
    const std::string wire = "data: " + payload + "\r\n\r\n";
    for (std::size_t alignment = 0; alignment < 8; ++alignment) {
      const std::string storage = std::string(alignment, 'x') + wire;
      chhttp::SseParser binary;
      unsigned received = 0;
      binary.on_message([&](const auto &event) { CHECK(event.data == payload); ++received; });
      CHECK(!binary.feed(std::string_view(storage).substr(alignment)));
      CHECK(!binary.finish() && received == 1);
    }
  }
  chhttp::SseParser reentrant({.max_line_size = 8});
  unsigned callbacks = 0;
  reentrant.on_message([&](const auto &) {
    ++callbacks;
    CHECK(reentrant.feed("123456789").code == chhttp::Error::body_too_large);
  });
  CHECK(!reentrant.feed("data: x\n\n") && callbacks == 1);
  CHECK(!reentrant.feed(":ok\n"));
}

TEST(multipart_preallocation_preserves_escaping_headers_and_binary_content) {
  chhttp::MultipartForm form{
      {.name = "a\r\n\"\\b", .filename = "file\"\\.bin", .content_type = "application/octet-stream",
       .content = std::string(256 * 1024, '\0')},
      {.name = "empty", .content = ""}};
  for (std::size_t i = 0; i < form[0].content.size(); ++i)
    form[0].content[i] = static_cast<char>(i % 251);
  form[0].headers.add("X-Valid", "retained");
  form[0].headers.add("Bad Name", "omitted");
  form[0].headers.add("X-Bad", "bad\r\nvalue");
  form[0].headers.add("content-type", "ignored/type");
  form[0].headers.add("Content-Disposition", "ignored");
  auto [type, wire] = chhttp::make_multipart(form, "boundary-test");
  CHECK(type == "multipart/form-data; boundary=boundary-test");
  CHECK(wire.find("omitted") == std::string::npos && wire.find("ignored") == std::string::npos);
  auto parsed = chhttp::parse_multipart(wire, type);
  CHECK(parsed && parsed->size() == 2);
  CHECK((*parsed)[0].name == "a\"\\b" && (*parsed)[0].filename == form[0].filename);
  CHECK((*parsed)[0].content == form[0].content);
  CHECK((*parsed)[0].content_type == form[0].content_type);
  CHECK((*parsed)[0].headers.get("X-Valid") == "retained");
  CHECK((*parsed)[1].name == "empty" && (*parsed)[1].content.empty());
  CHECK(chhttp::make_multipart({}, "boundary-test").second == "--boundary-test--\r\n");
}

TEST(base64_bulk_encoding_matches_independent_quartets_at_every_split) {
  constexpr std::string_view alphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string input(199, '\0');
  for (std::size_t i = 0; i < input.size(); ++i)
    input[i] = static_cast<char>(i * 73 + 29);
  for (std::size_t size : {47u, 48u, 49u, 50u, 51u, 65u, 66u, 67u, 93u, 95u,
                           96u, 97u, 113u, 114u, 115u, 127u, 197u, 198u, 199u}) {
    std::string expected;
    for (std::size_t i = 0; i < size; i += 3) {
      unsigned bits = static_cast<unsigned char>(input[i]) << 16;
      if (i + 1 < size) bits |= static_cast<unsigned char>(input[i + 1]) << 8;
      if (i + 2 < size) bits |= static_cast<unsigned char>(input[i + 2]);
      expected.push_back(alphabet[bits >> 18]);
      expected.push_back(alphabet[(bits >> 12) & 63]);
      expected.push_back(i + 1 < size ? alphabet[(bits >> 6) & 63] : '=');
      expected.push_back(i + 2 < size ? alphabet[bits & 63] : '=');
    }
    const auto value = std::string_view(input).substr(0, size);
    CHECK(chhttp::detail::base64_encode(value) == expected);
    const auto decoded = chhttp::detail::base64_decode(expected);
    CHECK(decoded && *decoded == value);
    const auto bytes = std::as_bytes(std::span(value));
    // Exercise every carry length before a short update, then consume the
    // remainder to check that the next update sees the correct saved bytes.
    for (std::size_t prefix = 0; prefix < 3; ++prefix) {
      for (std::size_t length = 0; length <= 7; ++length) {
        chhttp::Base64Encoder encoder;
        CHECK(encoder.update(bytes.first(prefix)).empty());
        auto encoded = encoder.update(bytes.subspan(prefix, length));
        CHECK(encoded.size() == (prefix + length) / 3 * 4);
        CHECK(encoder.update({}).empty());
        encoded += encoder.update(bytes.subspan(prefix + length));
        encoded += encoder.finish();
        CHECK(encoded == expected);
      }
    }
    for (std::size_t split = 0; split <= size; ++split) {
      chhttp::Base64Encoder encoder;
      auto encoded = encoder.update(bytes.first(split));
      encoded += encoder.update(bytes.subspan(split));
      encoded += encoder.finish();
      CHECK(encoded == expected);
    }
  }
}

TEST(base64_bulk_decode_preserves_invalid_and_padded_quartets) {
  const std::string binary(150, static_cast<char>(0xfe));
  const auto encoded = chhttp::detail::base64_encode(binary);
  for (std::size_t i = 0; i < encoded.size(); ++i) {
    for (const char invalid : {char{0}, '#', static_cast<char>(0xff), '='}) {
      auto input = encoded;
      input[i] = invalid;
      const auto decoded = chhttp::detail::base64_decode(input);
      if (invalid == '=' && i + 1 == encoded.size()) {
        CHECK(decoded && *decoded == binary.substr(0, binary.size() - 1));
      } else {
        CHECK(!decoded && decoded.error().code == chhttp::Error::protocol);
      }
    }
  }
  // The first invalid character or misplaced pad determines the diagnostic,
  // including when the bad quartet falls in an overlapping final block.
  for (const auto prefix_size : {0u, 64u, 84u, 88u, 120u, 148u}) {
    const std::string prefix(prefix_size, 'A');
    for (const auto &[suffix, reason] : {
             std::pair{"A?=A", "Invalid Base64 character"},
             std::pair{"A=??", "Invalid Base64 padding"},
             std::pair{"AA=A", "Invalid Base64 character"},
             std::pair{"AA==AAAA", "Invalid Base64 padding"}}) {
      const auto decoded = chhttp::detail::base64_decode(prefix + suffix);
      CHECK(!decoded && decoded.error().message == reason);
    }
  }
  for (std::size_t size = 88; size <= binary.size(); ++size) {
    const auto input = std::string_view(binary).substr(0, size);
    auto decoded = chhttp::detail::base64_decode(chhttp::detail::base64_encode(input));
    CHECK(decoded && *decoded == input);
  }
}

TEST(query_escape_positions_survive_invalid_and_empty_fields) {
  const chhttp::Params expected{{"a", "x"}, {"b y", "z"}, {"c", " k/+"},
                                {"j+", ""}, {" k/", " /"}, {"", "+"}, {"a", "2"}};
  CHECK(chhttp::parse_query("?a=x&&b+y=z&bad%xx=+&c=+k%2F%2B&j%2B&+k%2F=+%2F"
                            "&drop=bad%&=%2B&&a=2") == expected);
  for (const auto &sample : {std::string("x=1&&x=2&a=b=c&="),
                             std::string("x=1&bad%&x=%32&a=b%3Dc&=")}) {
    const chhttp::Params fields{{"x", "1"}, {"x", "2"}, {"a", "b=c"}, {"", ""}};
    for (const std::size_t length : {31u, 32u, 33u})
      CHECK(chhttp::parse_query(sample + std::string(length - sample.size(), '&')) == fields);
  }
}

TEST(multipart_metadata_retains_quoted_delimiters_and_owned_events) {
  const std::string type = R"(multipart/form-data; x="a;b"; boundary=xyz)";
  const std::string disposition = R"(form-data; name="old"; name="a;\"b"; filename="x\\y"; extra=";")";
  std::string wire = "--xyz\r\nContent-Disposition: " + disposition +
                     "\r\nContent-Type: text/plain\r\n\r\npayload\r\n--xyz--\r\n";
  auto buffered = chhttp::parse_multipart(wire, type);
  CHECK(buffered && buffered->size() == 1);
  chhttp::MultipartParser parser(type);
  auto events = parser.feed(wire);
  CHECK(events && events->size() == 3 && parser.finish());
  wire.clear();
  for (const auto *part : {&buffered->front(), &events->front().part, &events->back().part}) {
    CHECK(part->name == "a;\"b" && part->filename == "x\\y");
    CHECK(part->content_type == "text/plain");
    CHECK(part->headers.get("Content-Disposition") == disposition);
  }
  CHECK((*events)[1].data == "payload");
}

TEST(json_string_mixed_escape_groups_and_tails) {
  auto sink = std::make_shared<MultipartCaptureSink>();
  chhttp::StreamWriter writer(sink);
  chhttp::JsonStreamWriter json(writer);
  for (unsigned mask = 0; mask < 16; ++mask) {
    for (unsigned tail = 0; tail <= 8; ++tail) {
      std::string input, expected = "\"";
      for (unsigned i = 0; i < 4; ++i) {
        const bool escape = (mask & (1u << i)) != 0;
        input += escape ? "\n" : "x";
        expected += escape ? "\\n" : "x";
      }
      input += "a\"\\\t";
      expected += "a\\\"\\\\\\t";
      input.append(tail, 'q');
      expected.append(tail, 'q');
      sink->bytes.clear();
      CHECK(json.string(input).get());
      CHECK(sink->bytes == expected + '"');
      input.push_back('\x01');
      input += "abcdefgh";
      expected += "\\u0001abcdefgh\"";
      sink->bytes.clear();
      CHECK(json.string(input).get());
      CHECK(sink->bytes == expected);
    }
  }
}

TEST(json_string_escapes_all_bytes_across_writer_blocks) {
  auto sink = std::make_shared<MultipartCaptureSink>();
  chhttp::StreamWriter writer(sink);
  chhttp::JsonStreamWriter json(writer);
  const std::string prefix(16383, 'a');
  std::string input = prefix;
  std::string expected = "\"" + prefix;
  constexpr char hex[] = "0123456789abcdef";
  for (unsigned ch = 0; ch < 256; ++ch) {
    input.push_back(static_cast<char>(ch));
    switch (ch) {
    case '"': expected += "\\\""; break;
    case '\\': expected += "\\\\"; break;
    case '\b': expected += "\\b"; break;
    case '\f': expected += "\\f"; break;
    case '\n': expected += "\\n"; break;
    case '\r': expected += "\\r"; break;
    case '\t': expected += "\\t"; break;
    default:
      if (ch < 32) {
        expected += "\\u00";
        expected += hex[ch >> 4];
        expected += hex[ch & 15];
      } else {
        expected += static_cast<char>(ch);
      }
    }
  }
  CHECK(json.string(input).get());
  CHECK(sink->bytes == expected + '"');
}

TEST(greedy_route_captures_preserve_component_and_embedded_suffixes) {
  chhttp::Server server;
  server.get("/files/{dir}/{stem}.{ext}", [](const auto &req, auto &res) {
    res.body = req.path_params.at("dir") + ":" + req.path_params.at("stem") +
               ":" + req.path_params.at("ext");
  });
  server.get("/pair/{a}{b}", [](const auto &req, auto &res) {
    res.body = req.path_params.at("a") + ":" + req.path_params.at("b");
  });
  server.get("/reports/{name}.csv", [](const auto &req, auto &res) {
    res.body = req.path_params.at("name");
  });
  server.get("/archive/{dir}/v1.0/*/report+{ext}", [](const auto &req, auto &res) {
    res.body = req.path_params.at("dir") + ":" + req.path_params.at("wildcard") +
               ":" + req.path_params.at("ext");
  });
  const auto mark = [](std::string tag) {
    return [tag = std::move(tag)](const auto &, auto &res) { res.headers.set("X-Route", tag); };
  };
  server.head("/choose/{name}.one", mark("head"));
  server.get("/choose/{name}.two", mark("get"));
  server.head("/choose/literal", mark("literal"));
  server.get("/choose/*", mark("wildcard"));
  server.head("/choose/{name}", mark("late"));
  CHECK(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  CHECK(client.get("/files/d/name.part.txt")->body == "d:name.part:txt");
  CHECK(client.get("/files/d/name.")->status == 404);
  CHECK(client.get("/files/d/a/b.txt")->status == 404);
  CHECK(client.get("/pair/abc")->body == "ab:c");
  CHECK(client.get("/pair/a")->status == 404);
  CHECK(client.get("/reports/a.csv.csv")->body == "a.csv");
  CHECK(client.get("/reports/.csv")->status == 404);
  CHECK(client.get("/reports/a/b.csv")->status == 404);
  CHECK(client.get("/archive/d/v1.0/a/b/report+csv")->body == "d:a/b:csv");
  CHECK(client.get("/archive/d/v1x0/a/b/report+csv")->status == 404);
  CHECK(client.head("/choose/a.one")->headers.get("X-Route") == "head");
  CHECK(client.head("/choose/a.two")->headers.get("X-Route") == "get");
  CHECK(client.head("/choose/literal")->headers.get("X-Route") == "literal");
  CHECK(client.head("/choose/a")->headers.get("X-Route") == "wildcard");
}

TEST(websocket_utf8_boundaries_in_fragmented_messages) {
  const auto read = [](const std::string &wire) {
    chhttp::detail::ReadBuffer buffer;
    buffer.append_view(wire);
    auto channel = chhttp::detail::make_websocket_channel(
        {}, std::move(buffer), false, {}, std::chrono::seconds(5));
    return channel->read().get();
  };
  const std::string_view valid[] = {"\x7f", "\xc2\x80", "\xdf\xbf", "\xe0\xa0\x80",
      "\xed\x9f\xbf", "\xee\x80\x80", "\xf0\x90\x80\x80", "\xf4\x8f\xbf\xbf"};
  const std::string_view invalid[] = {"\x80", "\xc0\xbf", "\xc1\xbf", "\xe0\x9f\xbf",
      "\xed\xa0\x80", "\xf0\x8f\xbf\xbf", "\xf4\x90\x80\x80", "\xf5\x80\x80\x80",
      "\xe2", "\xe2\x82", "\xf0\x90\x80", "\xf0\x90x\x80"};
  for (const auto codepoint : valid) {
    if (codepoint.size() == 1) continue;
    std::string text;
    for (unsigned lane = 0; lane < 24; ++lane) text += codepoint;
    auto decoded = read(masked_websocket_frame(0x81, text));
    CHECK(decoded && decoded->data == text);
    for (std::size_t offset = 0; offset < text.size(); offset += codepoint.size()) {
      auto damaged = text;
      damaged[offset + 1] = 'x';
      CHECK(!read(masked_websocket_frame(0x81, damaged)));
      for (const auto bad : invalid) {
        if (bad.size() != codepoint.size()) continue;
        damaged.replace(offset, bad.size(), bad);
        CHECK(!read(masked_websocket_frame(0x81, damaged)));
      }
    }
  }
  // Shift each sequence across the vector boundary inside non-uniform text.
  for (std::size_t offset = 0; offset < 16; ++offset) {
    const auto prefix = std::string("x\xc2\xa2") + std::string(offset, 'q');
    const std::string suffix = "z\xe4\xb8\xad" + std::string(16, 'r');
    for (const auto codepoint : valid) {
      const auto text = prefix + std::string(codepoint) + suffix;
      auto message = read(masked_websocket_frame(0x81, text));
      CHECK(message && message->data == text);
    }
    for (const auto bad : invalid) {
      const auto text = prefix + std::string(bad) + suffix;
      auto message = read(masked_websocket_frame(0x81, text));
      CHECK(!message && message.error().code == chhttp::Error::protocol);
    }
  }
  for (bool expect_valid : {false, true}) {
    const std::span<const std::string_view> sequences = expect_valid
        ? std::span<const std::string_view>(valid) : std::span<const std::string_view>(invalid);
    for (const auto sequence : sequences) {
      for (std::size_t prefix = 0; prefix <= 64; ++prefix) {
        const auto input = std::string(prefix, 'a') + std::string(sequence);
        for (std::size_t split = prefix; split <= input.size(); ++split) {
          const auto wire = masked_websocket_frame(0x01, input.substr(0, split)) +
                            masked_websocket_frame(0x00, "") +
                            masked_websocket_frame(0x80, input.substr(split));
          auto message = read(wire);
          if (expect_valid) {
            CHECK(message && message->data == input &&
                  message->type == chhttp::WebSocket::MessageType::text);
          } else {
            CHECK(!message && message.error().code == chhttp::Error::protocol);
          }
        }
      }
    }
  }
}

TEST(websocket_client_appends_unmasked_fragments_across_control_messages) {
  // Split a UTF-8 code point across frames and deliver a pong between them.
  constexpr std::string_view wire =
      "\x01\x02" "a\xe2"
      "\x8a\x01" "p"
      "\x80\x03" "\x82\xac" "b";
  chhttp::detail::ReadBuffer buffer;
  buffer.append_view(wire);
  auto runtime = std::make_shared<chhttp::detail::Runtime>();
  auto connection = std::make_shared<chhttp::detail::Connection>(runtime);
  auto channel = chhttp::detail::make_websocket_channel(
      connection, std::move(buffer), true, {}, std::chrono::seconds(5));
  auto pong = channel->read().get();
  CHECK(pong && pong->type == chhttp::WebSocket::MessageType::pong && pong->data == "p");
  auto text = channel->read().get();
  CHECK(text && text->type == chhttp::WebSocket::MessageType::text &&
        text->data == "a\xe2\x82\xac" "b");
}
