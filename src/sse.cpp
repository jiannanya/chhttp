#include "detail.hpp"
#include "byte_scan.hpp"

#include <charconv>
#include <mutex>

namespace chhttp {

namespace {
#if defined(__aarch64__) && defined(__ARM_NEON)
uint8x16_t line_breaks(uint8x16_t chars) noexcept {
  return vorrq_u8(vceqq_u8(chars, vdupq_n_u8('\r')),
                  vceqq_u8(chars, vdupq_n_u8('\n')));
}
#endif

// For transport fragments use overlapping loads on a short tail. Large
// batches commonly start with a short field, so check the first blocks
// before scanning four at a time. Never load outside the borrowed bytes.
std::size_t find_line_break(std::string_view bytes) noexcept {
#if defined(__aarch64__) && defined(__ARM_NEON)
  std::size_t offset = 0;
  if constexpr (std::endian::native == std::endian::little) {
    const auto *input = reinterpret_cast<const std::uint8_t *>(bytes.data());
    const auto mask = [&](uint8x16_t chars) {
      // Narrow each matching byte to four bits, in input order.
      const auto nibbles = vshrn_n_u16(vreinterpretq_u16_u8(line_breaks(chars)), 4);
      return vget_lane_u64(vreinterpret_u64_u8(nibbles), 0);
    };
    if (bytes.size() >= 16) {
      if (bytes.size() >= 128) {
        while (offset < 48) {
          const auto bits = mask(vld1q_u8(input + offset));
          if (bits) return offset + std::countr_zero(bits) / 4;
          offset += 16;
        }
        while (bytes.size() - offset >= 64) {
          const auto *p = input + offset;
          const auto lo = vorrq_u8(line_breaks(vld1q_u8(p)), line_breaks(vld1q_u8(p + 16)));
          const auto hi = vorrq_u8(line_breaks(vld1q_u8(p + 32)), line_breaks(vld1q_u8(p + 48)));
          if (vmaxvq_u8(vorrq_u8(lo, hi))) break;
          offset += 64;
        }
      }
      while (bytes.size() - offset >= 16) {
        const auto bits = mask(vld1q_u8(input + offset));
        if (bits) return offset + std::countr_zero(bits) / 4;
        offset += 16;
      }
      // Overlap the last known nonmatching block to cover a short tail.
      if (offset < bytes.size()) {
        const auto last = bytes.size() - 16;
        const auto bits = mask(vld1q_u8(input + last));
        if (bits) return last + std::countr_zero(bits) / 4;
      }
      return std::string_view::npos;
    }
    if (bytes.size() >= 8) {
      const auto bits = mask(vcombine_u8(vld1_u8(input), vld1_u8(input + bytes.size() - 8)));
      if (!bits) return std::string_view::npos;
      const auto pos = static_cast<std::size_t>(std::countr_zero(bits) / 4);
      return pos < 8 ? pos : bytes.size() - (16 - pos);
    }
  }
#endif
  return detail::find_byte_pair<'\r', '\n'>(bytes);
}

// Continuations of a fragmented line only need a yes/no answer. Two
// overlapping loads cover all 16 to 32 bytes, without scanning the tail.
bool short_fragment(std::string_view bytes) noexcept {
  if (bytes.size() < 16 || bytes.size() > 32) return false;
#if defined(__aarch64__) && defined(__ARM_NEON)
  const auto *p = reinterpret_cast<const std::uint8_t *>(bytes.data());
  return !vmaxvq_u8(vorrq_u8(line_breaks(vld1q_u8(p)),
                              line_breaks(vld1q_u8(p + bytes.size() - 16))));
#else
  return find_line_break(bytes) == std::string_view::npos;
#endif
}
} // namespace

class SseParser::Impl {
public:
  explicit Impl(SseParserOptions value_options)
      : options(std::move(value_options)), storage{.id = options.last_event_id} {}

  static constexpr std::size_t reuse_limit = 64 * 1024;
  static constexpr std::size_t event_name_limit = 256;

  static void clear_buffer(std::string &buffer, std::size_t limit = reuse_limit) {
    if (buffer.capacity() > limit) std::string{}.swap(buffer);
    else buffer.clear();
  }

