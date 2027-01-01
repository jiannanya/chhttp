#include "detail.hpp"
#include "byte_scan.hpp"

#include <array>
#include <cerrno>
#include <fstream>
#include <limits>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace chhttp {
namespace {

class FileIoPool {
public:
  FileIoPool() {
    const auto count = std::clamp<unsigned>(std::thread::hardware_concurrency(),
                                            2, 4);
    workers_.reserve(count);
    for (unsigned index = 0; index < count; ++index) {
      workers_.emplace_back([this](std::stop_token token) {
        for (;;) {
          std::function<void()> job;
          {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, token, [&] { return !jobs_.empty(); });
            if (token.stop_requested() && jobs_.empty())
              return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
          }
          job();
        }
      });
    }
  }

  ~FileIoPool() {
    for (auto &worker : workers_) worker.request_stop();
    ready_.notify_all();
  }

  void submit(std::function<void()> job) {
    {
      std::lock_guard lock(mutex_);
      jobs_.push_back(std::move(job));
    }
    ready_.notify_one();
  }

  static FileIoPool &instance() {
    static FileIoPool pool;
    return pool;
  }

private:
  std::mutex mutex_;
  std::condition_variable_any ready_;
  std::deque<std::function<void()>> jobs_;
  std::vector<std::jthread> workers_;
};

struct FileIoAwaiter {
  explicit FileIoAwaiter(std::function<void()> &operation) : operation(operation) {}

  std::function<void()> &operation;
  uv_work_t request{};
  std::coroutine_handle<> continuation{};
  std::shared_ptr<detail::Runtime> runtime;
  std::exception_ptr exception{};

  void execute() noexcept {
    try {
      operation();
    } catch (...) {
      exception = std::current_exception();
    }
  }

  bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> handle) {
    if (auto *owner = detail::current_runtime()) {
      // A uv request keeps the loop alive until its completion callback runs,
      // including while Runtime::stop closes the general-purpose post queue.
      // The running Task owns the awaiter until that callback resumes it.
      runtime = owner->shared_from_this();
      continuation = handle;
      request.data = this;
      const int status = uv_queue_work(runtime->loop(), &request,
          [](uv_work_t *request) {
            static_cast<FileIoAwaiter *>(request->data)->execute();
          }, [](uv_work_t *request, int) {
            auto *awaiter = static_cast<FileIoAwaiter *>(request->data);
            auto runtime = std::move(awaiter->runtime);
            auto handle = awaiter->continuation;
            handle.resume();
          });
      if (status != 0) {
        exception = std::make_exception_ptr(std::runtime_error(uv_strerror(status)));
        return false;
      }
    } else {
      FileIoPool::instance().submit([this, handle] {
        execute();
        handle.resume();
      });
    }
    return true;
  }
  void await_resume() {
    if (exception) std::rethrow_exception(exception);
  }
};

Result<std::uint64_t> validate_file_slice(const std::filesystem::path &path,
                                          FileBodyOptions options) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error) || error)
    return ErrorInfo{Error::invalid_argument,
                     "File body path is not a readable regular file"};
  const auto size = std::filesystem::file_size(path, error);
  if (error)
    return ErrorInfo{Error::read, "Unable to determine file body size"};
  if (options.offset > size)
    return ErrorInfo{Error::invalid_argument,
                     "File body offset exceeds the file size"};
  const auto available = size - options.offset;
  const auto length = options.length.value_or(available);
  if (length > available)
    return ErrorInfo{Error::invalid_argument,
                     "File body length exceeds the available file data"};
  if (options.offset >
      static_cast<std::uint64_t>((std::numeric_limits<std::streamoff>::max)()))
    return ErrorInfo{Error::invalid_argument,
                     "File body offset exceeds the stream limit"};
  return length;
}

StreamHandler make_file_producer(std::filesystem::path path,
                                 std::uint64_t offset, std::uint64_t length) {
  return [path = std::move(path), offset,
          length](StreamWriter &writer) -> Task<void> {
    std::ifstream input;
    std::unique_ptr<char[]> chunk;
    std::uint64_t remaining = length;
    std::size_t count{};
    const auto read = [&] {
      if (!input.is_open()) {
        input.open(path, std::ios::binary);
        if (!input)
          throw detail::StreamError({Error::read, "Unable to open file request body"});
        input.seekg(static_cast<std::streamoff>(offset));
        if (!input)
          throw detail::StreamError({Error::read, "Unable to seek file request body"});
      }
      if (remaining) {
        const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, 64 * 1024));
        if (!chunk) chunk = std::make_unique_for_overwrite<char[]>(size);
        input.read(chunk.get(), static_cast<std::streamsize>(size));
        const auto actual = input.gcount();
        count = actual > 0 ? static_cast<std::size_t>(actual) : 0;
      }
      if (count == remaining) input.close();
    };
    std::exception_ptr exception;
    try {
      // Open with the first read, close with the last. A short read
      // still reports all available bytes before the premature EOF.
      do {
        co_await detail::run_file_io(std::ref(read));
        if (!remaining || (remaining == length && !writer.open())) break;
        if (input.bad())
          throw detail::StreamError({Error::read, "Unable to read file request body"});
        if (!count)
          throw detail::StreamError(
              {Error::read, "File request body ended before its fixed length"});
        remaining -= count;
        if (!co_await writer.write(std::string_view{chunk.get(), count})) break;
      } while (remaining && writer.open());
    } catch (...) {
      exception = std::current_exception();
    }
    if (input.is_open())
      co_await detail::run_file_io([&] { input.close(); });
    if (exception) std::rethrow_exception(exception);
  };
}
void validate_part_metadata(const MultipartPart &part) {
  if (part.name.empty() || part.name.find_first_of("\r\n") != std::string::npos)
    throw std::invalid_argument("Multipart part name is invalid");
  if (part.filename.find_first_of("\r\n") != std::string::npos)
    throw std::invalid_argument("Multipart filename is invalid");
  if (!part.content_type.empty() &&
      !detail::valid_header_value(part.content_type))
    throw std::invalid_argument("Multipart content type is invalid");
  for (const auto &[name, value] : part.headers) {
    if (!detail::valid_header_name(name) || !detail::valid_header_value(value))
      throw std::invalid_argument("Multipart custom header is invalid");
  }
}

constexpr auto json_unicode = [] {
  constexpr char hex[] = "0123456789abcdef";
  std::array<std::array<char, 6>, 32> table{};
  for (unsigned i = 0; i < table.size(); ++i)
    table[i] = {'\\', 'u', '0', '0', hex[i >> 4], hex[i & 15]};
  return table;
}();
constexpr auto json_short_escape = [] {
  std::array<char, 256> table{};
  table['"'] = '"';
  table['\\'] = '\\';
  table['\b'] = 'b';
  table['\f'] = 'f';
  table['\n'] = 'n';
  table['\r'] = 'r';
  table['\t'] = 't';
  return table;
}();
constexpr auto json_cost = [] {
  std::array<unsigned char, 256> table{};
  for (std::size_t ch = 0; ch < table.size(); ++ch)
    table[ch] = json_short_escape[ch] ? 1 : ch < 0x20 ? 5 : 0;
  return table;
}();

