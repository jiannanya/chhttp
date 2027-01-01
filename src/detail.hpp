#pragma once

#include <chhttp/chhttp.hpp>

#include <uv.h>

#ifdef CHHTTP_HAS_TLS
#include <openssl/ssl.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstring>
#include <deque>
#include <future>
#include <limits>
#include <random>
#include <sstream>
#include <thread>
#include <typeinfo>
#include <variant>

namespace chhttp::detail {

inline constexpr std::size_t read_block_size = 32 * 1024;
inline constexpr std::size_t tls_record_size = 16 * 1024;

// Consuming protocol bytes advances a cursor. Compact only when appending
// requires space, so many tiny chunks/frames do not repeatedly move the tail.
class ReadBuffer {
public:
  ReadBuffer() = default;
  ReadBuffer(const ReadBuffer &) = delete;
  ReadBuffer &operator=(const ReadBuffer &) = delete;
  ReadBuffer(ReadBuffer &&other) noexcept
      : storage_(std::move(other.storage_)),
        offset_(std::exchange(other.offset_, 0)) {}
  ReadBuffer &operator=(ReadBuffer &&other) noexcept {
    if (this != &other) {
      storage_ = std::move(other.storage_);
      offset_ = std::exchange(other.offset_, 0);
    }
    return *this;
  }
  [[nodiscard]] std::string_view view() const noexcept {
    return std::string_view(storage_).substr(offset_);
  }
  [[nodiscard]] std::size_t size() const noexcept { return storage_.size() - offset_; }
  [[nodiscard]] bool empty() const noexcept { return size() == 0; }
  [[nodiscard]] const char *data() const noexcept { return storage_.data() + offset_; }
  char operator[](std::size_t index) const noexcept { return data()[index]; }
  std::size_t find(std::string_view text, std::size_t start = 0) const noexcept {
    return view().find(text, start);
  }
  std::size_t find(char ch, std::size_t start = 0) const noexcept {
    return view().find(ch, start);
  }
  std::string substr(std::size_t start, std::size_t count) const {
    return std::string(view().substr(start, count));
  }
  void consume(std::size_t count) noexcept {
    offset_ += count;
    if (offset_ == storage_.size()) clear();
  }
  void clear() noexcept {
    offset_ = 0;
    // Large WebSocket frames must not pin their entire allocation while idle.
    if (storage_.capacity() > reuse_limit) std::string{}.swap(storage_);
    else storage_.clear();
  }
  [[nodiscard]] bool large_for_idle() const noexcept {
    return storage_.capacity() > 4 * 1024;
  }
  void append(std::string bytes) {
    if (empty()) {
      storage_ = std::move(bytes);
      offset_ = 0;
      return;
    }
    if (offset_ >= storage_.size() / 2 ||
        bytes.size() > storage_.capacity() - storage_.size()) {
      storage_.erase(0, offset_);
      offset_ = 0;
    }
    storage_.append(bytes);
  }
  // Copy a borrowed input directly into reusable storage (no temporary string).
  void append_view(std::string_view bytes) {
    if (offset_ != 0 && (offset_ >= storage_.size() / 2 ||
        bytes.size() > storage_.capacity() - storage_.size())) {
      storage_.erase(0, offset_);
      offset_ = 0;
    }
    storage_.append(bytes);
  }

  // Start only after a full block. Plan backwards from the wire size,
  // halving its lower bound separately so rounding a header up cannot
  // trigger an extra doubling. Only the final growth gets any slack.
  void reserve_frame(std::size_t frame_size, std::size_t received, std::size_t block_size) {
    if (frame_size <= reuse_limit || received < block_size ||
        received > reuse_limit || storage_.capacity() >= received) return;
    auto target = frame_size;
    auto minimum = frame_size - frame_slack;
    while (minimum > 2 * received) {
      minimum = (minimum + 1) / 2;
      target = (target + 1) / 2;
    }
    if (target != frame_size) target = std::min(target, 2 * received);
    if (target > received) storage_.reserve(target);
  }

  // Keep small fragmented frames in reusable storage. Once the next
  // doubling would exceed the reuse limit, reserve for the frame and
  // remember whether that allocation can become the returned message.
  bool append_frame(std::string_view bytes, std::size_t frame_size, std::string &frame,
                    std::size_t block_size, bool &handoff) {
    const auto capacity = storage_.capacity();
    const auto needed = frame_size - size();
    if (!handoff && bytes.size() > capacity - size()) {
      if ((frame_size > reuse_limit ||
           (capacity > reuse_limit / 2 && frame_size > capacity && bytes.size() <= needed)) &&
          frame_size <= 2 * capacity + frame_slack) {
        if (offset_) {
          storage_.erase(0, offset_);
          offset_ = 0;
        }
        if (!fits_frame(frame_size))
          storage_.reserve(std::max(frame_size, size() + bytes.size()));
        handoff = fits_frame(frame_size);
      } else if (capacity < block_size / 2) {
        reserve_frame(frame_size, size() + bytes.size(), block_size);
      }
    }
    if (handoff && bytes.size() >= needed && frame.empty()) {
      // Preserve a coalesced prefix of the next frame separately.
      storage_.append(bytes.substr(0, needed));
      storage_.swap(frame);
      if (bytes.size() > needed) storage_.append(bytes.substr(needed));
      return true;
    }
    append_view(bytes);
    return false;
  }

  // Hand off storage that clear() would discard. Keep coalesced frames
  // and avoid pinning excess capacity in the returned message.
  bool detach_frame(std::string &frame, std::size_t frame_size) noexcept {
    if (frame_size <= reuse_limit || size() != frame_size || !fits_frame(frame_size) ||
        !frame.empty())
      return false;
    storage_.swap(frame);
    offset_ = 0;
    return true;
  }

private:
  // The largest header is 14 bytes. Receiving it separately before
  // the first full read can also shift the doubling point by 2 headers.
  static constexpr std::size_t frame_slack = 3 * 14;
  static constexpr std::size_t reuse_limit = 64 * 1024;
  bool fits_frame(std::size_t frame_size) const noexcept {
    return storage_.capacity() >= frame_size &&
           storage_.capacity() - frame_size <= frame_size / 1024;
  }
  std::string storage_;
  std::size_t offset_{0};
};

class StreamError final : public std::runtime_error {
public:
  explicit StreamError(ErrorInfo error)
      : std::runtime_error(error.message), error_(std::move(error)) {}
  [[nodiscard]] const ErrorInfo &error() const noexcept { return error_; }
  [[nodiscard]] const char *what() const noexcept override {
    return error_.message.c_str();
  }

private:
  ErrorInfo error_;
};

struct UrlOrigin {
  std::string host;
  std::uint16_t port{0};
  bool secure{false};
  bool websocket{false};

