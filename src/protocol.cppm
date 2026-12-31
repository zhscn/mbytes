module;

#include <algorithm>
#include <array>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <type_traits>
#include <utility>

export module mbytes:protocol;

export namespace mbytes {
using byte_span = std::span<const std::byte>;
using mutable_byte_span = std::span<std::byte>;

// An empty chunk marks the logical end. A failed advance leaves the position
// intact.
template <class C>
concept byte_cursor = requires(C &c, const C &input, std::size_t n) {
  { input.chunk() } -> std::same_as<byte_span>;
  { c.advance(n) } -> std::same_as<bool>;
};

// Copies must advance independently over the same stable payload.
template <class C>
concept forward_byte_cursor = byte_cursor<C> && std::copyable<C>;

template <class C>
concept sized_byte_cursor = byte_cursor<C> && requires(const C &input) {
  { input.remaining() } -> std::same_as<std::size_t>;
};

template <class S>
concept byte_sink = requires(S &out, std::size_t n) {
  { out.writable_tail() } -> std::same_as<mutable_byte_span>;
  { out.commit(n) } -> std::same_as<bool>;
};

template <class R>
concept byte_range =
    std::ranges::contiguous_range<R> && std::ranges::sized_range<R> &&
    std::ranges::borrowed_range<R> &&
    !std::is_volatile_v<
        std::remove_reference_t<std::ranges::range_reference_t<R>>> &&
    (std::same_as<std::ranges::range_value_t<R>, std::byte> ||
     std::same_as<std::ranges::range_value_t<R>, char> ||
     std::same_as<std::ranges::range_value_t<R>, unsigned char> ||
     std::same_as<std::ranges::range_value_t<R>, signed char> ||
     std::same_as<std::ranges::range_value_t<R>, char8_t>);

template <byte_range R> [[nodiscard]] byte_span as_byte_span(R &&data) {
  return std::as_bytes(std::span{data});
}
} // namespace mbytes

namespace mbytes::detail {
struct project_bytes {
  template <byte_range R> byte_span operator()(R &&r) const {
    return as_byte_span(std::forward<R>(r));
  }
};

// Materialize the span before incrementing. Some iterators keep their current
// descriptor inside the iterator itself.
template <class I, class S, class F> class chunk_cursor {
  I next_;
  S end_;
  [[no_unique_address]] F project_;
  byte_span part_;

  byte_span next_chunk(I &it) const {
    while (it != end_) {
      byte_span part = std::invoke(project_, *it);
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

template <class T>
concept integer = std::unsigned_integral<T> && !std::same_as<T, bool>;
} // namespace mbytes::detail

export namespace mbytes {
// The projection must refer to storage that survives iterator movement and
// cursor copies. Requiring a span result rejects accidental owning temporaries.
template <std::ranges::forward_range R, class F = detail::project_bytes>
  requires std::ranges::borrowed_range<R> && std::copyable<F> &&
           std::same_as<std::invoke_result_t<const F &,
                                             std::ranges::range_reference_t<R>>,
                        byte_span>
[[nodiscard]] auto from_chunks(R &&parts, F project = {}) {
  return detail::chunk_cursor(std::ranges::begin(parts),
                              std::ranges::end(parts), std::move(project));
}

template <forward_byte_cursor C>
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

template <forward_byte_cursor C> [[nodiscard]] auto chunks(C input) {
  return chunks_view<C>(std::move(input));
}

// Consume accepted chunks and return the position of the first rejected one.
template <forward_byte_cursor C, class F>
  requires std::invocable<F &, const byte_span &> &&
           std::convertible_to<std::invoke_result_t<F &, const byte_span &>,
                               bool>
C for_each_chunk_while(C input, F &&accept) {
  while (!input.chunk().empty()) {
    const auto part = input.chunk();
    if (!std::invoke(accept, part))
      break;
    (void)input.advance(part.size());
  }
  return input;
}

template <forward_byte_cursor C> class bytes_view {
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

template <forward_byte_cursor C>
[[nodiscard]] auto take_prefix(C &input, std::size_t n) {
  return bytes_view<C>::take(input, n);
}

// Check availability before writing the destination. For unsized input, stop
// probing once the requested prefix fits.
template <forward_byte_cursor C>
[[nodiscard]] bool read_exact(C &input, mutable_byte_span out) {
  if constexpr (sized_byte_cursor<C>) {
    if (out.size() > input.remaining())
      return false;
  } else if (out.size() > input.chunk().size()) {
    auto probe = input;
    if (!probe.advance(out.size()))
      return false;
  }
  while (!out.empty()) {
    auto part = input.chunk();
    auto n = std::min(part.size(), out.size());
    std::memcpy(out.data(), part.data(), n);
    out = out.subspan(n);
    (void)input.advance(n);
  }
  return true;
}

// A non-owning, single-position handle for non-template parser interfaces.
class reader_ref {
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

[[nodiscard]] inline bool read_exact(reader_ref &input, mutable_byte_span out) {
  return input.read_exact(out);
}

template <byte_cursor C, byte_sink S> std::size_t copy_to(C &input, S &output) {
  std::size_t copied = 0;
  while (!input.chunk().empty()) {
    auto dst = output.writable_tail();
    if (dst.empty())
      break;
    auto part = input.chunk();
    auto n = std::min({part.size(), dst.size(),
                       std::numeric_limits<std::size_t>::max() - copied});
    if (!n)
      break;
    std::memcpy(dst.data(), part.data(), n);
    if (!output.commit(n))
      break;
    (void)input.advance(n);
    copied += n;
  }
  return copied;
}

template <forward_byte_cursor A, forward_byte_cursor B>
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
} // namespace mbytes

namespace mbytes::detail {
template <integer T, bool Little, class C>
std::optional<T> read_integer(C &input) {
  std::array<std::byte, sizeof(T)> buf;
  if (!mbytes::read_exact(input, buf))
    return std::nullopt;
  T result = 0;
  for (std::size_t i = 0; i < buf.size(); ++i) {
    auto shift = 8 * (Little ? i : buf.size() - i - 1);
    result |= static_cast<T>(std::to_integer<T>(buf[i]) << shift);
  }
  return result;
}
} // namespace mbytes::detail

export namespace mbytes {
template <detail::integer T, class C>
  requires(forward_byte_cursor<C> || std::same_as<C, reader_ref>)
[[nodiscard]] std::optional<T> read_be(C &input) {
  return detail::read_integer<T, false>(input);
}

template <detail::integer T, class C>
  requires(forward_byte_cursor<C> || std::same_as<C, reader_ref>)
[[nodiscard]] std::optional<T> read_le(C &input) {
  return detail::read_integer<T, true>(input);
}
} // namespace mbytes
