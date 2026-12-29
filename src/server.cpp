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
namespace detail {

struct CompletedWrite {
  static Task<bool> success() {
    // One immutable, already published result per loop thread. Only lend
    // it to a single consumer at a time. A caller can move its task to
    // another thread or keep it past loop shutdown.
    static thread_local const auto ready = complete();
    auto &refs = ready.frame_.promise().state.references;
    unsigned idle = 1;
    if (!refs.compare_exchange_strong(idle, 2, std::memory_order_acq_rel))
      return complete();
    return Task<bool>{ready.frame_};
  }

private:
  static Task<bool> complete() { co_return true; }
};

} // namespace detail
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

class ChunkSink final : public detail::SmallStreamSink,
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
    if (data.size() > 64 * 1024 || !connection_->on_loop_thread() || connection_->secure())
      return write_async(std::move(data));

    if (chunked_ && data.size() >= detail::WriteAwaiter::chunk_threshold)
      return queue_write(std::move(data), 0, true);
    if (chunked_) detail::frame_stream_chunk(data);
    // Most small writes finish on the stack. Only the unsent suffix
    // needs a coroutine that owns the data and the libuv request.
    if (const auto sent = connection_->try_stream_write(data)) {
      if (*sent == data.size()) return detail::CompletedWrite::success();
      return queue_write(std::move(data), *sent, false);
    }
    open_ = false;
    return completed(false);
  }
  Task<bool> write_small(std::string_view data) override {
    if (!open_) return completed(false);
    if (!connection_->on_loop_thread()) return write_async(std::string(data));
#ifdef CHHTTP_HAS_TLS
    if (connection_->secure()) {
      // Only a completed write can return the block to the loop. A pending
      // SSL retry requires the same address even if another stream writes.
      const auto needed = data.size() + (chunked_ ? 9 : 0);
      auto buffer = std::move(tls_spare());
      if (!buffer.bytes || buffer.capacity < needed)
        buffer = {std::make_unique_for_overwrite<char[]>(needed), needed};
      if (chunked_) data = frame_chunk(buffer.bytes.get(), data);
      else {
        std::memcpy(buffer.bytes.get(), data.data(), data.size());
        data = {buffer.bytes.get(), data.size()};
      }
      auto write = connection_->start_write(data, timeout_);
      if (!write.frame) {
        tls_spare() = std::move(buffer);
        return detail::CompletedWrite::success();
      }
      return finish_tls_write(std::move(buffer.bytes), std::move(write));
    }
#endif
    // If the synchronous TCP probe short-writes, copy only the unsent suffix.
    std::array<char, limit + 9> frame;
    if (chunked_) data = frame_chunk(frame.data(), data);
    if (const auto sent = connection_->try_stream_write(data)) {
      if (*sent == data.size()) return detail::CompletedWrite::success();
      return queue_write(std::string(data.substr(*sent)), 0, false);
    }
    open_ = false;
    return completed(false);
  }

  Task<bool> flush() override { return completed(open()); }
  bool open() const noexcept override {
    return open_ && connection_ && connection_->open();
  }
  void close() noexcept {
    open_ = false;
#ifdef CHHTTP_HAS_TLS
    if (connection_->on_loop_thread() && connection_->secure()) tls_spare() = {};
#endif
  }

private:
  static Task<bool> completed(bool success) { co_return success; }

  static std::string_view frame_chunk(char *frame, std::string_view data) {
    auto *end = std::to_chars(frame, frame + 5, data.size(), 16).ptr;
    *end++ = '\r';
    *end++ = '\n';
    std::memcpy(end, data.data(), data.size());
    end += data.size();
    *end++ = '\r';
    *end++ = '\n';
    return {frame, static_cast<std::size_t>(end - frame)};
  }

#ifdef CHHTTP_HAS_TLS
  struct TlsBuffer {
    std::unique_ptr<char[]> bytes;
    std::size_t capacity{};
  };

  static TlsBuffer &tls_spare() {
    static thread_local TlsBuffer spare;
    return spare;
  }

  Task<bool> finish_tls_write(std::unique_ptr<char[]> bytes,
                              detail::Connection::BufferedWrite write) {
    auto keep_alive = shared_from_this();
    const bool success = !(co_await std::move(write));
    bytes.reset();
    if (!success) open_ = false;
    co_return success;
  }