  [[nodiscard]] bool same_origin(const UrlOrigin &other) const noexcept {
    return port == other.port && secure == other.secure &&
           websocket == other.websocket && host == other.host;
  }
};

struct ParsedUrl : UrlOrigin {
  std::string target{"/"};

  [[nodiscard]] std::string_view scheme() const noexcept {
    if (websocket) return secure ? "wss" : "ws";
    return secure ? "https" : "http";
  }
  [[nodiscard]] std::string_view authority(std::span<char> scratch,
                                           std::string &fallback) const;
  [[nodiscard]] std::string authority() const;
  [[nodiscard]] std::string origin() const;
};

Result<ParsedUrl> parse_url(std::string_view input, std::string_view base = {});
Result<ParsedUrl> parse_url_from_base(std::string_view input, const ParsedUrl &base);
Result<ParsedUrl> parse_owned_url_from_base(std::string input, const ParsedUrl &base);
bool iequals(std::string_view lhs, std::string_view rhs) noexcept;
bool istarts_with(std::string_view value, std::string_view prefix) noexcept;
std::string lower(std::string_view value);
std::string_view trim_whitespace(std::string_view value) noexcept;
std::string trim(std::string_view value);
Result<std::string> multipart_boundary_parameter(std::string_view content_type);
bool valid_multipart_boundary(std::string_view boundary) noexcept;
std::size_t find_multipart_delimiter(std::string_view bytes, std::string_view delimiter) noexcept;
std::size_t multipart_reserve_hint(std::string_view bytes, std::string_view delimiter,
                                    std::size_t limit, bool events) noexcept;
// A null destination still performs the complete streaming validation.
ErrorInfo parse_multipart_head(std::string_view fields, MultipartPart *part);
// Borrows the stored value so internal callers do not materialize a std::string
// for every header they merely inspect.
const std::string *find_header(const Headers &headers,
                               std::string_view name) noexcept;
std::vector<std::string> split_tokens(std::string_view value, char separator);
std::string random_boundary();
std::size_t multipart_head_size(std::size_t boundary_size, const MultipartPart &part);
void format_multipart_head(std::string &output, std::string_view boundary,
                           const MultipartPart &part);
bool valid_header_name(std::string_view value) noexcept;
bool valid_header_value(std::string_view value) noexcept;
// Matches one token inside a comma-separated field value. Shared by has_token()
// and by callers that already hold the single value they need to inspect.
bool header_value_has_token(std::string_view value,
                            std::string_view token) noexcept;
bool has_token(const Headers &headers, std::string_view name,
               std::string_view token);

#ifdef CHHTTP_HAS_COMPRESSION
// Without a logger the transport may borrow a separate compressed block
// instead of materialising the entire capacity as a zero-filled string.
struct CompressedBlock {
  std::unique_ptr<char[]> bytes;
  std::size_t size{};
};
bool compress_response(std::string &body, std::string_view encoding,
                       CompressedBlock *separate);
#endif
Result<std::string> compress(std::string_view input,
                             std::string_view encoding);
Result<std::string> decompress(std::string_view input,
                               std::string_view encoding,
                               std::size_t max_output);
std::string select_encoding(std::string_view accept_encoding);
// Borrowed form of the public status_reason() so the response serializer can
// append the reason phrase without materialising a temporary string.
std::string_view status_reason_view(int status) noexcept;

inline constexpr auto hex_values = [] {
  std::array<unsigned char, 256> result{};
  result.fill(0xff);
  for (unsigned char ch = '0'; ch <= '9'; ++ch) result[ch] = ch - '0';
  for (unsigned char ch = 'a'; ch <= 'f'; ++ch) result[ch] = ch - 'a' + 10;
  for (unsigned char ch = 'A'; ch <= 'F'; ++ch) result[ch] = ch - 'A' + 10;
  return result;
}();

inline constexpr std::string_view base64_alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
inline constexpr std::size_t base64_batch_triples = 16;

inline void base64_encode_triple(const char *bytes, char *output) noexcept {
  const auto a = static_cast<unsigned char>(bytes[0]);
  const auto b = static_cast<unsigned char>(bytes[1]);
  const auto c = static_cast<unsigned char>(bytes[2]);
  output[0] = base64_alphabet[a >> 2];
  output[1] = base64_alphabet[((a & 3) << 4) | (b >> 4)];
  output[2] = base64_alphabet[((b & 15) << 2) | (c >> 6)];
  output[3] = base64_alphabet[c & 63];
}

std::string base64_encode(std::string_view value);
// Input contains complete triples; output has room for input.size() / 3 * 4.
void base64_encode_blocks(std::string_view input, char *output) noexcept;
Result<std::string> base64_decode(std::string_view value);
std::string sha1_base64(std::string_view value);
std::string websocket_accept(std::string_view key);

ErrorInfo make_error(Error code, std::string message, int system_code = 0,
                     long tls_code = 0);
bool path_is_within(const std::filesystem::path &root,
                    const std::filesystem::path &candidate);
// Variant for roots that are already canonical, which avoids resolving the same
// root again for every candidate checked against it.
bool path_is_within_canonical(const std::filesystem::path &canonical_root,
                              const std::filesystem::path &candidate);

class DetachedTask {
public:
  struct promise_type {
    DetachedTask get_return_object() const noexcept { return {}; }
    std::suspend_never initial_suspend() const noexcept { return {}; }
    std::suspend_never final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
    void unhandled_exception() const noexcept {}
  };
};

inline DetachedTask detach_task(Task<void> task) {
  co_await std::move(task);
}

class Runtime : public std::enable_shared_from_this<Runtime> {
public:
  Runtime();
  ~Runtime();
  Runtime(const Runtime &) = delete;
  Runtime &operator=(const Runtime &) = delete;

