export module mbytes:protocol;

import std;
import :span;

namespace mbytes {
// An empty chunk marks the logical end. A failed advance leaves the position
// intact.
export template <class C>
concept byte_cursor = requires(C &c, const C &input, std::size_t n) {
  { input.chunk() } -> std::same_as<byte_span>;
  { c.advance(n) } -> std::same_as<bool>;
};

// Copies must advance independently over the same stable payload.
export template <class C>
concept forward_byte_cursor = byte_cursor<C> && std::copyable<C>;

export template <class C>
concept sized_byte_cursor = byte_cursor<C> && requires(const C &input) {
  { input.remaining() } -> std::same_as<std::size_t>;
};

export template <class S>
concept byte_sink = requires(S &out, std::size_t n) {
  { out.writable_tail() } -> std::same_as<mutable_byte_span>;
  { out.commit(n) } -> std::same_as<bool>;
};

// A stream can consume its current chunk but may have no way to rewind.
export template <class C>
concept byte_input =
    byte_cursor<C> || requires(C &c, const C &input, std::size_t n) {
      { input.chunk() } -> std::same_as<byte_span>;
      { c.consume(n) } -> std::same_as<bool>;
    };

// Reserve contiguous space for one field. A short window stays uncommitted.
export template <byte_sink S>
[[nodiscard]] mutable_byte_span prepare(S &out, std::size_t minimum) {
  mutable_byte_span space;
  if constexpr (requires {
                  { out.prepare(minimum) } -> std::same_as<mutable_byte_span>;
                })
    space = out.prepare(minimum);
  else
    space = out.writable_tail();
  return space.size() >= minimum ? space : mutable_byte_span{};
}

struct project_bytes {
  template <byte_range R> byte_span operator()(R &&r) const {
    return mbytes::as_byte_span(std::forward<R>(r));
  }
};

// Capturing lambdas are copy-constructible but delete copy assignment.
// Wrap non-assignable projections so forward cursors remain std::copyable.
template <class F>
concept boxable = std::copy_constructible<F> && std::is_object_v<F>;

template <boxable F> class copyable_box {
  std::optional<F> value_;

public:
  constexpr copyable_box() noexcept(std::is_nothrow_default_constructible_v<F>)
    requires std::default_initializable<F>
      : value_(std::in_place) {}
  constexpr explicit copyable_box(F value) noexcept(
      std::is_nothrow_move_constructible_v<F>)
      : value_(std::move(value)) {}
  constexpr copyable_box(const copyable_box &) = default;
  constexpr copyable_box(copyable_box &&) = default;

  constexpr copyable_box &operator=(const copyable_box &other) noexcept(
      std::is_nothrow_copy_constructible_v<F>) {
    if (this != std::addressof(other)) {
      if (other.value_)
        value_.emplace(*other.value_);
      else
        value_.reset();
    }
    return *this;
  }

  constexpr copyable_box &operator=(copyable_box &&other) noexcept(
      std::is_nothrow_move_constructible_v<F>) {
    if (this != std::addressof(other)) {
      if (other.value_)
        value_.emplace(std::move(*other.value_));
      else
        value_.reset();
    }
    return *this;
  }

  constexpr const F &operator*() const noexcept { return *value_; }
};

template <boxable F>
  requires std::copyable<F>
class copyable_box<F> {
  [[no_unique_address]] F value_;

public:
  constexpr copyable_box()
    requires std::default_initializable<F>
  = default;
  constexpr explicit copyable_box(F value) noexcept(
      std::is_nothrow_move_constructible_v<F>)
      : value_(std::move(value)) {}
  constexpr const F &operator*() const noexcept { return value_; }
};

// Materialize the span before incrementing. Some iterators keep their current
// descriptor inside the iterator itself.
template <class I, class S, class F> class chunk_cursor {
  I next_;
  S end_;
  [[no_unique_address]] copyable_box<F> project_;
  byte_span part_;

  byte_span next_chunk(I &it) const {
    while (it != end_) {
      byte_span part = std::invoke(*project_, *it);
      ++it;
      if (!part.empty())
        return part;
    }
    return {};
  }

public:
  chunk_cursor(I first, S last, F project)
      : next_(std::move(first)), end_(std::move(last)),
        project_(std::move(project)), part_(next_chunk(next_)) {}

  byte_span chunk() const noexcept { return part_; }

  [[nodiscard]] bool advance(std::size_t n) {
    if (!n)
      return true;
    if (n < part_.size()) {
      part_ = part_.subspan(n);
      return true;
    }
    auto it = next_;
    auto part = part_;
    while (n && n >= part.size()) {
      if (part.empty())
        return false;
      n -= part.size();
      part = next_chunk(it);
    }
    next_ = std::move(it);
    part_ = part.subspan(n);
    return true;
  }
};

// An input iterator can overwrite its scratch buffer on increment. Keep the
// iterator at the current descriptor until the last byte has been consumed.
template <class I, class S, class F> class input_chunks {
  I current_;
  S end_;
  [[no_unique_address]] F project_;
  std::size_t offset_ = 0;

  void skip_empty() {
    while (current_ != end_ && chunk().empty())
      ++current_;
  }

public:
  input_chunks(I first, S last, F project)
      : current_(std::move(first)), end_(std::move(last)),
        project_(std::move(project)) {
    skip_empty();
  }
  input_chunks(input_chunks &&) = default;
  input_chunks(const input_chunks &) = delete;

  byte_span chunk() const {
    if (current_ == end_)
      return {};
    return std::invoke(project_, *current_).subspan(offset_);
  }

  [[nodiscard]] bool consume(std::size_t n) {
    const auto size = chunk().size();
    if (n > size)
      return false;
    if (n && n == size) {
      offset_ = 0;
      ++current_;
      skip_empty();
    } else {
      offset_ += n;
    }
    return true;
  }
};

template <byte_input C> void consume_chunk(C &input, std::size_t n) {
  if constexpr (byte_cursor<C>)
    (void)input.advance(n);
  else
    (void)input.consume(n);
}

export template <byte_input C>
[[nodiscard]] std::size_t skip_at_most(C &input, std::size_t n) {
  std::size_t skipped = 0;
  while (skipped < n) {
    auto step = std::min(input.chunk().size(), n - skipped);
    if (!step)
      break;
    mbytes::consume_chunk(input, step);
    skipped += step;
  }
  return skipped;
}

export template <byte_input C>
[[nodiscard]] std::size_t read_at_most(C &input, mutable_byte_span out) {
  std::size_t copied = 0;
  while (copied < out.size()) {
    auto part = input.chunk();
    if (part.empty())
      break;
    auto n = std::min(part.size(), out.size() - copied);
    std::memcpy(out.data() + copied, part.data(), n);
    mbytes::consume_chunk(input, n);
    copied += n;
  }
  return copied;
}

template <class T>
concept integer = std::unsigned_integral<T> && !std::same_as<T, bool>;

// Forward ranges provide stable payloads across copies and increments.
// Single-pass ranges only have to keep the current payload stable.
export template <std::ranges::input_range R, class F = project_bytes>
  requires std::ranges::borrowed_range<R> && std::is_object_v<F> &&
           (std::ranges::forward_range<R> ? std::copy_constructible<F>
                                          : std::move_constructible<F>) &&
           std::same_as<std::invoke_result_t<const F &,
                                             std::ranges::range_reference_t<R>>,
                        byte_span>
[[nodiscard]] auto from_chunks(R &&parts, F project = {}) {
  if constexpr (std::ranges::forward_range<R>)
    return chunk_cursor(std::ranges::begin(parts), std::ranges::end(parts),
                        std::move(project));
  else
    return input_chunks(std::ranges::begin(parts), std::ranges::end(parts),
                        std::move(project));
}

export template <forward_byte_cursor C>
class chunks_view : public std::ranges::view_interface<chunks_view<C>> {
  C start_;

