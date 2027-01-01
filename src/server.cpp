#include "detail.hpp"

#ifdef CHHTTP_HAS_TLS
#include <openssl/err.h>
#endif

#include <charconv>
#include <condition_variable>
#include <fstream>
#include <map>
#include <regex>
#include <shared_mutex>

namespace chhttp {
namespace {

// A compiled route pattern is matched by a small hand-written matcher whenever
// the pattern stays within the documented mini-language. Only patterns that ask
// for a real regular expression (or place a wildcard somewhere other than the
// end) fall back to std::regex, which keeps matching independent of the standard
// library's regex implementation and avoids its per-match overhead.
struct PatternSegment {
  std::string literal;
  std::string name;
  bool parameter{false};
  bool wildcard{false};
};

struct CompiledPattern {
  std::optional<std::regex> expression;
  std::vector<std::string> names;
  std::string literal; // Full literal path, or the fixed suffix of a linear pattern.
  std::vector<PatternSegment> segments;
  bool literal_only{false};
  bool linear{false};
};

using PatternCaptures = std::vector<std::pair<std::string_view, std::string_view>>;

bool regex_special(char ch) {
  constexpr std::string_view special = R"(.^$|()[]{}+?\)";
  return special.find(ch) != std::string_view::npos;
}

CompiledPattern compile_pattern(std::string_view pattern) {
  CompiledPattern compiled;
  if (pattern.starts_with("regex:")) {
    compiled.expression.emplace(std::string(pattern.substr(6)));
    return compiled;
  }
  if (pattern.starts_with('^')) {
    compiled.expression.emplace(std::string(pattern));
    return compiled;
  }
  if (pattern.find_first_of("{*:") == std::string_view::npos) {
    compiled.literal_only = true;
    compiled.literal = std::string(pattern);
    return compiled;
  }
  std::vector<PatternSegment> segments;
  std::string pending_literal;
  std::size_t wildcards = 0;
  const auto flush_literal = [&] {
    if (pending_literal.empty()) return;
    PatternSegment segment;
    segment.literal = std::move(pending_literal);
    pending_literal.clear();
    segments.push_back(std::move(segment));
  };
  const auto add_parameter = [&](std::string_view name) {
    if (name.empty())
      throw std::invalid_argument("Route parameter name cannot be empty");
    flush_literal();
    PatternSegment segment;
    segment.parameter = true;
    segment.name = std::string(name);
    segments.push_back(std::move(segment));
  };
  for (std::size_t index = 0; index < pattern.size();) {
    if (pattern[index] == '{') {
      const auto end = pattern.find('}', index + 1);
      if (end == std::string_view::npos)
        throw std::invalid_argument("Unclosed route parameter");
      add_parameter(pattern.substr(index + 1, end - index - 1));
      index = end + 1;
    } else if (pattern[index] == ':' &&
               (index == 0 || pattern[index - 1] == '/')) {
      auto end = index + 1;
      while (end < pattern.size() && pattern[end] != '/') ++end;
      add_parameter(pattern.substr(index + 1, end - index - 1));
      index = end;
    } else if (pattern[index] == '*') {
      flush_literal();
      PatternSegment segment;
      segment.wildcard = true;
      segment.name = "wildcard";
      segments.push_back(std::move(segment));
      ++wildcards;
      ++index;
    } else {
      pending_literal.push_back(pattern[index++]);
    }
  }
  flush_literal();
  // A trailing wildcard is the only form the linear matcher can resolve without
  // backtracking across the whole remaining path.
  if (wildcards == 0 || (wildcards == 1 && !segments.empty() &&
                         segments.back().wildcard)) {
    compiled.linear = true;
    // A final literal is anchored at the end. Strip it before matching the
    // variable prefix so a suffix mismatch never visits the capture matcher.
    if (!segments.empty() && !segments.back().literal.empty()) {
      compiled.literal = std::move(segments.back().literal);
      segments.pop_back();
    }
    compiled.segments = std::move(segments);
  } else {
    std::string expression = "^";
    for (auto &segment : segments) {
      if (segment.parameter || segment.wildcard) {
        compiled.names.push_back(std::move(segment.name));
        expression += segment.wildcard ? "(.*)" : "([^/]+)";
      } else {
        for (const auto ch : segment.literal) {
          if (regex_special(ch)) expression.push_back('\\');
          expression.push_back(ch);
        }
      }
    }
    expression += '$';
    compiled.expression.emplace(std::move(expression));
  }
  return compiled;
}

// Greedy leftmost match with backtracking, mirroring the ECMAScript semantics of
// the equivalent generated regular expression. Restores `captures` on failure so
// a rejected candidate cannot leak partial bindings.
bool match_segments(const std::vector<PatternSegment> &segments,
                    std::size_t index, std::string_view path,
                    PatternCaptures &captures) {
  const std::size_t entry = captures.size();
  if (index == segments.size()) {
    if (path.empty()) return true;
    captures.resize(entry);
    return false;
  }
  const PatternSegment &segment = segments[index];
  if (segment.wildcard) {
    if (index + 1 != segments.size()) {
      captures.resize(entry);
      return false;
    }
    captures.emplace_back(segment.name, path);
    return true;
  }
  if (!segment.parameter) {
    if (path.starts_with(segment.literal) &&
        match_segments(segments, index + 1,
                       path.substr(segment.literal.size()), captures))
      return true;
    captures.resize(entry);
    return false;
  }
  // "[^/]+" is greedy but cannot cross a separator, so candidate lengths are
  // bounded by the next slash.
  const auto slash = path.find('/');
  const std::size_t limit = slash == std::string_view::npos ? path.size() : slash;
  if (limit == 0) return false;
  if (index + 1 == segments.size()) {
    if (limit != path.size()) return false;
    captures.emplace_back(segment.name, path);
    return true;
  }
  // A following slash can only match at the end of this component. Embedded
  // parameters and literal suffixes still try each shorter greedy capture.
  const auto shortest = segments[index + 1].literal.starts_with('/') ? limit : 1;
  for (std::size_t length = limit; length >= shortest; --length) {
    captures.emplace_back(segment.name, path.substr(0, length));
    if (match_segments(segments, index + 1, path.substr(length), captures))
      return true;
    captures.resize(entry);
  }
  captures.resize(entry);
  return false;
}

bool match_pattern(const CompiledPattern &pattern, std::string_view path,
                   PathParams &parameters, PatternCaptures &captures) {
  if (pattern.literal_only) return path == pattern.literal;
  if (pattern.linear) {
    if (!pattern.literal.empty()) {
      if (!path.ends_with(pattern.literal)) return false;
      path.remove_suffix(pattern.literal.size());
    }
    captures.clear();
    if (!match_segments(pattern.segments, 0, path, captures)) return false;
    for (const auto &[name, value] : captures) {
      auto decoded = url_decode(value);
      parameters[std::string(name)] =
          decoded ? std::move(*decoded) : std::string(value);
    }
    return true;
  }
  std::match_results<std::string_view::const_iterator> matches;
  if (!std::regex_match(path.begin(), path.end(), matches, *pattern.expression))
    return false;
  for (std::size_t index = 0;
       index < pattern.names.size() && index + 1 < matches.size(); ++index) {
    const std::string encoded(matches[index + 1].first,
                              matches[index + 1].second);
    auto decoded = url_decode(encoded);
    parameters[pattern.names[index]] = decoded ? std::move(*decoded) : encoded;
  }
  return true;
}

struct ByteRange {
  std::uint64_t first{0};
  std::uint64_t last{0};
};

std::optional<ByteRange> parse_range(std::string_view value,
                                     std::uint64_t size) {
  if (!detail::iequals(value.substr(0, 6), "bytes=") || value.find(',') != std::string_view::npos ||
      size == 0)
    return std::nullopt;
  value.remove_prefix(6);
  const auto dash = value.find('-');
  if (dash == std::string_view::npos) return std::nullopt;
  const auto parse_number = [](std::string_view text,
                               std::uint64_t &result) {
    if (text.empty()) return false;
    const auto parsed =
        std::from_chars(text.data(), text.data() + text.size(), result);
    return parsed.ec == std::errc{} &&
           parsed.ptr == text.data() + text.size();
  };
  ByteRange range;
  if (dash == 0) {
    std::uint64_t suffix = 0;
    if (!parse_number(value.substr(1), suffix) || suffix == 0) return std::nullopt;
    suffix = std::min(suffix, size);
    range.first = size - suffix;
    range.last = size - 1;
  } else {
    if (!parse_number(value.substr(0, dash), range.first) || range.first >= size)
      return std::nullopt;
    if (dash + 1 == value.size()) {
      range.last = size - 1;
    } else if (!parse_number(value.substr(dash + 1), range.last) ||
               range.last < range.first) {
      return std::nullopt;
    }
    range.last = std::min(range.last, size - 1);
  }
  return range;
}

class WorkerPool {
  struct Job {
    Job *next = nullptr;
    std::coroutine_handle<> continuation;
    void (*run)(Job *);
  };

public:
  WorkerPool(std::shared_ptr<detail::Runtime> runtime, std::size_t count)
      : runtime_(std::move(runtime)) {
    count = std::max<std::size_t>(1, count);
    threads_.reserve(count);
    for (std::size_t index = 0; index < count; ++index)
      threads_.emplace_back([this] { worker(); });
  }
  ~WorkerPool() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    ready_.notify_all();
    for (auto &thread : threads_)
      if (thread.joinable()) thread.join();
  }