#endif

  Task<bool> queue_write(std::string data, std::size_t offset, bool gather) {
    // A producer may return before a queued write completes. Rebuild
    // the view after moving the string, including inline payloads.
    auto keep_alive = shared_from_this();
    detail::WriteAwaiter write{connection_.get(), data, timeout_};
    if (gather) write.queue_chunk();
    else write.offset = offset;
    write.request.swap(queued_write_);
    const bool success = !(co_await write);
    write.request.swap(queued_write_);
    if (!success) open_ = false;
    co_return success;
  }

  Task<bool> write_async(std::string data) {
    auto keep_alive = shared_from_this();
    bool success;
    if (data.size() <= 64 * 1024) {
      if (chunked_) detail::frame_stream_chunk(data);
      success = !(co_await connection_->start_write(data, timeout_));
    } else {
      success = !(co_await (chunked_
          ? detail::write_stream_chunk(connection_, data, timeout_)
          : connection_->write(std::move(data), timeout_)));
    }
    if (!success) open_ = false;
    co_return success;
  }

  std::shared_ptr<detail::Connection> connection_;
  std::unique_ptr<uv_write_t> queued_write_;
  std::chrono::milliseconds timeout_;
  bool chunked_{true};
  std::atomic_bool open_{true};
};

} // namespace

class ServerRequestBodySource final : public RequestBodyStream::Source {
public:
  ServerRequestBodySource(std::shared_ptr<detail::Connection> connection,
                          detail::RequestBodyState state,
                          detail::HttpReadOptions options, Request *request)
      : connection_(std::move(connection)),
        state_(std::move(state)), options_(std::move(options)),
        request_(request) {
    if (!state_.chunked && state_.content_length.value_or(0) == 0) {
      complete_ = true;
    }
  }