  // Callbacks that are already running on this runtime's loop are invoked
  // directly, so the common on-loop path never builds a type-erased
  // std::function or touches the cross-thread queue.
  template <class Callback> void post(Callback &&callback) {
    if (on_loop_thread()) {
      std::forward<Callback>(callback)();
      return;
    }
    post_remote(std::function<void()>(std::forward<Callback>(callback)));
  }
  void stop();
  [[nodiscard]] bool on_loop_thread() const noexcept;
  [[nodiscard]] uv_loop_t *loop() noexcept { return &loop_; }

private:
  static void async_callback(uv_async_t *handle);
  void drain();
  void post_remote(std::function<void()> callback);

  uv_loop_t loop_{};
  uv_async_t async_{};
  std::mutex queue_mutex_;
  std::vector<std::function<void()>> queue_;
  // Loop-thread-only scratch for the batch currently being drained.
  std::vector<std::function<void()>> drain_scratch_;
  std::thread thread_;
  std::thread::id thread_id_{};
  std::promise<void> ready_;
  std::atomic_bool stopping_{false};

  // Only the loop thread touches this count, including during startup
  // and failure cleanup. Listeners and timers do not contribute.
  friend class Connection;
  std::uint32_t sockets_{0};
};

Runtime *current_runtime() noexcept;
bool after_read(std::coroutine_handle<> continuation) noexcept;
void stop_runtime(std::shared_ptr<Runtime> runtime) noexcept;

// Hands the current coroutine back to a runtime's loop. This is a plain awaiter
// rather than a Task so that the common no-op case (the coroutine already runs
// on the target loop) costs neither a coroutine frame nor a TaskState
// allocation.
template <class Handle> class ResumeOnAwaiter {
public:
  explicit ResumeOnAwaiter(Handle runtime)
      : runtime_(std::move(runtime)) {}
  [[nodiscard]] bool await_ready() const noexcept {
    return runtime_->on_loop_thread();
  }
  void await_suspend(std::coroutine_handle<> continuation) {
    runtime_->post([continuation] { continuation.resume(); });
  }
  void await_resume() const noexcept {}

private:
  Handle runtime_;
};

inline auto resume_on(std::shared_ptr<Runtime> runtime) {
  return ResumeOnAwaiter(std::move(runtime));
}

// For coroutines that already keep their loop alive across every suspension.
inline auto resume_on(Runtime &runtime) {
  return ResumeOnAwaiter(&runtime);
}

// Run blocking filesystem work on a bounded pool, then return to the caller's
// I/O loop when invoked from one. Exceptions propagate through the Task.
Task<void> run_file_io(std::function<void()> operation);

#ifdef CHHTTP_HAS_TLS
SSL_CTX *create_client_tls_context(const TlsClientOptions &options,
                                   ErrorInfo &error);
SSL_CTX *create_server_tls_context(const TlsServerOptions &options,
                                   ErrorInfo &error);
#endif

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

// An empty awaiter represents a completed, successful operation.
struct ErrorAwaiter : Task<ErrorInfo>::Awaiter {
  ErrorAwaiter() = default;
  ErrorAwaiter(Task<ErrorInfo> pending)
      : Awaiter(std::move(pending).operator co_await()) {}
  ErrorInfo await_resume() {
    return frame ? Awaiter::await_resume() : ErrorInfo{};
  }
};

struct WriteAwaiter;

class Connection : public std::enable_shared_from_this<Connection> {
public:
  // A received byte range that owns its storage. The transport hands over the
  // block the kernel filled, so consumers that only view the bytes pay no
  // payload copy and the bytes stay valid after the read callback returns.
  class ReadChunk {
  public:
    ReadChunk() = default;
    struct Release {
      void operator()(char *bytes) const noexcept;
    };
    using Storage = std::unique_ptr<char[], Release>;
    ReadChunk(Storage storage, std::size_t size)
        : storage_(std::move(storage)), size_(size) {}
    ReadChunk(ReadChunk &&) noexcept = default;
    ReadChunk &operator=(ReadChunk &&) noexcept = default;
    ReadChunk(const ReadChunk &) = delete;
    ReadChunk &operator=(const ReadChunk &) = delete;

    // The transport reached end of stream, so no storage is involved.
    [[nodiscard]] static ReadChunk closed() {
      ReadChunk chunk;
      chunk.eof = true;
      return chunk;
    }
    // Copies a borrowed range into owned storage; used where the transport
    // cannot hand its own block over (TLS decrypts into a stack buffer).
    [[nodiscard]] static ReadChunk copy_of(std::string_view bytes) {
      ReadChunk chunk;
      if (!bytes.empty()) {
        chunk.storage_.reset(new char[bytes.size()]);
        std::memcpy(chunk.storage_.get(), bytes.data(), bytes.size());
      }
      chunk.size_ = bytes.size();
      return chunk;
    }

    [[nodiscard]] std::string_view view() const noexcept {
      return std::string_view(storage_.get(), size_);
    }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] const char *data() const noexcept { return storage_.get(); }

    // Return false if the bytes must be copied before suspending.
    [[nodiscard]] bool retain() noexcept;
    bool eof{false};

  private:
    Storage storage_;
    std::size_t size_{0};
  };

  static Task<Result<std::shared_ptr<Connection>>>
  connect(std::shared_ptr<Runtime> runtime, std::string host,
          std::uint16_t port, std::chrono::milliseconds timeout,
          std::function<void(const std::shared_ptr<Connection> &)> on_created = {});
  static std::shared_ptr<Connection>
  accept(std::shared_ptr<Runtime> runtime, uv_stream_t *listener);

  ~Connection();
  Connection(const Connection &) = delete;
  Connection &operator=(const Connection &) = delete;

#ifdef CHHTTP_HAS_TLS
  ErrorInfo enable_tls(SSL_CTX *context, bool server,
                       std::string_view server_name = {});
  Task<ErrorInfo> handshake(std::chrono::milliseconds timeout);
#endif