  // The suspended coroutine owns the queue node. Once the worker posts
  // the continuation the loop can destroy the awaiter immediately.
  template <class Function> class DispatchAwaiter : private Job {
  public:
    DispatchAwaiter(WorkerPool *pool, Function function)
        : pool_(pool), function_(std::move(function)) {}

    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> handle) {
      continuation = handle;
      run = [](Job *job) {
        auto *self = static_cast<DispatchAwaiter *>(job);
        try {
          self->function_();
        } catch (...) {
          self->exception_ = std::current_exception();
        }
        self->pool_->runtime_->post([resume = job->continuation] { resume.resume(); });
      };
      pool_->enqueue(this);
    }
    void await_resume() {
      if (exception_) std::rethrow_exception(exception_);
    }

  private:
    WorkerPool *pool_;
    Function function_;
    std::exception_ptr exception_;
  };

  template <class Function> DispatchAwaiter<Function> execute(Function function) {
    return DispatchAwaiter<Function>{this, std::move(function)};
  }

private:
  void enqueue(Job *job) {
    bool wake = false;
    {
      std::lock_guard lock(mutex_);
      // `sleeping_` is only modified while the mutex is held, and a worker
      // increments it before atomically releasing the lock inside wait(). So a
      // zero count guarantees every worker is either running a job or on its way
      // back to the queue, and no signal is needed. Busy intervals that push many
      // jobs therefore cost one wake-up instead of one per request.
      wake = sleeping_ != 0;
      if (tail_) tail_->next = job;
      else head_ = job;
      tail_ = job;
    }
    if (wake) ready_.notify_one();
  }
  void worker() {
    for (;;) {
      Job *job;
      {
        std::unique_lock lock(mutex_);
        for (;;) {
          if (head_) {
            job = head_;
            head_ = job->next;
            if (!head_) tail_ = nullptr;
            break;
          }
          if (stopping_) return;
          ++sleeping_;
          ready_.wait(lock);
          --sleeping_;
        }
      }
      job->run(job);
    }
  }

  std::shared_ptr<detail::Runtime> runtime_;
  std::mutex mutex_;
  std::condition_variable ready_;
  Job *head_ = nullptr;
  Job *tail_ = nullptr;
  std::vector<std::thread> threads_;
  std::size_t sleeping_{0};
  bool stopping_{false};
};

class ChunkSink final : public detail::BorrowedStreamSink,
                        public std::enable_shared_from_this<ChunkSink> {
public:
  ChunkSink(std::shared_ptr<detail::Connection> connection,
            std::chrono::milliseconds timeout, bool chunked)
      : connection_(std::move(connection)), timeout_(timeout),
        chunked_(chunked) {
#ifdef __cpp_rtti
    response_type.store(&typeid(ChunkSink), std::memory_order_relaxed);
#endif
  }

  Task<bool> write(std::string data) override {
    if (!open_) return completed(false);
    if (data.empty()) return completed(true);
    if (!connection_->on_loop_thread()) return write_async(std::move(data));
#ifdef CHHTTP_HAS_TLS
    if (connection_->secure() && data.size() <= block_limit) return write_view(data);
#endif
    if (data.size() > block_limit && (chunked_ || connection_->secure()))
      return write_async(std::move(data));

    if (chunked_ && data.size() <= frame_limit) return write_view(data);
    return send(data, chunked_, &data);
  }

  std::size_t joined_size_limit() const noexcept override {
    return connection_->on_loop_thread() ? detail::PreparedField::limit + 2 : 0;
  }

  std::optional<Task<bool>> try_event(std::string_view prefix, std::string_view data) override {
    if (!open_) return completed(false);
    if (!connection_->on_loop_thread() || connection_->secure() || !connection_->sole_socket())
      return std::nullopt;
    detail::WriteSucceeded probe{connection_.get(), data, timeout_};
    std::string pending;
    if (probe.probe_event(prefix, chunked_, pending)) {
      if (probe.await_resume()) return detail::CompletedWrite::success();
      open_ = false;
      return completed(false);
    }
    // No bytes offered when the loop has exhausted its write budget.
    if (pending.empty()) return std::nullopt;
    return queue_write(std::move(pending), 0, false);
  }

  Task<bool> write_prepared(detail::PreparedField field) override {
    if (!open_) return completed(false);
    if (!connection_->on_loop_thread()) return write_async(std::string(field.frame(false)));
    return send(field.frame(chunked_), false);
  }

  Task<bool> write_view(std::string_view data) override {
    if (!open_) return completed(false);
    if (!connection_->on_loop_thread()) return write_async(std::string(data));
    if (!chunked_) return send(data, false);
    return write_chunk(data, [this](std::string_view frame, bool unframed) {
      return send(frame, unframed);
    });
  }

  Task<bool> send(std::string_view data, bool unframed, std::string *owned = nullptr) {
    if ((unframed && data.size() > block_limit) || connection_->secure()) {
      auto write = write_blocks(*connection_, data, unframed, timeout_);
      if (!write.frame) return detail::CompletedWrite::success();
      return finish_write(std::move(write));
    }
    if (!unframed) {
      // The bytes already have their wire representation. A synchronous
      // probe needs only an offset and status, even for a short write.
      std::size_t offset = 0;
      detail::Transport::WriteStatus error;
      const auto head = data.substr(0, detail::WriteAwaiter::probe_payload);
      const auto state = detail::Transport::probe_tcp_write(*connection_, head, offset, error);
      if (!error) {
        if (state == chtcp::detail::WriteProbe::complete && offset == data.size())
          return detail::CompletedWrite::success();
        if (owned) return queue_write(std::move(*owned), offset, false);
        return queue_write(std::string(data.substr(offset)), 0, false);
      }
    } else {
      detail::WriteSucceeded probe{connection_.get(), data, timeout_};
      if (!probe.probe_stream(true)) {
        if (probe.offset) return queue_write(probe.stream_suffix(), 0, false);
        if (owned) return queue_write(std::move(*owned), 0, true);
        return queue_write(std::string(data), 0, true);
      }
      if (probe.await_resume()) return detail::CompletedWrite::success();
    }
    open_ = false;
    return completed(false);
  }

  Task<bool> flush() override { return completed(open()); }
  bool open() const noexcept override {
    return open_ && connection_ && connection_->open();
  }
  void close() noexcept { open_ = false; }

private:
  static Task<bool> completed(bool success) { co_return success; }

  Task<bool> finish_write(detail::Connection::BufferedWrite write) {
    auto keep_alive = shared_from_this();
    const bool success = !(co_await std::move(write));
    if (!success) open_ = false;
    co_return success;
  }

  Task<bool> queue_write(std::string data, std::size_t offset, bool gather) {
    // A producer may return before a queued write completes. Rebuild
    // the view after moving the string, including inline payloads.
    auto keep_alive = shared_from_this();
    detail::WriteSucceeded write{connection_.get(), data, timeout_};
    if (gather) write.queue_chunk();
    else write.offset = offset;
    write.request.swap(queued_write_);
    const bool success = co_await write;
    write.request.swap(queued_write_);
    if (!success) open_ = false;
    co_return success;
  }

  Task<bool> write_async(std::string data) {
    auto keep_alive = shared_from_this();
    bool success;
    if (data.size() <= block_limit) {
      if (chunked_) detail::frame_stream_chunk(data);
      success = !(co_await connection_->start_write(data, timeout_));
    } else if (chunked_) {
      // The chunk writer borrows data across suspensions. Keep the move
      // into the unframed writer on its own control-flow path.
      success = !(co_await detail::write_stream_chunk(connection_, data, timeout_));
    } else {
      success = !(co_await connection_->write(std::move(data), timeout_));
    }
    if (!success) open_ = false;
    co_return success;
  }

  std::shared_ptr<detail::Connection> connection_;
  std::unique_ptr<io::Write> queued_write_;
  std::chrono::milliseconds timeout_;
  bool chunked_{true};
  std::atomic_bool open_{true};
};

} // namespace