  struct iterator {
    using iterator_concept = std::input_iterator_tag;
    using value_type = byte_span;
    using difference_type = std::ptrdiff_t;

    C pos;
    byte_span operator*() const { return pos.chunk(); }
    iterator &operator++() {
      (void)pos.advance(pos.chunk().size());
      return *this;
    }
    void operator++(int) { ++*this; }
    bool operator==(std::default_sentinel_t) const {
      return pos.chunk().empty();
    }
  };

public:
  explicit chunks_view(C start) : start_(std::move(start)) {}
  auto begin() const { return iterator{start_}; }
  auto end() const { return std::default_sentinel; }
};

export template <forward_byte_cursor C> [[nodiscard]] auto chunks(C input) {
  return chunks_view<C>(std::move(input));
}

// Consume accepted chunks and return the position of the first rejected one.
export template <byte_input C, class F>
  requires std::invocable<F &, const byte_span &> &&
           std::convertible_to<std::invoke_result_t<F &, const byte_span &>,
                               bool>
C for_each_chunk_while(C input, F &&accept) {
  for (;;) {
    const auto part = input.chunk();
    if (part.empty() || !std::invoke(accept, part))
      break;
    mbytes::consume_chunk(input, part.size());
  }
  return input;
}

export template <forward_byte_cursor C> class bytes_view {
  C start_;
  std::size_t left_;

  bytes_view(C first, std::size_t count)
      : start_(std::move(first)), left_(count) {}

public:
  static std::optional<bytes_view> take(C &input, std::size_t n) {
    auto first = input;
    if (!input.advance(n))
      return std::nullopt;
    return bytes_view(std::move(first), n);
  }

  std::size_t remaining() const noexcept { return left_; }
  byte_span chunk() const {
    if (!left_)
      return {};
    auto part = start_.chunk();
    return part.first(std::min(left_, part.size()));
  }
  [[nodiscard]] bool advance(std::size_t n) {
    if (n > left_)
      return false;
    if (n < left_ && !start_.advance(n))
      return false;
    left_ -= n;
    return true;
  }
  auto chunks() const { return mbytes::chunks(*this); }
};

export template <forward_byte_cursor C>
[[nodiscard]] auto take_prefix(C &input, std::size_t n) {
  return bytes_view<C>::take(input, n);
}

export template <class C>
  requires(sized_byte_cursor<C> || forward_byte_cursor<C>)
[[nodiscard]] bool can_advance(const C &input, std::size_t n) {
  if constexpr (sized_byte_cursor<C>)
    return n <= input.remaining();
  else {
    if (n <= input.chunk().size())
      return true;
    auto probe = input;
    return probe.advance(n);
  }
}

// Check availability before writing the destination. For unsized input, stop
// probing once the requested prefix fits.
export template <forward_byte_cursor C>
[[nodiscard]] bool read_exact(C &input, mutable_byte_span out) {
  if (out.empty())
    return true;
  auto part = input.chunk();
  if (out.size() <= part.size()) {
    std::memcpy(out.data(), part.data(), out.size());
    return input.advance(out.size());
  }
  return mbytes::can_advance(input, out.size()) &&
         mbytes::read_at_most(input, out) == out.size();
}

// A non-owning, single-position handle for non-template parser interfaces.
export class reader_ref {
  struct operations {
    byte_span (*chunk)(const void *);
    bool (*advance)(void *, std::size_t);
    bool (*read)(void *, mutable_byte_span);
  };
  template <class C>
  static constexpr operations table{
      [](const void *p) { return static_cast<const C *>(p)->chunk(); },
      [](void *p, std::size_t n) { return static_cast<C *>(p)->advance(n); },
      [](void *p, mutable_byte_span out) {
        return mbytes::read_exact(*static_cast<C *>(p), out);
      }};
  void *state_;
  const operations *ops_;

public:
  template <class C>
    requires(!std::same_as<C, reader_ref> && forward_byte_cursor<C>)
  explicit reader_ref(C &c) noexcept
      : state_(std::addressof(c)), ops_(&table<C>) {}
  reader_ref(const reader_ref &) = delete;
  reader_ref(reader_ref &&) = default;