  Task<Result<ReadChunk>> read(std::chrono::milliseconds timeout,
                               bool short_lived = false,
                               const std::function<bool()> *cancelled = nullptr);
  // A complete TLS record already in the input BIO can be returned in
  // place. A read that needs I/O keeps its Task, including any record
  // that must wait for an outgoing TLS flush before delivery.
  struct ReadAttempt : Task<Result<ReadChunk>>::Awaiter {
    ReadAttempt(Task<Result<ReadChunk>> pending)
        : Awaiter(std::move(pending).operator co_await()) {}
    ReadAttempt(ReadChunk chunk) : ready(std::move(chunk)) {}
    Result<ReadChunk> await_resume() {
      if (frame) return Awaiter::await_resume();
      return std::move(ready);
    }
    ReadChunk ready;
  };
  Task<ErrorInfo> write(std::string data, std::chrono::milliseconds timeout);
  // Caller keeps the bytes alive and immutable until this task completes.
  Task<ErrorInfo> write_buffered(std::string_view data,
                                 std::chrono::milliseconds timeout);
  using BufferedWrite = ErrorAwaiter;
  // Normally the caller owns the plaintext until await_resume. A transient
  // buffer needs to stay valid only until start_write returns.
  enum class Lifetime { borrowed, transient };
  BufferedWrite start_write(std::string_view data, std::chrono::milliseconds timeout,
                            Lifetime lifetime = Lifetime::borrowed);
  struct TlsWriteResult {
    int error;
    long code;
  };
  template <class Bytes>
  Task<ErrorInfo> write_impl(Bytes data, std::chrono::milliseconds timeout,
                            std::optional<TlsWriteResult> submitted = std::nullopt);
  ErrorInfo set_no_delay(bool enabled);
  void close();
  [[nodiscard]] bool open() const noexcept;
  [[nodiscard]] bool secure() const noexcept;
  [[nodiscard]] bool on_loop_thread() const noexcept { return runtime_->on_loop_thread(); }
  [[nodiscard]] std::string remote_address() const;
  [[nodiscard]] std::uint16_t remote_port() const noexcept;
  [[nodiscard]] std::shared_ptr<Runtime> runtime() const { return runtime_; }

public: // Internal transport implementation; not exposed by the public API.
  explicit Connection(std::shared_ptr<Runtime> runtime);
  int initialize_on_loop();
  bool sole_socket() const noexcept { return runtime_->sockets_ == 1; }
  struct PendingRead {
    std::shared_ptr<Connection> connection;
    std::chrono::milliseconds timeout;
    std::coroutine_handle<> continuation;
    Result<ReadChunk> *completion{nullptr};
    bool short_lived{false};
    bool concurrent{false};
    bool retain_plaintext{false}; // the consumer may keep decrypted bytes across a wait
    int start_error{0};

    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> handle);
    bool start();
    Result<ReadChunk> await_resume();
  };

  // The first await obtains any missing transport input. Its result is
  // either ready plaintext or a task for a partial record or TLS flush.
  struct RecordInput {
    RecordInput(Task<Result<ReadChunk>> task)
        : state(std::in_place_type<ReadAttempt>, std::move(task)) {}
    RecordInput(ReadAttempt attempt) : state(std::move(attempt)) {}
    RecordInput(PendingRead pending) : state(std::move(pending)) {}
    std::variant<ReadAttempt, PendingRead> state;
    bool await_ready() const noexcept { return std::holds_alternative<ReadAttempt>(state); }
    bool await_suspend(std::coroutine_handle<> handle) {
      return std::get<PendingRead>(state).await_suspend(handle);
    }
    ReadAttempt await_resume();
  };

  static RecordInput read_input(const std::shared_ptr<Connection> &socket,
                                std::chrono::milliseconds timeout, bool short_lived) {
#ifdef CHHTTP_HAS_TLS
    if (socket->ssl_) return socket->read_encrypted(timeout, short_lived);
#endif
    return PendingRead{socket, timeout, {}, nullptr, short_lived};
  }
  ReadAttempt start_read(std::chrono::milliseconds timeout, bool short_lived,
                         const std::function<bool()> *cancelled = nullptr);
#ifdef CHHTTP_HAS_TLS
  RecordInput read_encrypted(std::chrono::milliseconds timeout, bool short_lived);
#endif

  // Synchronous consumers return their input block before resuming the caller.
  template <class Consumer> struct ImmediateRead : PendingRead {
    Consumer consume;
    const std::function<bool()> *cancelled;

    bool await_ready() const { return cancelled && *cancelled && (*cancelled)(); }
    bool await_suspend(std::coroutine_handle<> handle) {
      short_lived = true;
      return PendingRead::await_suspend(handle);
    }

    // Return false on EOF. Like HTTP reads, preserve a socket timeout
    // even if the request was cancelled while waiting for it.
    Result<bool> await_resume() {
      if (completion && !*completion && completion->error().code == Error::timeout)
        return completion->error();
      // Skipping await_suspend means cancellation was already requested.
      if (!short_lived || (cancelled && *cancelled && (*cancelled)()))
        return ErrorInfo{Error::cancelled, "Request cancelled"};
      auto result = PendingRead::await_resume();
      if (!result) return result.error();
      if (result->eof) return false;
      return consume(result->view());
    }
  };

  template <class Consumer>
  auto read_immediate(std::chrono::milliseconds timeout, Consumer consume,
                      const std::function<bool()> *cancelled = nullptr) {
    return ImmediateRead<Consumer>{{shared_from_this(), timeout, {}},
                                   std::move(consume), cancelled};
  }

  auto read_into(ReadBuffer &buffer, std::chrono::milliseconds timeout,
                 const std::function<bool()> *cancelled = nullptr) {
    return read_immediate(timeout, [&buffer](std::string_view bytes) {
      buffer.append_view(bytes);
      return true;
    }, cancelled);
  }

  struct PendingConnect;

  static Task<Result<ReadChunk>> failed_read(ErrorInfo error);
  Task<Result<ReadChunk>> raw_read(std::chrono::milliseconds timeout,
                                   bool short_lived = false);
  void close_on_loop();
  void finish_connect(Result<std::shared_ptr<Connection>> result);
  void finish_read(Result<ReadChunk> result);

  static void allocate(uv_handle_t *, std::size_t, uv_buf_t *);
  static void read_callback(uv_stream_t *, ssize_t, const uv_buf_t *);
  static void write_callback(uv_write_t *, int);
  static void close_callback(uv_handle_t *);
  static void read_timeout(uv_timer_t *);
  static void write_timeout(uv_timer_t *);

  // The HTTP input stays with the socket while its client lease moves between
  // the pool and requests. All access, including idle cleanup, is on the loop.
  ReadBuffer http_input;
  void schedule_http_cleanup();
  void cancel_http_cleanup();

  std::shared_ptr<Runtime> runtime_;
  std::shared_ptr<Connection> self_keep_;
  uv_tcp_t tcp_{};
  uv_timer_t read_timer_{};
  uv_timer_t write_timer_{};
  bool tcp_initialized_{false};
  bool read_timer_initialized_{false};
  bool write_timer_initialized_{false};
  bool closing_{false};
  std::atomic_bool open_{false};
  // Server shutdown closes idle sockets before draining active handlers.
  std::atomic_bool in_request_{false};
  bool cleanup_scheduled_{false};