class ServerRequestBodySource final
    : public detail::ServerBodySource,
      public std::enable_shared_from_this<ServerRequestBodySource> {
public:
  ServerRequestBodySource(std::shared_ptr<detail::Connection> connection,
                          detail::RequestBodyState state,
                          const detail::HttpReadLimits &limits,
                          std::optional<std::chrono::steady_clock::time_point> deadline,
                          Request *request)
      : connection_(std::move(connection)), state_(std::move(state)),
        limits_(limits), options_{.limits = limits_, .deadline = deadline},
        request_(request) {
    if (!state_.chunked && state_.content_length.value_or(0) == 0) {
      complete_ = true;
    }
  }

  Task<ErrorInfo> consume(AsyncBodyConsumer consumer) override {
    return read(std::move(consumer));
  }

  Task<ErrorInfo> consume_sync(BodyConsumer consumer) override {
    return read(detail::SyncUpload{std::move(consumer)});
  }

  void cancel() noexcept override {
    cancelled_ = true;
    if (connection_) connection_->close();
  }

  [[nodiscard]] std::optional<std::uint64_t>
  content_length() const noexcept override {
    return state_.content_length;
  }
  [[nodiscard]] std::uint64_t received() const noexcept override {
    return received_.load();
  }
  [[nodiscard]] bool consumed() const noexcept override { return consumed_; }
  [[nodiscard]] bool complete() const noexcept override { return complete_; }
  [[nodiscard]] const Headers &headers() const noexcept { return state_.headers; }
  [[nodiscard]] const ErrorInfo &error() const noexcept { return error_; }
  void detach_request() noexcept { request_ = nullptr; }

private:
  using Consumer = std::variant<AsyncBodyConsumer, detail::SyncUpload>;

  static Task<ErrorInfo> completed(ErrorInfo error = {}) { co_return error; }

  Task<ErrorInfo> read(Consumer consumer) {
    if (consumed_.exchange(true))
      return completed(complete_
          ? ErrorInfo{Error::invalid_argument, "Request body stream was already consumed"}
          : ErrorInfo{Error::cancelled, "Request body stream is no longer available"});
    if (complete_) return completed();
    if (cancelled_) return completed({Error::cancelled, "Request body stream cancelled"});
    if (state_.content_length && *state_.content_length > limits_.max_body_size) {
      error_ = {Error::body_too_large, "Request body exceeds the stream route limit"};
      return completed(error_);
    }
    // Keep one owning copy for the lifetime of the source. There is no
    // need to carry a moved-from callback in the reader's coroutine.
    consumer_ = std::move(consumer);
    return consume_body();
  }

  Task<ErrorInfo> consume_body() {
    // A handler can release its RequestBodyStream before a pending read ends.
    auto keep_alive = shared_from_this();
    const bool plain = !state_.expect_continue &&
                       (!limits_.auto_decompress ||
                        !detail::find_header(state_.headers, "Content-Encoding"));
    options_.cancelled = [this] { return cancelled_.load(); };
    const auto *sync = std::get_if<detail::SyncUpload>(&consumer_);
    if (sync && plain && connection_->on_loop_thread()) {
      options_.on_data = detail::SyncUpload{[this, sync](std::string_view data) {
        if (!receive(data)) return false;
        return !sync->consume || sync->consume(data);
      }};
    } else {
      options_.on_data = [this](std::string_view data) {
        if (!receive(data)) return rejected();
        return std::visit([data](const auto &callback) { return callback(data); },
                          consumer_);
      };
    }
    auto &buffer = connection_->http_input;
    const bool buffered = plain && !state_.chunked &&
                          state_.content_length.value_or(0) <= buffer.size();
    if (buffered && options_.awaited() && connection_->on_loop_thread()) {
      const auto count = static_cast<std::size_t>(state_.content_length.value_or(0));
      if (auto error = co_await detail::deliver_buffered(
              connection_, options_, buffer.view().substr(0, count))) {
        error_ = std::move(error);
        co_return error_;
      }
      buffer.consume(count);
    } else {
      Result<std::string> body;
      if (buffered && !options_.awaited())
        body = detail::HeadInput{}.read_body(buffer, state_.content_length, options_);
      else if (plain)
        body = co_await detail::read_stream_body(connection_, state_, options_);
      else
        body = co_await detail::read_request_body(connection_, buffer, state_, options_);
      if (!connection_->on_loop_thread()) co_await detail::resume_on(connection_->runtime());
      if (!body) {
        error_ = body.error();
        co_return error_;
      }
    }
    complete_ = true;
    if (request_) request_->headers = state_.headers;
    co_return ErrorInfo{};
  }

  bool receive(std::string_view data) {
    if (cancelled_) return false;
    received_ += data.size();
    return true;
  }
  static Task<bool> rejected() { co_return false; }

  std::shared_ptr<detail::Connection> connection_;
  detail::RequestBodyState state_;
  const detail::HttpReadLimits limits_;
  detail::HttpReadOptions options_;
  Consumer consumer_;
  Request *request_{nullptr};
  std::atomic_uint64_t received_{0};
  std::atomic_bool consumed_{false};
  std::atomic_bool complete_{false};
  std::atomic_bool cancelled_{false};
  ErrorInfo error_;
};

