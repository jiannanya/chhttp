namespace tcp_io = chtcp::detail::io;

// Exercise transport fallback paths with bounded socket buffers
// on all platforms. Peers deliberately do not read until a write is pending.
struct TransportPair {
  std::shared_ptr<chhttp::detail::Runtime> runtime =
      std::make_shared<chhttp::detail::Runtime>();
  std::shared_ptr<chhttp::detail::Listener> listener;
  std::shared_ptr<chhttp::detail::Connection> sender;
  std::shared_ptr<chhttp::detail::Connection> receiver;

  std::shared_ptr<chhttp::detail::Runtime> peer_runtime;

  void connect(bool separate_loops = false) {
    if (separate_loops) peer_runtime = std::make_shared<chhttp::detail::Runtime>();
    std::promise<std::shared_ptr<chhttp::detail::Connection>> accepted;
    auto created = chhttp::detail::Listener::create(
        peer_runtime ? peer_runtime : runtime, "127.0.0.1", 0, 16,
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
    CHECK(tcp_io::send_buffer_size(tcp_io::handle(&sender->tcp_), &size) == 0);
    size = 4096;
    CHECK(tcp_io::recv_buffer_size(tcp_io::handle(&receiver->tcp_), &size) == 0);
  }

  ~TransportPair() {
    if (sender) sender->close();
    if (receiver) receiver->close();
    if (listener) listener->close();
    runtime->stop();
    if (peer_runtime) peer_runtime->stop();
  }
};

TEST(blocking_void_task_get_observes_completion_and_rethrows_after_handoff) {
  const auto work = [](std::shared_ptr<HandoffGate> gate, int &value, bool fail)
      -> chhttp::Task<void> {
    co_await HandoffGateAwaiter{gate};
    value = 42;
    if (fail) throw std::runtime_error("worker failure");
  };
  for (int i = 0; i < 64; ++i) {
    const bool fail = i % 2 != 0;
    auto gate = std::make_shared<HandoffGate>();
    int observed = 0;
    auto task = work(gate, observed, fail);
    std::jthread producer([gate] { gate->open(); });
    bool caught = false;
    try {
      task.get();
    } catch (const std::runtime_error &error) {
      caught = std::string_view(error.what()) == "worker failure";
    }
    CHECK(observed == 42 && caught == fail);
  }
}

TEST(connect_cancellation_before_and_after_start_preserves_loop_lifetime) {
  using chhttp::detail::Connection;
  auto runtime = std::make_shared<chhttp::detail::Runtime>();
  auto listener = chhttp::detail::Listener::create(
      runtime, "127.0.0.1", 0, 16, [](auto connection) { connection->close(); }, false);
  CHECK(listener);
  auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(runtime);
    for (const auto *host : {"127.0.0.1", "::1", "localhost"}) {
      for (bool immediate : {true, false}) {
        std::shared_ptr<Connection> current;
        auto connecting = Connection::connect(
            runtime, host, (*listener)->port(), std::chrono::seconds(5), [&](const auto &connection) {
              current = connection;
              if (immediate) current->close();
            });
        CHECK(current);
        if (!immediate) {
          // Platforms without IPv6 can reject the connect immediately.
          if (connecting.ready()) {
            auto result = co_await std::move(connecting);
            CHECK(!result && result.error().code == chhttp::Error::connect);
            continue;
          }
          current->close();
        }
        auto result = co_await std::move(connecting);
        CHECK(!result && result.error().code == chhttp::Error::cancelled);
        CHECK(!current->open());
      }
    }
  };
  run().get();
  (*listener)->close();
  runtime->stop();
}

#ifdef CHHTTP_HAS_COMPRESSION
TEST(compressed_responses_keep_the_encoded_bytes_for_writes_and_loggers) {
  const std::string small_body(1024, 'a');
  std::string large(256 * 1024, 'b');
  for (std::size_t i = 0; i < large.size(); ++i)
    large[i] = static_cast<char>((i * 7 + i / 41) % 251);
  for (bool log : {false, true}) {
    std::atomic<int> verified{};
    chhttp::Server server({.compression_threshold = 0});
    server.get("/", [&](const auto &request, auto &response) {
      response.body = request.headers.contains("X-Large") ? large : small_body;
    });
    if (log) {
      server.set_logger([&](const auto &request, const auto &response) {
        auto decoded = chhttp::detail::decompress(
            response.body, response.headers.get("Content-Encoding"), large.size());
        if (decoded && *decoded == (request.headers.contains("X-Large") ? large : small_body))
          ++verified;
      });
    }
    CHECK(server.start("127.0.0.1", 0));
    chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()),
                          {.auto_decompress = false});
    for (const auto *coding : {"gzip", "deflate", "zstd", "br"}) {
      for (bool use_large : {false, true}) {
        chhttp::Headers headers{{"Accept-Encoding", coding}};
        if (use_large) headers.set("X-Large", "yes");
        auto wire = client.get("/", std::move(headers));
        auto expected = chhttp::detail::compress(use_large ? large : small_body, coding);
        CHECK(wire && expected && wire->body == *expected);
        CHECK(wire->headers.get("Content-Encoding") == coding);
        CHECK(wire->headers.get("Content-Length") == std::to_string(expected->size()));
      }
    }
    server.stop();
    CHECK(verified == (log ? 8 : 0));
  }
}

TEST(direct_encoded_responses_preserve_the_pipeline_and_rejected_wire_bytes) {
  using namespace chhttp::detail;
  TransportPair pair;
  pair.connect();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await resume_on(pair.runtime);
    const std::string next = "HTTP/1.1 204 No Content\r\n\r\n";
    const auto send = [&](std::string_view bytes) {
      CHECK(pair.receiver->pending_read_);
      pair.receiver->finish_read(Connection::ReadChunk::copy_of(bytes));
    };
    HttpReadLimits limits;
    limits.auto_decompress = true;
    for (const std::string coding : {"gzip", "zstd"}) {
      const std::string text(81000, 'a');
      auto encoded = compress(text, coding);
      CHECK(encoded);
      const std::string head = "HTTP/1.1 200 OK\r\nContent-Encoding: " + coding +
          "\r\nContent-Length: " + std::to_string(encoded->size()) + "\r\n\r\n";
      for (const bool awaited : {false, true}) {
        for (const bool reject : {false, true}) {
          ReadBuffer input;
          HttpReadOptions options{.limits = limits};
          std::string output;
          auto consume = [&](std::string_view part) {
            output.append(part);
            return !reject;
          };
          if (awaited) {
            options.on_data = [&](std::string_view part) -> chhttp::Task<bool> {
              co_await chhttp::sleep_for(std::chrono::milliseconds(1));
              co_return consume(part);
            };
          } else options.on_data = consume;
          auto response = read_response(pair.receiver, input, "GET", options);
          send(head + *encoded + next);
          auto result = co_await std::move(response);
          if (reject) {
            CHECK(!result && result.error().code == chhttp::Error::cancelled);
            CHECK(input.view() == *encoded + next);
          } else {
            CHECK(result && result->body.empty() && output == text && input.view() == next);
          }
        }
      }
      ReadBuffer input;
      HttpReadOptions options{.limits = limits};
      auto response = read_response(pair.receiver, input, "GET", options);
      send(head + encoded->substr(0, 3));
      CHECK(!response.ready());
      send(encoded->substr(3) + next);
      auto result = co_await std::move(response);
      CHECK(result && result->body == text && input.view() == next);
    }

    // Many small chunks can finish without producing any data. A later
    // callback may suspend on a different loop and still borrow its bytes.
    auto other = std::make_shared<Runtime>();
    std::mt19937 random(36);
    std::string text(8193, '\0');
    for (auto &byte : text) byte = static_cast<char>(random());
    auto encoded = compress(text, "zstd");
    CHECK(encoded);
    ReadBuffer input;
    input.append_view("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n"
                      "Content-Encoding: zstd\r\n\r\n");
    std::string_view bytes = *encoded;
    while (!bytes.empty()) {
      const auto part = bytes.substr(0, 256);
      char digits[16];
      const auto end = std::to_chars(digits, digits + sizeof(digits), part.size(), 16).ptr;
      input.append_view({digits, static_cast<std::size_t>(end - digits)});
      input.append_view("\r\n");
      input.append_view(part);
      input.append_view("\r\n");
      bytes.remove_prefix(part.size());
    }
    input.append_view("0\r\n\r\n" + next);
    std::string received;
    HttpReadOptions options{.limits = limits};
    options.on_data = [&](std::string_view part) -> chhttp::Task<bool> {
      co_await resume_on(other);
      received.append(part);
      co_return true;
    };
    auto response = co_await read_response(pair.receiver, input, "GET", options);
    CHECK(response && response->body.empty() && received == text && input.view() == next);
    CHECK(pair.runtime->on_loop_thread());
    other->stop();
  };
  run().get();
}

TEST(decoded_blocks_keep_callback_boundaries_across_await_and_truncation) {
  auto runtime = std::make_shared<chhttp::detail::Runtime>();
  auto connection = std::make_shared<chhttp::detail::Connection>(runtime);
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(runtime);
    for (const std::string coding : {"gzip", "deflate", "br", "zstd"}) {
      for (const auto size : {64u, 512u, 513u, 4096u, 4097u, 6144u, 32768u, 65537u}) {
        std::string text(size, 'a');
        for (std::size_t i = 0; i < size; ++i)
          text[i] = static_cast<char>('a' + (i + i / 997) % 24);
        auto encoded = chhttp::detail::compress(text, coding);
        CHECK(encoded);
        for (bool truncated : {false, true}) {
          if (truncated) encoded->pop_back();
          const auto wire = "HTTP/1.1 200 OK\r\nContent-Encoding: " + coding +
              "\r\nContent-Length: " + std::to_string(encoded->size()) + "\r\n\r\n" + *encoded;
          std::vector<std::size_t> reference;
          for (bool awaited : {false, true}) {
            chhttp::detail::ReadBuffer input;
            input.append_view(wire);
            chhttp::detail::HttpReadLimits read_limits;
            chhttp::detail::HttpReadOptions options{.limits = read_limits};
            read_limits.auto_decompress = true;
            std::vector<std::size_t> blocks;
            std::size_t offset = 0;
            const auto append = [&](std::string_view part) {
              CHECK(part.size() <= 32 * 1024);
              CHECK(std::string_view(text).substr(offset, part.size()) == part);
              offset += part.size();
              blocks.push_back(part.size());
              return true;
            };
            if (awaited) {
              options.on_data = [&](std::string_view part) -> chhttp::Task<bool> {
                if (!truncated && (size == 64 || size == 4096 || size == 65537))
                  co_await chhttp::sleep_for(std::chrono::milliseconds(1));
                co_return append(part);
              };
            } else {
              options.on_data = append;
            }
            auto response = co_await chhttp::detail::read_response(connection, input, "GET", options);
            if (truncated) CHECK(!response && response.error().code == chhttp::Error::compression);
            else CHECK(response && offset == size);
            if (awaited) CHECK(blocks == reference);
            else reference = std::move(blocks);
          }
        }
      }
    }
  };
  run().get();
}
#endif

TEST(response_storage_reuse_preserves_replay_progress_and_pipeline) {
  TransportPair pair;
  pair.connect();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    const std::string content(4096, 'r');
    const auto head = [&](int status) {
      return "HTTP/1.1 " + std::to_string(status) + " Status\r\nContent-Length: 4096\r\n\r\n";
    };
    for (int status : {200, 201, 301, 302, 303, 307, 308, 400, 401, 413, 500}) {
      std::string upload(content.size(), 'u');
      chhttp::detail::ReadBuffer buffer;
      buffer.append("HTTP/1.1 100 Continue\r\n\r\n" + head(status) + content + "next");
      chhttp::detail::HttpReadOptions options;
      chhttp::RequestOptions request;
      request.on_response_head = [&](const chhttp::ResponseHead &head) {
        return head.status == status && upload == std::string(content.size(), 'u');
      };
      chhttp::detail::ResponseDelivery delivery{&request.on_response_head};
      options.delivery = &delivery;
      auto response = co_await chhttp::detail::read_response(
          pair.receiver, buffer, "POST", options, &upload);
      CHECK(response && response->body == content && buffer.view() == "next");
      CHECK(delivery.started && delivery.head_accepted);
      if (status < 300 || (status >= 400 && status != 401)) CHECK(upload.empty());
      else CHECK(upload == std::string(content.size(), 'u'));
    }

    for (bool streaming : {false, true}) {
      std::string upload(streaming ? 128 * 1024 : content.size(), 'u');
      chhttp::detail::ReadBuffer buffer;
      buffer.append(head(streaming ? 413 : 200) + content.substr(0, 17));
      chhttp::detail::HttpReadOptions options;
      std::vector<std::uint64_t> progress;
      std::string bytes;
      if (streaming) {
        options.on_data = [&](std::string_view data) {
          bytes.append(data);
          return true;
        };
      }
      chhttp::detail::DownloadProgress download;
      options.progress = &download;
      download.update = [&](const chhttp::TransferProgress &value) {
        progress.push_back(value.transferred);
        return value.total == content.size();
      };
      auto reading = chhttp::detail::read_response(pair.receiver, buffer, "PUT", options, &upload);
      CHECK(!reading.ready() && upload.empty() && progress.size() == 1 && progress.front() == 17);
      CHECK(upload.capacity() < content.size());
      CHECK(!(co_await pair.sender->write(content.substr(17), std::chrono::seconds(5))));
      auto response = co_await std::move(reading);
      CHECK(response && (streaming ? bytes : response->body) == content);
      CHECK(progress.back() == content.size());
    }
  };
  run().get();
}

TEST(direct_http_reads_preserve_pipeline_bytes_and_rejected_prefixes) {
  using chhttp::detail::Connection;
  TransportPair pair;
  pair.connect();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    const std::string head = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n";
    const std::string next = "HTTP/1.1 204 No Content\r\n\r\n";
    const auto send = [&](std::string_view data) {
      CHECK(pair.receiver->pending_read_);
      pair.receiver->finish_read(Connection::ReadChunk::copy_of(data));
    };
    for (std::size_t split = 0; split <= 4; ++split) {
      chhttp::detail::ReadBuffer buffer;
      chhttp::detail::HttpReadOptions options;
      auto task = chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
      const std::string payload = "body";
      send(head + payload.substr(0, split) + (split == 4 ? next : ""));
      if (split != 4) {
        CHECK(!task.ready() && buffer.empty());
        send(payload.substr(split) + next);
      }
      auto response = co_await std::move(task);
      CHECK(response && response->body == payload && buffer.view() == next);
      auto followup = co_await chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
      CHECK(followup && followup->status == 204 && buffer.empty());
    }
    enum class Refusal { head, head_throw, data, data_throw, progress };
    for (const auto failure : {Refusal::head, Refusal::head_throw, Refusal::data,
                               Refusal::data_throw, Refusal::progress}) {
      const bool reject_head = failure == Refusal::head || failure == Refusal::head_throw;
      const bool throws = failure == Refusal::head_throw || failure == Refusal::data_throw;
      for (const std::string prefix : {"bo", "body"}) {
        chhttp::detail::ReadBuffer buffer;
        chhttp::RequestOptions request;
        chhttp::detail::ResponseDelivery delivery{&request.on_response_head};
        chhttp::detail::HttpReadOptions options;
        options.delivery = &delivery;
        chhttp::detail::DownloadProgress download;
        if (reject_head) {
          request.on_response_head = [&](const auto &) {
            if (throws) throw std::runtime_error("head");
            return false;
          };
        } else if (failure == Refusal::progress) {
          download.update = [](const auto &) { return false; };
          options.progress = &download;
        } else {
          options.on_data = [&](std::string_view) {
            if (throws) throw std::runtime_error("data");
            return false;
          };
        }
        auto task = chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
        const auto tail = prefix + (prefix.size() == 4 ? next : "");
        send(head + tail);
        CHECK(task.ready());
        auto result = co_await std::move(task);
        CHECK(!result && result.error().code ==
                             (throws ? chhttp::Error::internal : chhttp::Error::cancelled));
        CHECK(delivery.started && delivery.head_accepted == !reject_head);
        CHECK(buffer.view() == tail);
      }
    }
  };
  run().get();
}