#ifdef CHHTTP_HAS_TLS
  bool tls_server_{false};
#endif
  // Slot in exactly one client or server list, protected by its mutex.
  std::size_t active_index_{0};
  std::shared_ptr<PendingConnect> pending_connect_;
  PendingRead *pending_read_{nullptr};
  WriteAwaiter *pending_write_{nullptr};
  std::string remote_address_;
  std::uint16_t remote_port_{0};
  // Small writes yield after 64 successes to let the loop run timers and I/O.
  std::uint16_t immediate_writes_{0};
  int closing_handles_{0};

#ifdef CHHTTP_HAS_TLS
  static constexpr std::size_t tls_scratch_size = tls_record_size;
  SSL *ssl_{nullptr};
  Task<Result<ReadChunk>> read_next(std::chrono::milliseconds timeout, bool short_lived,
                                    const std::function<bool()> *cancelled,
                                    ReadChunk chunk, int ssl_error);
  auto read_tls_input(std::chrono::milliseconds timeout, Error phase);
  TlsWriteResult submit_tls(std::string_view &input);
  // On complete submission the caller must immediately continue the
  // message with start_write. A partial submission owns its own retry.
  BufferedWrite stage_tls_record(std::string_view data, std::chrono::milliseconds timeout);
  bool try_flush_tls(ErrorInfo &error, bool &skip_probe, bool staging = false);
  Task<ErrorInfo> flush_tls(std::chrono::milliseconds timeout,
                            bool skip_probe = false);
#endif
};

// The owner holds its list mutex. A removal moves at most one connection
// and preserves every other slot, even during a burst of disconnects.
using ActiveConnections = std::vector<std::shared_ptr<Connection>>;
inline void add_active(ActiveConnections &list, const std::shared_ptr<Connection> &connection) {
  connection->active_index_ = list.size();
  list.push_back(connection);
}

inline void remove_active(ActiveConnections &list, const Connection &connection) {
  const auto index = connection.active_index_;
  if (index != list.size() - 1) {
    list[index] = std::move(list.back());
    list[index]->active_index_ = index;
  }
  list.pop_back();
}

// A pending write only needs a reason and the libuv status. Build a
// full ErrorInfo with a diagnostic string only when the caller needs it.
struct WriteStatus {
  enum Failure { none, closed, busy, start_failed, failed, timeout, cancelled };
  Failure failure{none};
  int status{0};

  explicit operator bool() const noexcept { return failure != none; }
  ErrorInfo error() const;
};

struct WriteAwaiter {
  // A queued TLS fallback already owns the unsent suffix, starting at zero.
  // Otherwise the offset remains unset until the synchronous probe runs.
  static constexpr auto unprobed = (std::numeric_limits<std::size_t>::max)();

  WriteAwaiter(Connection *value_connection, std::string_view value_data,
               std::chrono::milliseconds value_timeout, bool skip_probe = false)
      : connection(value_connection), data(value_data), timeout(value_timeout),
        offset(skip_probe ? 0 : unprobed) {}

  WriteAwaiter(Connection *connection, std::string_view head, std::string_view body,
               std::chrono::milliseconds timeout, std::size_t sent = unprobed)
      : WriteAwaiter(connection, head, timeout) {
    tail = body;
    offset = sent;
  }

  // The coroutine owns the bytes and this state until the write callback,
  // including when closing the socket cancels a queued write.
  Connection *connection;
  std::string_view data;
  std::string_view tail;
  std::shared_ptr<Connection> owner;
  std::chrono::milliseconds timeout;
  std::unique_ptr<uv_write_t> request;
  std::coroutine_handle<> continuation;
  WriteStatus result;
  std::size_t offset;
  std::array<char, 7> chunk_header;
  unsigned char chunk_header_size{0};

  // Larger chunks can carry the header and terminator as separate buffers.
  static constexpr std::size_t chunk_threshold = 16 * 1024;
  static constexpr std::size_t probe_payload = 256 * 1024;
  static constexpr std::size_t probe_limit = probe_payload + 512;
  void queue_chunk();
  bool probe_stream(bool chunked);
  bool probe_event(std::string_view prefix, bool chunked, std::string &pending);
  std::string stream_suffix(std::string_view following = {}) const;
  bool await_ready();
  bool await_suspend(std::coroutine_handle<> handle);
  bool start(uv_write_t *submission = nullptr);
  ErrorInfo await_resume() const { return result ? result.error() : ErrorInfo{}; }
};

// Stream and WebSocket writers only report success to their caller.
struct WriteSucceeded : WriteAwaiter {
  using WriteAwaiter::WriteAwaiter;
  bool await_resume() const noexcept { return !result; }
};

class Listener : public std::enable_shared_from_this<Listener> {
public:
  using AcceptCallback = std::function<void(std::shared_ptr<Connection>)>;

  static Result<std::shared_ptr<Listener>>
  create(std::shared_ptr<Runtime> runtime, std::string host, std::uint16_t port,
         int backlog, AcceptCallback callback, bool reuse_address);
  ~Listener();
  void close();
  [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

private:
  explicit Listener(std::shared_ptr<Runtime> runtime);
  static void connection_callback(uv_stream_t *, int);
  static void close_callback(uv_handle_t *);

  std::shared_ptr<Runtime> runtime_;
  std::shared_ptr<Listener> self_keep_;
  uv_tcp_t tcp_{};
  AcceptCallback callback_;
  std::uint16_t port_{0};
  bool initialized_{false};
  bool closing_{false};
};

// One exchange owns this observer, including a fresh byte count per redirect.
// The reader needs an owning head snapshot only for a user callback.
struct DownloadProgress {
  using Legacy = decltype(RequestOptions::on_progress);
  std::variant<ProgressHandler, Legacy> update;