  // Dispatch directly from the parser's event buffers. A handler may feed,
  // finish or reset the parser recursively. Only then does it need a new
  // event, carrying the last ID but leaving the current callback's data intact.
  struct Dispatch {
    Impl &parser;
    SseEvent &event;
    Dispatch *parent;
    std::optional<SseEvent> nested;

    Dispatch(Impl &owner, SseEvent &value)
        : parser(owner), event(value), parent(std::exchange(owner.dispatching, this)) {}

    ~Dispatch() {
      parser.dispatching = parent;
      if (nested) {
        event = std::move(*nested);
      } else {
        clear_buffer(event.data);
        clear_buffer(event.event, event_name_limit);
        event.retry.reset();
      }
    }
  };

  SseEvent &next_event() {
    if (!dispatching) return storage;
    if (!dispatching->nested)
      dispatching->nested.emplace(SseEvent{.id = dispatching->event.id});
    return *dispatching->nested;
  }

  const std::string &last_id() const {
    if (!dispatching) return storage.id;
    return dispatching->nested ? dispatching->nested->id : dispatching->event.id;
  }

  void reset() {
    auto &event = next_event();
    clear_buffer(line);
    clear_buffer(event.data);
    clear_buffer(event.event, event_name_limit);
    event.id = std::string(options.last_event_id);
    has_retry = false;
    event.retry.reset();
    first_line = true;
    skip_lf = false;
    failed = {};
  }

  void dispatch(SseEvent &event) {
    if (event.data.empty()) {
      clear_buffer(event.event, event_name_limit);
      event.retry.reset();
      return;
    }
    event.data.pop_back();
    deliver(event);
  }

  void deliver(SseEvent &event) {
    if (event.event.empty()) event.event = "message";
    Dispatch guard(*this, event);
    try {
      if (message_handler) message_handler(event);
      if (!event_handlers.empty()) {
        const auto found = event_handlers.find(event.event);
        if (found != event_handlers.end()) found->second(event);
      }
      // A successful outer callback supersedes any nested parser error.
      if (failed) failed = {};
    } catch (const std::exception &exception) {
      failed = {Error::internal,
                "SSE callback failed: " + std::string(exception.what())};
    } catch (...) {
      failed = {Error::internal, "SSE callback failed"};
    }
  }

  static std::string_view data_field(std::string_view value) {
    auto field = value.size() == 4 ? std::string_view{} : value.substr(5);
    if (field.starts_with(' ')) field.remove_prefix(1);
    return field;
  }

  bool accepts_data(const SseEvent &event, std::size_t size) {
    if (size < options.max_event_size &&
        !exceeds_event_limit(event.data.size(), event.event.size(), event.id.size(), size + 1))
      return true;
    failed = {Error::body_too_large, "SSE event exceeds configured limit"};
    return false;
  }

  template <bool Fragmented>
  void process_line(SseEvent &event, std::string_view value, bool has_lf) {
    if (first_line) {
      first_line = false;
      if (value.starts_with("\xEF\xBB\xBF")) value.remove_prefix(3);
    }
    if (value.empty()) return dispatch(event);
    if (value.front() == ':') return;
    if (value.starts_with("data:") || value == "data") {
      const auto field_value = data_field(value);
      if (!accepts_data(event, field_value.size())) return;
      if (has_lf && !field_value.empty()) {
        // A borrowed LF-terminated line already includes the separator.
        event.data.append(field_value.data(), field_value.size() + 1);
      } else {
        auto &data = event.data;
        if (Fragmented && data.empty() && field_value.size() >= data.capacity()) {
          // Reuse a completed fragment, including enough room for the LF.
          // If growth overshot the cache limit, retain space for a whole
          // line of this size so the next event can reuse it.
          if (line.capacity() > reuse_limit && line.size() < reuse_limit) {
            data.reserve(line.size());
            data.append(field_value);
          } else {
            line.erase(0, line.size() - field_value.size());
            data.swap(line);
          }
        } else if (!field_value.empty()) {
          data.append(field_value);
        }
        data.push_back('\n');
      }
      return;
    }
    metadata(event, value);
  }

  bool exceeds_event_limit(std::size_t data_size, std::size_t type_size,
                           std::size_t id_size, std::size_t extra = 0) const {
    auto remaining = options.max_event_size;
    for (auto size : {data_size, type_size, id_size}) {
      if (size > remaining) return true;
      remaining -= size;
    }
    return extra > remaining;
  }