std::size_t json_escape_extra(std::string_view remaining) noexcept {
  std::size_t extra = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (remaining.size() >= 16) {
    const auto costs = vld1q_u8_x2(json_cost.data());
    while (remaining.size() >= 16) {
      // A control byte adds up to five bytes, so 51 vectors can be
      // accumulated in byte lanes without an overflow.
      const auto vectors = (std::min)(remaining.size() / 16, std::size_t{51});
      auto counts = vdupq_n_u8(0);
      const auto *input = reinterpret_cast<const std::uint8_t *>(remaining.data());
      for (std::size_t i = 0; i < vectors; ++i) {
        const auto bytes = vld1q_u8(input + 16 * i);
        const auto quoted = vorrq_u8(vceqq_u8(bytes, vdupq_n_u8('"')),
                                     vceqq_u8(bytes, vdupq_n_u8('\\')));
        counts = vaddq_u8(counts, vsubq_u8(vqtbl2q_u8(costs, bytes), quoted));
      }
      extra += vaddlvq_u8(counts);
      remaining.remove_prefix(vectors * 16);
    }
  }
#else
  // Pass whole words with no control, quote or backslash. Only the
  // presence of a zero byte matters, not its position within the word.
  constexpr std::uint64_t one = 0x0101010101010101ull;
  constexpr std::uint64_t high = one * 0x80;
  while (remaining.size() >= 8) {
    std::uint64_t word;
    std::memcpy(&word, remaining.data(), sizeof(word));
    const auto control = ~(word | ((word & ~high) + 0x60 * one));
    const auto quote = word ^ (one * '"');
    const auto slash = word ^ (one * '\\');
    if ((control | ((quote - one) & ~quote) | ((slash - one) & ~slash)) & high) break;
    remaining.remove_prefix(8);
  }
#endif
  for (const unsigned char ch : remaining) extra += json_cost[ch];
  return extra;
}

void write_json_byte(char *&out, unsigned char ch) noexcept {
  if (const auto escaped = json_short_escape[ch]) {
    *out++ = '\\';
    *out++ = escaped;
  } else if (ch < 0x20) {
    std::memcpy(out, json_unicode[ch].data(), 6);
    out += 6;
  } else {
    *out++ = static_cast<char>(ch);
  }
}

#if defined(__aarch64__) && defined(__ARM_NEON)
void write_json_literals(char *&out, std::string_view &value) noexcept {
  // Store a run of literals directly. At an escape only the prefix
  // is committed and the store is overwritten from that point on.
  while (value.size() >= 16) {
    const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t *>(value.data()));
    const auto quoted = vorrq_u8(vceqq_u8(bytes, vdupq_n_u8('"')),
                                 vceqq_u8(bytes, vdupq_n_u8('\\')));
    const auto mask = detail::match_mask(vorrq_u8(quoted, vcltq_u8(bytes, vdupq_n_u8(32))));
    vst1q_u8(reinterpret_cast<std::uint8_t *>(out), bytes);
    if (!mask) {
      out += 16;
      value.remove_prefix(16);
      continue;
    }
    const auto literals = std::countr_zero(mask) / 4;
    out += literals;
    value.remove_prefix(literals);
    write_json_byte(out, static_cast<unsigned char>(value.front()));
    value.remove_prefix(1);
  }
}

void write_json_groups(char *&out, std::string_view &value) noexcept {
  // Each position selects the prefix backslash (when needed) and
  // the literal or escape code in the interleaved vector.
  static constexpr auto shuffles = [] {
    std::array<std::array<std::uint8_t, 8>, 16> table{};
    for (unsigned m = 0; m < table.size(); ++m) {
      unsigned j = 0;
      for (unsigned i = 0; i < 4; ++i) {
        if (m & (1u << i)) table[m][j++] = 2 * i;
        table[m][j++] = 2 * i + 1;
      }
    }
    return table;
  }();
  const auto codes = vld1q_u8_x2(reinterpret_cast<const std::uint8_t *>(json_short_escape.data()));
  const uint8x8_t positions = {1, 2, 4, 8, 16, 32, 64, 128};
  while (value.size() >= 16) {
    const auto bytes = vld1_u8(reinterpret_cast<const std::uint8_t *>(value.data()));
    const auto low = vclt_u8(bytes, vdup_n_u8(32));
    const auto values = vbsl_u8(low, vqtbl2_u8(codes, bytes), bytes);
    // A control with no short code needs a six-byte Unicode escape.
    if (!vminv_u8(values)) break;
    const auto quotes = vorr_u8(vceq_u8(bytes, vdup_n_u8('"')), vceq_u8(bytes, vdup_n_u8('\\')));
    const auto flags = vorr_u8(quotes, low);
    const auto selected = vaddv_u8(vand_u8(flags, positions));
    const auto chars = vzip_u8(vdup_n_u8('\\'), values);
    const auto low4 = vld1_u8(shuffles[selected & 15].data());
    const auto high4 = vld1_u8(shuffles[selected >> 4].data());
    // Each nibble holds the number of backslashes in its half.
    const uint8x8_t weight = {1, 1, 1, 1, 16, 16, 16, 16};
    const auto sizes = vaddv_u8(vand_u8(flags, weight));
    // At least 16 bytes of output remain. The second store overwrites
    // unused bytes of the first, and the tail covers the final padding.
    auto *dst = reinterpret_cast<std::uint8_t *>(out);
    vst1_u8(dst, vtbl1_u8(chars.val[0], low4));
    vst1_u8(dst + 4 + (sizes & 15), vtbl1_u8(chars.val[1], high4));
    out += 8 + (sizes & 15) + (sizes >> 4);
    value.remove_prefix(8);
  }
}
#endif

std::size_t json_escape_size(std::string_view value, bool open_quote = false) {
  const auto max_size = std::string{}.max_size();
  if (value.size() > max_size - open_quote)
    throw std::length_error("Escaped JSON string exceeds the string size limit");
  auto size = value.size() + open_quote;
  // Each byte adds at most five bytes. Accumulate a bounded block before
  // checking its total, including for an arbitrarily long Base64 prefix.
  for (auto rest = value; !rest.empty();) {
    const auto block = rest.substr(0, max_size / 6);
    const auto extra = json_escape_extra(block);
    if (extra > max_size - size)
      throw std::length_error("Escaped JSON string exceeds the string size limit");
    size += extra;
    rest.remove_prefix(block.size());
  }
  return size;
}

void escape_json_to(char *out, std::string_view value, std::size_t extra) {
#if defined(__aarch64__) && defined(__ARM_NEON)
  if constexpr (std::endian::native == std::endian::little) {
    if (extra < value.size() / 8) write_json_literals(out, value);
  }
  if (value.size() >= 16) write_json_groups(out, value);
#endif
  // Mixed text can emit four one- or two-byte codes with independent
  // lookups. The next store overwrites each literal's padding byte. Leave
  // at least one input byte for the tail so even the last store fits.
  static constexpr auto pairs = [] {
    std::array<std::array<char, 2>, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i)
      table[i] = {json_short_escape[i] ? '\\' : static_cast<char>(i), json_short_escape[i]};
    return table;
  }();
  // Heavily escaped text is cheaper in the scalar loop. It also handles
  // any remaining input once a six-byte Unicode escape is encountered.
  if (extra < value.size()) {
    while (value.size() > 4) {
      const auto *p = reinterpret_cast<const unsigned char *>(value.data());
      const auto a = json_cost[p[0]], b = json_cost[p[1]];
      const auto c = json_cost[p[2]], d = json_cost[p[3]];
      if ((a | b | c | d) > 1) break;
      std::memcpy(out, pairs[p[0]].data(), 2);
      std::memcpy(out + 1 + a, pairs[p[1]].data(), 2);
      std::memcpy(out + 2 + a + b, pairs[p[2]].data(), 2);
      std::memcpy(out + 3 + a + b + c, pairs[p[3]].data(), 2);
      out += 4 + a + b + c + d;
      value.remove_prefix(4);
    }
  }
  for (const unsigned char ch : value) write_json_byte(out, ch);
}