  DownloadProgress() = default;
  explicit DownloadProgress(RequestOptions &options) {
    if (options.on_progress) update = std::move(options.on_progress);
    else update = std::move(options.on_download_progress);
  }
};

struct ResponseDelivery {
  const decltype(RequestOptions::on_response_head) *head{};
  std::uint64_t downloaded = 0;
  bool started = false;
  bool head_accepted = false;
};

struct HttpReadLimits {
  std::size_t max_header_size{64 * 1024};
  std::size_t max_body_size{128 * 1024 * 1024};
  std::chrono::milliseconds read_timeout{60s};
  std::optional<std::chrono::milliseconds> header_timeout;
  std::optional<std::chrono::milliseconds> first_body_byte_timeout;
  std::optional<std::chrono::milliseconds> idle_timeout;
  bool auto_decompress{false};
};

// Only the built-in server can consume synchronous callbacks directly.
// Keep the public Source interface usable by existing implementations.
struct ServerBodySource : RequestBodyStream::Source {
  virtual Task<ErrorInfo> consume_sync(BodyConsumer consumer) = 0;
};

// The reader can lend a transport block for the duration of a synchronous
// upload callback. Other sources use the asynchronous adapter.
struct SyncUpload {
  BodyConsumer consume;
  Task<bool> operator()(std::string_view data) const;
};

struct HttpReadOptions {
  // The client or server owns the limits for the entire read, including
  // callbacks and any nested reads of compressed wire data.
  static constexpr HttpReadLimits defaults{};
  const HttpReadLimits &limits{defaults};
  std::optional<std::chrono::steady_clock::time_point> deadline;
  std::function<bool()> cancelled;
  ResponseDelivery *delivery{};
  // Client validation only permits one delivery mode. The server and
  // decoders also install at most one consumer for a body.
  using Consumer =
      std::variant<std::monostate, BodyConsumer, AsyncBodyConsumer, SyncUpload>;
  Consumer on_data;
  const DownloadProgress *progress{};

  // Count decoded bytes even with no user callback. Report before
  // checking its return value so cancellation preserves the count.
  bool report(std::uint64_t bytes, std::optional<std::uint64_t> total) const {
    if (delivery) delivery->downloaded = bytes;
    if (!progress) return true;
    if (const auto *callback = std::get_if<ProgressHandler>(&progress->update))
      return !*callback || (*callback)({bytes, total});
    const auto &legacy = std::get<DownloadProgress::Legacy>(progress->update);
    return !legacy || legacy(bytes, total.value_or(0));
  }

  [[nodiscard]] bool streaming() const noexcept { return on_data.index() != 0; }
  [[nodiscard]] bool awaited() const noexcept {
    return std::holds_alternative<AsyncBodyConsumer>(on_data);
  }
};

struct RequestBodyState {
  Headers headers;
  std::optional<std::uint64_t> content_length;
  bool chunked{false};
  bool expect_continue{false};
  bool continue_sent{false};
};

struct RequestHeadResult {
  Request request;
  RequestBodyState body;
};

// An empty view requests more data. A complete head aliases the input
// until it is consumed or modified. Keep the cursor across partial reads.
Result<std::string_view> poll_head_bytes(std::string_view bytes,
                                         std::size_t limit, std::size_t &start);
inline Result<std::string_view> poll_head_bytes(const ReadBuffer &buffer,
                                                std::size_t limit, std::size_t &start) {
  return poll_head_bytes(buffer.view(), limit, start);
}

// Borrow a complete first read for synchronous parsing. A partial head
// must move to the connection buffer before the next read. Once parsed,
// keep only bytes not consumed by the head and its fixed-length body.
class HeadInput {
public:
  void receive(ReadBuffer &buffer, Connection::ReadChunk chunk) {
    if (buffer.empty()) block_ = std::move(chunk);
    else buffer.append_view(chunk.view());
  }

  Result<std::string_view> poll(ReadBuffer &buffer, std::size_t limit) {
    if (!direct()) return poll_head_bytes(buffer, limit, cursor_);
    auto head = poll_head_bytes(block_.view(), limit, cursor_);
    if (!head || head->empty()) restore(buffer);
    else cursor_ = head->size() + 2;
    return head;
  }

  [[nodiscard]] bool direct() const noexcept { return !block_.empty(); }
  [[nodiscard]] std::string_view tail(const ReadBuffer &buffer) const {
    return direct() ? block_.view().substr(cursor_) : buffer.view();
  }

  [[nodiscard]] bool retain() noexcept { return block_.retain(); }
  void release() noexcept { block_ = {}; }
  void restore(ReadBuffer &buffer) { save(buffer, 0); }
  void keep_tail(ReadBuffer &buffer, std::size_t body_bytes = 0) {
    save(buffer, cursor_ + body_bytes);
  }

  // Advance only after both data and progress callbacks succeed.
  void consume(ReadBuffer &buffer, std::size_t count) {
    if (direct()) keep_tail(buffer, count);
    else if (count) buffer.consume(count);
  }

  // For a complete, fixed-length body with synchronous delivery.
  Result<std::string> read_body(ReadBuffer &buffer, std::optional<std::uint64_t> length,
                                const HttpReadOptions &options, std::string *storage = nullptr);

private:
  void save(ReadBuffer &buffer, std::size_t consumed) {
    if (!direct()) return;
    if (consumed < block_.size()) buffer.append_view(block_.view().substr(consumed));
    release();
  }