class Server::Impl {
public:
  struct Route {
    std::string method;
    CompiledPattern pattern;
    Handler sync;
    AsyncHandler async;
  };
  struct WsRoute {
    CompiledPattern pattern;
    WebSocketHandler handler;
    SubprotocolSelector selector;
  };
  struct StreamRoute {
    std::string method;
    CompiledPattern pattern;
    StreamRequestHandler handler;
    StreamRouteOptions options;
  };
  struct Mount {
    std::string prefix;
    std::filesystem::path root;
    Headers headers;
  };
  explicit Impl(ServerOptions server_options)
      : options(std::move(server_options)) {
    if (options.worker_threads == 0)
      options.worker_threads = std::clamp<std::size_t>(
          std::thread::hardware_concurrency(), 1, 8);
    default_error_handler = [](const Request &, Response &response) {
      response.set_content(response.status == 404 ? "Not Found"
                                                  : status_reason(response.status));
    };
    default_exception_handler = [](const Request &, Response &response,
                                   std::exception_ptr) {
      response.status = 500;
      response.set_content("Internal Server Error");
    };
  }

  ~Impl() { stop(); }

  bool start(std::string host, std::uint16_t requested_port) {
    std::lock_guard state_lock(state_mutex);
    if (started) return false;
    runtime = std::make_shared<detail::Runtime>();
    workers = std::make_unique<WorkerPool>(runtime, options.worker_threads);
#ifdef CHHTTP_HAS_TLS
    if (options.tls) {
      ErrorInfo error;
      tls_context = detail::create_server_tls_context(*options.tls, error);
      if (!tls_context) {
        last_start_error = error.message;
        workers.reset();
        runtime->stop();
        runtime.reset();
        return false;
      }
    }
#else
    if (options.tls) {
      last_start_error = "TLS support is disabled";
      workers.reset();
      runtime->stop();
      runtime.reset();
      return false;
    }
#endif
    auto weak = std::weak_ptr<detail::Runtime>(runtime);
    auto created = detail::Listener::create(
        runtime, std::move(host), requested_port, 1024,
        [this, weak](std::shared_ptr<detail::Connection> connection) {
          if (stopping || weak.expired()) {
            connection->close();
            return;
          }
          if (auto error = connection->set_no_delay(options.tcp_no_delay)) {
            connection->close();
            return;
          }
          {
            std::lock_guard lock(sessions_mutex);
            if (stopping) {
              connection->close();
              return;
            }
            detail::add_active(sessions, connection);
            ++active_sessions;
          }
          detail::detach_task(serve(std::move(connection)));
        },
        options.reuse_address);
    if (!created) {
      last_start_error = created.error().message;
#ifdef CHHTTP_HAS_TLS
      if (tls_context) {
        SSL_CTX_free(tls_context);
        tls_context = nullptr;
      }
#endif
      workers.reset();
      runtime->stop();
      runtime.reset();
      return false;
    }
    listener = *created;
    bound_port = listener->port();
    build_dispatch_index();
    stopping = false;
    started = true;
    return true;
  }

  void stop() {
    bool expected = false;
    if (!started || !stopping.compare_exchange_strong(expected, true)) return;
    if (listener) listener->close();
    {
      std::lock_guard lock(sessions_mutex);
      for (const auto &connection : sessions)
        if (!connection->activity.in_request) connection->close();
    }
    {
      std::unique_lock lock(state_mutex);
      sessions_cv.wait_for(lock, options.shutdown_timeout,
                           [&] { return active_sessions.load() == 0; });
    }
    if (active_sessions != 0) {
      std::lock_guard lock(sessions_mutex);
      for (const auto &connection : sessions) connection->close();
    }
    {
      std::unique_lock lock(state_mutex);
      sessions_cv.wait_for(lock, 2s,
                           [&] { return active_sessions.load() == 0; });
    }
    listener.reset();
    workers.reset();
    if (runtime) runtime->stop();
    runtime.reset();
#ifdef CHHTTP_HAS_TLS
    if (tls_context) {
      SSL_CTX_free(tls_context);
      tls_context = nullptr;
    }
#endif
    started = false;
    bound_port = 0;
    state_cv.notify_all();
  }

  // Only malformed requests need a synthetic request and response. Keep
  // them outside the frame retained for the entire keep-alive session.
  Task<void> reject_head(const std::shared_ptr<detail::Connection> &connection,
                         Error code) {
    Request invalid;
    invalid.keep_alive = false;
    Response response;
    response.status = code == Error::body_too_large ? 413 : 400;
    response.keep_alive = false;
    response.set_content(status_reason(response.status));
    co_await detail::write_response(connection, invalid, response, options.request_timeout);
  }

  std::shared_ptr<ServerRequestBodySource> make_body_source(
      const std::shared_ptr<detail::Connection> &connection, Request &request,
      detail::RequestBodyState &body, const StreamRoute &entry, std::size_t body_limit) {
    const detail::HttpReadLimits limits{
        .max_header_size = options.max_header_size,
        .max_body_size = body_limit,
        .read_timeout = options.request_timeout,
        .first_body_byte_timeout = entry.options.first_body_byte_timeout,
        .idle_timeout = entry.options.idle_timeout,
        .auto_decompress = options.auto_decompress_request &&
                           entry.options.auto_decompress};
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (entry.options.total_timeout)
      deadline = std::chrono::steady_clock::now() + *entry.options.total_timeout;
    return std::make_shared<ServerRequestBodySource>(
        connection, std::move(body), limits, deadline, &request);
  }

  static std::string select_protocol(const WsRoute &entry, const Request &request) {
    std::vector<std::string> offered;
    for (const auto &value :
         request.headers.get_all("Sec-WebSocket-Protocol")) {
      auto protocols = detail::split_tokens(value, ',');
      offered.insert(offered.end(), protocols.begin(), protocols.end());
    }
    std::string selected = entry.selector ? entry.selector(offered) : "";
    if (!selected.empty() &&
        (!detail::valid_header_name(selected) ||
         std::ranges::find(offered, selected) == offered.end())) {
      selected.clear();
    }
    return selected;
  }

  std::shared_ptr<WebSocket::Channel> open_websocket(
      const std::shared_ptr<detail::Connection> &connection, std::string &&selected) {
    return detail::make_websocket_channel(connection, std::move(connection->http_input),
                                          false, std::move(selected), options.request_timeout);
  }

  static void parse_form(Request &request) {
    // Borrowed lookup: the common non-multipart body path must not allocate a
    // Content-Type copy just to compare a prefix.
    const auto *content_type =
        detail::find_header(request.headers, "Content-Type");
    if (content_type &&
        detail::istarts_with(*content_type, "multipart/form-data")) {
      auto files = parse_multipart(request.body, *content_type);
      if (files) request.files = std::move(*files);
    }
  }

  struct FileTransfer;
  // Resolve and open the file in one job only when no hook
  // can change the selected file or headers after routing.
  Task<void> try_mount(Request &request, Response &response, bool &served,
                        std::unique_ptr<FileTransfer> &prepared) {
    return detail::run_file_io([&, prepare = !post_routing] {
      served = serve_static(request, response);
      if (served && prepare) {
        auto file = std::make_unique<FileTransfer>();
        file->open(request, response);
        prepared = std::move(file);
      }
    });
  }

  static bool accept_body(Request &request, Response &response, Result<std::string> &&body) {
    if (body) {
      request.body = std::move(*body);
      return true;
    }
    const auto &error = body.error();
    response.status = error.code == Error::body_too_large ? 413
                    : error.code == Error::timeout ? 408 : 400;
    response.keep_alive = false;
    response.set_content(error.message);
    return false;
  }