TEST(awaited_response_prefix_survives_overlap_rejection_and_pipeline) {
  using chhttp::detail::Connection;
  TransportPair pair;
  pair.connect();
  const auto other = std::make_shared<chhttp::detail::Runtime>();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    // Give the reader one deterministic transport block, including the
    // payload prefix, without depending on how TCP splits a write.
    const auto send = [&](std::string_view data) {
      CHECK(pair.receiver->pending_read_);
      tcp_io::Buffer block;
      Connection::allocate(tcp_io::handle(&pair.receiver->tcp_),
                           chhttp::detail::read_block_size, &block);
      CHECK(block.base && block.len >= data.size());
      std::memcpy(block.base, data.data(), data.size());
      pair.receiver->finish_read(Connection::ReadChunk{
          Connection::ReadChunk::Storage(block.base), data.size()});
    };
    const std::string head = "HTTP/1.1 200 OK\r\nContent-Length: 512\r\n\r\n";
    const std::string payload(512, 'x');
    const std::string next = "HTTP/1.1 204 No Content\r\n\r\n";
    for (bool complete : {false, true}) {
      for (int failure = 0; failure <= 4; ++failure) {
        auto gate = std::make_shared<HandoffGate>();
        std::string received;
        chhttp::detail::ReadBuffer buffer;
        chhttp::detail::HttpReadOptions options;
        options.on_data = [&](std::string_view part) -> chhttp::Task<bool> {
          CHECK(pair.receiver->on_loop_thread());
          if (received.empty()) co_await HandoffGateAwaiter{gate};
          received.append(part);
          if (complete) co_await chhttp::detail::resume_on(other);
          if (failure == 2) throw std::runtime_error("data");
          co_return failure != 1;
        };
        chhttp::detail::DownloadProgress download;
        options.progress = &download;
        download.update = [&](const auto &state) {
          CHECK(pair.receiver->on_loop_thread() && state.transferred == received.size());
          if (failure == 4) throw std::runtime_error("progress");
          return failure != 3;
        };
        auto response = chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
        const auto first = complete ? payload + next : payload.substr(0, 128);
        send(head + first);
        CHECK(gate->armed.load() && !response.ready());
        auto read = pair.receiver->read(std::chrono::seconds(5), true);
        send(std::string(1024, 'z'));
        auto overlapping = co_await std::move(read);
        CHECK(overlapping && overlapping->size() == 1024);
        gate->open();
        if (!complete && !failure) send(payload.substr(128) + next);
        auto result = co_await std::move(response);
        if (!failure) {
          CHECK(result && received == payload && result->body.empty());
          CHECK(buffer.view() == next);
        } else {
          CHECK(!result && received == payload.substr(0, complete ? 512 : 128));
          CHECK(result.error().code == (failure % 2 ? chhttp::Error::cancelled
                                                     : chhttp::Error::internal));
          CHECK(buffer.view() == first);
        }
      }
    }
  };
  run().get();
}

TEST(ready_and_suspended_body_callbacks_preserve_progress_and_failures) {
  auto runtime = std::make_shared<chhttp::detail::Runtime>();
  auto connection = std::make_shared<chhttp::detail::Connection>(runtime);
  const auto run = [&]() -> chhttp::Task<void> {
    for (bool suspend : {false, true}) {
      for (int failure = 0; failure <= 4; ++failure) {
        co_await chhttp::detail::resume_on(runtime);
        chhttp::detail::ReadBuffer buffer;
        buffer.append("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                      "3\r\none\r\n3\r\ntwo\r\n0\r\n\r\nnext");
        chhttp::detail::HttpReadOptions options;
        unsigned calls = 0, progress = 0;
        options.on_data = [&](std::string_view part) -> chhttp::Task<bool> {
          CHECK(connection->on_loop_thread());
          if (suspend) co_await chhttp::sleep_for(std::chrono::milliseconds(1));
          CHECK(part == (calls ? "two" : "one"));
          ++calls;
          if (failure == 2) throw std::runtime_error("data");
          co_return failure != 1;
        };
        chhttp::detail::DownloadProgress download;
        options.progress = &download;
        download.update = [&](const auto &value) {
          CHECK(connection->on_loop_thread());
          ++progress;
          CHECK(value.transferred == 3 * progress);
          if (failure == 4) throw std::runtime_error("progress");
          return failure != 3;
        };
        auto response = co_await chhttp::detail::read_response(connection, buffer, "GET", options);
        if (failure == 0) {
          CHECK(response && calls == 2 && progress == 2 && buffer.view() == "next");
        } else {
          CHECK(!response && calls == 1 && progress == (failure > 2 ? 1u : 0u));
          if (failure == 1 || failure == 3) {
            CHECK(response.error().code == chhttp::Error::cancelled);
          } else {
            CHECK(response.error().code == chhttp::Error::internal);
            CHECK(response.error().message == (failure == 2 ? "HTTP body callback failed: data"
                                                            : "HTTP body callback failed: progress"));
          }
        }
      }
    }
  };
  run().get();
}

TEST(result_owns_errors_from_lvalues_and_suspended_tasks) {
  const std::string message(256, 'e');
  chhttp::ErrorInfo error{chhttp::Error::read, message, 17, 23,
                          chhttp::TransferContext{chhttp::TransferPhase::response_body,
                                                  41, 73, true}};
  const auto propagate = [](const chhttp::ErrorInfo &failure)
      -> chhttp::Task<chhttp::Result<std::string>> {
    co_await chhttp::sleep_for(std::chrono::milliseconds(1));
    co_return failure;
  };
  auto result = propagate(error).get();
  const chhttp::Result<void> copied = error;
  error.message.clear();
  error.transfer.reset();
  CHECK(!copied && copied.error().message == message);
  CHECK(!result && result.error().message == message);
  CHECK(result.error().system_code == 17 && result.error().tls_code == 23);
  CHECK(result.error().transfer && result.error().transfer->downloaded == 73);
  CHECK(result.error().transfer->uploaded == 41 && result.error().transfer->response_started);
  const chhttp::Result<void> moved = chhttp::ErrorInfo{chhttp::Error::write, message};
  CHECK(!moved && moved.error().message == message);
}

TEST(response_tasks_preserve_values_diagnostics_and_exceptions) {
  using chhttp::ResponseResult;
  const auto copy = [](const ResponseResult &result) -> chhttp::Task<ResponseResult> {
    co_return result;
  };
  const auto forward = [](chhttp::Task<ResponseResult> child) -> chhttp::Task<ResponseResult> {
    co_return co_await std::move(child);
  };
  const auto fail = []() -> chhttp::Task<ResponseResult> {
    throw std::runtime_error("no response");
    co_return chhttp::Response{};
  };

  chhttp::Response response;
  response.set_content(std::string(2048, 'v'));
  ResponseResult original(std::move(response));
  auto result = forward(copy(original)).get();
  CHECK(result && !result.error() && result->body == std::string(2048, 'v'));
  result->body.clear();
  CHECK(original->body.size() == 2048);

  // The diagnostic is part of the returned Result even on success. An
  // explicitly supplied ErrorInfo never contains a response, even for none.
  const auto &diagnostic = result.error();
  result = forward(copy(chhttp::ErrorInfo{})).get();
  CHECK(!result && !result.error());
  result = forward(copy(chhttp::ErrorInfo{chhttp::Error::read, std::string(256, 'e')})).get();
  CHECK(!result && diagnostic.code == chhttp::Error::read);
  CHECK(diagnostic.message == std::string(256, 'e'));
  bool caught = false;
  try {
    (void)forward(fail()).get();
  } catch (const std::runtime_error &error) {
    caught = std::string_view(error.what()) == "no response";
  }
  CHECK(caught);
}

TEST(queued_worker_jobs_preserve_order_exceptions_and_middleware) {
  constexpr std::size_t count = 32;
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<std::string> dispatched, executed;
  bool release = false;
  chhttp::Server server({.worker_threads = 1});
  server.set_pre_routing_handler([&](const auto &request, auto &) {
    std::lock_guard lock(mutex);
    dispatched.push_back(request.target);
    if (dispatched.size() == count) changed.notify_all();
    return false;
  });
  server.set_post_routing_handler([](const auto &, auto &response) {
    response.headers.set("X-Post", "yes");
    return false;
  });
  server.set_exception_handler([](const auto &request, auto &response, std::exception_ptr e) {
    try {
      std::rethrow_exception(e);
    } catch (const std::runtime_error &failure) {
      response.status = 500;
      response.body = failure.what();
      response.headers.set("X-Failed", request.target);
    }
  });
  server.get("/job", [&](const auto &request, auto &response) {
    {
      std::unique_lock lock(mutex);
      changed.wait_for(lock, std::chrono::seconds(10), [&] { return release; });
      executed.push_back(request.target);
    }
    if (request.get_param("id") == "7") throw std::runtime_error(request.target);
    response.body = request.target;
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::AsyncClient client("http://127.0.0.1:" + std::to_string(server.port()));
  std::vector<chhttp::Task<chhttp::ResponseResult>> tasks;
  for (std::size_t i = 0; i < count; ++i)
    tasks.push_back(client.get("/job?id=" + std::to_string(i)));
  {
    std::unique_lock lock(mutex);
    const auto queued = changed.wait_for(lock, std::chrono::seconds(5),
                                         [&] { return dispatched.size() == count; });
    release = true;
    changed.notify_all();
    CHECK(queued);
  }
  for (std::size_t i = 0; i < count; ++i) {
    auto response = tasks[i].get();
    CHECK(response && response->body == "/job?id=" + std::to_string(i));
    CHECK(response->status == (i == 7 ? 500 : 200));
    CHECK(response->headers.contains("X-Post") == (i != 7));
    if (i == 7) CHECK(response->headers.get("X-Failed") == response->body);
  }
  std::lock_guard lock(mutex);
  CHECK(dispatched == executed);
}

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
      chhttp::detail::HttpReadLimits read_limits;
      chhttp::detail::HttpReadOptions options{.limits = read_limits};
      read_limits.max_header_size = incomplete.size();
      auto error = chhttp::detail::read_request_head({}, partial, options).get();
      CHECK(!error && error.error().message == "HTTP headers exceed configured limit");
    }
  }
}