  Connection::ReadChunk block_;
  // Next scan position on a split, or the body offset on a direct read.
  std::size_t cursor_ = 0;
};

ErrorInfo parse_request_head_into(RequestHeadResult &out, ReadBuffer &buffer,
                                  std::string_view bytes, bool duplicate_headers,
                                  Headers *spare = nullptr);
Result<RequestHeadResult> parse_request_head(ReadBuffer &buffer,
                                            std::string_view bytes,
                                            bool duplicate_headers);

// `duplicate_headers` mirrors the parsed fields onto `Request::headers`. Callers
// that go on to take ownership of `RequestBodyState::headers` can pass false and
// avoid a second copy of every field.
Task<Result<RequestHeadResult>>
read_request_head(const std::shared_ptr<Connection> &connection,
                  ReadBuffer &buffer, const HttpReadOptions &options,
                  bool duplicate_headers = true);
// Ordinary server uploads need neither decoding nor an interim response.
Task<Result<std::string>>
read_fixed_request_body(const std::shared_ptr<Connection> &connection,
                        ReadBuffer &buffer, RequestBodyState &state,
                        const HttpReadOptions &options, HeadInput &incoming);
// Stream routes can hand their unencoded fields directly to the reader.
// The source owns the state until the final callback and resumes on the loop.
// A complete async consumer can finish inline. The caller owns the input
// until this operation completes, even on errors or cancellation.
ErrorAwaiter deliver_buffered(const std::shared_ptr<Connection> &connection,
                              const HttpReadOptions &options, std::string_view bytes);

Task<Result<std::string>>
read_stream_body(const std::shared_ptr<Connection> &connection,
                 RequestBodyState &state, const HttpReadOptions &options);
Task<Result<std::string>>
read_request_body(const std::shared_ptr<Connection> &connection,
                  ReadBuffer &buffer, RequestBodyState &state,
                  const HttpReadOptions &options);

Task<Result<Request>> read_request(const std::shared_ptr<Connection> &connection,
                                   ReadBuffer &buffer,
                                   const HttpReadOptions &options);
struct ParsedHead {
  Headers headers;
  std::optional<std::uint64_t> content_length;
  bool chunked{false};
  bool has_host{false};
  bool duplicate_host{false};
  bool invalid_host{false};
  bool connection_close{false};
  bool connection_keep_alive{false};
  bool has_expect{false};
  bool expect_continue{false};
};

// Carry only the cancellation check and the selected deadline's diagnostic
// across the socket wait. The response coroutine already owns the read.
struct TimedRead : Connection::RecordInput {
  const HttpReadOptions *options;
  const char *timeout_message;

  struct Completion : Connection::ReadAttempt {
    const HttpReadOptions *options;
    const char *timeout_message;
    Result<Connection::ReadChunk> await_resume();
  };

  Completion await_resume();
};

inline constexpr bool redirect_status(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 ||
         status == 308;
}

// A redirect or authentication challenge can require the original
// body and a fresh copy of the consumer for another exchange.
inline constexpr bool may_replay_request(int status) {
  return status == 401 || redirect_status(status);
}

// The client and the standalone HTTP reader can drive the same parser
// from their own coroutine. A complete first read needs no child task.
class ResponseReader {
  struct Reading {
    ParsedHead head;
    HeadInput incoming;
    std::optional<std::chrono::steady_clock::time_point> deadline;
    int status{};
    unsigned version{};
    bool head_only{};
    bool tunnel{};
    bool until_eof{};
    bool reusable{};
    bool decode{};
  };

public:
  explicit ResponseReader(std::string_view method);
  bool needs_input(ReadBuffer &buffer, const HttpReadOptions &options);
  TimedRead read(const std::shared_ptr<Connection> &connection,
                 const HttpReadOptions &options) const;
  void receive(ReadBuffer &buffer, Result<Connection::ReadChunk> &&chunk);

  bool has_body() const noexcept { return std::holds_alternative<Reading>(result); }
  int body_status() const { return std::get<Reading>(result).status; }
  std::optional<Task<Result<std::string>>> start_body(
      const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
      const HttpReadOptions &options, std::string *upload);
  void finish(Result<std::string> &&body, const HttpReadOptions &options);

  std::variant<Reading, Response, ErrorInfo> result;

private:
  void complete(std::string &&payload);
};

// When supplied, upload belongs to the client exchange. The response
// reader can take its storage once a final, non-replayable head is accepted.
Task<ResponseResult> read_response(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    std::string_view request_method, const HttpReadOptions &options,
    std::string *upload = nullptr);

inline constexpr char accepted_encodings[] = "gzip, deflate, br, zstd";

// An outbound request uses only the fields needed to serialize each
// hop. Its target is already owned by the client's parsed URL.
struct OutgoingRequest {
  std::string method{"GET"};
  unsigned version{11};
  bool keep_alive{true};
  // Only an internal transferred-byte counter observes producer writes.
  bool count_upload_only{false};
  bool inherit_headers{false};
  Headers headers;
  std::string body;
  // The operation owns this only for requests with a producer.
  struct Stream {
    StreamHandler produce;
    std::optional<std::uint64_t> length;
  };
  Stream *stream{};

  void clear_stream() noexcept {
    if (stream) std::exchange(stream, nullptr)->produce = {};
  }
};

// A simple client policy can lend its immutable fields to the writer
// without growing or copying the caller's header container.
struct DefaultRequestHeaders {
  static constexpr std::size_t merge_limit = 64;
  const ParsedUrl *url = nullptr;
  bool auto_decompress = false;
  bool redirected = false;
  const Headers *fields = nullptr;
};

Connection::BufferedWrite write_request(
    const std::shared_ptr<Connection> &connection, const OutgoingRequest &request,
    std::string_view wire_target, std::chrono::milliseconds timeout,
    ProgressHandler on_upload_progress = {}, DefaultRequestHeaders defaults = {});
Connection::BufferedWrite write_response(
    const std::shared_ptr<Connection> &connection, const Request &request,
    const Response &response, std::chrono::milliseconds timeout);
// A file block or compressed representation can be separate from
// response.body. The caller keeps it alive through the write.
Connection::BufferedWrite write_response_payload(
    const std::shared_ptr<Connection> &connection, const Request &request,
    const Response &response, std::string_view payload, std::chrono::milliseconds timeout);
Connection::BufferedWrite write_response_head(
    const std::shared_ptr<Connection> &connection, const Request &request,
    const Response &response, bool chunked, std::optional<std::uint64_t> content_length,
    std::chrono::milliseconds timeout);
Task<ErrorInfo> write_chunk(const std::shared_ptr<Connection> &connection,
                            std::string_view data,
                            std::chrono::milliseconds timeout);
// A generated field reserves six bytes for a hexadecimal chunk header
// and two for its terminator. A quoted JSON field also leaves room for
// the two one-byte chunks used by its opening and closing quotes.
struct PreparedField {
  static constexpr std::size_t prefix = 6 + 6;
  static constexpr std::size_t suffix = 2 + 6;
  static constexpr std::size_t limit = 16 * 1024 - prefix - suffix;
  char *data;
  std::size_t size;
  bool quoted;
  std::size_t payload_size() const { return size + 2 * quoted; }
  std::string_view frame(bool chunked) const;
};

// Optional internal fast path. A borrowed view is valid only until the
// function returns, even if the returned task is still pending.
struct BorrowedStreamSink : StreamWriter::Sink {
  // Only the built-in sinks opt in. Matching an exact type keeps custom
  // sinks on the owning interface without a hierarchy walk.
  static inline constinit std::atomic<const std::type_info *> response_type{nullptr};
  static inline constinit std::atomic<const std::type_info *> request_type{nullptr};
  // Four hex digits and two CRLFs still fit within the TCP probe.
  static constexpr std::size_t frame_limit = 16 * 1024 - 8;
  static constexpr std::size_t block_limit = 64 * 1024;
  virtual Task<bool> write_view(std::string_view data) = 0;