  Task<void> serve(std::shared_ptr<detail::Connection> connection) {
#ifdef CHHTTP_HAS_TLS
    if (tls_context) {
      auto error = connection->enable_tls(tls_context, true);
      if (!error)
        error = co_await connection->handshake(options.request_timeout);
      if (error) {
        connection->close();
        session_finished(*connection);
        co_return;
      }
    }
#endif
    auto &buffer = connection->http_input;
    std::size_t request_count = 0;
    while (connection->open() &&
           request_count < options.keep_alive_max_requests) {
      connection->activity.in_request = false;
      if (stopping) break;
      const auto timeout = request_count == 0 ? options.request_timeout
                                              : options.keep_alive_timeout;
      if (request_count) connection->schedule_idle_cleanup();
      detail::HeadInput incoming;
      // Only the cursor survives a partial read. Keep the poll result
      // local and retain just the error code for a possible rejection.
      std::string_view input;
      Error header_error = Error::none;
      for (;;) {
        {
          auto bytes = incoming.poll(buffer, options.max_header_size);
          if (!bytes) {
            header_error = bytes.error().code;
            break;
          }
          if (!bytes->empty()) {
            input = *bytes;
            break;
          }
        }
        auto pending = co_await detail::Connection::read_input(
            connection, timeout, /*short_lived=*/true);
        auto chunk = co_await pending;
        if (!chunk || chunk->eof) {
          header_error = chunk ? Error::protocol : chunk.error().code;
          break;
        }
        incoming.receive(buffer, std::move(*chunk));
      }
      detail::RequestHeadResult parsed;
      if (header_error == Error::none)
        header_error = detail::parse_request_head_into(
            parsed, buffer, input, false, &spare_headers).code;
      if (header_error != Error::none) {
        incoming.release();
        if (header_error == Error::body_too_large || header_error == Error::protocol)
          co_await reject_head(connection, header_error);
        break;
      }
      connection->activity.in_request = true;
      // The parsed request is reused in place rather than moved into a second
      // object: it is only ever touched while `parsed` is alive, and a duplicate
      // would be reserved in this frame (which stays resident while the session
      // waits for its next request) for no benefit.
      Request &request = parsed.request;
      request.remote_address = connection->remote_address();
      request.remote_port = connection->remote_port();
      {
        const auto stream = find_stream_route(request);
        std::shared_ptr<ServerRequestBodySource> source;
        RequestBodyStream body;
        Response response;
        if (stream) {
          incoming.keep_tail(buffer);
          const auto &entry = *stream;
          // Stream handlers observe the fields before the body is consumed.
          request.headers = parsed.body.headers;
          const auto body_limit = entry.options.max_body_size == 0
                                      ? options.max_body_size
                                      : entry.options.max_body_size;
          if (parsed.body.content_length &&
              *parsed.body.content_length > body_limit) {
            // Name the discarded result in each rejection branch so its storage
            // can be reused by the rest of the session.
            response.status = 413;
            response.keep_alive = false;
            response.set_content(status_reason(response.status));
            [[maybe_unused]] auto error = co_await detail::write_response(
                connection, request, response, options.request_timeout);
            break;
          }
          source = make_body_source(connection, request, parsed.body, entry, body_limit);
          body = RequestBodyStream(source);
        } else {
          // A request that declares no body needs no body reader at all. Skipping
          // the call avoids a coroutine frame, its shared state and the header
          // round-trip through the body reader for the most common request shape.
          const bool has_body = parsed.body.chunked ||
                                parsed.body.content_length.value_or(0) != 0 ||
                                parsed.body.expect_continue;
          if (has_body) {
            const auto &state = parsed.body;
            const bool fixed = !state.expect_continue && !state.chunked &&
                (!options.auto_decompress_request ||
                 !detail::find_header(state.headers, "Content-Encoding"));
            // Keep the synchronous, consuming read out of a conditional
            // expression with co_await. GCC 13 can evaluate it twice.
            bool ok;
            if (!fixed) {
              incoming.keep_tail(buffer);
              ok = accept_body(request, response, co_await detail::read_request_body(
                  connection, buffer, parsed.body, body_options));
            } else if (state.content_length.value_or(0) <= incoming.tail(buffer).size()) {
              ok = accept_body(request, response,
                               incoming.read_body(buffer, state.content_length, body_options));
            } else {
              ok = accept_body(request, response, co_await detail::read_fixed_request_body(
                  connection, buffer, parsed.body, body_options, incoming));
            }
            if (!ok) {
              [[maybe_unused]] auto error = co_await detail::write_response(
                  connection, request, response, options.request_timeout);
              break;
            }
          } else {
            incoming.keep_tail(buffer);
          }
          request.headers = std::move(parsed.body.headers);
          parse_form(request);
          if (detail::is_websocket_upgrade(request)) {
            const auto route = find_ws_route(request);
            if (!route) {
              response.status = 404;
              response.keep_alive = false;
              default_error_handler(request, response);
              [[maybe_unused]] auto error = co_await detail::write_response(
                  connection, request, response, options.request_timeout);
              break;
            }
            auto &entry = websocket_routes[*route];
            auto selected = select_protocol(entry, request);
            if (co_await detail::websocket_server_handshake(
                    connection, request, selected, options.request_timeout))
              break;
            auto channel = open_websocket(connection, std::move(selected));
            WebSocket socket(channel);
            bool handler_failed = false;
            try {
              co_await entry.handler(request, socket);
            } catch (...) {
              handler_failed = true;
            }
            if (socket.open())
              co_await socket.close(handler_failed ? 1011 : 1000,
                                    handler_failed ? "Handler error" : "");
            session_finished(*connection);
            co_return;
          }
        }

        std::unique_ptr<FileTransfer> prepared;
        response.version = request.version;
        response.keep_alive = request.keep_alive;
        try {
          if (!pre_routing || !pre_routing(request, response)) {
            if (stream) {
              co_await stream->handler(request, body, response);
            } else if (const auto route = find_route(request)) {
              auto &entry = routes[*route];
              if (entry.async)
                co_await entry.async(request, response);
              else
                co_await workers->execute(
                    [&entry, &request, &response] { entry.sync(request, response); });
            } else {
              bool served = false;
              if (!mounts.empty())
                co_await try_mount(request, response, served, prepared);
              if (!served) {
                response.status = 404;
                (error_handler ? error_handler : default_error_handler)(request, response);
              }
            }
            if (post_routing) post_routing(request, response);
          }
        } catch (...) {
          (exception_handler ? exception_handler : default_exception_handler)(
              request, response, std::current_exception());
        }
        if (!runtime->on_loop_thread()) co_await detail::resume_on(runtime);
        if (source) source->detach_request();
        if (!connection->open()) {
          if (prepared && prepared->input.is_open())
            co_await prepared->close();
          break;
        }
        if (source) {
          request.headers = source->headers();
          if (source->error() && response.status == 200 && response.body.empty() &&
              !response.is_streaming()) {
            response.status = source->error().code == Error::body_too_large
                                  ? 413
                                  : source->error().code == Error::timeout ? 408
                                                                           : 400;
            response.set_content(source->error().message);
          }
          if (!source->complete()) response.keep_alive = false;
        }
        if (request_count + 1 >= options.keep_alive_max_requests || stopping)
          response.keep_alive = false;
        // A slow peer need not pin a buffered upload during the reply.
        // The logger and stream producers can still inspect the request.
        if (request.body.capacity() > std::string{}.capacity() && !logger &&
            !source && !response.is_streaming()) {
          std::string{}.swap(request.body);
          if (!request.files.empty()) MultipartForm{}.swap(request.files);
        }
        auto error = co_await send_response(connection, request, response, prepared.get());
        // A close-delimited stream or a failed file open can disable keep-alive
        // while generating the response. Send EOF as soon as the write finishes.
        const bool reusable = response.keep_alive && request.keep_alive &&
                              (!source || source->complete());
        if (logger) {
          try {
            logger(request, response);
          } catch (...) {
          }
        }
        ++request_count;
        connection->activity.in_request = false;
        if (error || !reusable) break;
      }
      ServerAccess::recycle(request.headers, spare_headers);
    }
    connection->close();
    session_finished(*connection);
  }