std::string json_escape(std::string_view value, bool open_quote = false) {
  const auto size = json_escape_size(value, open_quote);
  if (size == value.size() + open_quote) {
    if (!open_quote) return std::string(value);
    std::string quoted;
    quoted.reserve(value.size() + 1);
    quoted.push_back('"');
    quoted.append(value);
    return quoted;
  }
  std::string output(size, '\0');
  auto *out = output.data();
  if (open_quote) *out++ = '"';
  const auto extra = size - value.size() - open_quote;
  escape_json_to(out, value, extra);
  return output;
}

Task<bool> write_escaped(detail::BorrowedStreamSink &sink, std::string_view value,
                         std::size_t extra, bool quoted) {
  const auto size = value.size() + extra;
  if (size <= detail::PreparedField::limit) {
    return sink.generate(size, quoted, [&](char *out) {
      if (extra) escape_json_to(out, value, extra);
      else if (!value.empty()) std::memcpy(out, value.data(), value.size());
    });
  }
  std::string encoded(size, '\0');
  escape_json_to(encoded.data(), value, extra);
  return sink.write(std::move(encoded));
}

} // namespace

Task<void> detail::run_file_io(std::function<void()> operation) {
  co_await FileIoAwaiter{operation};
}

Result<void> Request::set_file_body(std::filesystem::path file_path,
                                    FileBodyOptions options) {
  auto length = validate_file_slice(file_path, options);
  if (!length)
    return length.error();
  set_stream_body(make_file_producer(std::move(file_path), options.offset, *length),
                  *length);
  return {};
}

class AsyncFileSink::Impl
    : public std::enable_shared_from_this<AsyncFileSink::Impl> {
public:
  struct ActionState {
    struct LoopCompletion {
      uv_async_t handle{};
      std::shared_ptr<detail::Runtime> runtime;
      std::shared_ptr<ActionState> state;
    };
    std::function<ErrorInfo(Impl &)> action;
    std::coroutine_handle<> continuation{};
    ErrorInfo result;
    std::unique_ptr<LoopCompletion> loop;
    std::atomic_bool completed{false};

    void complete() {
      if (loop) {
        completed.store(true, std::memory_order_release);
        uv_async_send(&loop->handle);
      } else {
        continuation.resume();
      }
    }
  };

  struct ActionAwaiter {
    std::shared_ptr<Impl> impl;
    std::shared_ptr<ActionState> state;

    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> continuation) {
      state->continuation = continuation;
      if (auto *runtime = detail::current_runtime()) {
        state->loop = std::make_unique<ActionState::LoopCompletion>();
        state->loop->runtime = runtime->shared_from_this();
        state->loop->handle.data = state.get();
        // This referenced handle keeps shutdown waiting for queued disk work.
        // Completion resumes on the originating loop even after post() closes.
        const auto status = uv_async_init(runtime->loop(), &state->loop->handle,
            [](uv_async_t *handle) {
              auto *pending = static_cast<ActionState *>(handle->data);
              if (!pending->completed.load(std::memory_order_acquire)) return;
              uv_close(reinterpret_cast<uv_handle_t *>(handle), [](uv_handle_t *closed) {
                auto *pending = static_cast<ActionState *>(closed->data);
                auto completed = std::move(pending->loop->state);
                completed->continuation.resume();
              });
            });
        if (status != 0) {
          state->result = {Error::internal, "Unable to initialize file completion", status};
          state->loop.reset();
          return false;
        }
        state->loop->state = state;
      }
      try {
        impl->submit(state);
      } catch (...) {
        state->result = {Error::internal, "Unable to queue asynchronous file operation"};
        if (!state->loop) return false;
        state->complete();
      }
      return true;
    }
    ErrorInfo await_resume() { return std::move(state->result); }
  };

  ActionAwaiter enqueue(std::function<ErrorInfo(Impl &)> action) {
    auto state = std::make_shared<ActionState>();
    state->action = std::move(action);
    return ActionAwaiter{shared_from_this(), std::move(state)};
  }

  void submit(std::shared_ptr<ActionState> state) {
    std::lock_guard lock(queue_mutex);
    pending.push_back(std::move(state));
    if (!worker_running) {
      try {
        auto self = shared_from_this();
        FileIoPool::instance().submit(
            [self = std::move(self)] { self->process(); });
        worker_running = true;
      } catch (...) {
        pending.pop_back();
        throw;
      }
    }
  }

  void process() {
    for (;;) {
      std::shared_ptr<ActionState> state;
      {
        std::lock_guard lock(queue_mutex);
        if (pending.empty()) {
          worker_running = false;
          return;
        }
        state = std::move(pending.front());
        pending.pop_front();
      }

      try {
        state->result = state->action(*this);
      } catch (const std::exception &exception) {
        state->result = {Error::internal,
                         "Asynchronous file operation failed: " +
                             std::string(exception.what())};
      } catch (...) {
        state->result = {Error::internal,
                         "Asynchronous file operation failed"};
      }
      // Release the owned write buffer before notifying the awaiting caller.
      state->action = {};
      state->complete();
    }
  }

  std::fstream output;
  std::filesystem::path path;
  std::atomic<std::uint64_t> written{0};
  std::atomic<std::uint64_t> position{0};

private:
  std::mutex queue_mutex;
  std::deque<std::shared_ptr<ActionState>> pending;
  bool worker_running{false};
};

Result<AsyncFileSink> AsyncFileSink::open(std::filesystem::path path,
                                          FileSinkOptions options) {
  if (path.empty())
    return ErrorInfo{Error::invalid_argument,
                     "Asynchronous file sink path is empty"};
  if (options.offset >
      static_cast<std::uint64_t>((std::numeric_limits<std::streamoff>::max)()))
    return ErrorInfo{Error::invalid_argument,
                     "Asynchronous file sink offset exceeds the stream limit"};
  if (options.mode != FileSinkMode::write_at && options.offset != 0)
    return ErrorInfo{Error::invalid_argument,
                     "File sink offset is only valid in write_at mode"};

  auto impl = std::make_shared<Impl>();
  impl->path = std::move(path);
  const auto read_write = std::ios::binary | std::ios::in | std::ios::out;
  if (options.mode == FileSinkMode::truncate) {
    impl->output.open(impl->path, read_write | std::ios::trunc);
  } else {
    impl->output.open(impl->path, read_write);
    if (!impl->output) {
      impl->output.clear();
      std::ofstream create(impl->path, std::ios::binary | std::ios::trunc);
      create.close();
      impl->output.open(impl->path, read_write);
    }
  }
  if (!impl->output)
    return ErrorInfo{Error::write, "Unable to open asynchronous file sink"};

  std::uint64_t position = options.offset;
  if (options.mode == FileSinkMode::append) {
    impl->output.seekp(0, std::ios::end);
    const auto end = impl->output.tellp();
    if (end < 0)
      return ErrorInfo{Error::write,
                       "Unable to determine asynchronous file sink size"};
    position = static_cast<std::uint64_t>(end);
  } else {
    impl->output.seekp(static_cast<std::streamoff>(position));
  }
  if (!impl->output)
    return ErrorInfo{Error::write, "Unable to seek asynchronous file sink"};
  impl->position.store(position, std::memory_order_relaxed);
  return AsyncFileSink(std::move(impl));
}