  void metadata(SseEvent &event, std::string_view value) {
    const auto colon = value.find(':');
    const auto field = value.substr(0, colon);
    auto field_value = colon == std::string_view::npos
                           ? std::string_view{}
                           : value.substr(colon + 1);
    if (!field_value.empty() && field_value.front() == ' ')
      field_value.remove_prefix(1);
    if (field == "event") {
      if (exceeds_event_limit(event.data.size(), field_value.size(), event.id.size())) {
        failed = {Error::body_too_large, "SSE event exceeds configured limit"};
        return;
      }
      event.event = field_value;
    } else if (field == "id" &&
               field_value.find('\0') == std::string_view::npos) {
      if (exceeds_event_limit(event.data.size(), event.event.size(), field_value.size())) {
        failed = {Error::body_too_large, "SSE event ID exceeds configured limit"};
        return;
      }
      event.id = field_value;
    } else if (field == "retry") {
      std::uint64_t milliseconds = 0;
      const auto converted = std::from_chars(
          field_value.data(), field_value.data() + field_value.size(),
          milliseconds);
      if (converted.ec == std::errc{} &&
          converted.ptr == field_value.data() + field_value.size() &&
          milliseconds <= static_cast<std::uint64_t>(
                              std::chrono::milliseconds::max().count())) {
        retry_delay = std::chrono::milliseconds(milliseconds);
        has_retry = true;
        event.retry = retry_delay;
      }
    }
  }

  void consume_break(std::string_view &bytes, std::size_t end) {
    const bool cr = bytes[end] == '\r';
    bytes.remove_prefix(end + 1);
    skip_lf = cr && bytes.empty();
    if (cr && bytes.starts_with('\n')) bytes.remove_prefix(1);
  }

  ErrorInfo feed(std::string_view bytes) {
    if (failed) return failed;
    if (skip_lf && !bytes.empty()) {
      skip_lf = false;
      if (bytes.front() == '\n') bytes.remove_prefix(1);
    }
    auto &event = dispatching ? next_event() : storage;
    // Only the first line may span the previous chunk.
    if (!line.empty() && !bytes.empty()) {
      const auto end = find_line_break(bytes);
      const auto count = std::min(bytes.size(), end);
      if (count > options.max_line_size - line.size()) return line_too_large();
      line.append(bytes.substr(0, count));
      if (end == std::string_view::npos) return {};
      process_line<true>(event, line, false);
      if (failed) return failed;
      clear_buffer(line);
      consume_break(bytes, end);
    }
    while (!bytes.empty()) {
      if (bytes.front() == '\n' || bytes.front() == '\r') {
        first_line = false;
        dispatch(event);
        if (failed) return failed;
        if (!line.empty()) clear_buffer(line);
        consume_break(bytes, 0);
      } else {
        const auto end = find_line_break(bytes);
        if (end == std::string_view::npos) {
          if (bytes.size() > options.max_line_size) return line_too_large();
          if (event.data.empty() && event.data.capacity() > line.capacity() &&
              bytes.starts_with("data:"))
            line.swap(event.data);
          line.append(bytes);
          break;
        }
        if (end > options.max_line_size) return line_too_large();
        const auto value = bytes.substr(0, end);
        const bool lf = bytes[end] == '\n';
        consume_break(bytes, end);
        if (event.data.empty() && !bytes.empty() &&
            (bytes.front() == '\r' || bytes.front() == '\n') && value.starts_with("data:")) {
          // A complete single-line payload followed by an empty line can
          // go directly to the handler. Still charge the implicit LF
          // against max_event_size, even though it need not be stored.
          const auto field = data_field(value);
          if (!accepts_data(event, field.size())) return failed;
          first_line = false;
          event.data.assign(field);
          deliver(event);
          if (failed) return failed;
          if (!line.empty()) clear_buffer(line);
          consume_break(bytes, 0);
        } else {
          process_line<false>(event, value, lf);
          if (failed) return failed;
        }
      }
    }
    return {};
  }

  ErrorInfo line_too_large() {
    failed = {Error::body_too_large, "SSE line exceeds configured limit"};
    return failed;
  }

  ErrorInfo finish() {
    if (failed) return failed;
    auto &event = next_event();
    // EOF is not an event delimiter. A final event is dispatched only after an
    // empty line; any partial line or accumulated data is intentionally lost.
    clear_buffer(line);
    clear_buffer(event.data);
    clear_buffer(event.event, event_name_limit);
    event.retry.reset();
    skip_lf = false;
    return {};
  }