  void session_finished(const detail::Connection &connection) {
    {
      std::lock_guard lock(sessions_mutex);
      detail::remove_active(sessions, connection);
    }
    // stop() checks this predicate while holding state_mutex. Publish under
    // the same mutex so completion cannot notify between its check and wait,
    // otherwise an already-drained server may sleep for the full grace period.
    {
      std::lock_guard lock(state_mutex);
      --active_sessions;
    }
    sessions_cv.notify_all();
  }

  // Routes stay in registration order and are immutable while the server is
  // running. The sorted literal index borrows their strings and uses binary
  // search; only patterns registered before a literal hit need to be tested.
  using LiteralRoute = std::pair<std::string_view, std::size_t>;
  struct MethodRoutes {
    std::vector<std::size_t> patterned;
    std::vector<LiteralRoute> literals;
  };
  using MethodRoutesMap = std::map<std::string, MethodRoutes, std::less<>>;

  // Lower-cases the request method without allocating for the usual short verbs.
  class MethodKey {
  public:
    explicit MethodKey(std::string_view method) : length_(method.size()) {
      if (length_ <= buffer_.size()) {
        for (std::size_t index = 0; index < length_; ++index) {
          const auto ch = static_cast<unsigned char>(method[index]);
          buffer_[index] = ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + 32)
                                                  : static_cast<char>(ch);
        }
      } else {
        fallback_ = detail::lower(method);
      }
    }
    [[nodiscard]] std::string_view view() const noexcept {
      return fallback_.empty() ? std::string_view(buffer_.data(), length_)
                               : std::string_view(fallback_);
    }