TEST(owned_request_target_preserves_url_resolution_and_errors) {
  for (const auto &[input, canonical] : {
           std::pair{"HtTp", "http"}, std::pair{"hTtPs", "https"},
           std::pair{"WS", "ws"}, std::pair{"WsS", "wss"}}) {
    auto parsed = chhttp::detail::parse_url(std::string(input) + "://example.com?q");
    const bool secure = std::string_view(canonical) == "https" ||
                        std::string_view(canonical) == "wss";
    CHECK(parsed && parsed->scheme() == canonical && parsed->secure == secure);
    CHECK(parsed->port == (secure ? 443 : 80) && parsed->target == "/?q");
  }
  const auto unsupported = chhttp::detail::parse_url("HtTp+X://example.com/");
  CHECK(!unsupported && unsupported.error().message == "Unsupported URL scheme: http+x");
  const auto extra_colon = chhttp::detail::parse_url("HTTP:x://example.com/");
  CHECK(!extra_colon && extra_colon.error().message == "Unsupported URL scheme: http:x");
  const auto base_url = chhttp::detail::parse_url("https://example.com/v1.1/base/item");
  CHECK(base_url);
  for (const auto &[reference, expected] : {
           std::pair{"/v1.1/files/../item?q=/../#old", "/v1.1/item?q=/../"},
           std::pair{"/x/.hidden/./a//b.txt", "/x/.hidden/a//b.txt"},
           std::pair{"/a//b?link=/./v1.0#frag", "/a//b?link=/./v1.0"},
           std::pair{"../v2/file.ext", "/v1.1/v2/file.ext"},
           std::pair{"/file.name/..", "/"}}) {
    auto parsed = chhttp::detail::parse_owned_url_from_base(reference, *base_url);
    CHECK(parsed && parsed->target == expected && parsed->same_origin(*base_url));
  }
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
      chhttp::detail::HttpReadLimits read_limits;
      chhttp::detail::HttpReadOptions options{.limits = read_limits};
      read_limits.read_timeout = phase_timeout ? std::chrono::seconds(5)
                                           : std::chrono::milliseconds(20);
      if (phase_timeout) read_limits.header_timeout = std::chrono::milliseconds(20);
      auto head = co_await chhttp::detail::read_request_head(pair.receiver, buffer, options);
      CHECK(!head && head.error().code == chhttp::Error::timeout);
      CHECK(head.error().system_code == tcp_io::timed_out);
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
      chhttp::detail::HttpReadLimits read_limits;
      chhttp::detail::HttpReadOptions options{.limits = read_limits};
      options.deadline = std::chrono::steady_clock::now() + timeout;
      read_limits.header_timeout = read_limits.first_body_byte_timeout = read_limits.idle_timeout = timeout;
      std::string delivered;
      if (awaited) {
        options.on_data = [&](std::string_view data) -> chhttp::Task<bool> {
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

TEST(response_read_preserves_timeout_priority_and_phase_messages) {
  TransportPair pair;
  pair.connect();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    for (const auto phase : {"Request deadline exceeded", "Response header timed out",
                             "First response body byte timed out", "Response body idle timed out",
                             "Response trailer timed out"}) {
      const std::string_view expected = phase;
      chhttp::detail::ReadBuffer buffer;
      chhttp::detail::HttpReadLimits read_limits;
      chhttp::detail::HttpReadOptions options{.limits = read_limits};
      const auto limit = std::chrono::seconds(5);
      if (expected.starts_with("Request")) {
        options.deadline = std::chrono::steady_clock::now() + limit;
      } else if (expected.starts_with("Response header")) {
        read_limits.header_timeout = limit;
      } else if (expected.starts_with("Response trailer")) {
        buffer.append("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nx\r\n0\r\n");
        read_limits.idle_timeout = limit;
      } else {
        buffer.append("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n");
        if (expected.starts_with("Response body")) buffer.append_view("x");
        read_limits.first_body_byte_timeout = read_limits.idle_timeout = limit;
      }
      bool stop = false;
      options.cancelled = [&] { return stop; };
      auto reading = chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
      CHECK(pair.receiver->pending_read_ && !reading.ready());
      // Inject both conditions in the same loop turn, independent of scheduling.
      stop = true;
      pair.receiver->finish_read(chhttp::ErrorInfo{
          chhttp::Error::timeout, "Socket read timed out", tcp_io::timed_out, 7});
      auto result = co_await std::move(reading);
      CHECK(!result && result.error().code == chhttp::Error::timeout);
      CHECK(result.error().message == expected && result.error().system_code == tcp_io::timed_out);
      CHECK(result.error().tls_code == 7 && !pair.receiver->pending_read_);
      buffer.clear();
      auto early = co_await chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
      CHECK(!early && early.error().code == chhttp::Error::cancelled);
      CHECK(!pair.receiver->pending_read_);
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
  std::array<TransportPair, 6> pairs;
  for (auto &pair : pairs) pair.connect();
  std::atomic_size_t arrived{0};
  std::promise<void> release;
  const auto gate = release.get_future().share();
  const auto run = [&](TransportPair &pair, char marker) -> chhttp::Task<bool> {
    co_await chhttp::detail::resume_on(pair.runtime);
    constexpr auto timeout = std::chrono::seconds(5);
    if (co_await pair.sender->write(std::string(1, marker), timeout)) co_return false;
    // Hold every scratch block until further readers have taken the owned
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

TEST(awaited_reads_retain_distinct_blocks_until_released_off_loop) {
  TransportPair pair;
  pair.connect();
  constexpr auto timeout = std::chrono::seconds(5);
  for (int round = 0; round < 2; ++round) {
    // Keep more reads alive than there are scratch slots. The calling
    // thread releases them before the next round reuses the same socket.
    std::vector<chhttp::detail::Connection::ReadChunk> held;
    const std::string input = round ? "another" : "example";
    for (char byte : input) {
      CHECK(!pair.sender->write(std::string(1, byte), timeout).get());
      auto chunk = pair.receiver->read(timeout).get();
      CHECK(chunk && !chunk->eof);
      held.emplace_back(std::move(*chunk));
    }
    std::string result;
    for (const auto &chunk : held) result.append(chunk.view());
    CHECK(result == input);
  }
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
      options.on_data = [&](std::string_view part) -> chhttp::Task<bool> {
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

TEST(stream_upload_redirects_replay_then_release_the_producer) {
  chhttp::Server server;
  server.post("/start", [](const auto &request, auto &response) {
    CHECK(request.body == "stream");
    response.set_redirect("/again", 307);
  });
  server.post("/again", [](const auto &request, auto &response) {
    CHECK(request.body == "stream");
    response.set_redirect("/done", 303);
  });
  server.get("/done", [](const auto &request, auto &response) {
    CHECK(request.body.empty() && !request.has_header("Transfer-Encoding"));
    response.body = "ok";
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::AsyncClient client("http://127.0.0.1:" + std::to_string(server.port()));
  for (bool forwarded : {false, true}) {
    std::stop_source stop;
    unsigned writes = 0;
    std::uint64_t downloaded = 0;
    std::weak_ptr<std::string> producer;
    chhttp::Task<chhttp::ResponseResult> pending;
    {
      auto block = std::make_shared<std::string>("stream");
      producer = block;
      chhttp::Request request;
      request.method = "POST";
      request.target = "/start";
      if (forwarded) request.path = "/original";
      request.set_stream_body([block](auto &writer) -> chhttp::Task<void> {
        CHECK(co_await writer.write(*block));
      }, forwarded ? std::optional<std::uint64_t>(block->size()) : std::nullopt);
      chhttp::RequestOptions options;
      options.idle_timeout = std::chrono::seconds(5);
      options.stop_token = stop.get_token();
      options.on_upload_progress = [&](const auto &update) {
        CHECK(update.transferred == 6);
        ++writes;
        return true;
      };
      options.on_progress = [&](std::uint64_t current, std::uint64_t) {
        downloaded = current;
        return true;
      };
      pending = client.request(std::move(request), std::move(options));
    }
    const auto result = pending.get();
    CHECK(result && result->body == "ok" && writes == 2 && downloaded == 2);
    CHECK(producer.expired());
  }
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
                         prefix + "Content-Encoding: identity\r\nContent-Length: 3\r\n"
                                  "X-ID: middle\r\n\r\nabc" +
                         prefix + "Content-Length: 2\r\nX-ID: two\r\n"
                                  "Connection: close\r\n\r\nok");
  const auto first = replies.find("data|one");
  const auto middle = replies.find("abc|middle");
  const auto second = replies.find("ok|two");
  CHECK(first < middle && middle < second && second != std::string::npos);
  const auto rejected = raw_http_exchange(
      server.port(), prefix + "Content-Length: 5\r\nConnection: close\r\n\r\nextra");
  CHECK(rejected.starts_with("HTTP/1.1 413 "));
}

TEST(pipelined_fields_survive_response_cleanup_and_stay_isolated) {
  std::atomic_bool released{false};
  chhttp::Server server;
  server.get_async("/first", [&](const auto &request, auto &response) -> chhttp::Task<void> {
    // The response producer can still refer to the request while its
    // captures are destroyed, after the last byte has been written.
    auto borrow = std::shared_ptr<const chhttp::Request>(
        &request, [&](const auto *owner) { released = owner->has_header("X-First"); });
    response.set_stream("text/plain", [borrow](auto &writer) -> chhttp::Task<void> {
      co_await writer.write(borrow->get_header("X-First"));
    });
    co_return;
  });
  server.get_async("/next", [&](const auto &request, auto &response) -> chhttp::Task<void> {
    response.body = std::to_string(request.headers.size()) + "|" +
                    (request.has_header("X-First") ? "old" : "new");
    for (const auto &value : request.headers.get_all("X-Next"))
      response.body += "|" + value;
    co_return;
  });
  CHECK(server.start("127.0.0.1", 0));
  const auto replies = raw_http_exchange(
      server.port(), "GET /first HTTP/1.1\r\nHost: localhost\r\nX-First: original\r\nX-Other: v\r\n\r\n"
                     "GET /next HTTP/1.1\r\nHost: localhost\r\nX-Next: a\r\nx-next: b\r\n\r\n"
                     "GET /next HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
  const auto first = replies.find("original");
  const auto second = replies.find("3|new|a|b");
  const auto third = replies.find("2|new");
  CHECK(released && first < second && second < third && third != std::string::npos);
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

TEST(upload_consumers_preserve_custom_source_errors_and_empty_callbacks) {
  struct ThrowingSource : FileTestBodySource {
    chhttp::Task<chhttp::ErrorInfo> consume(chhttp::AsyncBodyConsumer) override {
      throw std::runtime_error("source failure");
    }
  };
  const auto fails = [](chhttp::Task<chhttp::ErrorInfo> task, std::string_view message) {
    try {
      (void)task.get();
    } catch (const std::runtime_error &error) {
      return std::string_view(error.what()) == message;
    }
    return false;
  };
  chhttp::RequestBodyStream throwing(std::make_shared<ThrowingSource>());
  CHECK(fails(throwing.discard(), "source failure"));
  CHECK(fails(throwing.consume([](std::string_view) { return true; }), "source failure"));
  CHECK(throwing.consume(chhttp::BodyConsumer{}).get().code == chhttp::Error::invalid_argument);
  chhttp::RequestBodyStream custom(std::make_shared<FileTestBodySource>());
  CHECK(fails(custom.consume([](std::string_view) -> bool {
    throw std::runtime_error("consumer failure");
  }), "consumer failure"));
  CHECK(custom.consume([](std::string_view) { return false; }).get().code ==
        chhttp::Error::cancelled);
  CHECK(!custom.discard().get() && custom.complete());
}

TEST(upload_consumers_preserve_chunks_trailers_and_errors) {
  chhttp::Server server;
  server.post_stream("/{mode}", [](auto &request, auto &body, auto &response) -> chhttp::Task<void> {
    std::string seen;
    auto error = co_await body.consume([&](std::string_view bytes) {
      seen.append(bytes);
      CHECK(body.received() == seen.size());
      if (request.path == "/throw") throw std::runtime_error("stop");
      return request.path != "/reject";
    });
    CHECK(body.consumed() && body.complete() == !error);
    const auto second = co_await body.discard();
    CHECK(second.code == (error ? chhttp::Error::cancelled : chhttp::Error::invalid_argument));
    if (request.path == "/reject") CHECK(error.code == chhttp::Error::cancelled);
    if (request.path == "/throw") CHECK(error.code == chhttp::Error::internal);
    response.body = error ? error.message : seen + "/" + request.get_header("X-End");
  });
  CHECK(server.start("127.0.0.1", 0));
  const auto replies = raw_http_exchange(
      server.port(), "POST /read HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
                     "3\r\none\r\n3\r\ntwo\r\n0\r\nX-End: done\r\n\r\n"
                     "POST /next HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n"
                     "Connection: close\r\n\r\nend");
  const auto first = replies.find("onetwo/done");
  const auto second = replies.find("end/");
  CHECK(first < second && second != std::string::npos);
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  auto rejected = client.post("/reject", "abc", "text/plain");
  CHECK(rejected && rejected->body == "HTTP async body callback cancelled the transfer");
  auto failed = client.post("/throw", "abc", "text/plain");
  CHECK(failed && failed->body == "HTTP body callback failed: stop");
}

TEST(upload_writes_keep_pending_bytes_and_report_only_payload_progress) {
  constexpr std::array sizes{1u, 23u, 64u, 1023u, 1024u, 1025u, 4096u, 8192u, 8193u, 16384u};
  std::string expected;
  std::vector<std::size_t> offsets;
  for (unsigned i = 0; i < 144; ++i) {
    expected.append(sizes[i % sizes.size()], static_cast<char>(i));
    offsets.push_back(expected.size());
  }
  chhttp::Server server;
  server.post_async("/", [&](const auto &request, auto &response) -> chhttp::Task<void> {
    response.status = request.body == expected ? 204 : 400;
    co_return;
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::AsyncClient client("http://127.0.0.1:" + std::to_string(server.port()));
  for (bool fixed : {false, true}) {
    chhttp::Request request;
    request.method = "POST";
    request.set_stream_body([&](auto &writer) -> chhttp::Task<void> {
      std::string data;
      CHECK(co_await writer.write(""));
      for (unsigned i = 0; i < offsets.size(); ++i) {
        data.assign(sizes[i % sizes.size()], static_cast<char>(i));
        auto pending = writer.write(data);
        std::fill(data.begin(), data.end(), '!');
        CHECK(co_await std::move(pending));
      }
      CHECK(co_await writer.flush());
    }, fixed ? std::optional<std::uint64_t>(expected.size()) : std::nullopt);
    std::size_t count = 0;
    chhttp::RequestOptions options;
    options.on_upload_progress = [&](const auto &progress) {
      CHECK(count < offsets.size() && progress.transferred == offsets[count]);
      CHECK(fixed ? progress.total == expected.size() : !progress.total);
      ++count;
      return true;
    };
    auto result = client.request(std::move(request), std::move(options)).get();
    CHECK(result && result->status == 204 && count == offsets.size());
  }
}

TEST(upload_writer_detaches_progress_when_a_producer_leaves_a_write_pending) {
  for (bool throws : {false, true}) {
    TransportPair pair;
    pair.connect();
    chhttp::StreamWriter retained;
    const auto run = [&]() -> chhttp::Task<void> {
      co_await chhttp::detail::resume_on(pair.runtime);
      chhttp::detail::OutgoingRequest request;
      request.method = "POST";
      chhttp::detail::OutgoingRequest::Stream stream{.length = 64};
      request.stream = &stream;
      chhttp::Task<bool> pending;
      unsigned callbacks = 0;
      stream.produce = [&](auto &writer) -> chhttp::Task<void> {
        retained = writer;
        // Force the transport to queue this block until the loop runs again.
        pair.sender->immediate_writes_ = 64;
        pending = writer.write(std::string(64, 'x'));
        if (throws) throw std::runtime_error("producer stopped");
        co_return;
      };
      const auto error = co_await chhttp::detail::write_request(
          pair.sender, request, "/", std::chrono::seconds(5),
          [&](const auto &) { ++callbacks; return true; });
      CHECK(error.code == (throws ? chhttp::Error::internal : chhttp::Error::protocol));
      CHECK(error.transfer && error.transfer->uploaded == 0);
      CHECK(!pending.ready() && !retained.open());
      CHECK(co_await std::move(pending));
      CHECK(callbacks == 0 && !pair.sender->pending_write_);
    };
    run().get();
    CHECK(!retained.write("late").get() && !retained.flush().get());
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

TEST(websocket_ready_reads_are_independent_across_threads_and_abandonment) {
  const auto reader = [](std::string wire) {
    chhttp::detail::ReadBuffer buffer;
    buffer.append(std::move(wire));
    return chhttp::detail::make_websocket_channel(
        {}, std::move(buffer), false, {}, std::chrono::seconds(5));
  };
  const std::string first(125, 'a');
  const std::string second(99, '\0');
  const auto one = masked_websocket_frame(0x81, first);
  const auto two = masked_websocket_frame(0x82, second);
  auto channel = reader(one + two + one + two + one + two);
  auto held = channel->read();
  auto other = channel->read();
  CHECK(held.ready() && other.ready());
  auto binary = other.get();
  CHECK(binary && binary->type == chhttp::WebSocket::MessageType::binary &&
        binary->data == second);
  auto remote = std::async(std::launch::async, [task = std::move(held)]() mutable {
    return task.get();
  });
  auto text = channel->read().get();
  auto original = remote.get();
  CHECK(text && original && text->data == first && original->data == first);
  // Abandon a ready task, then abandon its successor after taking the awaiter.
  {
    auto dropped = channel->read();
    CHECK(dropped.ready());
  }
  {
    auto dropped = channel->read().operator co_await();
    CHECK(dropped.await_ready());
  }
  auto last = channel->read().get();
  CHECK(last && last->data == second);

  using Read = chhttp::Task<chhttp::Result<chhttp::WebSocket::Message>>;
  std::promise<Read> result;
  std::thread producer([&] { result.set_value(reader(two)->read()); });
  producer.join();
  auto after_exit = result.get_future().get().get();
  CHECK(after_exit && after_exit->data == second);

  auto invalid = reader(masked_websocket_frame(0x81, "\xc0\x80") + one);
  auto bad = invalid->read().get();
  CHECK(!bad && bad.error().code == chhttp::Error::protocol);
  auto following = invalid->read().get();
  CHECK(following && following->data == first);
}

TEST(websocket_pending_send_owns_input_before_the_caller_reuses_it) {
  // Client channel destruction stops the loop. Let the pair close both
  // sockets and the listener first.
  std::shared_ptr<chhttp::WebSocket::Channel> client, server;
  TransportPair pair;
  pair.connect();
  constexpr auto timeout = std::chrono::seconds(5);
  server = chhttp::detail::make_websocket_channel(pair.sender, {}, false, {}, timeout);
  client = chhttp::detail::make_websocket_channel(pair.receiver, {}, true, {}, timeout);
  chhttp::WebSocket sender(server), receiver(client);
  const auto exercise = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    // Retaining a completed write must not keep the channel's write lock.
    auto first = sender.send_text("first");
    if (first.ready()) {
      auto second = sender.send_text("second");
      CHECK(co_await std::move(second));
      CHECK(co_await std::move(first));
    } else {
      CHECK(co_await std::move(first));
      CHECK(co_await sender.send_text("second"));
    }
    auto one = co_await receiver.read();
    auto two = co_await receiver.read();
    CHECK(one && two && one->data == "first" && two->data == "second");
    pair.limit_buffers();
    for (const auto size : {32u, 64u, 125u, 126u, 4096u, 16383u, 16384u,
                            65535u, 65536u, 65537u, 131073u}) {
      std::string expected(size, 'x');
      for (std::size_t i = 0; i < size; ++i) expected[i] = static_cast<char>(i * 37);
      std::string data = expected;
      pair.sender->immediate_writes_ = 64;
      auto sent = sender.send_binary(std::as_bytes(std::span(data)));
      CHECK(!sent.ready());
      data.assign(size, 'y');
      auto received = co_await receiver.read();
      CHECK(co_await std::move(sent));
      CHECK(received && received->data == expected);

      pair.receiver->immediate_writes_ = 64;
      auto reverse = receiver.send_text(data);
      CHECK(!reverse.ready());
      data.clear();
      auto masked = co_await sender.read();
      CHECK(co_await std::move(reverse));
      CHECK(masked && masked->data == std::string(size, 'y'));
    }
  };
  exercise().get();

  // Pause the loop while the caller overwrites inline and heap-backed
  // masked frames. Both must own the bytes before posting the write.
  for (const auto size : {4u, 32u, 64u, 65u, 126u, 65539u}) {
    std::promise<void> release;
    pair.runtime->post([gate = release.get_future().share()] {
      gate.wait_for(std::chrono::seconds(5));
    });
    std::string text(size, 'a');
    auto pending = receiver.send_text(text);
    const auto ready = pending.ready();
    text.assign(size, 'b');
    release.set_value();
    CHECK(!ready);
    auto message = sender.read().get();
    CHECK(pending.get());
    CHECK(message && message->data == std::string(size, 'a'));
  }
}

TEST(websocket_partial_server_frames_survive_caller_buffer_reuse) {
  std::shared_ptr<chhttp::WebSocket::Channel> server, client;
  TransportPair pair;
  pair.connect(/*separate_loops=*/true);
  constexpr auto timeout = std::chrono::seconds(5);
  server = chhttp::detail::make_websocket_channel(pair.sender, {}, false, {}, timeout);
  client = chhttp::detail::make_websocket_channel(pair.receiver, {}, true, {}, timeout);
  chhttp::WebSocket sender(server), receiver(client);
  const auto run = [&]() -> chhttp::Task<void> {
    for (auto size : {262144u, 262145u, 524288u, 1048576u, 1048577u}) {
      co_await chhttp::detail::resume_on(pair.runtime);
      CHECK(pair.sender->sole_socket());
      if (size == 524288) {
        int limit = 4096;
        CHECK(tcp_io::send_buffer_size(tcp_io::handle(&pair.sender->tcp_), &limit) == 0);
      }
      std::string expected(size, 'x');
      for (std::size_t i = 0; i < size; ++i)
        expected[i] = static_cast<char>(i * 41 + i / 65536);
      auto bytes = expected;
      auto pending = sender.send_binary(std::as_bytes(std::span(bytes)));
      std::fill(bytes.begin(), bytes.end(), 'y');
      auto message = co_await receiver.read();
      CHECK(co_await std::move(pending));
      CHECK(message && message->type == chhttp::WebSocket::MessageType::binary);
      CHECK(message->data == expected);
    }
    CHECK(co_await sender.send_text("done"));
    auto next = co_await receiver.read();
    CHECK(next && next->data == "done");
  };
  run().get();
}

TEST(websocket_frame_growth_defers_allocation_and_keeps_coalesced_bytes) {
  chhttp::detail::ReadBuffer buffer;
  std::string message;
  for (const auto block : {chhttp::detail::read_block_size, chhttp::detail::tls_record_size}) {
    buffer.reserve_frame(64 * 1024 * 1024, block - 1, block);
    CHECK(!buffer.large_for_idle());
  }
  bool handoff = false;
  constexpr auto block = chhttp::detail::read_block_size;
  CHECK(!buffer.append_frame("x", 64 * 1024 * 1024, message, block, handoff));
  CHECK(buffer.view() == "x" && !buffer.large_for_idle());
  const std::string data(32 * 1024, 'x');
  const std::string next(512, 'y');
  for (const auto frame_size : {48 * 1024 + 4, 65520, 80 * 1024 + 10, 300 * 1024 + 14}) {
    handoff = false;
    buffer.clear();
    buffer.append_view("old" + data);
    buffer.consume(3);
    while (buffer.size() + data.size() < static_cast<std::size_t>(frame_size))
      CHECK(!buffer.append_frame(data, frame_size, message, block, handoff));
    const auto rest = frame_size - buffer.size();
    if (!buffer.append_frame(std::string(rest, 'x') + next, frame_size, message,
                             block, handoff)) {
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
    const auto frame = [&](unsigned char tag, std::string_view data,
                           unsigned char salt = 0) {
      auto mask = key;
      for (auto &byte : mask) byte ^= salt;
      std::string wire(1, static_cast<char>(tag));
      const unsigned length = data.size() < 126 ? static_cast<unsigned>(data.size())
                              : data.size() < 65536 ? 126 : 127;
      wire.push_back(static_cast<char>(length | (masked ? 128 : 0)));
      for (int n = length == 127 ? 8 : length == 126 ? 2 : 0; n > 0; --n)
        wire.push_back(static_cast<char>(std::uint64_t(data.size()) >> (8 * (n - 1))));
      if (masked) wire.append(reinterpret_cast<const char *>(mask.data()), 4);
      for (std::size_t i = 0; i < data.size(); ++i)
        wire.push_back(static_cast<char>(data[i] ^ (masked ? mask[i % 4] : 0)));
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
    for (auto size : {1u, 125u, 126u, 257u, 4096u, 65535u}) {
      const std::string first(size, '\0'), middle(size, 'b'), last(size, 'c');
      auto channel = reader(frame(0x02, first) + frame(0x00, middle, 73) +
                            frame(0x80, last, 229) + frame(0x81, "next"));
      auto message = channel->read().get();
      auto next = channel->read().get();
      CHECK(message && message->type == chhttp::WebSocket::MessageType::binary);
      CHECK(message->data == first + middle + last && next && next->data == "next");
    }
    {
      auto valid = reader(frame(0x01, "a\xe2") + frame(0x80, "\x82\xac", 42));
      auto message = valid->read().get();
      CHECK(message && message->data == "a\xe2\x82\xac");
      auto invalid = reader(frame(0x01, "a\xe2") + frame(0x80, "xy", 7));
      auto rejected = invalid->read().get();
      CHECK(!rejected && rejected.error().code == chhttp::Error::protocol);
    }
    {
      auto channel = reader(frame(0x01, "ab") + frame(0x8a, "ok") + frame(0x80, "cd", 81));
      auto pong = channel->read().get();
      auto message = channel->read().get();
      CHECK(pong && pong->type == chhttp::WebSocket::MessageType::pong && pong->data == "ok");
      CHECK(message && message->data == "abcd");
    }
    for (auto size : {16385u, 32768u, 49152u, 65520u, 65535u, 65536u, 65537u, 131103u, 524288u}) {
      std::string payload(size, '\0');
      for (std::size_t i = 0; i < size; ++i)
        payload[i] = static_cast<char>(i * 73 + 3);
      const auto large = frame(0x82, payload);
      const auto small_frame = frame(0x81, "next");
      for (bool first : {false, true}) {
        auto channel = reader(first ? large + small_frame : small_frame + large);
        auto a = channel->read().get();
        auto b = channel->read().get();
        CHECK(a && b && (first ? a : b)->data == payload && (first ? b : a)->data == "next");
      }
      auto fragments = reader(frame(0x02, "odd") + frame(0x80, payload));
      auto message = fragments->read().get();
      CHECK(message && message->data == "odd" + payload);
    }
    // Exercise growth from real transport blocks as well as preloaded input.
    // A separate header bypasses the first-block length hint.
    for (const bool split : {false, true}) {
      for (auto size : {32767u, 32768u, 49152u, 65520u, 65535u, 65536u, 65537u,
                        81920u, 131105u}) {
        std::shared_ptr<chhttp::WebSocket::Channel> channel;
        TransportPair pair;
        pair.connect();
        constexpr auto timeout = std::chrono::seconds(5);
        std::string payload(size, 'x');
        payload[size / 2] = '\0';
        const auto wire = frame(0x82, payload);
        const auto prefix = split ? wire.size() - size : 0;
        chhttp::detail::ReadBuffer buffer;
        buffer.append_view(std::string_view(wire).substr(0, prefix));
        channel = chhttp::detail::make_websocket_channel(
            pair.receiver, std::move(buffer), !masked, {}, timeout);
        auto first = channel->read();
        CHECK(!pair.sender->write(wire.substr(prefix) + frame(0x81, "next"), timeout).get());
        auto message = first.get();
        auto next = channel->read().get();
        CHECK(message && message->data == payload && next && next->data == "next");
      }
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
          // Exceed the synchronous write budget even on an idle socket.
          // Leave the handler while I/O still owns the submitted buffers.
          writing.set_value(writer.write(std::string(1024 * 1024, 'x')));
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

TEST(owned_chunk_writes_resume_inside_the_header_payload_and_trailer) {
  using namespace std::chrono_literals;
  TransportPair pair;
  pair.connect();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    const std::string payload = "0123456789abcdef";
    const std::string wire = "10\r\n" + payload + "\r\n";
    for (std::size_t sent = 0; sent < wire.size(); ++sent) {
      chhttp::detail::WriteAwaiter write{pair.sender.get(), payload, 5s};
      write.queue_chunk();
      write.offset = sent;
      CHECK(!(co_await write));
      std::string received;
      while (received.size() < wire.size() - sent) {
        auto chunk = co_await pair.receiver->read(5s);
        CHECK(chunk && !chunk->eof);
        received.append(chunk->view());
      }
      CHECK(received == std::string_view(wire).substr(sent));
    }
  };
  run().get();
}

TEST(large_sse_writes_preserve_chunk_boundaries_after_mutating_the_input) {
  chhttp::Server server;
  server.get("/", [](const auto &, auto &response) {
    response.set_sse([](chhttp::SseWriter &out) -> chhttp::Task<void> {
      // Place the two final LFs on opposite sides of a 64 KiB boundary.
      std::string data(65529, 'A');
      auto sent = out.data(data);
      data.assign(data.size(), 'x');
      CHECK(co_await std::move(sent));
      chhttp::SseEvent event{.data = std::string(131072, 'B'), .id = "id"};
      sent = out.send(event);
      event = {};
      CHECK(co_await std::move(sent));
    });
  });
  CHECK(server.start("127.0.0.1", 0));
  const auto first = "data: " + std::string(65529, 'A') + "\n\n";
  const auto second = "id: id\ndata: " + std::string(131072, 'B') + "\n\n";
  for (bool chunked : {true, false}) {
    const auto wire = raw_http_exchange(server.port(),
        std::string("GET / HTTP/1.") + (chunked ? "1" : "0") +
        "\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    const auto end = wire.find("\r\n\r\n");
    CHECK(end != std::string::npos);
    std::string expected;
    if (chunked) {
      expected = "10000\r\n" + first.substr(0, 65536) + "\r\n1\r\n\n\r\n";
      expected += "10000\r\n" + second.substr(0, 65536) + "\r\n";
      expected += "10000\r\n" + second.substr(65536, 65536) + "\r\n";
      expected += "f\r\n" + second.substr(131072) + "\r\n0\r\n\r\n";
    } else {
      expected = first + second;
    }
    CHECK(std::string_view(wire).substr(end + 4) == expected);
  }
}

TEST(stream_short_writes_own_only_the_unsent_wire_bytes) {
  const std::string payload(65536, 'x');
  const std::string wire = "10000\r\n" + payload + "\r\n";
  for (bool chunked : {false, true}) {
    chhttp::detail::WriteAwaiter probe{nullptr, payload, std::chrono::seconds(1)};
    if (chunked) probe.queue_chunk();
    const auto &expected = chunked ? wire : payload;
    for (std::size_t i : {0u, 1u, 5u, 6u, 7u, 8u, 32768u, 65535u, 65536u,
                          65542u, 65543u, 65544u, 65545u}) {
      if (i > expected.size()) continue;
      probe.offset = i;
      CHECK(probe.stream_suffix() == std::string_view(expected).substr(i));
      if (chunked)
        CHECK(probe.stream_suffix("following") == expected.substr(i) + "following");
    }
  }
}

TEST(json_stream_uses_original_chunks_and_progress_even_when_writes_are_joined) {
  using namespace std::chrono_literals;
  TransportPair pair;
  pair.connect();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    for (bool fixed : {false, true}) {
      for (unsigned stop : {0u, 1u, 2u, 3u, 4u}) {
        chhttp::detail::OutgoingRequest request;
        request.method = "POST";
        chhttp::detail::OutgoingRequest::Stream stream;
        if (fixed) stream.length = 5;
        request.stream = &stream;
        unsigned count = 0;
        chhttp::ProgressHandler progress;
        if (stop) progress = [&](const auto &update) {
          constexpr std::uint64_t expected[] = {1, 4, 5};
          CHECK(count < 3 && update.transferred == expected[count]);
          CHECK(update.total == stream.length);
          return ++count != stop;
        };
        const bool cancelled = stop && stop <= 3;
        stream.produce = [&](auto &writer) -> chhttp::Task<void> {
          chhttp::JsonStreamWriter json(writer);
          pair.sender->immediate_writes_ = 64;
          CHECK((co_await json.string("x\n")) == !cancelled);
        };
        auto error = co_await chhttp::detail::write_request(
            pair.sender, request, "/", 5s, std::move(progress));
        CHECK(count == std::min(stop, 3u));
        if (cancelled) {
          CHECK(error.code == chhttp::Error::cancelled && error.transfer);
          CHECK(error.transfer->uploaded == (stop == 1 ? 1 : stop == 2 ? 4 : 5));
        } else CHECK(!error);
        std::string body = fixed ? "\"" : "1\r\n\"\r\n";
        if (stop != 1) body += fixed ? "x\\n" : "3\r\nx\\n\r\n";
        if (stop != 1 && stop != 2) body += fixed ? "\"" : "1\r\n\"\r\n";
        if (!fixed && !cancelled) body += "0\r\n\r\n";
        std::string raw;
        std::size_t head;
        do {
          auto bytes = co_await pair.receiver->read(5s);
          CHECK(bytes && !bytes->eof);
          raw.append(bytes->view());
          head = raw.find("\r\n\r\n");
        } while (head == std::string::npos || raw.size() - head - 4 < body.size());
        CHECK(raw.substr(head + 4) == body);
      }
    }
  };
  run().get();
}

TEST(generated_sse_and_json_fields_preserve_boundaries_and_binary_data) {
  std::vector<chhttp::SseEvent> events;
  std::string expected;
  for (unsigned n : {0u, 1u, 15u, 16u, 255u, 256u, 1024u, 1025u, 16364u, 16365u, 65536u}) {
    const std::string text(n, 'x');
    chhttp::SseEvent event{.data = text + std::string("\0\n", 2),
                           .event = "tick", .id = "42",
                           .retry = std::chrono::milliseconds(15)};
    expected += "\"" + text + "\"" + chhttp::format_sse(event);
    expected += ": " + text + "\n\n" + chhttp::format_sse({.data = text});
    events.push_back(std::move(event));
  }
  const auto produce = [&](chhttp::StreamWriter &writer) -> chhttp::Task<void> {
    chhttp::SseWriter sse(writer);
    chhttp::JsonStreamWriter json(writer);
    for (const auto &event : events) {
      const auto text = std::string_view(event.data).substr(0, event.data.size() - 2);
      CHECK(co_await json.string(text));
      CHECK(co_await sse.send(event));
      CHECK(co_await sse.comment(text));
      CHECK(co_await sse.data(text));
    }
  };
  chhttp::Server server({.auto_compress_response = false});
  server.post_async("/", [&](const auto &request, auto &response) -> chhttp::Task<void> {
    CHECK(request.body == expected);
    response.set_stream("application/octet-stream", produce);
    co_return;
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::AsyncClient client("http://127.0.0.1:" + std::to_string(server.port()));
  for (bool fixed : {false, true}) {
    for (bool report : {false, true}) {
      chhttp::Request request;
      request.method = "POST";
      request.set_stream_body(produce, fixed ? std::optional<std::uint64_t>(expected.size())
                                             : std::nullopt);
      chhttp::RequestOptions options;
      std::uint64_t uploaded = 0;
      if (report) options.on_upload_progress = [&](const auto &progress) {
        // The first string is empty and still has two distinct quote writes.
        if (uploaded < 2) CHECK(progress.transferred == uploaded + 1);
        uploaded = progress.transferred;
        return true;
      };
      auto result = client.request(std::move(request), std::move(options)).get();
      CHECK(result && result->status == 200 && result->body == expected);
      CHECK(!report || uploaded == expected.size());
    }
  }
}

TEST(stream_sinks_preserve_plain_tcp_frames_and_upload_progress) {
  std::vector<std::string> parts;
  std::string expected;
  for (const auto size : {0u, 1u, 15u, 16u, 31u, 32u, 255u, 256u, 1024u, 1025u,
                          16376u, 16377u, 16384u, 16385u, 32768u, 65535u, 65536u, 65537u}) {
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

TEST(stress_transport_partial_writes_preserve_bytes_and_reject_concurrent_writers) {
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
  // A loopback provider can accept a whole MiB despite the requested socket
  // buffer size. Exceed the immediate budget to guarantee a queued gather.
  constexpr std::size_t block_size = 16 * 1024;
  std::string payload((chtcp::detail::write_budget + 1) * block_size, '\0');
  for (std::size_t i = 0; i < payload.size(); ++i)
    payload[i] = static_cast<char>(i % 251);
  const auto send = [&]() -> chhttp::Task<void> {
    const std::array<std::size_t, 4> splits{1, 8192, 16383, 127};
    for (std::size_t pos = 0; pos < payload.size(); pos += block_size) {
      const auto block = std::string_view(payload).substr(pos, block_size);
      const auto split = splits[pos / block_size % splits.size()];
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

// Exercise both HTTP serializers after they have returned to their caller.
// A queued write must keep the generated head alive through the last byte.
chhttp::Task<void> check_http_writes(TransportPair &pair, bool force_queue = true) {
  constexpr auto timeout = std::chrono::seconds(5);
  const auto receive = [&](std::string expected) -> chhttp::Task<void> {
    std::string bytes;
    while (bytes.size() < expected.size()) {
      auto chunk = co_await pair.receiver->read(timeout);
      CHECK(chunk && !chunk->eof);
      bytes.append(chunk->view());
    }
    CHECK(bytes == expected);
  };
  chhttp::detail::OutgoingRequest request;
  const auto oversized = std::string(300, 'h') + ".test:65535";
  for (const auto &authority : {std::string("example.test"), std::string("[::1]"),
                                std::string("[2001:db8::2]:1234"), oversized}) {
    const auto url = chhttp::detail::parse_url("https://" + authority + "/");
    CHECK(url && url->authority() == authority && url->origin() == "https://" + authority);
    pair.sender->immediate_writes_ = 64;
    auto write = chhttp::detail::write_request(
        pair.sender, request, "/", timeout, {}, {.url = &*url});
    co_await receive("GET / HTTP/1.1\r\nHost: " + authority +
                     "\r\nContent-Length: 0\r\nConnection: keep-alive\r\nUser-Agent: chhttp/0.4\r\n\r\n");
    CHECK(!(co_await std::move(write)));
  }
  request.method = "POST";
  request.headers.add("content-length", "0");
  request.headers.add("Transfer-Encoding", "chunked");
  request.headers.add("CONTENT-LENGTH", "123");
  chhttp::Request peer;
  peer.method = request.method;
  chhttp::Response response;
  for (auto size : {0u, 4u, 400u, 512u, 1023u, 1024u, 16384u, 24576u, 49152u,
                    65536u, 65537u, 131073u}) {
    const std::string pad(size == 400 ? 1024 : size == 49152 ? 18000 : 1, 'p');
    request.headers.set("X-Pad", pad);
    request.body.assign(size, 'b');
    if (size) request.body[size / 2] = '\0';
    response.body = request.body;
    const auto length = "Content-Length: " + std::to_string(size) + "\r\n";
    unsigned callbacks = 0;
    pair.sender->immediate_writes_ = force_queue ? 64 : 0;
    auto upload = chhttp::detail::write_request(
        pair.sender, request, "/wire", timeout, [&](const chhttp::TransferProgress &progress) {
          CHECK(progress.total == size && progress.transferred <= size);
          ++callbacks;
          return progress.transferred < size;
        });
    if (force_queue) CHECK(pair.sender->pending_write_);
    co_await receive("POST /wire HTTP/1.1\r\n" + length + "X-Pad: " + pad +
                     "\r\nConnection: keep-alive\r\nUser-Agent: chhttp/0.4\r\n\r\n" + request.body);
    const auto error = co_await std::move(upload);
    if (size) {
      // The separate body reports each block. Cancel on the last callback.
      CHECK(callbacks == (size + 65535) / 65536 && error.code == chhttp::Error::cancelled);
      CHECK(error.transfer && error.transfer->phase == chhttp::TransferPhase::request_body &&
            error.transfer->uploaded == size);
    } else CHECK(!error && callbacks == 0);

    pair.sender->immediate_writes_ = force_queue ? 64 : 0;
    auto download = chhttp::detail::write_response(pair.sender, peer, response, timeout);
    if (force_queue) CHECK(pair.sender->pending_write_);
    co_await receive("HTTP/1.1 200 OK\r\nServer: chhttp/0.4\r\nConnection: keep-alive\r\n" +
                     length + "\r\n" + response.body);
    CHECK(!(co_await std::move(download)));
  }
  pair.sender->immediate_writes_ = 64;
  auto head = chhttp::detail::write_response_head(
      pair.sender, peer, response, true, std::nullopt, timeout);
  CHECK(pair.sender->pending_write_);
  co_await receive("HTTP/1.1 200 OK\r\nServer: chhttp/0.4\r\nConnection: keep-alive\r\n"
                   "Transfer-Encoding: chunked\r\n\r\n");
  CHECK(!(co_await std::move(head)));
}

TEST(buffered_upload_stays_alive_for_response_producers_and_loggers) {
  const std::string payload(131073, 'p');
  const auto [type, wire] = chhttp::make_multipart(
      {{.name = "file", .filename = "upload.bin", .content = payload}}, "test-boundary");
  for (bool log : {false, true}) {
    std::atomic<unsigned> logged{};
    chhttp::Server server({.auto_compress_response = false});
    const auto valid = [&](const chhttp::Request &request) {
      return request.body == wire && request.files.size() == 1 &&
             request.files[0].content == payload;
    };
    server.post_async("/plain", [&](const auto &request, auto &response) -> chhttp::Task<void> {
      CHECK(valid(request));
      response.body = request.files[0].content;
      co_return;
    });
    server.post_async("/stream", [&](const auto &request, auto &response) -> chhttp::Task<void> {
      response.set_stream("application/octet-stream", [&](auto &writer) -> chhttp::Task<void> {
        co_await chhttp::sleep_for(std::chrono::milliseconds(1));
        CHECK(valid(request));
        CHECK(co_await writer.write(request.files[0].content));
      });
      co_return;
    });
    if (log) server.set_logger([&](const auto &request, const auto &) {
      if (valid(request)) ++logged;
    });
    CHECK(server.start("127.0.0.1", 0));
    chhttp::AsyncClient client("http://127.0.0.1:" + std::to_string(server.port()));
    for (const auto target : {"/plain", "/stream"}) {
      auto response = client.post(target, wire, type).get();
      CHECK(response && response->status == 200 && response->body == payload);
    }
    server.stop();
    CHECK(logged == (log ? 2u : 0u));
  }
}

TEST(queued_http_writes_preserve_fairness_busy_and_close_results) {
  for (bool separate : {false, true}) {
    TransportPair pair;
    pair.connect(separate);
    const auto run = [&]() -> chhttp::Task<void> {
      co_await chhttp::detail::resume_on(pair.runtime);
      CHECK(pair.sender->sole_socket() == separate);
      constexpr auto timeout = std::chrono::seconds(5);
      // A real socket read is already a yield, unlike processing more
      // pipelined requests from one read buffer.
      pair.sender->immediate_writes_ = 64;
      auto wake = pair.receiver->write("r", timeout);
      auto byte = co_await pair.sender->read(timeout);
      CHECK(byte && byte->view() == "r" && pair.sender->immediate_writes_ == 0);
      CHECK(!(co_await std::move(wake)));
      co_await chhttp::detail::resume_on(pair.runtime);
      int size = 4096;
      CHECK(tcp_io::send_buffer_size(tcp_io::handle(&pair.sender->tcp_), &size) == 0);
      chhttp::Request request;
      chhttp::Response response;
      response.body.assign(131073, 'r');
      pair.sender->immediate_writes_ = 64;
      auto reply = chhttp::detail::write_response(pair.sender, request, response, timeout);
      CHECK(!reply.await_ready() && pair.sender->pending_write_);
      // Sharing a loop keeps large responses on the bounded block writer.
      CHECK(pair.sender->pending_write_->tail.size() == (separate ? response.body.size() : 0));

      chhttp::detail::OutgoingRequest upload;
      upload.method = "POST";
      upload.body.assign(16384, 'p');
      unsigned progress = 0;
      auto busy = co_await chhttp::detail::write_request(
          pair.sender, upload, "/", timeout, [&](const auto &) { ++progress; return true; });
      CHECK(busy.code == chhttp::Error::write && progress == 0);
      CHECK(busy.transfer && busy.transfer->phase == chhttp::TransferPhase::request_body &&
            busy.transfer->uploaded == 0);
      pair.sender->close();
      const auto cancelled = co_await std::move(reply);
      CHECK(cancelled.code == chhttp::Error::cancelled && !pair.sender->pending_write_);
    };
    run().get();
  }
}

TEST(http_writes_keep_queued_headers_body_and_progress_intact) {
  TransportPair pair;
  pair.connect();
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    pair.limit_buffers();
    co_await check_http_writes(pair);
    // Allow the first gathered write to reach the socket. The small buffers
    // also exercise resuming a short write in the middle of the body.
    co_await check_http_writes(pair, false);
    chhttp::detail::OutgoingRequest request;
    constexpr auto timeout = std::chrono::seconds(5);
    request.headers.add("Transfer-Encoding", "bad\r\nvalue");
    const auto invalid = co_await chhttp::detail::write_request(pair.sender, request, "/", timeout);
    CHECK(invalid.code == chhttp::Error::protocol && !pair.sender->pending_write_);
    request.headers = {};
    request.body = "small";
    pair.sender->immediate_writes_ = 64;
    auto upload = chhttp::detail::write_request(pair.sender, request, "/", timeout);
    CHECK(pair.sender->pending_write_);
    pair.sender->close();
    const auto cancelled = co_await std::move(upload);
    CHECK(cancelled.code == chhttp::Error::cancelled && cancelled.transfer);
    CHECK(cancelled.transfer->phase == chhttp::TransferPhase::request_body);
    CHECK(!pair.sender->pending_write_);
  };
  run().get();
}

TEST(response_consumers_start_each_redirect_with_the_original_capture) {
  chhttp::Server server;
  server.get("/hop", [](const auto &, auto &response) {
    response.set_redirect("/end", 307);
    response.body = "first";
  });
  server.get("/end", [](const auto &, auto &response) { response.body = "second"; });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::AsyncClient client("http://127.0.0.1:" + std::to_string(server.port()));
  for (bool async : {false, true}) {
    for (bool with_head : {false, true}) {
      std::size_t position = 0;
      std::string received;
      auto consume = [&, local = std::size_t{}](std::string_view part) mutable {
        if (!with_head && received.size() == 5) position = 0;
        if (position != local) return false;
        position += part.size();
        local += part.size();
        received.append(part);
        return true;
      };
      chhttp::RequestOptions options;
      if (with_head)
        options.on_response_head = [&](const auto &) { position = 0; return true; };
      if (async) {
        options.on_data_async = [consume](std::string_view part) mutable -> chhttp::Task<bool> {
          co_await chhttp::sleep_for(std::chrono::milliseconds(1));
          co_return consume(part);
        };
      } else {
        options.on_data = consume;
      }
      auto result = client.get("/hop", {}, std::move(options)).get();
      CHECK(result && result->status == 200 && result->body.empty());
      CHECK(received == "firstsecond" && position == 6);
    }
  }
}

TEST(client_generated_headers_preserve_order_and_update_host_on_redirect) {
  const auto report = [](const chhttp::Request &request, chhttp::Response &response) {
    for (const auto &[name, value] : request.headers)
      response.body += name + ": " + value + "\n";
  };
  chhttp::Server target;
  target.get("/end", report);
  CHECK(target.start("127.0.0.1", 0));
  const auto destination = "127.0.0.1:" + std::to_string(target.port());
  chhttp::Server source;
  source.get("/first", report);
  source.get("/next", [&](const auto &, auto &response) {
    response.set_redirect("http://" + destination + "/end", 307);
  });
  CHECK(source.start("127.0.0.1", 0));
  const auto origin = "127.0.0.1:" + std::to_string(source.port());
  chhttp::Client client("http://" + origin);
  const std::string tail = "Content-Length: 0\nConnection: keep-alive\nUser-Agent: chhttp/0.4\n";
  std::string encoding;
#ifdef CHHTTP_HAS_COMPRESSION
  encoding = "Accept-Encoding: gzip, deflate, br, zstd\n";
#endif
  auto first = client.get("/first");
  CHECK(first && first->body == "Host: " + origin + "\n" + encoding + tail);
  auto next = client.get("/next");
  CHECK(next && next->body == encoding + "Host: " + destination + "\n" + tail);
  auto plain = client.get("/next", {}, {.auto_decompress = false});
  CHECK(plain && plain->body == "Host: " + destination + "\n" + tail);
  auto custom = client.get("/first", {{"Accept-Encoding", "identity"}, {"Host", "old"}});
  CHECK(custom && custom->body == "Accept-Encoding: identity\nHost: " + origin + "\n" + tail);
  const chhttp::Headers supplied{{"X-First", "a"}, {"host", "old"}, {"X-Next", "b"},
                                 {"HOST", "again"}, {"User-Agent", "custom"}};
  const std::string prefix = "X-First: a\nX-Next: b\nUser-Agent: custom\n";
  const std::string generated = "Content-Length: 0\nConnection: keep-alive\n";
  auto fields = client.get("/first", supplied);
  CHECK(fields && fields->body == prefix + "Host: " + origin + "\n" + encoding + generated);
  auto redirected = client.get("/next", supplied);
  CHECK(redirected && redirected->body == prefix + encoding + "Host: " + destination +
                                              "\n" + generated);
  auto kept = client.get("/next", {{"aCCEPT-Encoding", "identity"}, {"x", "ok"}});
  CHECK(kept && kept->body == "aCCEPT-Encoding: identity\nx: ok\nHost: " + destination +
                                "\n" + tail);

  chhttp::ClientOptions options;
  options.default_headers = {{"X-Marker", "default"}, {"User-Agent", "mine"},
                             {"Cookie", "id=1"}, {"Authorization", "my-token"}};
  chhttp::Client configured("http://" + origin, options);
  const std::string credentials = "Cookie: id=1\nAuthorization: my-token\n";
  const std::string defaults = "X-Marker: default\nUser-Agent: mine\n";
  auto inherited = configured.get("/first");
  CHECK(inherited && inherited->body == defaults + credentials + "Host: " + origin +
                                         "\n" + encoding + generated);
  chhttp::Headers mixed{{"x-marker", "a"}, {"HOST", "old"}, {"X-Marker", "b"}};
  const std::string merged = "x-marker: a\nX-Marker: b\nUser-Agent: mine\n";
  auto combined = configured.get("/first", mixed);
  CHECK(combined && combined->body == merged + credentials + "Host: " + origin +
                                       "\n" + encoding + generated);
  auto followed = configured.get("/next", mixed);
  CHECK(followed && followed->body == merged + encoding + "Host: " + destination +
                                       "\n" + generated);
  options.default_headers.add("x-marker", "ignored");
  auto duplicate = chhttp::Client("http://" + origin, options).get("/first");
  CHECK(duplicate && duplicate->body == inherited->body);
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
      if (!close) CHECK(error.system_code == tcp_io::timed_out);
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
  // Writing before the handshake forces WANT_READ. The retry must be
  // independent of the transient caller buffer, even if it has been reused.
  using Lifetime = chhttp::detail::Connection::Lifetime;
  {
    std::shared_ptr<chhttp::WebSocket::Channel> client, server;
    TransportPair fresh;
    fresh.connect();
    const auto handshake_write = [&]() -> chhttp::Task<void> {
      const auto timeout = std::chrono::seconds(5);
      co_await chhttp::detail::resume_on(fresh.runtime);
      CHECK(!fresh.sender->enable_tls(client_context.get(), false, "127.0.0.1"));
      CHECK(!fresh.receiver->enable_tls(server_context.get(), true));
      std::string temporary(425, 'x');
      auto pending = fresh.sender->start_write(temporary, timeout, Lifetime::transient);
      CHECK(!pending.await_ready());
      std::fill(temporary.begin(), temporary.end(), 'y');
      CHECK(!(co_await fresh.receiver->handshake(timeout)));
      CHECK(!(co_await std::move(pending)));
      auto chunk = co_await fresh.receiver->read(timeout);
      CHECK(chunk && chunk->view() == std::string(425, 'x'));

      // A masked 64 KiB frame has a 14-byte header. Its key must carry
      // over at an offset of two bytes into subsequent TLS records.
      client = chhttp::detail::make_websocket_channel(fresh.sender, {}, true, {}, timeout);
      server = chhttp::detail::make_websocket_channel(fresh.receiver, {}, false, {}, timeout);
      chhttp::WebSocket sender(client), receiver(server);
      for (bool partial : {false, true}) {
        if (partial) {
          SSL_set_mode(fresh.sender->ssl_, SSL_MODE_ENABLE_PARTIAL_WRITE);
          CHECK(SSL_set_max_send_fragment(fresh.sender->ssl_, 4096) == 1);
        }
        for (auto size : {0u, 16376u, 16377u, 24576u, 32769u, 49152u, 65520u,
                          65535u, 65536u, 65537u, 131073u}) {
          std::string expected(size, 'x');
          for (std::size_t i = 0; i < size; ++i) expected[i] = static_cast<char>(i * 37);
          auto bytes = expected;
          fresh.sender->immediate_writes_ = 64;
          auto sending = sender.send_binary(std::as_bytes(std::span(bytes)));
          CHECK(!sending.ready());
          std::fill(bytes.begin(), bytes.end(), 'y');
          auto message = co_await receiver.read();
          CHECK(co_await std::move(sending));
          CHECK(message && message->data == expected);
        }
      }
    };
    handshake_write().get();
  }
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
    const auto server_mode = SSL_get_mode(pair.sender->ssl_);
    SSL_set_mode(pair.receiver->ssl_, SSL_MODE_RELEASE_BUFFERS);
    const auto client_mode = SSL_get_mode(pair.receiver->ssl_);
    auto server_handshake = pair.sender->handshake(timeout);
    CHECK(!(co_await pair.receiver->handshake(timeout)));
    CHECK(!(co_await std::move(server_handshake)));
    CHECK(SSL_get_mode(pair.sender->ssl_) == server_mode);
    CHECK(SSL_get_mode(pair.receiver->ssl_) == client_mode);
    SSL_clear_mode(pair.receiver->ssl_, SSL_MODE_RELEASE_BUFFERS);
    // A server can wait for the first request before any application
    // bytes arrive. Empty probes must leave the first actual read armed.
    chhttp::detail::Connection::ReadChunk empty;
    for (int i = 0; i < 2; ++i) {
      CHECK(pair.sender->read_tls_record(empty, true) == SSL_ERROR_WANT_READ);
      CHECK(empty.empty() && pair.sender->trim_first_read_ && pair.sender->trim_first_idle_);
    }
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
    CHECK(SSL_set_max_send_fragment(pair.sender->ssl_, 4096) == 1);
    co_await check_http_writes(pair);
    CHECK(SSL_set_max_send_fragment(pair.sender->ssl_, 16384) == 1);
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
    // A transient partial write must also own the unsent suffix while
    // the socket is backpressured. Force the first record into the queue.
    pair.sender->immediate_writes_ = 64;
    std::string transient(partial);
    auto queued = pair.sender->start_write(transient, timeout, Lifetime::transient);
    CHECK(!queued.await_ready());
    std::fill(transient.begin(), transient.end(), 'x');
    received.clear();
    while (received.size() < partial.size()) {
      auto chunk = co_await pair.receiver->read(timeout);
      CHECK(chunk && !chunk->eof);
      received.append(chunk->view());
    }
    CHECK(!(co_await std::move(queued)));
    CHECK(received == partial);
    SSL_clear_mode(pair.sender->ssl_, SSL_MODE_ENABLE_PARTIAL_WRITE);

    // Hold more records than there are shared blocks. Both the pooled
    // storage and the independent fallback must retain their original bytes.
    auto large = pair.sender->write_buffered(payload, timeout);
    std::vector<chhttp::detail::Connection::ReadChunk> held;
    std::size_t retained = 0;
    while (held.size() < 5) {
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

    // A large write in the other direction can take the drained allocation.
    // The two peers must still own distinct BIOs at every step.
    const auto storage_of = [](BIO *bio) {
      BUF_MEM *storage = nullptr;
      CHECK(BIO_get_mem_ptr(bio, &storage) > 0 && storage);
      return storage;
    };
    auto *output = SSL_get_wbio(pair.sender->ssl_);
    auto *input = SSL_get_rbio(pair.receiver->ssl_);
    auto *other_output = SSL_get_wbio(pair.receiver->ssl_);
    auto *original = storage_of(output);
    CHECK(original->max >= chhttp::detail::tls_record_size);
    const auto block = std::string_view(payload).substr(0, chhttp::detail::tls_record_size);
    auto reverse = pair.receiver->write_buffered(block, timeout);
    received.clear();
    while (received.size() < block.size()) {
      auto chunk = co_await pair.sender->read(timeout);
      CHECK(chunk && !chunk->eof);
      received.append(chunk->view());
    }
    CHECK(!(co_await std::move(reverse)) && received == block);
    CHECK(storage_of(output) != original && storage_of(other_output) == original);

    // Pending output makes the previous allocation ineligible for reuse.
    std::string_view unsent = "held";
    auto step = pair.receiver->submit_tls(unsent);
    CHECK(step.error == SSL_ERROR_NONE && unsent.empty());
    const auto pending_output = BIO_ctrl_pending(other_output);
    CHECK(pending_output > 0);
    auto forward = pair.sender->write_buffered(block, timeout);
    CHECK(BIO_ctrl_pending(other_output) == pending_output);
    CHECK(storage_of(other_output) == original);
    CHECK(!(co_await pair.receiver->flush_tls(timeout)));
    received.clear();
    while (received.size() < block.size()) {
      auto chunk = co_await pair.receiver->read(timeout);
      CHECK(chunk && !chunk->eof);
      received.append(chunk->view());
    }
    CHECK(!(co_await std::move(forward)) && received == block);
    auto held_record = co_await pair.sender->read(timeout);
    CHECK(held_record && held_record->view() == "held");
    CHECK(!pair.sender->trim_first_read_ && pair.sender->trim_first_idle_);

    pair.sender->schedule_idle_cleanup();
    pair.receiver->schedule_idle_cleanup();
    CHECK(pair.sender->cleanup_scheduled_ && pair.receiver->cleanup_scheduled_);
    CHECK(pair.sender->trim_first_read_ && !pair.sender->trim_first_idle_);
    CHECK(pair.sender->read_tls_record(empty, true) == SSL_ERROR_WANT_READ);
    CHECK(!pair.sender->trim_first_read_ && !pair.sender->trim_first_idle_);
    CHECK(!pair.receiver->trim_first_read_ && !pair.receiver->trim_first_idle_);

    // Place complete records directly in the peer's input BIO to make the
    // buffered path independent of how the OS splits TCP packets.
    const auto buffer_record = [&](std::string_view data) {
      auto step = pair.sender->submit_tls(data);
      CHECK(step.error == SSL_ERROR_NONE && data.empty());
      std::array<char, 1024> packet;
      const auto n = BIO_read(SSL_get_wbio(pair.sender->ssl_), packet.data(), packet.size());
      CHECK(n > 0 && BIO_write(SSL_get_rbio(pair.receiver->ssl_), packet.data(), n) == n);
    };
    buffer_record("one");
    buffer_record("two");
    buffer_record("three");
    // Data can arrive after the timer is armed. Keep all three records.
    const auto pending_bytes = BIO_ctrl_pending(input);
    CHECK(pending_bytes > 0);
    co_await chhttp::sleep_for(std::chrono::milliseconds(350));
    co_await chhttp::detail::resume_on(pair.runtime);
    CHECK(!pair.sender->cleanup_scheduled_ && !pair.receiver->cleanup_scheduled_);
    CHECK(pair.receiver->trim_first_read_ && pair.receiver->trim_first_idle_);
    CHECK(BIO_ctrl_pending(input) == pending_bytes);
    CHECK(BIO_ctrl_pending(output) == 0);
    CHECK(storage_of(output)->max < chhttp::detail::tls_record_size);
    int checks = 0;
    const std::function<bool()> stop_after_read = [&] { return ++checks == 2; };
    auto first_read = pair.receiver->start_read(timeout, true);
    CHECK(first_read.await_ready() && !first_read.frame);
    auto first_record = co_await std::move(first_read);
    CHECK(first_record && first_record->view() == "one");
    CHECK(!pair.receiver->trim_first_read_ && pair.receiver->trim_first_idle_);
    auto result = co_await pair.receiver->start_read(timeout, true, &stop_after_read);
    CHECK(!result && result.error().code == chhttp::Error::cancelled && checks == 2);
    auto last_read = pair.receiver->start_read(timeout, false);
    CHECK(last_read.await_ready() && !last_read.frame);
    auto last_record = co_await std::move(last_read);
    CHECK(last_record && last_record->view() == "three");
    CHECK(first_record->view() == "one");

    // Split one TLS record inside its header, then inside the ciphertext.
    // The callback keeps the plaintext while the transport can reuse its input.
    {
      chhttp::detail::ReadBuffer buffer;
      buffer.append("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n");
      chhttp::detail::HttpReadOptions options;
      std::string delivered;
      options.on_data = [&](std::string_view bytes) -> chhttp::Task<bool> {
        co_await chhttp::sleep_for(std::chrono::milliseconds(1));
        delivered.append(bytes);
        co_return true;
      };
      auto response = chhttp::detail::read_response(pair.receiver, buffer, "GET", options);
      std::string_view text = "hello";
      CHECK(pair.sender->submit_tls(text).error == SSL_ERROR_NONE && text.empty());
      std::array<char, 1024> packet;
      const int size = BIO_read(SSL_get_wbio(pair.sender->ssl_), packet.data(), packet.size());
      CHECK(size > 8);
      const std::string_view record(packet.data(), static_cast<std::size_t>(size));
      for (auto part : {record.substr(0, 2), record.substr(2, 6), record.substr(8)}) {
        CHECK(pair.receiver->pending_read_ && pair.receiver->pending_read_->short_lived);
        pair.receiver->finish_read(chhttp::detail::Connection::ReadChunk::copy_of(part));
      }
      auto result = co_await std::move(response);
      CHECK(result && delivered == "hello" && buffer.empty());
      CHECK(first_record->view() == "one" && last_record->view() == "three");
    }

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
    pair.receiver->schedule_idle_cleanup();
    CHECK(!pair.receiver->cleanup_scheduled_ && input.view() == "next");
    input.consume(4);
    CHECK(input.large_for_idle());
    pair.receiver->schedule_idle_cleanup();
    CHECK(pair.receiver->cleanup_scheduled_);
    auto reading = pair.receiver->raw_read(std::chrono::seconds(2));
    CHECK(!(co_await pair.sender->write("a", std::chrono::seconds(2))));
    auto first = co_await std::move(reading);
    CHECK(first && first->view() == "a");
    CHECK(!pair.receiver->cleanup_scheduled_);
    input.append(std::string(24 * 1024, 'y'));
    input.clear();
    pair.receiver->schedule_idle_cleanup();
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
TEST(tls_stream_preserves_overwritten_blocks_for_chunked_and_close_delimited_responses) {
  auto certificate = make_certificate();
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  options.tls = chhttp::TlsServerOptions{.certificate_file = certificate.certificate,
                                        .private_key_file = certificate.key};
  chhttp::Server server(options);
  constexpr std::array sizes{1u, 4u, 18u, 22u, 23u, 64u, 255u, 256u, 1023u,
                             1024u, 1025u, 1024u, 22u, 4u};
  std::vector<std::string> blocks;
  std::string expected, reversed;
  for (unsigned i = 0; i < 256; ++i) {
    blocks.emplace_back(sizes[i % sizes.size()], static_cast<char>(i));
    expected += blocks.back();
  }
  // Cross a record at each side of the chunk header and trailing CRLF.
  for (const auto size : {16375u, 16376u, 16383u, 16384u, 16385u, 32760u, 32761u,
                          32762u, 49146u, 65527u, 65528u, 65535u, 65536u, 65537u, 131073u}) {
    blocks.emplace_back(size, static_cast<char>(size));
    expected += blocks.back();
  }
  for (auto it = blocks.rbegin(); it != blocks.rend(); ++it) reversed += *it;
  server.get_async("/", [&](const auto &request, auto &response) -> chhttp::Task<void> {
    const bool reverse = request.get_param("reverse") == "1";
    response.set_stream("application/octet-stream", [&, reverse](auto &writer) -> chhttp::Task<void> {
      for (std::size_t i = 0; i < blocks.size(); ++i) {
        auto temporary = blocks[reverse ? blocks.size() - 1 - i : i];
        auto pending = writer.write(temporary);
        temporary.assign(temporary.size(), '!');
        CHECK(co_await std::move(pending));
      }
    });
    co_return;
  });
  server.post_async("/upload", [&](const auto &request, auto &response) -> chhttp::Task<void> {
    response.status = request.body == expected ? 204 : 400;
    co_return;
  });
  CHECK(server.start("127.0.0.1", 0));
  chhttp::ClientOptions client_options;
  client_options.tls.use_system_certificates = false;
  client_options.tls.ca_file = certificate.certificate;
  const auto url = "https://127.0.0.1:" + std::to_string(server.port());
  chhttp::Client client(url, client_options);
  for (auto version : {11u, 10u}) {
    chhttp::Request request;
    request.version = version;
    // The close-delimited reply must finish before the server's 30 s idle timeout.
    auto result = client.request(std::move(request), {.read_timeout = std::chrono::seconds(3)});
    CHECK(result && result->body == expected);
    if (version == 10) CHECK(result->headers.get("Connection") == "close");
    CHECK((result->headers.get("Transfer-Encoding") == "chunked") == (version == 11));
  }
  // Both producers cross the loop's immediate write limit and reuse their
  // inputs before awaiting completion. Pending writes must stay independent.
  chhttp::AsyncClient concurrent(url, client_options);
  for (bool fixed : {false, true}) {
    chhttp::Request upload;
    upload.method = "POST";
    upload.target = "/upload";
    upload.set_stream_body([&](auto &writer) -> chhttp::Task<void> {
      for (const auto &block : blocks) {
        auto temporary = block;
        auto pending = writer.write(temporary);
        temporary.assign(temporary.size(), '!');
        CHECK(co_await std::move(pending));
      }
    }, fixed ? std::optional<std::uint64_t>(expected.size()) : std::nullopt);
    auto result = concurrent.request(std::move(upload)).get();
    CHECK(result && result->status == 204);
  }
  auto forward = concurrent.get("/");
  auto backward = concurrent.get("/?reverse=1");
  auto first = forward.get();
  auto second = backward.get();
  CHECK(first && first->body == expected);
  CHECK(second && second->body == reversed);
}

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
  for (const auto size : {1u, 16384u, 49152u, 65536u}) {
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
      pair.sender->schedule_idle_cleanup();
      CHECK(pair.sender->cleanup_scheduled_);
      auto writing = pair.sender->write(std::string(4 * 1024 * 1024, 'x'),
                                         std::chrono::milliseconds(30));
      CHECK(!writing.ready());
      auto busy = co_await pair.sender->write("concurrent", std::chrono::seconds(1));
      CHECK(busy.code == chhttp::Error::write && busy.system_code == 0);
      CHECK(busy.message == "Concurrent writes are not supported");
      if (close) pair.sender->close();
      auto error = co_await std::move(writing);
      CHECK(error.code == (close ? chhttp::Error::cancelled : chhttp::Error::timeout));
      CHECK(error.message == (close ? "Connection closed" : "Socket write timed out"));
      CHECK(error.system_code == (close ? 0 : tcp_io::timed_out));
    };
    run().get();
    // Synchronize after the timeout callback finishes closing its TCP handle.
    auto error = pair.sender->write("closed", std::chrono::seconds(1)).get();
    CHECK(error.code == chhttp::Error::write);
    CHECK(error.message == "Connection is closed" && error.system_code == 0);
  }
}

TEST(transport_immediate_writes_yield_to_loop_timers) {
  for (bool chunked : {false, true}) {
    TransportPair pair;
    pair.connect();
    struct Probe {
      tcp_io::Timer timer{};
      std::shared_ptr<Probe> keep;
      std::size_t writes{0};
      std::optional<std::size_t> observed;
    };
    auto probe = std::make_shared<Probe>();
    auto run = [&]() -> chhttp::Task<void> {
      co_await chhttp::detail::resume_on(pair.runtime);
      CHECK(tcp_io::timer_init(pair.runtime->loop(), &probe->timer) == 0);
      probe->keep = probe;
      probe->timer.data = probe.get();
      tcp_io::timer_start(&probe->timer, [](tcp_io::Timer *timer) {
        auto *state = static_cast<Probe *>(timer->data);
        state->observed = state->writes;
        tcp_io::close(tcp_io::handle(timer), [](tcp_io::Handle *handle) {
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

TEST(repeated_chunk_headers_preserve_callback_order_limits_and_buffer) {
  TransportPair pair;
  pair.connect();
  auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(pair.runtime);
    enum class Stop { none, data, progress, limit, delimiter, cancelled };
    for (const std::string_view line : {"1\r\n", "01;name=test\r\n"}) {
      for (auto stop : {Stop::none, Stop::data, Stop::progress, Stop::limit,
                        Stop::delimiter, Stop::cancelled}) {
        std::string wire = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
        wire.append(line).append("a\r\n").append(line).append("b");
        wire.append(stop == Stop::delimiter ? "!\n" : "\r\n");
        wire.append(line).append("c\r\n1;next\r\nd\r\n0\r\nX-End: yes\r\n\r\nNEXT");
        chhttp::detail::ReadBuffer input;
        input.append(std::move(wire));
        chhttp::detail::HttpReadLimits read_limits;
        chhttp::detail::HttpReadOptions options{.limits = read_limits};
        read_limits.max_body_size = stop == Stop::limit ? 2 : 4;
        std::string received;
        std::uint64_t progress = 0;
        options.cancelled = [&] { return stop == Stop::cancelled && progress == 1; };
        options.on_data = [&](std::string_view data) {
          received += data;
          return stop != Stop::data || received.size() != 2;
        };
        chhttp::detail::DownloadProgress download;
        options.progress = &download;
        download.update = [&](const chhttp::TransferProgress &update) {
          CHECK(!update.total && update.transferred == progress + 1);
          progress = update.transferred;
          return stop != Stop::progress || progress != 2;
        };
        auto result = co_await chhttp::detail::read_response(pair.receiver, input, "GET", options);
        if (stop == Stop::none) {
          CHECK(result && result->headers.get("X-End") == "yes");
          CHECK(received == "abcd" && progress == 4 && input.view() == "NEXT");
        } else if (stop == Stop::limit) {
          CHECK(!result && result.error().code == chhttp::Error::body_too_large);
          CHECK(received == "ab" && progress == 2 && input.view().starts_with("c\r\n"));
        } else if (stop == Stop::delimiter) {
          CHECK(!result && result.error().code == chhttp::Error::protocol);
          CHECK(received == "ab" && progress == 2 && input.view().starts_with("!\n"));
        } else {
          CHECK(!result && result.error().code == chhttp::Error::cancelled);
          CHECK(received == (stop == Stop::cancelled ? "a" : "ab"));
          CHECK(progress == (stop == Stop::progress ? 2u : 1u));
          CHECK(input.view().starts_with("b\r\n"));
        }
      }
    }
  };
  run().get();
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
    // Vary the entire separator, including both CRLFs. A control byte
    // even in the middle of the third extension must end a matching run.
    for (std::size_t width = 5; width <= 34; ++width) {
      const std::string line = width < 7 ? std::string(width - 5, '0') + "3"
                                        : "3;" + std::string(width - 6, 'a');
      const std::string first = head + line + "\r\nabc\r\n" + line + "\r\ndef\r\n";
      for (std::size_t i = 0; i < line.size(); ++i) {
        std::string last = line;
        if (i) last[i] = '\x01';
        chhttp::detail::ReadBuffer input;
        input.append(first + last + "\r\nghi\r\n0\r\n\r\nnext");
        auto result = co_await chhttp::detail::read_response(pair.receiver, input, "GET", {});
        if (i) {
          CHECK(!result && result.error().code == chhttp::Error::protocol);
        } else {
          CHECK(result && result->body == "abcdefghi" && input.view() == "next");
        }
      }
    }
    // Cover both sides of the fixed-width copy and every small tail.
    for (unsigned n = 1; n <= 17; ++n) {
      char digits[4];
      const auto end = std::to_chars(digits, digits + sizeof(digits), n, 16).ptr;
      for (const auto copies : {2u, 3u, 16u, 17u}) {
        std::string wire = head, expected;
        for (unsigned i = 0; i < copies; ++i) {
          const std::string part(n, static_cast<char>(i));
          wire.append(digits, end).append(";kind=x\r\n").append(part).append("\r\n");
          expected += part;
        }
        chhttp::detail::ReadBuffer input;
        input.append(wire + "0\r\n\r\nnext");
        auto response = co_await chhttp::detail::read_response(
            pair.receiver, input, "GET", {.limits = {.max_body_size = expected.size()}});
        CHECK(response && response->body == expected && input.view() == "next");
      }
    }
    for (const bool extensions : {false, true}) {
      std::string wire = head, expected;
      for (unsigned n = 1; n <= 15; ++n) {
        const auto payload = std::string(n, static_cast<char>(n));
        wire += "0123456789AbCdEf"[n];
        if (extensions) wire += n % 2 ? ";x=1" : ";x=2";
        wire += "\r\n" + payload + "\r\n";
        expected += payload;
      }
      chhttp::detail::ReadBuffer input;
      input.append(wire + "0\r\nX-End: yes\r\n\r\nnext");
      auto result = co_await chhttp::detail::read_response(
          pair.receiver, input, "GET", {.limits = {.max_body_size = expected.size()}});
      CHECK(result && result->body == expected && input.view() == "next");
      CHECK(result->headers.get("X-End") == "yes");
    }
    for (const auto &suffix : {"2;v=3\r\nxy!!", "2;v=\n\r\nxy\r\n", "G;v=3\r\nxy\r\n"}) {
      chhttp::detail::ReadBuffer input;
      input.append(head + "1;v=1\r\na\r\n2;v=2\r\nbc\r\n" + suffix + "0\r\n\r\n");
      auto result = co_await chhttp::detail::read_response(pair.receiver, input, "GET", {});
      CHECK(!result && result.error().code == chhttp::Error::protocol);
    }
    {
      chhttp::detail::ReadBuffer input;
      input.append(head + "1\r\na\r\n2\r\nbc\r\n3\r\ndef\r\n0\r\n\r\n");
      auto result = co_await chhttp::detail::read_response(
          pair.receiver, input, "GET", {.limits = {.max_body_size = 5}});
      CHECK(!result && result.error().code == chhttp::Error::body_too_large);
      CHECK(input.view() == "def\r\n0\r\n\r\n");
    }
    {
      chhttp::detail::ReadBuffer input;
      input.append(head + "1\r\na\r\n2\r\nbc\r\n4\r\nde");
      auto writing = pair.sender->write("fg\r\n0\r\n\r\n", std::chrono::seconds(5));
      auto result = co_await chhttp::detail::read_response(pair.receiver, input, "GET", {});
      CHECK(result && result->body == "abcdefg" && input.empty());
      CHECK(!(co_await std::move(writing)));
    }
    for (const std::string_view line : {"3", "003", "3;x=y"}) {
      chhttp::detail::ReadBuffer input;
      std::string wire = head;
      for (const std::string_view part : {"abc", "def", "ghi"})
        wire.append(line).append("\r\n").append(part).append("\r\n");
      input.append(wire + "0\r\nX-End: ok\r\n\r\nnext");
      auto result = co_await chhttp::detail::read_response(
          pair.receiver, input, "GET", {.limits = {.max_body_size = 9}});
      CHECK(result && result->body == "abcdefghi" && input.view() == "next");
      CHECK(result->headers.get("X-End") == "ok");
    }
    {
      chhttp::detail::ReadBuffer input;
      input.append(head + run + "3;x=z\r\njkl\r\n0\r\nX-End: ok\r\n\r\nnext");
      auto result = co_await chhttp::detail::read_response(
          pair.receiver, input, "GET", {.limits = {.max_body_size = 12}});
      CHECK(result && result->body == "abcdefghijkl" && input.view() == "next");
      CHECK(result->headers.get("X-End") == "ok");
    }
    {
      chhttp::detail::ReadBuffer input;
      input.append(head + run + "0\r\n\r\n");
      auto result = co_await chhttp::detail::read_response(
          pair.receiver, input, "GET", {.limits = {.max_body_size = 8}});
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
      chhttp::detail::HttpReadLimits read_limits;
      chhttp::detail::HttpReadOptions options{.limits = read_limits};
      read_limits.max_header_size = head.size() - (valid ? 0 : 1);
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
          chhttp::detail::HttpReadLimits read_limits;
          chhttp::detail::HttpReadOptions options{.limits = read_limits};
          read_limits.max_body_size = size;
          std::string delivered;
          if (streaming) options.on_data = [&](std::string_view data) {
            delivered.append(data);
            return true;
          };
          std::uint64_t progress = 0;
          chhttp::detail::DownloadProgress download;
          options.progress = &download;
          download.update = [&](const chhttp::TransferProgress &value) {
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
      chhttp::detail::HttpReadLimits read_limits;
      chhttp::detail::HttpReadOptions options{.limits = read_limits};
      read_limits.max_body_size = cancelled ? 65537 : 65536;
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
        chhttp::detail::HttpReadLimits read_limits;
        chhttp::detail::HttpReadOptions options{.limits = read_limits};
        read_limits.max_body_size = 4;
        unsigned delivered = 0;
        const auto consume = [&](std::string_view data) {
          CHECK(data == "body");
          ++delivered;
          return true;
        };
        if (awaited) {
          options.on_data = [&](std::string_view data) -> chhttp::Task<bool> {
            co_await chhttp::sleep_for(std::chrono::milliseconds(1));
            co_return consume(data);
          };
        } else {
          options.on_data = consume;
        }
        chhttp::detail::DownloadProgress download;
        options.progress = &download;
        download.update = [&](const chhttp::TransferProgress &progress) {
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

  // Exercise each lane and the overlapping tail with non-letters that
  // differ by the ASCII case bit, including embedded NUL and high bytes.
  for (const auto n : {7u, 8u, 9u, 15u, 16u, 17u, 23u, 24u, 25u, 33u}) {
    std::string key(n, 'A'), query(n, 'a');
    chhttp::Headers headers{{key, "value"}};
    for (unsigned i = 0; i < n; ++i) {
      for (unsigned byte = 0; byte < 256; ++byte) {
        key[i] = static_cast<char>(byte);
        query[i] = static_cast<char>(byte ^ 0x20);
        headers.begin()->first[i] = key[i];
        const bool expected = fold(byte) == fold(byte ^ 0x20);
        CHECK(chhttp::detail::iequals(key, query) == expected);
        CHECK(chhttp::detail::istarts_with(key + "tail", query) == expected);
        CHECK(headers.contains(query) == expected);
      }
      key[i] = headers.begin()->first[i] = 'A';
      query[i] = 'a';
    }
  }
}

TEST(header_lookup_and_removal_preserve_order_across_many_duplicates) {
  chhttp::Headers fields;
  std::vector<std::string> values;
  for (int i = 0; i < 33; ++i) {
    fields.add("X-Unrelated", std::to_string(i));
    values.push_back("v" + std::to_string(i));
    fields.add(i % 2 ? "Set-Cookie" : "SET-COOKIE", values.back());
    CHECK(fields.get("set-cookie") == "v0");
    CHECK(fields.get_all("sEt-CoOkIe") == values);
  }
  CHECK(fields.erase("SeT-cOoKiE"));
  CHECK(fields.get("set-cookie", "fallback") == "fallback");
  CHECK(fields.get_all("set-cookie").empty());
  CHECK(fields.size() == values.size());
  int index = 0;
  for (const auto &[key, value] : fields)
    CHECK(key == "X-Unrelated" && value == std::to_string(index++));

  for (const auto length : {3u, 64u}) {
    const std::string name(length, 'A'), folded(length, 'a');
    for (bool from_value : {false, true}) {
      chhttp::Headers aliases{{name, folded}, {"Keep", "one"},
                              {folded, "two"}, {"Keep", "three"}};
      const auto &field = *aliases.begin();
      CHECK(aliases.erase(from_value ? field.second : field.first));
      CHECK(aliases.size() == 2 && !aliases.contains(name));
      CHECK(aliases.begin()->second == "one" && (aliases.begin() + 1)->second == "three");
    }
  }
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
  const auto retry = std::chrono::milliseconds::min();
  const auto line = std::string(8191, 'x');
  CHECK(chhttp::format_sse({.data = line + "\n\n" + line, .event = "tick",
                            .id = "1", .retry = retry}) ==
        "event: tick\nid: 1\nretry: " + std::to_string(retry.count()) +
            "\ndata: " + line + "\ndata: \ndata: " + line + "\n\n");
}

TEST(sse_fragmented_data_survives_split_crlf_and_subsequent_events) {
  const std::string line(65535, 'z');
  for (auto split : {1u, 7u, 16u, 31u, 64u, 4096u}) {
    chhttp::SseParser parser({.max_line_size = line.size() + 6});
    std::vector<std::string> events;
    parser.on_message([&](const auto &event) { events.push_back(event.data); });
    CHECK(!parser.feed("data: "));
    for (std::size_t i = 0; i < line.size(); i += split)
      CHECK(!parser.feed(std::string_view(line).substr(i, split)));
    CHECK(!parser.feed("\r"));
    CHECK(!parser.feed("\n\r\ndata: a\n"));
    CHECK(!parser.feed("data: " + line + "\n\ndata: \r"));
    CHECK(!parser.feed("\n\r\ndata: incomplete"));
    CHECK(!parser.finish());
    CHECK(events == std::vector<std::string>({line, "a\n" + line, ""}));
  }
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
  for (auto size : {0u, 23u, 32u, 1023u, 1024u, 1025u}) {
    std::string data(size, 'a');
    if (size) data[size / 2] = '\0';
    const auto wire = chhttp::format_sse({.data = data});
    auto pending = sse.data(data);
    data.clear();
    CHECK(pending.get() && sink->received == wire);
  }
  CHECK(sse.data("a\nb").get() && sink->received == "data: a\ndata: b\n\n");
  std::string comment(4096, 'x');
  auto commenting = sse.comment(comment);
  comment.clear();
  CHECK(commenting.get() && sink->received == ": " + std::string(4096, 'x') + "\n\n");
  chhttp::JsonStreamWriter json(writer);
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
    check_failure(sse.comment("x"));
    check_failure(json.raw("x"));
    check_failure(json.string("x"));
    check_failure(json.begin_base64_string("prefix"));
    sink->failure = 0;
    chhttp::JsonStreamWriter binary(writer);
    CHECK(binary.begin_base64_string().get());
    sink->failure = failure;
    const std::string input = "abcd";
    check_failure(binary.base64(std::as_bytes(std::span(input))));
    check_failure(binary.end_base64_string());
  }
}

TEST(json_string_resumes_each_write_once_and_stops_on_failure) {
  struct Sink final : chhttp::StreamWriter::Sink {
    struct Pause {
      std::coroutine_handle<> &blocked;
      bool await_ready() const noexcept { return false; }
      void await_suspend(std::coroutine_handle<> handle) const noexcept { blocked = handle; }
      void await_resume() const noexcept {}
    };
    std::coroutine_handle<> blocked;
    std::vector<std::string> writes;
    unsigned pause = 0, reject = 0;
    chhttp::Task<bool> write(std::string data) override {
      writes.push_back(std::move(data));
      if (writes.size() == pause) co_await Pause{blocked};
      co_return writes.size() != reject;
    }
    chhttp::Task<bool> flush() override { co_return true; }
    bool open() const noexcept override { return true; }
  };
  const std::string prefix(16383, 'x');
  const auto text = prefix + "\n\"";
  const std::vector<std::string> expected{"\"", prefix + "\\n", "\\\"", "\""};
  for (unsigned pause = 0; pause <= expected.size(); ++pause) {
    for (unsigned reject = 0; reject <= expected.size(); ++reject) {
      auto sink = std::make_shared<Sink>();
      sink->pause = pause;
      sink->reject = reject;
      chhttp::StreamWriter out(sink);
      chhttp::JsonStreamWriter json(out);
      auto pending = json.string(text);
      if (pause && (!reject || pause <= reject)) {
        CHECK(!pending.ready() && sink->writes.size() == pause && sink->blocked);
        std::exchange(sink->blocked, {}).resume();
      }
      CHECK(pending.ready() && pending.get() == !reject);
      CHECK(sink->writes.size() == (reject ? reject : expected.size()));
      CHECK(std::equal(sink->writes.begin(), sink->writes.end(), expected.begin()));
    }
  }
  const std::vector<std::string> pieces{"[", "\"P\\n", "YWJj", "ZA==", "\"", "]"};
  for (unsigned pause = 0; pause <= pieces.size(); ++pause) {
    for (unsigned reject = 0; reject <= pieces.size(); ++reject) {
      auto sink = std::make_shared<Sink>();
      sink->pause = pause;
      sink->reject = reject;
      chhttp::StreamWriter out(sink);
      chhttp::JsonStreamWriter json(out);
      const std::string bytes = "abcd";
      auto write = [&]() -> chhttp::Task<bool> {
        if (!co_await json.raw("[")) co_return false;
        if (!co_await json.begin_base64_string("P\n")) co_return false;
        if (!co_await json.base64({})) co_return false;
        if (!co_await json.base64(std::as_bytes(std::span(bytes)))) co_return false;
        if (!co_await json.end_base64_string()) co_return false;
        co_return co_await json.raw("]");
      };
      auto pending = write();
      if (pause && (!reject || pause <= reject)) {
        CHECK(!pending.ready() && sink->writes.size() == pause && sink->blocked);
        std::exchange(sink->blocked, {}).resume();
      }
      CHECK(pending.ready() && pending.get() == !reject);
      CHECK(sink->writes.size() == (reject ? reject : pieces.size()));
      CHECK(std::equal(sink->writes.begin(), sink->writes.end(), pieces.begin()));
      // A rejected body or tail leaves the string open. The final
      // quote is sent only after leaving Base64 mode.
      sink->pause = sink->reject = 0;
      CHECK(json.raw("x").get() == (reject != 3 && reject != 4));
    }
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

TEST(buffered_head_checks_names_and_values_across_word_boundaries) {
  constexpr std::string_view token =
      "!#$%&'*+-.^_`|~0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  const std::string prefix = "GET / HTTP/1.1\r\nHost: local\r\n";
  chhttp::detail::ReadBuffer input;
  auto parse = [&](const std::string &line) {
    input.clear();
    input.append(prefix + line + "\r\n\r\nnext");
    std::size_t cursor = 0;
    auto head = chhttp::detail::poll_head_bytes(input, 65536, cursor);
    CHECK(head && !head->empty());
    return chhttp::detail::parse_request_head(input, *head, false);
  };
  for (unsigned byte = 0; byte < 256; ++byte) {
    const auto ch = static_cast<char>(byte);
    for (unsigned offset : {1, 7, 8, 15, 16, 17, 31, 32, 63, 64, 79, 80}) {
      const std::string field = std::string(offset, 'x') + ch + "end";
      auto name = parse(field + ": value");
      // The first colon terminates the name, including when it is the
      // byte under test. Everything after it belongs to the value.
      if (ch == ':') {
        CHECK(name && name->body.headers.get(std::string(offset, 'x')) == "end: value");
      } else if (token.find(ch) != std::string_view::npos) {
        CHECK(name && name->body.headers.get(field) == "value");
      } else {
        CHECK(!name && name.error().code == chhttp::Error::protocol);
      }
      auto value = parse("X: \t" + field + " \t");
      if (ch == '\t' || (byte >= 0x20 && byte != 0x7f)) {
        CHECK(value && value->body.headers.get("X") == field && input.view() == "next");
      } else {
        CHECK(!value && value.error().code == chhttp::Error::protocol);
      }
    }
  }
  // Span multiple batches of counted bytes. Every fourth byte is an LF.
  std::string lines;
  for (unsigned i = 0; i < 4097; ++i) lines += "X:\r\n";
  auto many = parse(lines + "Y: last");
  CHECK(many && many->body.headers.size() == 4099);
  CHECK(many->body.headers.get("Y") == "last" && input.view() == "next");
}

TEST(sse_nested_callbacks_keep_fields_stable_and_preserve_the_latest_id) {
  const std::string outer_id(96, 'x'), inner_id(96, 'y'), type(48, 't');
  chhttp::SseParser parser({.last_event_id = "initial"});
  std::vector<std::string> order;
  parser.on_event(type, [&](const auto &event) {
    CHECK(event.data == "outer" && event.id == outer_id);
    order.push_back("named");
  });
  parser.on_message([&](const auto &event) {
    order.push_back(event.data);
    if (event.data == "outer") {
      CHECK(parser.last_event_id() == outer_id);
      CHECK(!parser.feed("id: " + inner_id + "\nretry: 0\ndata: inner\n\n"));
      CHECK(event.data == "outer" && event.id == outer_id && event.event == type);
      CHECK(event.retry == std::chrono::milliseconds(15));
    } else {
      CHECK(event.id == inner_id && event.event == "message");
      if (event.data == "inner") {
        CHECK(event.retry == std::chrono::milliseconds(0));
        CHECK(!parser.finish());
      } else {
        CHECK(!event.retry);
        parser.reset();
        CHECK(event.id == inner_id && event.data == "last");
      }
    }
  });
  CHECK(!parser.feed("id: " + outer_id + "\nevent: " + type + "\nretry: 15\ndata: outer\n\n"));
  CHECK(parser.last_event_id() == inner_id && parser.retry() == std::chrono::milliseconds(0));
  CHECK(!parser.feed("data: last\r\r"));
  CHECK(order == std::vector<std::string>({"outer", "inner", "named", "last"}));
  CHECK(parser.last_event_id() == "initial" && !parser.retry());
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
      for (std::size_t split : {1, 7, 8, 15, 16, 17, 31, 32, 33, 127, 128, 129, 8192}) {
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
  reentrant.on_message([&](const auto &) {
    CHECK(reentrant.feed("123456789").code == chhttp::Error::body_too_large);
    throw std::runtime_error("outer failure");
  });
  const auto error = reentrant.feed("data:\r\r");
  CHECK(error.code == chhttp::Error::internal && error.message == "SSE callback failed: outer failure");
  CHECK(reentrant.finish().message == error.message);
  reentrant.reset();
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

TEST(query_encoding_checks_each_byte_after_unescaped_blocks) {
  for (unsigned byte = 0; byte < 256; ++byte) {
    const std::string unit(1, static_cast<char>(byte));
    for (std::size_t offset = 0; offset < 16; ++offset) {
      // Exercise each possible escape position in the cached query
      // prefix and in a field that requires an exact size pass.
      const std::string lead(16 + offset, ' ');
      const std::string tail(16, 'a');
      const auto cached = lead + unit + tail;
      const auto expected = std::string(lead.size(), '+') + chhttp::url_encode(unit, true) + tail;
      CHECK(chhttp::make_query({{cached, cached}, {"z", "+"}}) ==
            expected + "=" + expected + "&z=%2B");
      const std::string prefix(256 + offset, 'a');
      const auto value = prefix + unit + " z";
      CHECK(chhttp::url_encode(value, false) == prefix + chhttp::url_encode(unit, false) + "%20z");
      const auto encoded = prefix + chhttp::url_encode(unit, true) + "+z";
      CHECK(chhttp::url_encode(value, true) == encoded);
      CHECK(chhttp::make_query({{"k", value}, {value, "x"}}) == "k=" + encoded + "&" + encoded + "=x");
    }
  }
}

TEST(query_escape_positions_survive_invalid_and_empty_fields) {
  // Compare a fully cached prefix, a prefix followed by a large field
  // and an oversized first field with independent URL encoding.
  for (const std::size_t length : {0u, 1u, 254u, 255u, 256u, 768u, 4096u}) {
    std::string data(length, '%');
    if (length > 255)
      for (unsigned i = 0; i < 256; ++i) data[i] = static_cast<char>(i);
    for (const bool large_first : {false, true}) {
      chhttp::Params fields;
      if (!large_first) fields.emplace_back("k", "v +");
      fields.emplace_back("", data);
      fields.emplace_back(data, "");
      fields.emplace_back("", "");
      fields.emplace_back("k", "+&=");
      std::string expected;
      for (const auto &[key, value] : fields) {
        if (!expected.empty()) expected += '&';
        expected += chhttp::url_encode(key, true) + "=" + chhttp::url_encode(value, true);
      }
      CHECK(chhttp::make_query(fields) == expected);
      CHECK(chhttp::parse_query(expected) == fields);
    }
  }
  const chhttp::Params empty_fields(400);
  CHECK(chhttp::parse_query(chhttp::make_query(empty_fields)) == empty_fields);
  for (std::size_t length = 0; length <= 65; ++length) {
    const std::string key(length, 'a');
    const std::string value(40, 'z');
    const chhttp::Params fields{{key, value + "=42"}, {key + "+", ""}, {"b", ""}};
    CHECK(chhttp::parse_query(key + "=" + value + "=42&" + key + "%2B&b") == fields);
  }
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

TEST(multipart_callbacks_keep_awaited_data_and_metadata_across_split_delimiters) {
  struct Slices : FileTestBodySource {
    std::size_t width = 512;
    chhttp::Task<chhttp::ErrorInfo> consume(chhttp::AsyncBodyConsumer consumer) override {
      std::string_view remaining(payload);
      while (!remaining.empty()) {
        std::string temporary(remaining.substr(0, width));
        remaining.remove_prefix(temporary.size());
        const bool accepted = co_await consumer(temporary);
        std::fill(temporary.begin(), temporary.end(), '#');
        if (!accepted)
          co_return chhttp::ErrorInfo{chhttp::Error::cancelled, "Rejected"};
      }
      done = true;
      co_return chhttp::ErrorInfo{};
    }
  };
  const std::string file = std::string(4097, 'p') + "\r\n--sliceXX\r\n--sli\r" +
                           std::string(65537, '\0') + "\r";
  const chhttp::MultipartForm parts{
      {.name = "empty"}, {.name = "file", .filename = "a.bin", .content = file},
      {.name = "last", .content = "end"}};
  const auto [type, wire] = chhttp::make_multipart(parts, "slice");
  for (unsigned width : {1u, 7u, 64u, 511u, 512u, 1024u, 65536u, 131072u}) {
    auto source = std::make_shared<Slices>();
    source->payload = wire;
    source->width = width;
    chhttp::RequestBodyStream stream(source);
    std::string received;
    std::size_t index = 0;
    bool active = false;
    auto error = chhttp::consume_multipart(stream, type, {
      .on_part_begin = [&](const chhttp::MultipartPart &part) -> chhttp::Task<bool> {
        if (width == 131072) co_await chhttp::sleep_for(std::chrono::milliseconds(1));
        CHECK(!active && index < parts.size() && part.name == parts[index].name);
        CHECK(part.filename == parts[index].filename);
        active = true;
        co_return true;
      },
      .on_part_data = [&](std::string_view data) -> chhttp::Task<bool> {
        if (width == 131072 || (width == 512 && received.size() < 1024))
          co_await chhttp::sleep_for(std::chrono::milliseconds(1));
        CHECK(active && !data.empty());
        received.append(data);
        co_return true;
      },
      .on_part_end = [&](const chhttp::MultipartPart &part) -> chhttp::Task<bool> {
        CHECK(active && part.name == parts[index].name && received == parts[index].content);
        active = false;
        received.clear();
        ++index;
        co_return true;
      }}, {.max_parts = parts.size(), .max_part_size = file.size(),
           .max_total_size = file.size() + 3}).get();
    CHECK(!error && source->done && !active && index == parts.size());
  }

  // Suppressing events must not skip validation or byte accounting.
  const auto run = [&](std::string bytes, chhttp::MultipartCallbacks callbacks,
                       chhttp::MultipartParserOptions limits = {}) {
    auto source = std::make_shared<Slices>();
    source->payload = std::move(bytes);
    chhttp::RequestBodyStream stream(source);
    return chhttp::consume_multipart(stream, type, std::move(callbacks), limits).get();
  };
  CHECK(run(wire, {}, {.max_parts = 2}).code == chhttp::Error::multipart);
  CHECK(run(wire, {}, {.max_part_size = file.size() - 1}).code == chhttp::Error::body_too_large);
  CHECK(run(wire, {}, {.max_total_size = file.size() + 2}).code == chhttp::Error::body_too_large);
  CHECK(run("--slice\r\nContent-Disposition: attachment\r\n\r\nx\r\n--slice--\r\n", {}).code ==
        chhttp::Error::multipart);
  unsigned calls = 0;
  auto cancelled = run(wire, {.on_part_data = [&](std::string_view) -> chhttp::Task<bool> {
    co_return ++calls < 2;
  }});
  CHECK(cancelled.code == chhttp::Error::cancelled && calls == 2);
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

TEST(multipart_streamed_size_matches_buffered_headers_and_owned_data) {
  const std::string boundary(70, 'm');
  const std::string filename = std::string(127, 'x') + "\\\".bin";
  const std::string name = "a;\"\\b";
  const std::string bytes("a\0\rb", 4);
  const chhttp::Headers extra{{"X-Note", "abc"}, {"Content-TYPE", "ignored"},
                              {"content-disposition", "ignored"}};
  const chhttp::MultipartForm parts{
      {.name = name, .filename = filename, .content_type = "application/octet-stream",
       .headers = extra, .content = bytes},
      {.name = "empty"}, {.name = "last", .content = "end"}};
  const auto [type, wire] = chhttp::make_multipart(parts, boundary);
  chhttp::MultipartWriter form(boundary);
  form.add_stream(name, filename, "application/octet-stream",
                  [&](chhttp::StreamWriter &out) -> chhttp::Task<void> {
                    CHECK(co_await out.write(bytes));
                  }, bytes.size(), extra);
  form.add_field("empty", "").add_field("last", "end");
  CHECK(form.content_type() == type);
  auto sink = std::make_shared<MultipartCaptureSink>();
  chhttp::StreamWriter writer(sink);
  for (int repeat = 0; repeat < 2; ++repeat) {
    sink->bytes.clear();
    CHECK(form.content_length() == wire.size());
    form.write(writer).get();
    CHECK(sink->bytes == wire);
  }
  form.add_stream("overflow", "", "", [](chhttp::StreamWriter &) -> chhttp::Task<void> {
    co_return;
  }, std::numeric_limits<std::uint64_t>::max());
  CHECK(!form.content_length());
}

TEST(multipart_batch_preserves_empty_parts_and_partial_boundary_matches) {
  const std::string boundary = "parts-42";
  chhttp::MultipartForm parts;
  for (unsigned i = 0; i < 35; ++i) {
    std::string data;
    if (i % 3) {
      data = "\r\n--parts-41" + std::string(64 + i, '\r') + "\r\n--pa42\r\n\r\n";
    }
    parts.push_back({.name = std::to_string(i), .content = std::move(data)});
  }
  const auto [type, wire] = chhttp::make_multipart(parts, boundary);
  const auto parsed = chhttp::parse_multipart(wire, type, parts.size());
  CHECK(parsed && parsed->size() == parts.size());
  CHECK(!chhttp::parse_multipart(wire, type, parts.size() - 1));
  for (std::size_t i = 0; i < parts.size(); ++i)
    CHECK((*parsed)[i].content == parts[i].content);
  for (const auto step : {1u, 63u, 64u, 65u, 1024u, 65536u}) {
    chhttp::MultipartParser parser(type, {.max_parts = parts.size()});
    std::size_t index = 0;
    std::string payload;
    std::string_view input(wire);
    while (!input.empty()) {
      const auto chunk = input.substr(0, step);
      auto events = parser.feed(chunk);
      CHECK(events);
      for (const auto &event : *events) {
        CHECK(index < parts.size() && event.part_index == index);
        if (event.type == chhttp::MultipartEventType::part_data) {
          payload += event.data;
        } else {
          CHECK(event.part.name == parts[index].name);
          if (event.type == chhttp::MultipartEventType::part_end) {
            CHECK(payload == parts[index].content);
            payload.clear();
            ++index;
          }
        }
      }
      input.remove_prefix(chunk.size());
    }
    CHECK(parser.finish() && index == parts.size());
  }
}

TEST(json_string_mixed_escape_groups_and_tails) {
  auto sink = std::make_shared<MultipartCaptureSink>();
  chhttp::StreamWriter writer(sink);
  chhttp::JsonStreamWriter json(writer);
  for (unsigned mask = 0; mask < 256; ++mask) {
    for (unsigned tail = 0; tail <= 8; ++tail) {
      std::string input, expected = "\"";
      for (unsigned i = 0; i < 8; ++i) {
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

TEST(websocket_utf8_long_runs_preserve_every_lane_and_carry) {
  const auto read = [](const std::string &text) {
    chhttp::detail::ReadBuffer input;
    // Split inside code points and independently of the vector boundaries.
    for (std::size_t i = 0; i < text.size(); i += 93) {
      const auto final = text.size() - i <= 93;
      const auto opcode = (i == 0 ? 1 : 0) | (final ? 0x80 : 0);
      input.append(masked_websocket_frame(static_cast<unsigned char>(opcode), text.substr(i, 93)));
    }
    auto channel = chhttp::detail::make_websocket_channel(
        {}, std::move(input), false, {}, std::chrono::seconds(5));
    return channel->read().get();
  };
  std::string pairs;
  for (int i = 0; i < 73; ++i) pairs += "\xc2\x80\xdf\xbf";
  auto decoded = read(pairs);
  CHECK(decoded && decoded->data == pairs);
  for (std::size_t i = 0; i < pairs.size(); ++i) {
    auto damaged = pairs;
    damaged[i] = static_cast<char>(i % 2 ? 0xc0 : 0xc1);
    CHECK(!read(damaged));
    damaged[i] = static_cast<char>(i % 2 ? 0x7f : 0xe0);
    CHECK(!read(damaged));
  }
  for (const auto offset : {15u, 16u, 31u, 32u, 63u, 64u, 127u, 128u, 255u, 256u}) {
    for (unsigned lead = 0; lead < 4; ++lead) {
      // Start with mixed text so the first group begins at offset zero.
      std::string prefix = "a\xe2\x82\xac";
      const auto extra = offset - lead - prefix.size();
      prefix += pairs.substr(0, extra - extra % 2);
      if (extra % 2) prefix += 'x';
      const auto suffix = pairs + std::string(65, 'x');
      const auto valid = prefix + "\xf4\x8f\xbf\xbf" + suffix;
      auto message = read(valid);
      CHECK(message && message->data == valid);
      for (const auto invalid : {"\xe0\x9f\x80", "\xed\xa0\x80",
                                 "\xf0\x8f\xbf\xbf", "\xf4\x90\x80\x80"}) {
        CHECK(!read(prefix + invalid + suffix));
      }
      CHECK(!read(prefix + "\xf0\x90\x80"));
    }
  }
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

TEST(mounted_files_preserve_ranges_hooks_and_logger_across_block_boundaries) {
  Round2TestDirectory directory;
  std::string data(256 * 1024 + 1, 'x');
  data.front() = 'A';
  data.back() = 'Z';
  std::ofstream(directory.path / "data", std::ios::binary) << data;
  std::ofstream(directory.path / "other", std::ios::binary) << "changed";
  std::atomic<int> logged{};
  chhttp::Server server;
  server.mount("/static", directory.path, {{"ETag", "\"tag\""}});
  server.set_logger([&](const auto &, const auto &response) {
    if (response.body.empty()) ++logged;
  });
  CHECK(server.start("127.0.0.1", 0));
  {
    chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
    auto first = client.get("/static/data", {{"Range", "bytes=0-262143"}});
    CHECK(first && first->status == 206 && first->body == data.substr(0, data.size() - 1));
    auto tail = client.get("/static/data", {{"Range", "bytes=-2"}, {"If-Range", "\"tag\""}});
    CHECK(tail && tail->status == 206 && tail->body == "xZ");
    auto full = client.get("/static/data", {{"Range", "bytes=1-3"}, {"If-Range", "\"old\""}});
    CHECK(full && full->status == 200 && full->body == data);
    auto past_end = client.get("/static/data", {{"Range", "bytes=262145-"}});
    CHECK(past_end && past_end->status == 416 && past_end->body.empty());
    auto head = client.head("/static/data");
    CHECK(head && head->body.empty() && head->headers.get("Content-Length") == "262145");
  }
  server.stop();
  CHECK(logged == 5);

  chhttp::Server hooked;
  hooked.mount("/static", directory.path);
  hooked.set_post_routing_handler([&](const auto &request, auto &response) {
    if (request.path == "/static/data")
      response.set_file(directory.path / "other");
    else
      response.set_content("replaced");
    return false;
  });
  CHECK(hooked.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(hooked.port()));
  auto changed = client.get("/static/data", {{"Range", "bytes=1-3"}});
  CHECK(changed && changed->status == 206 && changed->body == "han");
  auto replaced = client.get("/static/other");
  CHECK(replaced && replaced->status == 200 && replaced->body == "replaced");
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
