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

TEST(transport_pending_writes_keep_timeout_and_close_semantics) {
  for (bool close : {false, true}) {
    TransportPair pair;
    pair.connect();
    auto run = [&]() -> chhttp::Task<void> {
      co_await chhttp::detail::resume_on(pair.runtime);
      pair.limit_buffers();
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
    for (const auto &size_line : {std::string("1;v=" + std::string(16380, 'x')),
                                std::string("1;v=" + std::string(16381, 'x')),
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
    for (const std::size_t size : {65535u, 65536u, 65537u, 524287u, 524288u, 524289u}) {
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
  CHECK(writer.flush().get());
  for (int failure : {1, 2}) {
    sink->failure = failure;
    for (bool flush : {false, true}) {
      // Calling the API must return a task even for a synchronous sink error.
      auto task = flush ? writer.flush() : writer.write("x");
      bool caught = false;
      try { (void)task.get(); }
      catch (const std::runtime_error &error) { caught = std::string_view(error.what()) == "sink failure"; }
      CHECK(caught);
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

TEST(sse_word_scanner_preserves_delimiters_limits_and_fragments) {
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
  for (std::size_t size : {47u, 48u, 49u, 50u, 51u, 95u, 96u, 97u, 197u, 198u, 199u}) {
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
    const auto bytes = std::as_bytes(std::span(value));
    for (std::size_t split = 0; split <= size; ++split) {
      chhttp::Base64Encoder encoder;
      auto encoded = encoder.update(bytes.first(split));
      encoded += encoder.update(bytes.subspan(split));
      encoded += encoder.finish();
      CHECK(encoded == expected);
    }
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