  private:
    std::array<char, 32> buffer_{};
    std::string fallback_;
    std::size_t length_{0};
  };

  template <class Table>
  static void index_routes(const Table &table, MethodRoutesMap &methods) {
    methods.clear();
    for (std::size_t index = 0; index < table.size(); ++index) {
      const auto &route = table[index];
      auto &bucket = methods[route.method];
      if (route.pattern.literal_only)
        bucket.literals.emplace_back(route.pattern.literal, index);
      else
        bucket.patterned.push_back(index);
    }
    for (auto &[_, bucket] : methods) {
      auto &literals = bucket.literals;
      // The secondary sort key puts the first registration ahead of duplicates.
      std::ranges::sort(literals);
      const auto duplicates = std::ranges::unique(literals, {}, &LiteralRoute::first);
      if (!duplicates.empty()) {
        literals.erase(duplicates.begin(), duplicates.end());
        literals.shrink_to_fit();
      }
    }
  }

  void build_dispatch_index() {
    index_routes(routes, routes_by_method);
    index_routes(stream_routes, stream_routes_by_method);
  }

  // Walks at most two method buckets (HEAD also consults GET) in registration
  // order, stopping as soon as the matched literal route would be reached.
  template <class Table>
  std::optional<std::size_t>
  locate_route(const MethodRoutes *primary, const MethodRoutes *secondary,
               std::string_view path, PathParams &parameters,
               PatternCaptures &captures, const Table &table) const {
    const MethodRoutes *buckets[2]{primary, secondary};
    constexpr std::size_t none = (std::numeric_limits<std::size_t>::max)();
    std::size_t literal_index = none;
    for (const auto *bucket : buckets) {
      if (bucket == nullptr) continue;
      const auto found = std::ranges::lower_bound(bucket->literals, path, {}, &LiteralRoute::first);
      if (found != bucket->literals.end() && found->first == path && found->second < literal_index)
        literal_index = found->second;
    }
    // The two lists are disjoint and sorted by registration order. Once
    // either list is exhausted, scan the other without a per-route merge.
    std::span<const std::size_t> first, second;
    if (primary) first = primary->patterned;
    if (secondary) second = secondary->patterned;
    while (!first.empty() && !second.empty()) {
      auto &earlier = first.front() < second.front() ? first : second;
      const auto next = earlier.front();
      if (next >= literal_index) break;
      if (match_pattern(table[next].pattern, path, parameters, captures)) return next;
      earlier = earlier.subspan(1);
    }
    for (const auto next : first.empty() ? second : first) {
      if (next >= literal_index) break;
      if (match_pattern(table[next].pattern, path, parameters, captures)) return next;
    }
    if (literal_index != none) return literal_index;
    return std::nullopt;
  }

  const MethodRoutes *bucket_for(const MethodRoutesMap &map,
                                 std::string_view method) const {
    if (method.empty()) return nullptr;
    const auto found = map.find(method);
    return found == map.end() ? nullptr : &found->second;
  }

  std::optional<std::size_t> find_route(Request &request) const {
    const MethodKey key(request.method);
    const MethodRoutes *secondary = nullptr;
    if (key.view() == "head") {
      const auto found = routes_by_method.find("get");
      if (found != routes_by_method.end()) secondary = &found->second;
    }
    PathParams parameters;
    PatternCaptures captures;
    const auto matched = locate_route(bucket_for(routes_by_method, key.view()),
                                      secondary, request.path, parameters,
                                      captures, routes);
    if (!matched) return std::nullopt;
    request.path_params = std::move(parameters);
    return matched;
  }

  const StreamRoute *find_stream_route(Request &request) const {
    // Almost every server declares no stream routes; skip the method key and the
    // two lookup buffers entirely when the table is empty.
    if (stream_routes_by_method.empty()) return nullptr;
    const MethodKey key(request.method);
    PathParams parameters;
    PatternCaptures captures;
    const auto matched =
        locate_route(bucket_for(stream_routes_by_method, key.view()), nullptr,
                     request.path, parameters, captures, stream_routes);
    if (!matched) return nullptr;
    request.path_params = std::move(parameters);
    return &stream_routes[*matched];
  }

  std::optional<std::size_t> find_ws_route(Request &request) const {
    PathParams parameters;
    PatternCaptures captures;
    for (std::size_t index = 0; index < websocket_routes.size(); ++index) {
      if (match_pattern(websocket_routes[index].pattern, request.path,
                        parameters, captures)) {
        request.path_params = std::move(parameters);
        return index;
      }
      parameters.clear();
    }
    return std::nullopt;
  }

  bool serve_static(const Request &request, Response &response) const {
    if (!detail::iequals(request.method, "GET") &&
        !detail::iequals(request.method, "HEAD"))
      return false;
    for (const auto &mount : mounts) {
      if (!request.path.starts_with(mount.prefix)) continue;
      std::size_t begin = mount.prefix.size();
      while (begin < request.path.size() && request.path[begin] == '/') ++begin;
      auto path = mount.root /
                  std::filesystem::path(std::string_view(request.path).substr(begin));
      std::error_code ignored;
      auto status = std::filesystem::status(path, ignored);
      if (std::filesystem::is_directory(status)) {
        path /= "index.html";
        status = std::filesystem::status(path, ignored);
      }
      // The mount root was canonicalised at registration time, so only the
      // candidate needs resolving here.
      if (!std::filesystem::is_regular_file(status) ||
          !detail::path_is_within_canonical(mount.root, path))
        return false;
      response.set_file(std::move(path));
      for (const auto &[name, value] : mount.headers)
        response.headers.set(name, value);
      response.headers.set("Accept-Ranges", "bytes");
      return true;
    }
    return false;
  }

  // One transfer owns both the file on the worker and the bytes lent
  // to the transport. Only refill the block after the write has finished.
  struct FileTransfer {
    static constexpr std::size_t block_size = 256 * 1024;
    std::ifstream input;
    std::uint64_t length{};
    std::uint64_t remaining{};
    std::unique_ptr<char[]> bytes;
    std::size_t count{};
    bool send_head{};
    bool truncated{};

    Task<void> close() {
      return detail::run_file_io([this] { input.close(); });
    }

    void read_block() {
      count = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, block_size));
      if (!bytes) bytes = std::make_unique_for_overwrite<char[]>(count);
      input.read(bytes.get(), static_cast<std::streamsize>(count));
      truncated = input.bad() || input.gcount() != static_cast<std::streamsize>(count);
      remaining -= count;
      if (truncated || !remaining) input.close();
    }

    void open(const Request &request, Response &response) {
      input.open(*ServerAccess::file(response), std::ios::binary | std::ios::ate);
      const auto end = input.tellg();
      if (!input || end < 0) {
        if (input.is_open()) input.close();
        response.status = 500;
        response.keep_alive = false;
        response.set_content("Unable to open response file");
        return;
      }
      const auto size = static_cast<std::uint64_t>(end);
      std::uint64_t first = 0;
      std::uint64_t last = size == 0 ? 0 : size - 1;
      // Borrow the request and response fields: a conditional file request must
      // not materialise three string copies just to compare them.
      const auto *requested_range = detail::find_header(request.headers, "Range");
      const auto *validator = detail::find_header(request.headers, "If-Range");
      const auto *etag = detail::find_header(response.headers, "ETag");
      // A missing/stale/weak validator must not splice bytes into an older
      // representation. Date validators conservatively use the full response.
      const bool validator_matches =
          validator == nullptr ||
          (validator->size() >= 2 && validator->front() == '"' &&
           validator->back() == '"' && etag != nullptr && *validator == *etag);
      if (response.status == 200 && detail::iequals(request.method, "GET") &&
          requested_range != nullptr &&
          detail::istarts_with(*requested_range, "bytes=") && validator_matches) {
        auto range = parse_range(*requested_range, size);
        if (!range) {
          response.status = 416;
          response.headers.set("Content-Range", "bytes */" + std::to_string(size));
          response.body.clear();
          input.close();
          return;
        }
        first = range->first;
        last = range->last;
        response.status = 206;
        response.headers.set("Content-Range",
                             "bytes " + std::to_string(first) + "-" +
                                 std::to_string(last) + "/" + std::to_string(size));
      }
      length = size == 0 ? 0 : last - first + 1;
      send_head = true;
      if (!length || detail::iequals(request.method, "HEAD") ||
          (response.status >= 100 && response.status < 200) ||
          response.status == 204 || response.status == 205 || response.status == 304) {
        input.close();
        return;
      }
      remaining = length;
      input.seekg(static_cast<std::streamoff>(first));
      // Avoid a second worker dispatch for small files. For larger
      // responses, flush the headers before waiting on the first read.
      if (length <= 4096) read_block();
    }
  };

  detail::Connection::BufferedWrite send_prepared(
      const std::shared_ptr<detail::Connection> &connection,
      const Request &request, Response &response, FileTransfer &file) {
    if (!file.send_head)
      return detail::write_response(connection, request, response, options.request_timeout);
    if (file.truncated || file.remaining)
      return send_blocks(connection, request, response, file);
    if (file.count)
      return detail::write_response_payload(
          connection, request, response, {file.bytes.get(), file.count}, options.request_timeout);
    return detail::write_response_head(connection, request, response, false,
                                        file.length, options.request_timeout);
  }

  Task<ErrorInfo> send_file(const std::shared_ptr<detail::Connection> &connection,
                            const Request &request, Response &response) {
    FileTransfer file;
    auto open = [&] {
      try {
        file.open(request, response);
      } catch (...) {
        if (file.input.is_open()) file.input.close();
        throw;
      }
    };
    co_await detail::run_file_io(std::ref(open));
    co_return co_await send_prepared(connection, request, response, file);
  }

  Task<ErrorInfo> send_blocks(const std::shared_ptr<detail::Connection> &connection,
                              const Request &request, Response &response, FileTransfer &file) {
    ErrorInfo error;
    std::exception_ptr exception;
    try {
      error = co_await detail::write_response_head(connection, request, response, false,
                                                   file.length, options.request_timeout);
      std::unique_ptr<io::Write> pending;
      // Refill the buffer only once the preceding block has left
      // the socket queue.
      while (!error) {
        if (!connection->open()) {
          error = {Error::write, "File transfer connection closed"};
          break;
        }
        if (!file.count)
          co_await detail::run_file_io([&] { file.read_block(); });
        if (file.truncated) {
          error = {Error::read, "Static file read was truncated"};
          break;
        }
        const std::string_view block{file.bytes.get(), file.count};
        if (connection->secure()) {
          error = co_await connection->start_write(block, options.request_timeout);
        } else {
          detail::WriteAwaiter write{connection.get(), block, options.request_timeout};
          write.request = std::move(pending);
          error = co_await write;
          pending = std::move(write.request);
        }
        if (!file.remaining) break;
        file.count = 0;
      }
    } catch (...) {
      exception = std::current_exception();
    }
    if (file.input.is_open())
      co_await file.close();
    if (exception) std::rethrow_exception(exception);
    co_return error;
  }

  detail::Connection::BufferedWrite send_response(
      const std::shared_ptr<detail::Connection> &connection,
      const Request &request, Response &response, FileTransfer *prepared) {
    if (prepared) return send_prepared(connection, request, response, *prepared);
    if (ServerAccess::file(response))
      return send_file(connection, request, response);
    if (response.is_streaming())
      return send_stream(connection, request, response);
#ifdef CHHTTP_HAS_COMPRESSION
    if (options.auto_compress_response &&
        response.body.size() >= options.compression_threshold &&
        !response.headers.contains("Content-Encoding") &&
        !detail::iequals(request.method, "HEAD") &&
        !(response.status >= 100 && response.status < 200) &&
        response.status != 204 && response.status != 205 && response.status != 304) {
      const auto *accept_encoding =
          detail::find_header(request.headers, "Accept-Encoding");
      auto encoding =
          detail::select_encoding(accept_encoding ? *accept_encoding
                                                  : std::string_view{});
      if (!encoding.empty())
        return send_compressed(connection, request, response, std::move(encoding));
    }
#endif
    return detail::write_response(connection, request, response, options.request_timeout);
  }

  Task<ErrorInfo> send_stream(
      const std::shared_ptr<detail::Connection> &connection,
      const Request &request, Response &response) {
    const bool omit_body = detail::iequals(request.method, "HEAD") ||
                           (response.status >= 100 && response.status < 200) ||
                           response.status == 204 || response.status == 205 ||
                           response.status == 304;
    const bool chunked = request.version >= 11;
    if (!chunked) response.keep_alive = false;
    auto error = co_await detail::write_response_head(
        connection, request, response, chunked,
        chunked ? std::optional<std::uint64_t>{0} : std::nullopt,
        options.request_timeout);
    if (error || omit_body) co_return error;
    auto sink = std::make_shared<ChunkSink>(connection, options.request_timeout,
                                            chunked);
    StreamWriter writer(sink);
    try {
      co_await ServerAccess::stream(response)(writer);
    } catch (...) {
      sink->close();
      co_return ErrorInfo{Error::write, "Streaming response handler failed"};
    }
    // A producer can finish on a different executor. Finalize the stream
    // and arm any keep-alive timers on the socket's loop.
    if (!runtime->on_loop_thread()) co_await detail::resume_on(runtime);
    if (!sink->open()) {
      sink->close();
      co_return ErrorInfo{Error::write, "Streaming connection closed"};
    }
    if (chunked)
      error = co_await detail::write_last_chunk(connection,
                                                options.request_timeout);
    sink->close();
    co_return error;
  }