AsyncFileSink::~AsyncFileSink() = default;
AsyncFileSink::AsyncFileSink(AsyncFileSink &&) noexcept = default;
AsyncFileSink &AsyncFileSink::operator=(AsyncFileSink &&) noexcept = default;

Task<ErrorInfo> AsyncFileSink::write(std::string_view data) {
  if (!impl_)
    co_return ErrorInfo{Error::invalid_argument,
                        "Asynchronous file sink is not open"};
  std::string owned(data);
  co_return co_await impl_->enqueue([owned = std::move(owned)](
                                        Impl &impl) -> ErrorInfo {
    if (owned.empty())
      return {};
    if (owned.size() >
        static_cast<std::size_t>((std::numeric_limits<std::streamsize>::max)()))
      return {Error::invalid_argument,
              "Asynchronous file write exceeds the stream limit"};
    impl.output.write(owned.data(), static_cast<std::streamsize>(owned.size()));
    if (!impl.output)
      return {Error::write, "Unable to write asynchronous file sink"};
    impl.written.fetch_add(owned.size(), std::memory_order_relaxed);
    impl.position.fetch_add(owned.size(), std::memory_order_relaxed);
    return {};
  });
}

Task<ErrorInfo> AsyncFileSink::flush() {
  if (!impl_)
    co_return ErrorInfo{Error::invalid_argument,
                        "Asynchronous file sink is not open"};
  co_return co_await impl_->enqueue([](Impl &impl) -> ErrorInfo {
    impl.output.flush();
    if (!impl.output)
      return {Error::write, "Unable to flush asynchronous file sink"};
    return {};
  });
}