  byte_span chunk() const { return ops_->chunk(state_); }
  [[nodiscard]] bool advance(std::size_t n) { return ops_->advance(state_, n); }
  [[nodiscard]] bool read_exact(mutable_byte_span out) {
    return ops_->read(state_, out);
  }
};

export [[nodiscard]] inline bool read_exact(reader_ref &input,
                                            mutable_byte_span out) {
  return input.read_exact(out);
}

// Borrow the sink and dispatch only the operations used by the encoder.
export class writer_ref {
  struct operations {
    mutable_byte_span (*tail)(void *);
    mutable_byte_span (*prepare)(void *, std::size_t);
    bool (*commit)(void *, std::size_t);
  };
  template <class S>
  static constexpr operations table{
      [](void *p) { return static_cast<S *>(p)->writable_tail(); },
      [](void *p, std::size_t n) {
        return mbytes::prepare(*static_cast<S *>(p), n);
      },
      [](void *p, std::size_t n) { return static_cast<S *>(p)->commit(n); }};
  void *state_;
  const operations *ops_;

public:
  template <class S>
    requires(!std::same_as<S, writer_ref> && !std::is_const_v<S> &&
             byte_sink<S>)
  explicit writer_ref(S &s) noexcept
      : state_(std::addressof(s)), ops_(&table<S>) {}
  writer_ref(const writer_ref &) = delete;
  writer_ref(writer_ref &&) = default;