#ifdef CHHTTP_HAS_COMPRESSION
  Task<ErrorInfo> send_compressed(
      const std::shared_ptr<detail::Connection> &connection,
      const Request &request, Response &response, std::string encoding) {
    detail::CompressedBlock block;
    bool compressed = false;
    // The logger observes the wire representation in response.body.
    co_await workers->execute([&, separate = logger ? nullptr : &block] {
      compressed = detail::compress_response(response.body, encoding, separate);
    });
    if (compressed) {
      response.headers.set("Content-Encoding", encoding);
      if (!detail::has_token(response.headers, "Vary", "Accept-Encoding") &&
          !detail::has_token(response.headers, "Vary", "*"))
        response.headers.add("Vary", "Accept-Encoding");
    }
    const std::string_view payload = block.bytes
        ? std::string_view{block.bytes.get(), block.size} : std::string_view{response.body};
    co_return co_await detail::write_response_payload(connection, request, response, payload,
                                                       options.request_timeout);
  }
#endif

  ServerOptions options;
  Headers spare_headers;
  // Ordinary request bodies use the same immutable limits on every session.
  const detail::HttpReadLimits body_limits{
      .max_header_size = options.max_header_size,
      .max_body_size = options.max_body_size,
      .read_timeout = options.request_timeout,
      .auto_decompress = options.auto_decompress_request};
  const detail::HttpReadOptions body_options{.limits = body_limits};
  std::shared_ptr<detail::Runtime> runtime;
  std::unique_ptr<WorkerPool> workers;
  std::shared_ptr<detail::Listener> listener;
#ifdef CHHTTP_HAS_TLS
  SSL_CTX *tls_context{nullptr};
#endif
  std::vector<Route> routes;
  std::vector<StreamRoute> stream_routes;
  std::vector<WsRoute> websocket_routes;
  MethodRoutesMap routes_by_method;
  MethodRoutesMap stream_routes_by_method;
  std::vector<Mount> mounts;
  Middleware pre_routing;
  Middleware post_routing;
  ErrorHandler error_handler;
  ErrorHandler default_error_handler;
  ExceptionHandler exception_handler;
  ExceptionHandler default_exception_handler;
  Logger logger;
  std::atomic_bool started{false};
  std::atomic_bool stopping{false};
  std::atomic_size_t active_sessions{0};
  std::mutex sessions_mutex;
  detail::ActiveConnections sessions;
  std::mutex state_mutex;
  std::condition_variable state_cv;
  std::condition_variable sessions_cv;
  std::atomic_uint16_t bound_port{0};
  std::string last_start_error;
};

Server::Server(ServerOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}
Server::~Server() = default;
Server::Server(Server &&) noexcept = default;
Server &Server::operator=(Server &&) noexcept = default;

Server &Server::route(std::string method, std::string pattern,
                      Handler handler) {
  if (impl_->started) throw std::logic_error("Routes cannot change while running");
  impl_->routes.push_back({detail::lower(method), compile_pattern(pattern),
                           std::move(handler), {}});
  return *this;
}

Server &Server::route_async(std::string method, std::string pattern,
                            AsyncHandler handler) {
  if (impl_->started) throw std::logic_error("Routes cannot change while running");
  impl_->routes.push_back({detail::lower(method), compile_pattern(pattern), {},
                           std::move(handler)});
  return *this;
}

Server &Server::route_stream(std::string method, std::string pattern,
                             StreamRequestHandler handler,
                             StreamRouteOptions options) {
  if (impl_->started) throw std::logic_error("Routes cannot change while running");
  if (!handler) throw std::invalid_argument("Stream route handler is empty");
  impl_->stream_routes.push_back({detail::lower(method),
                                  compile_pattern(pattern), std::move(handler),
                                  std::move(options)});
  return *this;
}

Server &Server::get(std::string pattern, Handler handler) {
  return route("GET", std::move(pattern), std::move(handler));
}
Server &Server::post(std::string pattern, Handler handler) {
  return route("POST", std::move(pattern), std::move(handler));
}
Server &Server::put(std::string pattern, Handler handler) {
  return route("PUT", std::move(pattern), std::move(handler));
}
Server &Server::patch(std::string pattern, Handler handler) {
  return route("PATCH", std::move(pattern), std::move(handler));
}
Server &Server::del(std::string pattern, Handler handler) {
  return route("DELETE", std::move(pattern), std::move(handler));
}
Server &Server::options(std::string pattern, Handler handler) {
  return route("OPTIONS", std::move(pattern), std::move(handler));
}
Server &Server::head(std::string pattern, Handler handler) {
  return route("HEAD", std::move(pattern), std::move(handler));
}
Server &Server::get_async(std::string pattern, AsyncHandler handler) {
  return route_async("GET", std::move(pattern), std::move(handler));
}
Server &Server::post_async(std::string pattern, AsyncHandler handler) {
  return route_async("POST", std::move(pattern), std::move(handler));
}
Server &Server::post_stream(std::string pattern,
                            StreamRequestHandler handler,
                            StreamRouteOptions options) {
  return route_stream("POST", std::move(pattern), std::move(handler),
                      std::move(options));
}
Server &Server::put_stream(std::string pattern,
                           StreamRequestHandler handler,
                           StreamRouteOptions options) {
  return route_stream("PUT", std::move(pattern), std::move(handler),
                      std::move(options));
}
Server &Server::patch_stream(std::string pattern,
                             StreamRequestHandler handler,
                             StreamRouteOptions options) {
  return route_stream("PATCH", std::move(pattern), std::move(handler),
                      std::move(options));
}
Server &Server::websocket(std::string pattern, WebSocketHandler handler,
                          SubprotocolSelector selector) {
  if (impl_->started) throw std::logic_error("Routes cannot change while running");
  impl_->websocket_routes.push_back(
      {compile_pattern(pattern), std::move(handler), std::move(selector)});
  return *this;
}
Server &Server::mount(std::string prefix, std::filesystem::path directory,
                      Headers headers) {
  if (impl_->started) throw std::logic_error("Mounts cannot change while running");
  if (prefix.empty() || prefix.front() != '/')
    throw std::invalid_argument("Mount prefix must start with '/'");
  impl_->mounts.push_back({std::move(prefix),
                           std::filesystem::weakly_canonical(directory),
                           std::move(headers)});
  return *this;
}
Server &Server::set_pre_routing_handler(Middleware handler) {
  impl_->pre_routing = std::move(handler);
  return *this;
}
Server &Server::set_post_routing_handler(Middleware handler) {
  impl_->post_routing = std::move(handler);
  return *this;
}
Server &Server::set_error_handler(ErrorHandler handler) {
  impl_->error_handler = std::move(handler);
  return *this;
}
Server &Server::set_exception_handler(ExceptionHandler handler) {
  impl_->exception_handler = std::move(handler);
  return *this;
}
Server &Server::set_logger(Logger logger) {
  impl_->logger = std::move(logger);
  return *this;
}
bool Server::start(std::string host, std::uint16_t port) {
  return impl_->start(std::move(host), port);
}
bool Server::listen(std::string host, std::uint16_t port) {
  if (!start(std::move(host), port)) return false;
  wait();
  return true;
}
void Server::wait() {
  std::unique_lock lock(impl_->state_mutex);
  impl_->state_cv.wait(lock, [this] { return !impl_->started; });
}
void Server::stop() { impl_->stop(); }
bool Server::running() const noexcept { return impl_->started; }
std::uint16_t Server::port() const noexcept { return impl_->bound_port; }

} // namespace chhttp