  // An SSE line can borrow its payload directly while its fields and
  // terminator occupy separate buffers. Otherwise use the owned writer.
  static constexpr std::size_t event_prefix = 128;
  static constexpr std::size_t event_blocks = 4;
  static constexpr std::size_t event_limit = event_blocks * block_limit;
  virtual std::optional<Task<bool>> try_event(std::string_view, std::string_view) {
    return std::nullopt;
  }

  // Joining the quote writes must preserve the declared length, progress
  // callbacks, chunk boundaries and the source thread's ownership contract.
  virtual std::size_t joined_size_limit() const noexcept = 0;

  template <class Fill>
  Task<bool> generate(std::size_t size, bool quoted, Fill fill) {
    if (size > PreparedField::limit)
      throw std::length_error("Generated stream block is too large");
    if (size <= 1024) return generate_field<1024>(size, quoted, fill);
    return generate_field<PreparedField::limit>(size, quoted, fill);
  }

  static BorrowedStreamSink *get(StreamWriter::Sink *sink) noexcept {
#ifdef __cpp_rtti
    if (sink) {
      const auto *type = &typeid(*sink);
      if (type == response_type.load(std::memory_order_relaxed) ||
          type == request_type.load(std::memory_order_relaxed))
        return static_cast<BorrowedStreamSink *>(sink);
    }
#else
    (void)sink;
#endif
    return nullptr;
  }

protected:
  // On the socket loop, borrow bytes only until this call returns.
  static Connection::BufferedWrite write_blocks(Connection &connection, std::string_view data,
                                                 bool chunked, std::chrono::milliseconds timeout);

  template <class Send>
  static Task<bool> write_chunk(std::string_view data, Send send) {
    if (data.size() > frame_limit) return send(data, true);
    if (data.size() <= 1024) return write_framed<1024>(data, send);
    return write_framed<frame_limit>(data, send);
  }

private:
  virtual Task<bool> write_prepared(PreparedField field) = 0;

  template <std::size_t N, class Fill>
#if defined(__GNUC__) || defined(__clang__)
  [[gnu::noinline]]
#endif
  Task<bool> generate_field(std::size_t size, bool quoted, Fill fill) {
    std::array<char, PreparedField::prefix + N + PreparedField::suffix> bytes;
    auto *data = bytes.data() + PreparedField::prefix;
    fill(data);
    return write_prepared({data, size, quoted});
  }

  // Keep the larger frame off the stack for ordinary small writes.
  template <std::size_t N, class Send>
#if defined(__GNUC__) || defined(__clang__)
  [[gnu::noinline]]
#endif
  static Task<bool> write_framed(std::string_view data, Send send) {
    char frame[N + 8];
    static_assert(N < 0x10000);
    auto *end = std::to_chars(frame, frame + 4, data.size(), 16).ptr;
    *end++ = '\r';
    *end++ = '\n';
    std::memcpy(end, data.data(), data.size());
    end += data.size();
    *end++ = '\r';
    *end++ = '\n';
    return send({frame, static_cast<std::size_t>(end - frame)}, false);
  }
};

unsigned char chunk_prefix(std::array<char, 7> &header, std::size_t size);
// Prefix and terminate one nonempty producer block of at most 64 KiB.
void frame_stream_chunk(std::string &data);
Task<ErrorInfo> write_stream_chunk(const std::shared_ptr<Connection> &connection,
                                   std::string &data,
                                   std::chrono::milliseconds timeout);
Connection::BufferedWrite write_last_chunk(
    const std::shared_ptr<Connection> &connection,
    std::chrono::milliseconds timeout);

// Only the built-in channel can use this view, and only until it returns.
struct WebSocketDataChannel : WebSocket::Channel {
  virtual Task<bool> send_view(std::string_view bytes, bool binary) = 0;
};

bool is_websocket_upgrade(const Request &request);
Task<ErrorInfo> websocket_server_handshake(
    const std::shared_ptr<Connection> &connection, const Request &request,
    std::string_view subprotocol, std::chrono::milliseconds timeout);
Task<Result<std::shared_ptr<WebSocket>>> websocket_client_connect(
    std::shared_ptr<Runtime> runtime, std::string url, Headers headers,
    ClientOptions options);
std::shared_ptr<WebSocket::Channel> make_websocket_channel(
    std::shared_ptr<Connection> connection, ReadBuffer buffered,
    bool client_side, std::string subprotocol,
    std::chrono::milliseconds timeout);

} // namespace chhttp::detail

namespace chhttp {
struct ServerAccess {
  // Keep at most one small array per server loop. Destroy the strings,
  // including any large values, before releasing the request.
  static void recycle(Headers &headers, Headers &spare) {
    auto &fields = headers.values_;
    // A larger array can cover one smaller request. Retire it after
    // that use so a change in traffic cannot pin excess capacity.
    if (fields.empty() || fields.capacity() > 12 || fields.size() != fields.capacity()) return;
    fields.clear();
    spare.values_.swap(fields);
  }
  static void append(Headers &headers, std::string_view name, std::string_view value) {
    headers.values_.emplace_back(name, value);
  }
  static void reserve(Headers &headers, std::size_t count, Headers *spare) {
    if (spare && spare->values_.capacity() >= count)
      headers.values_.swap(spare->values_);
    else
      headers.reserve(count);
  }
  static std::optional<std::filesystem::path> &file(Response &response) {
    return response.file_path_;
  }
  static StreamHandler &stream(Response &response) {
    return response.stream_handler_;
  }
};
} // namespace chhttp