Task<ErrorInfo> AsyncFileSink::sync() {
  if (!impl_)
    co_return ErrorInfo{Error::invalid_argument,
                        "Asynchronous file sink is not open"};
  co_return co_await impl_->enqueue([](Impl &impl) -> ErrorInfo {
    impl.output.flush();
    if (!impl.output)
      return {Error::write, "Unable to flush asynchronous file sink"};
#ifdef _WIN32
    const auto handle =
        CreateFileW(impl.path.c_str(), GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
      return {Error::write, "Unable to open file for durable sync",
              static_cast<int>(GetLastError())};
    const auto synced = FlushFileBuffers(handle);
    const auto system_code = synced ? 0 : static_cast<int>(GetLastError());
    CloseHandle(handle);
    if (!synced)
      return {Error::write, "Unable to durably sync file", system_code};
#else
    const auto descriptor = ::open(impl.path.c_str(), O_WRONLY);
    if (descriptor == -1)
      return {Error::write, "Unable to open file for durable sync", errno};
    const auto synced = ::fsync(descriptor);
    const auto system_code = synced == 0 ? 0 : errno;
    ::close(descriptor);
    if (synced != 0)
      return {Error::write, "Unable to durably sync file", system_code};
#endif
    return {};
  });
}

std::uint64_t AsyncFileSink::written() const noexcept {
  return impl_ ? impl_->written.load(std::memory_order_relaxed) : 0;
}

std::uint64_t AsyncFileSink::position() const noexcept {
  return impl_ ? impl_->position.load(std::memory_order_relaxed) : 0;
}

static Task<bool> failed_callback(std::exception_ptr error = {}) {
  if (error) std::rethrow_exception(error);
  co_return false;
}

static Task<ErrorInfo> invalid_body_stream(const char *message) {
  co_return ErrorInfo{Error::invalid_argument, message};
}

static Task<ErrorInfo> failed_body_stream(std::exception_ptr error) {
  std::rethrow_exception(error);
  co_return ErrorInfo{};
}

Task<ErrorInfo> RequestBodyStream::consume(AsyncBodyConsumer consumer) {
  if (!source_) return invalid_body_stream("Request body stream is not connected");
  if (!consumer) return invalid_body_stream("Request body consumer is empty");
  try {
    return source_->consume(std::move(consumer));
  } catch (...) {
    // A custom source can throw before it returns a task.
    return failed_body_stream(std::current_exception());
  }
}

Task<bool> detail::SyncUpload::operator()(std::string_view data) const {
  try {
    return (!consume || consume(data)) ? CompletedWrite::success() : failed_callback();
  } catch (...) {
    return failed_callback(std::current_exception());
  }
}

Task<ErrorInfo> RequestBodyStream::consume(BodyConsumer consumer) {
  if (!consumer) return invalid_body_stream("Request body consumer is empty");
  try {
#ifdef __cpp_rtti
    if (auto *source = dynamic_cast<detail::ServerBodySource *>(source_.get()))
      return source->consume_sync(std::move(consumer));
#endif
    return consume(detail::SyncUpload{std::move(consumer)});
  } catch (...) {
    return failed_body_stream(std::current_exception());
  }
}

Task<ErrorInfo> RequestBodyStream::discard() {
  try {
#ifdef __cpp_rtti
    if (auto *source = dynamic_cast<detail::ServerBodySource *>(source_.get()))
      return source->consume_sync({});
#endif
    return consume([](std::string_view) { return detail::CompletedWrite::success(); });
  } catch (...) {
    return failed_body_stream(std::current_exception());
  }
}

Task<Result<StoredBody>>
RequestBodyStream::save_to_file(std::filesystem::path path) {
  std::ofstream output;
  co_await detail::run_file_io([&] {
    output.open(path, std::ios::binary | std::ios::trunc);
  });
  if (!output)
    co_return ErrorInfo{Error::write, "Unable to open request body file"};
  std::uint64_t size = 0;
  bool write_failed = false;
  ErrorInfo error;
  std::exception_ptr exception;
  try {
    error = co_await consume(
      [&](std::string_view data) -> Task<bool> {
        co_await detail::run_file_io([&] {
          output.write(data.data(), static_cast<std::streamsize>(data.size()));
        });
        if (!output) {
          write_failed = true;
          co_return false;
        }
        size += data.size();
        co_return true;
      });
  } catch (...) {
    exception = std::current_exception();
  }
  co_await detail::run_file_io([&] {
    output.close(); // close flushes and reports errors, too.
    if (!output) write_failed = true;
  });
  if (exception) std::rethrow_exception(exception);
  if (write_failed)
    co_return ErrorInfo{Error::write, "Unable to write request body file"};
  if (error) co_return error;
  co_return StoredBody{std::move(path), size};
}

Task<Result<StoredBody>>
RequestBodyStream::save_to_temp(std::filesystem::path directory) {
  std::error_code filesystem_error;
  if (directory.empty()) {
    co_await detail::run_file_io([&] {
      directory = std::filesystem::temp_directory_path(filesystem_error);
    });
  }
  if (filesystem_error)
    co_return ErrorInfo{Error::write,
                        "Unable to locate the temporary directory"};
  std::filesystem::path owner;
  co_await detail::run_file_io([&] {
    for (unsigned attempt = 0; attempt != 100; ++attempt) {
      owner = directory / ("chhttp-upload-" + detail::random_boundary());
      filesystem_error.clear();
      if (std::filesystem::create_directory(owner, filesystem_error)) break;
      owner.clear();
      if (filesystem_error) break;
    }
  });
  if (owner.empty())
    co_return ErrorInfo{Error::write,
                        "Unable to create a temporary upload directory"};
  Result<StoredBody> stored{ErrorInfo{Error::write, "Temporary upload did not complete"}};
  std::exception_ptr exception;
  try {
    stored = co_await save_to_file(owner / "body.bin");
  } catch (...) {
    exception = std::current_exception();
  }
  if (!stored || exception) {
    co_await detail::run_file_io([&] {
      std::filesystem::remove_all(owner, filesystem_error);
    });
    if (exception) std::rethrow_exception(exception);
    co_return stored.error();
  }
  co_return stored;
}

void RequestBodyStream::cancel() noexcept {
  if (source_) source_->cancel();
}

std::optional<std::uint64_t>
RequestBodyStream::content_length() const noexcept {
  return source_ ? source_->content_length() : std::nullopt;
}

std::uint64_t RequestBodyStream::received() const noexcept {
  return source_ ? source_->received() : 0;
}

bool RequestBodyStream::consumed() const noexcept {
  return source_ && source_->consumed();
}

bool RequestBodyStream::complete() const noexcept {
  return source_ && source_->complete();
}

namespace detail {

// A part belongs to the parser until the part-end event takes ownership.
// The begin callback can see it even when both events share one batch.
using MultipartDelivery = std::variant<const MultipartPart *, std::unique_ptr<MultipartPart>,
                                       std::string_view, std::string>;

template <bool Streaming>
class MultipartDecoder {
public:
  using Event = std::conditional_t<Streaming, MultipartDelivery, MultipartEvent>;
  enum class State { first_boundary, headers, body, boundary_suffix, complete };

  MultipartDecoder(std::string content_type, MultipartParserOptions parser_options,
                   const MultipartCallbacks *callbacks = nullptr)
      : options(parser_options),
        keep_parts(!callbacks || callbacks->on_part_begin || callbacks->on_part_end),
        keep_data(!callbacks || callbacks->on_part_data) {
    auto parsed = detail::multipart_boundary_parameter(content_type);
    if (!parsed) {
      error = parsed.error();
      return;
    }
    if (!detail::valid_multipart_boundary(*parsed)) {
      error = {Error::multipart, "Invalid multipart boundary"};
      return;
    }
    delimiter = "\r\n--" + *parsed;
  }

  // A delimiter may be split at any byte, including the first CR.
  // The validated boundary cannot itself contain a CR.
  std::size_t boundary_suffix(std::string_view bytes) const {
    const auto tail = bytes.substr(bytes.size() - std::min(bytes.size(), delimiter.size() - 1));
    const auto last = tail.rfind('\r');
    if (last == std::string_view::npos) return 0;
    return delimiter.starts_with(tail.substr(last)) ? tail.size() - last : 0;
  }

  Result<std::vector<Event>> feed(std::string_view input) {
    if (error) return error;
    std::vector<Event> events;
    // The public parser returns owned events. During an awaited consume,
    // slices of the input remain valid until dispatch has finished.
    while (!input.empty() && state != State::complete) {
      const auto count = std::min<std::size_t>(input.size(), 64 * 1024);
      auto bytes = input.substr(0, count);
      input.remove_prefix(count);
      const auto prefix = buffer.view();
      // In the body, a prefix without CR cannot start a delimiter across the
      // join. Emit it with the incoming payload and search the borrowed span.
      if (prefix.empty() || (state == State::body && count >= 512 &&
                             prefix.find('\r') == std::string_view::npos)) {
        if (auto failed = parse_available(bytes, events, prefix, true)) return failed;
        buffer.clear();
        if (!bytes.empty()) buffer.append_view(bytes);
      } else {
        buffer.append_view(bytes);
        bytes = buffer.view();
        const auto size = bytes.size();
        if (auto failed = parse_available(bytes, events, {}, false)) return failed;
        buffer.consume(size - bytes.size());
      }
    }
    return events;
  }

  ErrorInfo parse_available(std::string_view &bytes,
                            std::vector<Event> &events,
                            std::string_view body_prefix, bool borrowed) {
    for (;;) {
      if (state == State::first_boundary) {
        const auto first_marker = std::string_view(delimiter).substr(2);
        auto position = bytes.find(first_marker, search_from);
        while (position != std::string_view::npos && position != 0 &&
               (position < 2 || bytes.substr(position - 2, 2) != "\r\n"))
          position = bytes.find(first_marker, position + 1);
        if (position == std::string_view::npos) {
          const auto keep = first_marker.size() + 2;
          if (bytes.size() > options.max_header_size &&
              bytes.size() - options.max_header_size > keep)
            return fail("Multipart preamble exceeds configured limit");
          search_from = bytes.size() >= first_marker.size()
                            ? bytes.size() - first_marker.size() + 1 : 0;
          break;
        }
        if (position > options.max_header_size)
          return fail("Multipart preamble exceeds configured limit");
        const auto suffix = position + first_marker.size();
        if (bytes.size() < suffix + 2) {
          search_from = position;
          break;
        }
        const auto ending = bytes.substr(suffix, 2);
        if (ending != "\r\n" && ending != "--") {
          // Keep the original preamble origin for both line-start validation
          // and its cumulative size limit, even across false candidates.
          search_from = position + 1;
          continue;
        }
        bytes.remove_prefix(suffix);
        search_from = 0;
        state = State::boundary_suffix;
      } else if (state == State::boundary_suffix) {
        if (bytes.size() < 2) break;
        if (bytes.starts_with("--")) {
          bytes.remove_prefix(2);
          state = State::complete;
        } else if (bytes.starts_with("\r\n")) {
          bytes.remove_prefix(2);
          state = State::headers;
        } else {
          return fail("Malformed multipart delimiter suffix");
        }
      } else if (state == State::headers) {
        const auto end = bytes.find("\r\n\r\n", search_from);
        if (end == std::string_view::npos) {
          if (bytes.size() > options.max_header_size &&
              bytes.size() - options.max_header_size > 3)
            return fail("Multipart part headers exceed configured limit");
          search_from = bytes.size() > 3 ? bytes.size() - 3 : 0;
          break;
        }
        if (end > options.max_header_size)
          return fail("Multipart part headers exceed configured limit");
        MultipartPart part;
        auto *metadata = (!Streaming || keep_parts) ? &part : nullptr;
        if (auto failure = detail::parse_multipart_head(bytes.substr(0, end), metadata))
          return fail(std::move(failure.message));
        if (part_count >= options.max_parts)
          return fail("Too many multipart parts");
        current_size = 0;
        bytes.remove_prefix(end + 4);
        if ((!Streaming || keep_data || keep_parts) &&
            events.empty() && bytes.size() >= delimiter.size() + 2) {
          const bool all = !Streaming || (keep_parts && keep_data);
          const auto hint = detail::multipart_reserve_hint(
              bytes, delimiter, options.max_parts - part_count, all);
          events.reserve(!all && keep_parts ? 2 * hint : hint);
        }
        if constexpr (Streaming) {
          if (keep_parts) {
            current = std::make_unique<MultipartPart>(std::move(part));
            events.emplace_back(current.get());
          }
        } else {
          current = std::move(part);
          events.push_back({MultipartEventType::part_begin, part_count, current, {}});
        }
        ++part_count;
        search_from = 0;
        state = State::body;
      } else if (state == State::body) {
        const auto emit = [&](std::size_t count) {
          if (!emit_data(events, body_prefix, bytes.substr(0, count), borrowed)) return false;
          body_prefix = {};
          return true;
        };
        const auto position = detail::find_multipart_delimiter(bytes, delimiter);
        if (position != std::string_view::npos) {
          const auto suffix = position + delimiter.size();
          if (bytes.size() < suffix + 2) {
            if (!emit(position)) return error;
            bytes.remove_prefix(position);
            break;
          }
          const auto ending = bytes.substr(suffix, 2);
          if (ending != "\r\n" && ending != "--") {
            if (!emit(position + 2)) return error;
            bytes.remove_prefix(position + 2);
            continue;
          }
          if (!emit(position)) return error;
          if constexpr (Streaming) {
            if (current) events.emplace_back(std::move(current));
          } else {
            auto &event = events.emplace_back();
            event.type = MultipartEventType::part_end;
            event.part_index = part_count - 1;
            event.part = std::move(current);
          }
          bytes.remove_prefix(suffix);
          state = State::boundary_suffix;
        } else {
          std::size_t keep = delimiter.size() + 1;
          if constexpr (Streaming) keep = boundary_suffix(bytes);
          if (bytes.size() <= keep) break;
          const auto count = bytes.size() - keep;
          if (!emit(count)) return error;
          bytes.remove_prefix(count);
          break;
        }
      } else {
        bytes = {};
        break;
      }
    }
    return {};
  }

  Result<std::vector<Event>> finish() {
    auto events = feed({});
    if (!events) return events;
    if (state != State::complete)
      return fail("Multipart body has no complete closing delimiter");
    return events;
  }

  ErrorInfo fail(std::string message) {
    error = ErrorInfo{Error::multipart, std::move(message)};
    buffer.clear();
    return error;
  }

  bool account(std::size_t count) {
    if (count > options.max_part_size ||
        current_size > options.max_part_size - count) {
      error = {Error::body_too_large,
               "Multipart part exceeds configured limit"};
      return false;
    }
    if (count > options.max_total_size ||
        total_size > options.max_total_size - count) {
      error = {Error::body_too_large,
               "Multipart data exceeds configured limit"};
      return false;
    }
    current_size += count;
    total_size += count;
    return true;
  }

  bool emit_data(std::vector<Event> &events, std::string_view prefix,
                 std::string_view bytes, bool borrowed) {
    const auto count = prefix.size() + bytes.size();
    if (count == 0) return true;
    if (!account(count)) return false;
    if constexpr (Streaming) {
      if (!keep_data) return true;
      // Only slices of the current feed survive while dispatch is suspended.
      // The look-behind buffer can be compacted before dispatch begins.
      if (borrowed && prefix.empty()) {
        events.emplace_back(bytes);
        return true;
      }
    }
    auto data = prefix.empty() ? std::string(bytes) : std::string{};
    if (!prefix.empty()) {
      data.reserve(count);
      data.append(prefix);
      data.append(bytes);
    }
    if constexpr (Streaming) {
      events.emplace_back(std::move(data));
    } else {
      auto &event = events.emplace_back();
      event.part_index = part_count - 1;
      event.data = std::move(data);
    }
    return true;
  }

  MultipartParserOptions options;
  ErrorInfo error;
  State state{State::first_boundary};
  bool keep_parts;
  bool keep_data;
  std::string delimiter;
  detail::ReadBuffer buffer;
  std::size_t search_from{0};
  std::conditional_t<Streaming, std::unique_ptr<MultipartPart>, MultipartPart> current;
  std::size_t part_count{0};
  std::uint64_t current_size{0};
  std::uint64_t total_size{0};
};

} // namespace detail

class MultipartParser::Impl final : public detail::MultipartDecoder<false> {
public:
  using MultipartDecoder<false>::MultipartDecoder;
};

MultipartParser::MultipartParser(std::string content_type,
                                 MultipartParserOptions options)
    : impl_(std::make_unique<Impl>(std::move(content_type), options)) {}
MultipartParser::~MultipartParser() = default;
MultipartParser::MultipartParser(MultipartParser &&) noexcept = default;
MultipartParser &MultipartParser::operator=(MultipartParser &&) noexcept =
    default;

Result<std::vector<MultipartEvent>> MultipartParser::feed(std::string_view data) {
  return impl_->feed(data);
}

Result<std::vector<MultipartEvent>> MultipartParser::finish() {
  return impl_->finish();
}

bool MultipartParser::complete() const noexcept {
  return impl_->state == Impl::State::complete && !impl_->error;
}

Task<ErrorInfo> consume_multipart(RequestBodyStream &body,
                                  std::string content_type,
                                  MultipartCallbacks callbacks,
                                  MultipartParserOptions options) {
  using Decoder = detail::MultipartDecoder<true>;
  Decoder parser(std::move(content_type), options, &callbacks);
  ErrorInfo parser_error;
  auto dispatch = [&](Result<std::vector<Decoder::Event>> events) -> Task<bool> {
    if (!events) {
      parser_error = events.error();
      co_return false;
    }
    for (auto &event : *events) {
      bool accepted = true;
      if (auto *begin = std::get_if<const MultipartPart *>(&event)) {
        if (callbacks.on_part_begin) accepted = co_await callbacks.on_part_begin(**begin);
      } else if (auto *end = std::get_if<std::unique_ptr<MultipartPart>>(&event)) {
        if (callbacks.on_part_end) accepted = co_await callbacks.on_part_end(**end);
      } else if (callbacks.on_part_data) {
        auto *view = std::get_if<std::string_view>(&event);
        accepted = co_await callbacks.on_part_data(view ? *view : std::get<std::string>(event));
      }
      if (!accepted) co_return false;
    }
    co_return true;
  };
  auto consume = [&](std::string_view data) -> Task<bool> {
    // Forward a complete interior range directly. The request stream
    // keeps it alive until the awaited data callback finishes.
    if (parser.state == Decoder::State::body && parser.buffer.empty() &&
        !data.empty() && data.size() <= 64 * 1024 && !parser.error && parser.boundary_suffix(data) == 0 &&
        detail::find_multipart_delimiter(data, parser.delimiter) == std::string_view::npos) {
      if (!parser.account(data.size())) {
        parser_error = parser.error;
        return failed_callback();
      }
      try {
        return callbacks.on_part_data ? callbacks.on_part_data(data)
                                      : detail::CompletedWrite::success();
      } catch (...) {
        return failed_callback(std::current_exception());
      }
    }
    auto events = parser.feed(data);
    if (events && events->empty()) return detail::CompletedWrite::success();
    return dispatch(std::move(events));
  };
  auto consumed = co_await body.consume(consume);
  if (parser_error) co_return parser_error;
  if (consumed) co_return consumed;
  auto final_events = parser.finish();
  if (!final_events) co_return final_events.error();
  if (!final_events->empty() && !co_await dispatch(std::move(final_events)))
    co_return ErrorInfo{Error::cancelled,
                        "Multipart consumer cancelled the transfer"};
  co_return ErrorInfo{};
}

class MultipartWriter::Impl {
public:
  struct Part {
    MultipartPart metadata;
    StreamHandler producer;
    std::optional<std::uint64_t> size;
  };

  std::string boundary;
  std::vector<Part> parts;
};

MultipartWriter::MultipartWriter(std::string boundary)
    : impl_(std::make_shared<Impl>()) {
  if (!detail::valid_multipart_boundary(boundary))
    boundary = detail::random_boundary();
  impl_->boundary = std::move(boundary);
}

MultipartWriter &MultipartWriter::add_field(std::string name, std::string value,
                                            std::string content_type) {
  Impl::Part part;
  part.metadata.name = std::move(name);
  part.metadata.content_type = std::move(content_type);
  validate_part_metadata(part.metadata);
  part.size = value.size();
  part.metadata.content = std::move(value);
  impl_->parts.push_back(std::move(part));
  return *this;
}

MultipartWriter &MultipartWriter::add_file(std::string name,
                                           std::filesystem::path path,
                                           std::string content_type,
                                           std::string filename) {
  return add_file_slice(std::move(name), std::move(path), {},
                        std::move(content_type), std::move(filename));
}

MultipartWriter &MultipartWriter::add_file_slice(std::string name,
                                                 std::filesystem::path path,
                                                 FileBodyOptions options,
                                                 std::string content_type,
                                                 std::string filename) {
  auto size = validate_file_slice(path, options);
  if (!size)
    throw std::invalid_argument(size.error().message);
  if (content_type.empty())
    content_type = mime_type(path);
  if (filename.empty())
    filename = path.filename().string();
  return add_stream(
      std::move(name), std::move(filename), std::move(content_type),
      make_file_producer(std::move(path), options.offset, *size), *size);
}

MultipartWriter &MultipartWriter::add_stream(std::string name,
                                             std::string filename,
                                             std::string content_type,
                                             StreamHandler producer,
                                             std::optional<std::uint64_t> size,
                                             Headers headers) {
  if (!producer)
    throw std::invalid_argument("Multipart producer is empty");
  Impl::Part part;
  part.metadata.name = std::move(name);
  part.metadata.filename = std::move(filename);
  part.metadata.content_type = std::move(content_type);
  part.metadata.headers = std::move(headers);
  validate_part_metadata(part.metadata);
  part.producer = std::move(producer);
  part.size = size;
  impl_->parts.push_back(std::move(part));
  return *this;
}

std::string MultipartWriter::content_type() const {
  return "multipart/form-data; boundary=" + impl_->boundary;
}

std::optional<std::uint64_t> MultipartWriter::content_length() const {
  std::uint64_t total = 0;
  const auto add = [&](std::uint64_t value) {
    if (value > std::numeric_limits<std::uint64_t>::max() - total) return false;
    total += value;
    return true;
  };
  for (const auto &part : impl_->parts) {
    if (!part.size) return std::nullopt;
    if (!add(detail::multipart_head_size(impl_->boundary.size(), part.metadata)) ||
        !add(*part.size) || !add(2))
      return std::nullopt;
  }
  if (!add(impl_->boundary.size() + 6)) return std::nullopt;
  return total;
}

Task<void> MultipartWriter::write(StreamWriter &writer) const {
  std::string head;
  for (const auto &part : impl_->parts) {
    detail::format_multipart_head(head, impl_->boundary, part.metadata);
    if (!co_await writer.write(head)) co_return;
    if (head.capacity() > 64 * 1024) std::string{}.swap(head);
    if (part.producer) {
      co_await part.producer(writer);
      if (!writer.open()) co_return;
    } else if (!part.metadata.content.empty() &&
               !co_await writer.write(part.metadata.content)) {
      co_return;
    }
    if (!co_await writer.write("\r\n")) co_return;
  }
  head.assign("--").append(impl_->boundary).append("--\r\n");
  co_await writer.write(head);
}

void MultipartWriter::apply(Request &request) const {
  request.headers.set("Content-Type", content_type());
  auto self = *this;
  request.set_stream_body(
      [self = std::move(self)](StreamWriter &writer) { return self.write(writer); },
      content_length());
}

std::string Base64Encoder::update(std::span<const std::byte> data) {
  if (finished_) throw std::logic_error("Base64 encoder is already finished");
  const auto encode_one = [](const std::byte *bytes) {
    char encoded[4];
    detail::base64_encode_triple(reinterpret_cast<const char *>(bytes), encoded);
    return std::string(encoded, sizeof(encoded));
  };
  if (data.size() == 1) {
    if (pending_size_ < 2) {
      pending_[pending_size_++] = data.front();
      return {};
    }
    const std::byte triple[]{pending_[0], pending_[1], data.front()};
    pending_size_ = 0;
    return encode_one(triple);
  }
  if (data.size() == 3 && pending_size_ == 0)
    return encode_one(data.data());
  const auto groups = data.size() / 3 + (data.size() % 3 + pending_size_) / 3;
  if (groups == 0) {
    // Single bytes were handled above. Only an empty span or a pair
    // with no carry can reach this point.
    if (!data.empty()) {
      pending_[0] = data[0];
      pending_[1] = data[1];
      pending_size_ = 2;
    }
    return {};
  }
  // Construct short results directly from one or two complete quartets.
  // Only the first triple can span two updates. Save the next carry after
  // reading the previous one, even when the input ends on a group boundary.
  if (groups == 1) {
    if (pending_size_ == 0) {
      pending_size_ = data.size() - 3;
      if (pending_size_ != 0) pending_[0] = data[3];
      if (pending_size_ == 2) pending_[1] = data[4];
      return encode_one(data.data());
    }
    const auto needed = 3 - pending_size_;
    const std::byte triple[]{pending_[0], needed == 2 ? data[0] : pending_[1],
                             data[needed - 1]};
    pending_size_ = data.size() - needed;
    if (pending_size_ != 0) pending_[0] = data[needed];
    if (pending_size_ == 2) pending_[1] = data[needed + 1];
    return encode_one(triple);
  }
  if (groups == 2) {
    char encoded[8];
    const auto needed = 3 - pending_size_;
    if (pending_size_ == 0) {
      detail::base64_encode_triple(reinterpret_cast<const char *>(data.data()), encoded);
    } else {
      const std::byte triple[]{pending_[0], needed == 2 ? data[0] : pending_[1],
                               data[needed - 1]};
      detail::base64_encode_triple(reinterpret_cast<const char *>(triple), encoded);
    }
    const auto *next = reinterpret_cast<const char *>(data.data() + needed);
    detail::base64_encode_triple(next, encoded + 4);
    const auto consumed = needed + 3;
    pending_size_ = data.size() - consumed;
    if (pending_size_ != 0) pending_[0] = data[consumed];
    if (pending_size_ == 2) pending_[1] = data[consumed + 1];
    return std::string(encoded, sizeof(encoded));
  }
  // An incomplete trailing triple produces a final quartet. On large
  // chunks allow it to be appended without growing the string again.
  std::string output = [&] {
    if (groups >= 64) {
      const auto limit = std::string{}.max_size() / 4;
      if (groups > limit)
        throw std::length_error("Base64 output exceeds the string size limit");
      if (groups < limit && data.size() + pending_size_ != groups * 3) {
        std::string result(groups * 4 + 4, '\0');
        result.resize(groups * 4);
        return result;
      }
    }
    return std::string(groups * 4, '\0');
  }();
  char *destination = output.data();
  if (pending_size_ != 0) {
    // At least one triple is available. Fill only its missing one or two
    // bytes before encoding the remaining contiguous input.
    const auto needed = 3 - pending_size_;
    const std::byte triple[]{pending_[0], needed == 2 ? data[0] : pending_[1],
                             data[needed - 1]};
    detail::base64_encode_triple(reinterpret_cast<const char *>(triple), destination);
    destination += 4;
    data = data.subspan(needed);
  }
  pending_size_ = data.size() % 3;
  const auto complete = data.size() - pending_size_;
#if defined(__aarch64__) && defined(__ARM_NEON)
  constexpr auto batch = detail::base64_batch_triples / 2;
#else
  constexpr auto batch = detail::base64_batch_triples;
#endif
  if (complete < 3 * batch) {
    const auto *bytes = reinterpret_cast<const char *>(data.data());
    for (std::size_t i = 0; i < complete; i += 3, destination += 4)
      detail::base64_encode_triple(bytes + i, destination);
  } else {
    detail::base64_encode_blocks(
        std::string_view(reinterpret_cast<const char *>(data.data()), complete), destination);
  }
  if (pending_size_ != 0) pending_[0] = data[complete];
  if (pending_size_ == 2) pending_[1] = data[complete + 1];
  return output;
}

std::string Base64Encoder::finish() {
  if (finished_) return {};
  finished_ = true;
  if (pending_size_ == 0) return {};
  const auto first = std::to_integer<unsigned>(pending_[0]);
  const auto second = pending_size_ == 2
                          ? std::to_integer<unsigned>(pending_[1])
                          : 0u;
  std::string output(4, '=');
  output[0] = detail::base64_alphabet[first >> 2];
  output[1] = detail::base64_alphabet[((first & 3) << 4) | (second >> 4)];
  if (pending_size_ == 2) output[2] = detail::base64_alphabet[(second & 15) << 2];
  pending_size_ = 0;
  return output;
}

void Base64Encoder::reset() noexcept {
  pending_size_ = 0;
  finished_ = false;
}

std::optional<std::uint64_t>
base64_encoded_size(std::uint64_t input_size) noexcept {
  constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
  if (input_size > maximum - 2) return std::nullopt;
  const auto groups = (input_size + 2) / 3;
  if (groups > maximum / 4) return std::nullopt;
  return groups * 4;
}

Task<bool> JsonStreamWriter::raw(std::string_view json) {
  if (base64_string_open_) return failed_callback();
  return writer_.write(json);
}

Task<bool> JsonStreamWriter::string(std::string_view value) {
  if (base64_string_open_) return failed_callback();
  static constexpr auto quote = [](StreamWriter &out) {
    if (!out.sink_) return failed_callback();
    return out.sink_->write("\"");
  };
  static constexpr auto block = [](StreamWriter &out, std::string_view &rest) {
    const auto bytes = rest.substr(0, 16 * 1024);
    rest.remove_prefix(bytes.size());
    if (auto *sink = detail::BorrowedStreamSink::get(out.sink_.get())) {
      const auto extra = json_escape_extra(bytes);
      if (!extra) return sink->write_view(bytes);
      return write_escaped(*sink, bytes, extra, false);
    }
    return out.write_owned(json_escape(bytes));
  };
  static constexpr auto resume = [](StreamWriter &out, std::string_view rest,
                                    Task<bool> pending) -> Task<bool> {
    if (!co_await std::move(pending)) co_return false;
    while (!rest.empty())
      if (!co_await block(out, rest)) co_return false;
    co_return co_await quote(out);
  };

  // The built-in sinks can frame a complete short string in one send.
  // Custom sinks and upload progress callbacks observe the original writes.
  try {
    if (value.size() <= detail::PreparedField::limit) {
      if (auto *sink = detail::BorrowedStreamSink::get(writer_.sink_.get())) {
        const auto limit = sink->joined_size_limit();
        if (value.size() + 2 <= limit) {
          const auto extra = json_escape_extra(value);
          if (value.size() + extra + 2 <= limit)
            return write_escaped(*sink, value, extra, true);
        }
      }
    }
    // The two literal quotes each fit in an owning string. A separate
    // write here is observable by custom sinks and progress handlers.
    auto pending = quote(writer_);
    for (;;) {
      if (!pending.ready()) return resume(writer_, value, std::move(pending));
      if (!pending.get()) return failed_callback();
      if (value.empty()) return quote(writer_);
      pending = block(writer_, value);
    }
  } catch (...) {
    return failed_callback(std::current_exception());
  }
}

Task<bool> JsonStreamWriter::begin_base64_string(std::string_view prefix) {
  if (base64_string_open_) return failed_callback();
  static constexpr auto start = [](JsonStreamWriter *writer,
                                   Task<bool> pending) -> Task<bool> {
    if (!co_await std::move(pending)) co_return false;
    writer->base64_string_open_ = true;
    co_return true;
  };
  base64_.reset();
  try {
    auto pending = writer_.write_owned(json_escape(prefix, true));
    if (!pending.ready()) return start(this, std::move(pending));
    if (!pending.get()) return failed_callback();
    base64_string_open_ = true;
    return detail::CompletedWrite::success();
  } catch (...) {
    return failed_callback(std::current_exception());
  }
}

Task<bool> JsonStreamWriter::base64(std::span<const std::byte> data) {
  if (!base64_string_open_) return failed_callback();
  try {
    auto encoded = base64_.update(data);
    if (encoded.empty()) return detail::CompletedWrite::success();
    return writer_.write_owned(std::move(encoded));
  } catch (...) {
    return failed_callback(std::current_exception());
  }
}

Task<bool> JsonStreamWriter::end_base64_string() {
  if (!base64_string_open_) return failed_callback();
  static constexpr auto finish = [](JsonStreamWriter *writer,
                                    Task<bool> pending) -> Task<bool> {
    if (!co_await std::move(pending)) co_return false;
    writer->base64_string_open_ = false;
    co_return co_await writer->writer_.write("\"");
  };
  try {
    auto tail = base64_.finish();
    if (!tail.empty()) {
      auto pending = writer_.write(tail);
      if (!pending.ready()) return finish(this, std::move(pending));
      if (!pending.get()) return failed_callback();
    }
    base64_string_open_ = false;
    return writer_.write("\"");
  } catch (...) {
    return failed_callback(std::current_exception());
  }
}

bool JsonStreamWriter::open() const noexcept { return writer_.open(); }

} // namespace chhttp