  Task<ErrorInfo> consume(AsyncBodyConsumer consumer) override {
    if (consumed_.exchange(true))
      co_return complete_
                    ? ErrorInfo{Error::invalid_argument,
                                "Request body stream was already consumed"}
                    : ErrorInfo{Error::cancelled,
                                "Request body stream is no longer available"};
    if (complete_) co_return ErrorInfo{};
    if (cancelled_)
      co_return ErrorInfo{Error::cancelled, "Request body stream cancelled"};
    if (state_.content_length &&
        *state_.content_length > options_.max_body_size) {
      error_ = {Error::body_too_large,
                "Request body exceeds the stream route limit"};
      co_return error_;
    }
    options_.cancelled = [this] { return cancelled_.load(); };
    options_.on_data_async =
        [this, consumer = std::move(consumer)](
            std::string_view data) mutable -> Task<bool> {
      if (cancelled_) co_return false;
      received_ += data.size();
      const bool accepted = co_await consumer(data);
      co_return accepted;
    };
    auto body = co_await detail::read_request_body(connection_, connection_->http_input,
                                                   state_, options_);
    if (!body) {
      error_ = body.error();
      co_return error_;
    }
    complete_ = true;
    if (request_) request_->headers = state_.headers;
    co_return ErrorInfo{};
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
  std::shared_ptr<detail::Connection> connection_;
  detail::RequestBodyState state_;
  detail::HttpReadOptions options_;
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
        if (!connection->in_request_) connection->close();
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
    detail::HttpReadOptions read_options{
        .max_header_size = options.max_header_size,
        .max_body_size = body_limit,
        .read_timeout = options.request_timeout,
        .first_body_byte_timeout = entry.options.first_body_byte_timeout,
        .idle_timeout = entry.options.idle_timeout,
        .auto_decompress = options.auto_decompress_request &&
                           entry.options.auto_decompress};
    if (entry.options.total_timeout)
      read_options.deadline = std::chrono::steady_clock::now() +
                              *entry.options.total_timeout;
    return std::make_shared<ServerRequestBodySource>(
        connection, std::move(body), std::move(read_options), &request);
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
      connection->in_request_ = false;
      if (stopping) break;
      const auto timeout = request_count == 0 ? options.request_timeout
                                              : options.keep_alive_timeout;
      if (request_count) connection->schedule_http_cleanup();
      // Keep the scan cursor in this session while waiting for the next
      // request. The server only needs a socket timeout for header reads.
      std::size_t start = 0;
      // A partial scan needs only the cursor across a read. Keep each poll
      // result local, and retain just the error code for a possible rejection.
      std::string_view input;
      Error header_error = Error::none;
      for (;;) {
        {
          auto bytes = detail::poll_head_bytes(buffer, options.max_header_size, start);
          if (!bytes) {
            header_error = bytes.error().code;
            break;
          }
          if (!bytes->empty()) {
            input = *bytes;
            break;
          }
        }
        if (connection->secure()) {
          auto chunk = co_await connection->read(timeout, /*short_lived=*/true);
          if (!chunk || chunk->eof) {
            header_error = chunk ? Error::protocol : chunk.error().code;
            break;
          }
          buffer.append_view(chunk->view());
        } else {
          auto read = co_await connection->read_into(buffer, timeout);
          if (!read || !*read) {
            header_error = read ? Error::protocol : read.error().code;
            break;
          }
        }
      }
      if (header_error != Error::none) {
        if (header_error == Error::body_too_large || header_error == Error::protocol)
          co_await reject_head(connection, header_error);
        break;
      }
      auto parsed = detail::parse_request_head(buffer, input, false);
      if (!parsed) {
        if (parsed.error().code == Error::body_too_large ||
            parsed.error().code == Error::protocol) {
          co_await reject_head(connection, parsed.error().code);
        }
        break;
      }
      connection->in_request_ = true;
      // The parsed request is reused in place rather than moved into a second
      // object: it is only ever touched while `parsed` is alive, and a duplicate
      // would be reserved in this frame (which stays resident while the session
      // waits for its next request) for no benefit.
      Request &request = parsed->request;
      request.remote_address = connection->remote_address();
      request.remote_port = connection->remote_port();
      if (const auto route = find_stream_route(request)) {
        auto &entry = stream_routes[*route];
        // Stream handlers observe the fields before the body is consumed.
        request.headers = parsed->body.headers;
        const auto body_limit = entry.options.max_body_size == 0
                                    ? options.max_body_size
                                    : entry.options.max_body_size;
        if (parsed->body.content_length &&
            *parsed->body.content_length > body_limit) {
          // Name the discarded result in each rejection branch so its storage
          // can be reused by the rest of the session.
          Response response;
          response.status = 413;
          response.keep_alive = false;
          response.set_content(status_reason(response.status));
          [[maybe_unused]] auto error = co_await detail::write_response(
              connection, request, response, options.request_timeout);
          break;
        }
        auto source = make_body_source(connection, request, parsed->body, entry, body_limit);
        RequestBodyStream body(source);
        Response response;
        response.version = request.version;
        response.keep_alive = request.keep_alive;
        try {
          if (!pre_routing || !pre_routing(request, response)) {
            co_await entry.handler(request, body, response);
            if (post_routing) post_routing(request, response);
          }
        } catch (...) {
          (exception_handler ? exception_handler : default_exception_handler)(
              request, response, std::current_exception());
        }
        if (!runtime->on_loop_thread()) co_await detail::resume_on(runtime);
        source->detach_request();
        if (!connection->open()) break;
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
        if (request_count + 1 >= options.keep_alive_max_requests || stopping)
          response.keep_alive = false;
        auto error = co_await send_response(connection, request, response);
        const bool reusable = response.keep_alive && request.keep_alive &&
                              source->complete();
        if (logger) {
          try {
            logger(request, response);
          } catch (...) {
          }
        }
        ++request_count;
        connection->in_request_ = false;
        if (error || !reusable) break;
        continue;
      }

      // A request that declares no body needs no body reader at all. Skipping
      // the call avoids a coroutine frame, its shared state and the header
      // round-trip through the body reader for the most common request shape.
      const bool has_body = parsed->body.chunked ||
                            parsed->body.content_length.value_or(0) != 0 ||
                            parsed->body.expect_continue;
      if (has_body) {
        const auto &state = parsed->body;
        const bool buffered = !state.expect_continue && !state.chunked &&
            state.content_length.value_or(0) <= buffer.size() &&
            (!options.auto_decompress_request ||
             !detail::find_header(state.headers, "Content-Encoding"));
        auto request_body = buffered
            ? detail::read_buffered_body(buffer, state.content_length, body_options)
            : co_await detail::read_request_body(connection, buffer, parsed->body,
                                                 body_options);
        if (!request_body) {
          Response response;
          response.status = request_body.error().code == Error::body_too_large
                                ? 413
                                : request_body.error().code == Error::timeout ? 408
                                                                              : 400;
          response.keep_alive = false;
          response.set_content(request_body.error().message);
          [[maybe_unused]] auto error = co_await detail::write_response(
              connection, request, response, options.request_timeout);
          break;
        }
        request.body = std::move(*request_body);
      }
      request.headers = std::move(parsed->body.headers);
      // Borrowed lookup: the common non-multipart body path must not allocate a
      // Content-Type copy just to compare a prefix.
      const auto *content_type =
          detail::find_header(request.headers, "Content-Type");
      if (content_type &&
          detail::istarts_with(*content_type, "multipart/form-data")) {
        auto files = parse_multipart(request.body, *content_type);
        if (files) request.files = std::move(*files);
      }

      if (detail::is_websocket_upgrade(request)) {
        const auto route = find_ws_route(request);
        if (!route) {
          Response response;
          response.status = 404;
          response.keep_alive = false;
          default_error_handler(request, response);
          [[maybe_unused]] auto error = co_await detail::write_response(
              connection, request, response, options.request_timeout);
          break;
        }
        auto &entry = websocket_routes[*route];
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
        auto handshake = co_await detail::websocket_server_handshake(
            connection, request, selected, options.request_timeout);
        if (handshake) break;
        auto channel = detail::make_websocket_channel(
            connection, std::move(buffer), false, selected,
            options.request_timeout);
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

      Response response;
      response.version = request.version;
      response.keep_alive = request.keep_alive;
      try {
        if (!pre_routing || !pre_routing(request, response)) {
          if (const auto route = find_route(request)) {
            auto &entry = routes[*route];
            if (entry.async)
              co_await entry.async(request, response);
            else
              co_await workers->execute(
                  [&entry, &request, &response] { entry.sync(request, response); });
          } else {
            bool served = false;
            if (!mounts.empty())
              co_await detail::run_file_io([&] { served = serve_static(request, response); });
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
      if (!connection->open()) break;
      if (request_count + 1 >= options.keep_alive_max_requests || stopping)
        response.keep_alive = false;
      auto error = co_await send_response(connection, request, response);
      // A close-delimited stream or a failed file open can disable keep-alive
      // while generating the response. Send EOF as soon as the write finishes.
      const bool reusable = response.keep_alive && request.keep_alive;
      if (logger) {
        try {
          logger(request, response);
        } catch (...) {
        }
      }
      ++request_count;
      connection->in_request_ = false;
      if (error || !reusable) break;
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

  std::optional<std::size_t> find_stream_route(Request &request) const {
    // Almost every server declares no stream routes; skip the method key and the
    // two lookup buffers entirely when the table is empty.
    if (stream_routes_by_method.empty()) return std::nullopt;
    const MethodKey key(request.method);
    PathParams parameters;
    PatternCaptures captures;
    const auto matched =
        locate_route(bucket_for(stream_routes_by_method, key.view()), nullptr,
                     request.path, parameters, captures, stream_routes);
    if (!matched) return std::nullopt;
    request.path_params = std::move(parameters);
    return matched;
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
      response.set_file(path);
      for (const auto &[name, value] : mount.headers)
        response.headers.set(name, value);
      response.headers.set("Accept-Ranges", "bytes");
      return true;
    }
    return false;
  }

  Task<ErrorInfo> send_file(const std::shared_ptr<detail::Connection> &connection,
                            const Request &request, Response &response) {
    const auto &path = *ServerAccess::file(response);
    std::ifstream input;
    std::uint64_t size = 0;
    bool opened = false;
    co_await detail::run_file_io([&] {
      input.open(path, std::ios::binary | std::ios::ate);
      if (!input) return;
      const auto end = input.tellg();
      if (end < 0) { input.close(); return; }
      size = static_cast<std::uint64_t>(end);
      opened = true;
    });
    if (!opened) {
      response.status = 500;
      response.keep_alive = false;
      response.set_content("Unable to open response file");
      co_return co_await detail::write_response(connection, request, response,
                                                options.request_timeout);
    }
    auto transfer = [&]() -> Task<ErrorInfo> {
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
          co_return co_await detail::write_response(connection, request, response,
                                                     options.request_timeout);
        }
        first = range->first;
        last = range->last;
        response.status = 206;
        response.headers.set("Content-Range",
                             "bytes " + std::to_string(first) + "-" +
                                 std::to_string(last) + "/" + std::to_string(size));
      }
      const auto length = size == 0 ? 0 : last - first + 1;
      auto error = co_await detail::write_response_head(
          connection, request, response, false, length, options.request_timeout);
      if (error || detail::iequals(request.method, "HEAD") || length == 0 ||
          (response.status >= 100 && response.status < 200) ||
          response.status == 204 || response.status == 205 || response.status == 304)
        co_return error;
      std::uint64_t remaining = length;
      bool seek = true;
      // Each iteration costs a filesystem-pool hop plus a socket write, so larger
      // transfers are read in blocks that amortise both.
      constexpr std::uint64_t block_size = 256 * 1024;
      std::string chunk;
      while (remaining > 0) {
        if (!connection->open())
          co_return ErrorInfo{Error::write, "File transfer connection closed"};
        bool read_failed = false;
        co_await detail::run_file_io([&] {
          if (seek) {
            input.seekg(static_cast<std::streamoff>(first));
            seek = false;
          }
          chunk.resize(static_cast<std::size_t>(
              std::min<std::uint64_t>(remaining, block_size)));
          input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
          read_failed = input.bad() ||
              input.gcount() != static_cast<std::streamsize>(chunk.size());
          // The buffer survives closing the descriptor on the file worker.
          if (read_failed || chunk.size() == remaining) input.close();
        });
        if (read_failed)
          co_return ErrorInfo{Error::read, "Static file read was truncated"};
        remaining -= chunk.size();
        // Wait for the transport to release the block before refilling it.
        error = co_await connection->start_write(chunk, options.request_timeout);
        if (error) co_return error;
      }
      co_return ErrorInfo{};
    };
    ErrorInfo error;
    std::exception_ptr exception;
    try {
      error = co_await transfer();
    } catch (...) {
      exception = std::current_exception();
    }
    // Early exits can leave the file open before the final read is reached.
    if (input.is_open())
      co_await detail::run_file_io([&] { input.close(); });
    if (exception) std::rethrow_exception(exception);
    co_return error;
  }

  detail::Connection::BufferedWrite send_response(
      const std::shared_ptr<detail::Connection> &connection,
      const Request &request, Response &response) {
    if (ServerAccess::file(response))
      return send_file(connection, request, response);
    if (response.is_streaming())
      return send_stream(connection, request, response);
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

  Task<ErrorInfo> send_compressed(
      const std::shared_ptr<detail::Connection> &connection,
      const Request &request, Response &response, std::string encoding) {
    Result<std::string> compressed{ErrorInfo{Error::internal, "Compression pending"}};
    co_await workers->execute([&] {
      compressed = detail::compress(response.body, encoding);
    });
    if (compressed) {
      response.body = std::move(*compressed);
      response.headers.set("Content-Encoding", encoding);
      if (!detail::has_token(response.headers, "Vary", "Accept-Encoding") &&
          !detail::has_token(response.headers, "Vary", "*"))
        response.headers.add("Vary", "Accept-Encoding");
    }
    co_return co_await detail::write_response(connection, request, response,
                                               options.request_timeout);
  }

  ServerOptions options;
  // Ordinary request bodies use the same immutable limits on every session.
  const detail::HttpReadOptions body_options{
      .max_header_size = options.max_header_size,
      .max_body_size = options.max_body_size,
      .read_timeout = options.request_timeout,
      .auto_decompress = options.auto_decompress_request};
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