  SseParserOptions options;
  bool first_line{true};
  bool skip_lf{false};
  bool has_retry{false};
  MessageHandler message_handler;
  std::unordered_map<std::string, MessageHandler> event_handlers;
  std::string line;
  SseEvent storage;
  Dispatch *dispatching{};
  std::chrono::milliseconds retry_delay{};
  ErrorInfo failed;
};

SseParser::SseParser(SseParserOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}
SseParser::~SseParser() = default;
SseParser::SseParser(SseParser &&) noexcept = default;
SseParser &SseParser::operator=(SseParser &&) noexcept = default;

SseParser &SseParser::on_message(MessageHandler handler) {
  impl_->message_handler = std::move(handler);
  return *this;
}

SseParser &SseParser::on_event(std::string event, MessageHandler handler) {
  impl_->event_handlers[std::move(event)] = std::move(handler);
  return *this;
}

ErrorInfo SseParser::feed(std::string_view bytes) {
  if (!impl_) return {Error::internal, "Empty SSE parser"};
  if (bytes.size() == 1 && bytes.front() != '\r' && bytes.front() != '\n' &&
      !impl_->failed && impl_->line.size() < impl_->options.max_line_size) {
    impl_->skip_lf = false;
    impl_->line.push_back(bytes.front());
    return {};
  }
  if (!impl_->line.empty() && !impl_->failed &&
      bytes.size() <= impl_->options.max_line_size - impl_->line.size() &&
      short_fragment(bytes)) {
    impl_->line.append(bytes);
    return {};
  }
  return impl_->feed(bytes);
}

ErrorInfo SseParser::finish() {
  if (!impl_) return {Error::internal, "Empty SSE parser"};
  return impl_->finish();
}

void SseParser::reset() {
  if (impl_) impl_->reset();
}

std::string SseParser::last_event_id() const {
  return impl_ ? impl_->last_id() : std::string{};
}

std::optional<std::chrono::milliseconds> SseParser::retry() const {
  if (impl_ && impl_->has_retry) return impl_->retry_delay;
  return std::nullopt;
}

class SseClient::Impl {
public:
  Impl(AsyncClient &value_client, Request value_request,
       SseClientOptions value_options)
      : client(value_client), request(std::move(value_request)),
        options(std::move(value_options)), retry_delay(options.initial_retry),
        last_id(options.last_event_id) {}