  [[nodiscard]] mutable_byte_span writable_tail() { return ops_->tail(state_); }
  [[nodiscard]] mutable_byte_span prepare(std::size_t minimum) {
    return ops_->prepare(state_, minimum);
  }
  [[nodiscard]] bool commit(std::size_t n) { return ops_->commit(state_, n); }
};

export template <byte_input C, byte_sink S>
std::size_t copy_to(C &input, S &output) {
  std::size_t copied = 0;
  for (;;) {
    auto part = input.chunk();
    if (part.empty())
      break;
    auto dst = mbytes::prepare(output, 1);
    auto n = std::min({part.size(), dst.size(),
                       std::numeric_limits<std::size_t>::max() - copied});
    if (!n)
      break;
    std::memcpy(dst.data(), part.data(), n);
    if (!output.commit(n))
      break;
    mbytes::consume_chunk(input, n);
    copied += n;
  }
  return copied;
}

export template <byte_sink S>
[[nodiscard]] std::size_t write_at_most(S &output, byte_span in) {
  std::array parts{in};
  auto input = mbytes::from_chunks(parts);
  return mbytes::copy_to(input, output);
}

export template <forward_byte_cursor A, forward_byte_cursor B>
[[nodiscard]] std::strong_ordering compare(A a, B b) {
  while (!a.chunk().empty() && !b.chunk().empty()) {
    auto x = a.chunk(), y = b.chunk();
    auto n = std::min(x.size(), y.size());
    if (int d = std::memcmp(x.data(), y.data(), n))
      return d <=> 0;
    (void)a.advance(n);
    (void)b.advance(n);
  }
  return a.chunk().size() <=> b.chunk().size();
}

// On uniform-endian hosts the same byte swap handles both directions.
template <integer T, bool Little, bool Encode> T wire_order(T value) {
  if constexpr (sizeof(T) == 1 ||
                std::endian::native ==
                    (Little ? std::endian::little : std::endian::big))
    return value;
  else {
    auto bytes = std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
    if constexpr (std::endian::native == std::endian::little ||
                  std::endian::native == std::endian::big) {
      std::reverse(bytes.begin(), bytes.end());
    } else {
      T result = 0;
      for (std::size_t i = 0; i < bytes.size(); ++i) {
        auto shift = 8 * (Little ? i : bytes.size() - i - 1);
        if constexpr (Encode)
          bytes[i] = static_cast<std::byte>((value >> shift) & 0xffu);
        else
          result |= static_cast<T>(std::to_integer<T>(bytes[i]) << shift);
      }
      if constexpr (!Encode)
        return result;
    }
    return std::bit_cast<T>(bytes);
  }
}

template <integer T, bool Little, class C>
std::optional<T> read_integer(C &input) {
  T value;
  if (!mbytes::read_exact(input, std::as_writable_bytes(std::span{&value, 1})))
    return std::nullopt;
  return wire_order<T, Little, false>(value);
}

export template <integer T, class C>
  requires(forward_byte_cursor<C> || std::same_as<C, reader_ref>)
[[nodiscard]] std::optional<T> read_be(C &input) {
  return mbytes::read_integer<T, false>(input);
}

export template <integer T, class C>
  requires(forward_byte_cursor<C> || std::same_as<C, reader_ref>)
[[nodiscard]] std::optional<T> read_le(C &input) {
  return mbytes::read_integer<T, true>(input);
}

export template <byte_sink S>
[[nodiscard]] bool write_exact(S &output, byte_span in) {
  if (in.empty())
    return true;
  auto dst = mbytes::prepare(output, in.size());
  if (dst.empty())
    return false;
  std::memcpy(dst.data(), in.data(), in.size());
  return output.commit(in.size());
}

template <integer T, bool Little, byte_sink S>
bool write_integer(S &output, T value) {
  auto encoded = wire_order<T, Little, true>(value);
  return mbytes::write_exact(output, std::as_bytes(std::span{&encoded, 1}));
}

export template <integer T, byte_sink S>
[[nodiscard]] bool write_be(S &output, T value) {
  return mbytes::write_integer<T, false>(output, value);
}

export template <integer T, byte_sink S>
[[nodiscard]] bool write_le(S &output, T value) {
  return mbytes::write_integer<T, true>(output, value);
}
} // namespace mbytes