  Task<ErrorInfo> connect() {
    bool expected = false;
    if (!running.compare_exchange_strong(expected, true))
      co_return ErrorInfo{Error::protocol, "SSE client is already running"};
    retry_delay = options.initial_retry;
    while (running) {
      ErrorInfo parser_error;
      ErrorInfo head_error;
      bool stream_head_valid = false;
      SseParser parser({.max_line_size = 1024 * 1024,
                        .max_event_size = 8 * 1024 * 1024,
                        .last_event_id = last_id});
      parser.on_message([this](const SseEvent &event) {
        if (message_handler) message_handler(event);
      });
      for (const auto &[name, handler] : event_handlers)
        parser.on_event(name, handler);

      Request current = request;
      current.headers.set("Accept", "text/event-stream");
      current.headers.set("Cache-Control", "no-cache");
      if (!last_id.empty()) current.headers.set("Last-Event-ID", last_id);
      auto stop = std::make_shared<std::stop_source>();
      {
        std::lock_guard lock(stop_mutex);
        active_stop = stop;
      }
      RequestOptions request_options;
      request_options.stop_token = stop->get_token();
      request_options.on_response_head = [this, &head_error,
                                           &stream_head_valid](
                                              const ResponseHead &head) {
        const bool redirect =
            (head.status == 301 || head.status == 302 || head.status == 303 ||
             head.status == 307 || head.status == 308) &&
            head.headers.contains("Location");
        if (redirect) return true;
        if (head.status != 200) {
          head_error = {Error::protocol,
                        "SSE endpoint returned HTTP " +
                            std::to_string(head.status)};
          return false;
        }
        auto content_type = detail::lower(head.headers.get("Content-Type"));
        if (const auto parameter = content_type.find(';');
            parameter != std::string::npos)
          content_type.resize(parameter);
        if (detail::trim(content_type) != "text/event-stream") {
          head_error = {Error::protocol,
                        "SSE endpoint has an invalid Content-Type"};
          return false;
        }
        stream_head_valid = true;
        try {
          if (open_handler) open_handler(head);
        } catch (const std::exception &exception) {
          head_error = {Error::internal,
                        "SSE open callback failed: " +
                            std::string(exception.what())};
          return false;
        } catch (...) {
          head_error = {Error::internal, "SSE open callback failed"};
          return false;
        }
        return true;
      };
      request_options.on_data = [&](std::string_view bytes) {
        if (!stream_head_valid) return true;
        parser_error = parser.feed(bytes);
        return !parser_error && running;
      };
      auto result = co_await client.request(std::move(current),
                                            std::move(request_options));
      {
        std::lock_guard lock(stop_mutex);
        if (active_stop == stop) active_stop.reset();
      }
      if (!parser_error && running) parser_error = parser.finish();
      last_id = parser.last_event_id();
      if (parser.retry())
        retry_delay = std::min(*parser.retry(), options.max_retry);

      if (!running) {
        running = false;
        co_return ErrorInfo{};
      }
      ErrorInfo error;
      if (head_error)
        error = std::move(head_error);
      else if (parser_error)
        error = std::move(parser_error);
      else if (!result)
        error = result.error();
      else if (!stream_head_valid)
        error = {Error::protocol, "SSE endpoint did not open an event stream"};
      else
        error = {Error::read, "SSE connection ended"};
      if (error_handler) {
        try {
          error_handler(error);
        } catch (...) {
        }
      }
      if (!options.reconnect) {
        running = false;
        co_return error;
      }
      auto remaining = retry_delay;
      while (running && remaining > 0ms) {
        const auto interval = std::min(remaining, 25ms);
        co_await sleep_for(interval);
        remaining -= interval;
      }
      retry_delay = std::min(retry_delay * 2, options.max_retry);
    }
    running = false;
    co_return ErrorInfo{};
  }

  void stop() {
    if (!running.exchange(false)) return;
    std::shared_ptr<std::stop_source> stop;
    {
      std::lock_guard lock(stop_mutex);
      stop = active_stop;
    }
    if (stop) stop->request_stop();
  }

  AsyncClient &client;
  Request request;
  SseClientOptions options;
  MessageHandler message_handler;
  std::unordered_map<std::string, MessageHandler> event_handlers;
  ErrorCallback error_handler;
  OpenHandler open_handler;
  std::atomic_bool running{false};
  std::chrono::milliseconds retry_delay;
  std::string last_id;
  std::mutex stop_mutex;
  std::shared_ptr<std::stop_source> active_stop;
};

SseClient::SseClient(AsyncClient &client, std::string target, Headers headers,
                     SseClientOptions options)
    : SseClient(client,
                Request{.method = "GET",
                        .target = std::move(target),
                        .headers = std::move(headers)},
                std::move(options)) {}

SseClient::SseClient(AsyncClient &client, Request request,
                     SseClientOptions options)
    : impl_(std::make_shared<Impl>(client, std::move(request),
                                   std::move(options))) {}

SseClient::~SseClient() { stop(); }
SseClient::SseClient(SseClient &&) noexcept = default;
SseClient &SseClient::operator=(SseClient &&) noexcept = default;

SseClient &SseClient::on_message(MessageHandler handler) {
  impl_->message_handler = std::move(handler);
  return *this;
}

SseClient &SseClient::on_event(std::string event, MessageHandler handler) {
  impl_->event_handlers[std::move(event)] = std::move(handler);
  return *this;
}

SseClient &SseClient::on_open(OpenHandler handler) {
  impl_->open_handler = std::move(handler);
  return *this;
}

SseClient &SseClient::on_error(ErrorCallback handler) {
  impl_->error_handler = std::move(handler);
  return *this;
}

Task<ErrorInfo> SseClient::connect() {
  if (!impl_) co_return ErrorInfo{Error::internal, "Empty SSE client"};
  auto impl = impl_;
  co_return co_await impl->connect();
}

void SseClient::stop() {
  if (impl_) impl_->stop();
}

bool SseClient::running() const noexcept {
  return impl_ && impl_->running;
}

} // namespace chhttp
