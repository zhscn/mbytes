export module mbytes:chain;

import std;
import :span;
import :buffer;
import :protocol;

namespace mbytes {
export struct buffer_growth {
  std::size_t initial = 512;
  std::size_t limit = 128 * 1024;
};

export class buffer_chain {
  static constexpr std::size_t inline_count = 4;
  std::array<bytes, inline_count> local_;
  std::vector<bytes> heap_;
  std::size_t head_ = 0;
  std::size_t count_ = 0;
  std::size_t size_ = 0;
  // Only the uncommitted suffix is writable. Published segments hold their
  // own references, so a split can release a full block independently.
  mutable_byte_span tail_;
  owner_ref tail_owner_;
  buffer_growth growth_;
  std::size_t next_capacity_ = growth_.initial;
  std::pmr::memory_resource *resource_ = nullptr;
  // The inline path is enabled only for an idle, extendible last segment.
  bool extend_ = false;
  // A batch starts in tail_. Only scatter reads need more writable blocks.
  std::unique_ptr<std::deque<bytes_mut>> spare_;
  std::size_t pending_ = 0;

  bool can_extend() const noexcept;
  void require_idle() const {
    if (pending_)
      invalid_buffer_range();
  }
  bytes_mut allocate_block(std::size_t minimum);
  void use_block(bytes_mut block) noexcept;
  std::size_t reserve_windows(std::size_t slots, std::size_t maximum);
  void publish(std::size_t n) noexcept;
  bytes *data() noexcept {
    return (heap_.empty() ? local_.data() : heap_.data()) + head_;
  }
  bool has_descriptor() const noexcept {
    return head_ + count_ < (heap_.empty() ? inline_count : heap_.size());
  }
  mutable_byte_span prepare_slow(std::size_t minimum);
  bool commit_slow(std::size_t n) noexcept;
  bytes *grow(std::size_t n);
  bytes *make_gap(std::size_t count, std::size_t size, bool front);
  void insert(bytes part, bool front);
  void insert(const buffer_chain &parts, bool front);
  void insert(buffer_chain &&parts, bool front);
  static bytes join(std::span<const bytes> parts, std::size_t size,
                    std::pmr::memory_resource *resource);
  bytes coalesce_impl(std::pmr::memory_resource *resource) const;

public:
  buffer_chain() = default;
  explicit buffer_chain(buffer_growth growth) : growth_(growth) {
    if (!growth.initial || growth.initial > growth.limit)
      invalid_buffer_range();
  }
  explicit buffer_chain(std::pmr::memory_resource &resource) noexcept
      : resource_(&resource) {}
  buffer_chain(std::pmr::memory_resource &resource, buffer_growth growth)
      : buffer_chain(growth) {
    resource_ = &resource;
  }
  buffer_chain(const buffer_chain &) = delete;
  buffer_chain &operator=(const buffer_chain &) = delete;
  buffer_chain(buffer_chain &&other) noexcept;
  buffer_chain &operator=(buffer_chain &&other) noexcept;

  std::span<const bytes> segments() const && = delete;
  std::span<const bytes> segments() const & noexcept {
    return {(heap_.empty() ? local_.data() : heap_.data()) + head_, count_};
  }
  std::size_t segment_count() const noexcept { return count_; }
  std::size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }

  [[nodiscard]] mutable_byte_span writable_tail() & noexcept;
  [[nodiscard]] mutable_byte_span prepare(std::size_t minimum) & {
    if (extend_ && minimum <= tail_.size() &&
        tail_.size() <= std::numeric_limits<std::size_t>::max() - size_)
      return tail_;
    return prepare_slow(minimum);
  }
  // Emit only after storage and descriptors for the entire batch are ready.
  template <class F>
    requires std::is_nothrow_invocable_v<F &, std::size_t, mutable_byte_span>
  [[nodiscard]] std::size_t prepare_many(std::size_t slots, std::size_t maximum,
                                         F &&emit) & {
    auto count = reserve_windows(slots, maximum);
    auto left = pending_;
    for (std::size_t i = 0; i < count; ++i) {
      auto space = i ? (*spare_)[i - 1].writable_tail() : tail_;
      auto n = std::min(space.size(), left);
      std::invoke(emit, i, space.first(n));
      left -= n;
    }
    return count;
  }
  [[nodiscard]] std::size_t
  prepare_many(std::span<mutable_byte_span> out,
               std::size_t maximum = std::numeric_limits<std::size_t>::max()) &;
  [[nodiscard]] bool commit(std::size_t n) & noexcept {
    if (extend_ && n < tail_.size() &&
        n <= std::numeric_limits<std::size_t>::max() - size_) {
      auto &last = data()[count_ - 1];
      last.view_ = {last.data(), last.size() + n};
      tail_ = tail_.subspan(n);
      size_ += n;
      return true;
    }
    return commit_slow(n);
  }
  void reserve_segments(std::size_t n);
  void pack(std::size_t limit);

  void append(bytes part) { insert(std::move(part), false); }
  void prepend(bytes part) { insert(std::move(part), true); }
  [[nodiscard]] bool write_bytes(const bytes &payload) {
    if (pending_)
      return false;
    append(payload);
    return true;
  }

  // Deduce the chain argument so append({}) still selects an empty bytes.
  template <class C>
    requires std::same_as<std::remove_cvref_t<C>, buffer_chain>
  void append(C &&parts) {
    insert(std::forward<C>(parts), false);
  }
  template <class C>
    requires std::same_as<std::remove_cvref_t<C>, buffer_chain>
  void prepend(C &&parts) {
    insert(std::forward<C>(parts), true);
  }

  [[nodiscard]] buffer_chain split_to(std::size_t n);
  [[nodiscard]] bytes coalesce() const { return coalesce_impl(resource_); }
  [[nodiscard]] bytes coalesce(std::pmr::memory_resource &resource) const {
    return coalesce_impl(&resource);
  }
};

// A cursor borrows a stable source. Copies track their positions independently.
export class cursor {
  byte_span chunk_;
  // Keep the current descriptor while reading a suffix of its payload.
  std::span<const bytes> parts_;
  std::size_t remaining_ = 0;

  bool advance_slow(std::size_t n) noexcept;

public:
  explicit cursor(byte_span input) noexcept
      : chunk_(input), remaining_(input.size()) {}
  explicit cursor(const bytes &input) noexcept
      : chunk_(input.view()), parts_(&input, 1), remaining_(input.size()) {}
  explicit cursor(const buffer_chain &input) noexcept
      : parts_(input.segments()), remaining_(input.size()) {
    if (!parts_.empty())
      chunk_ = parts_.front().view();
  }
  template <std::ranges::contiguous_range R>
    requires(!std::ranges::borrowed_range<R>)
  cursor(R &&) = delete;
  cursor(const bytes &&) = delete;
  cursor(const buffer_chain &&) = delete;

  std::size_t remaining() const noexcept { return remaining_; }
  byte_span chunk() const noexcept { return chunk_; }
  [[nodiscard]] bytes retain_chunk(std::size_t n) const {
    if (n > chunk_.size())
      invalid_buffer_range();
    if (parts_.empty())
      return bytes::copy(chunk_.first(n));
    auto &part = parts_.front();
    return part.slice(part.size() - chunk_.size(), n);
  }
  [[nodiscard]] bool advance(std::size_t n) noexcept {
    if (n < chunk_.size()) {
      chunk_ = chunk_.subspan(n);
      remaining_ -= n;
      return true;
    }
    return advance_slow(n);
  }
  [[nodiscard]] bool read_exact(mutable_byte_span out) noexcept;

  template <integer T> std::optional<T> read_be() noexcept {
    return mbytes::read_be<T>(*this);
  }
  template <integer T> std::optional<T> read_le() noexcept {
    return mbytes::read_le<T>(*this);
  }
};

export [[nodiscard]] inline cursor make_cursor(const bytes &b) noexcept {
  return cursor(b);
}
export [[nodiscard]] inline cursor make_cursor(const bytes_mut &b) noexcept {
  return cursor(b.view());
}
export [[nodiscard]] inline cursor make_cursor(const buffer_chain &b) noexcept {
  return cursor(b);
}
export cursor make_cursor(const bytes &&) = delete;
export cursor make_cursor(const bytes_mut &&) = delete;
export cursor make_cursor(const buffer_chain &&) = delete;
export template <byte_range R> [[nodiscard]] cursor make_cursor(R &&r) {
  return cursor(mbytes::as_byte_span(std::forward<R>(r)));
}

export template <byte_sink S>
[[nodiscard]] std::size_t write_at_most(S &output, byte_span in) {
  auto input = make_cursor(in);
  return mbytes::copy_to(input, output);
}

// Retain only the visible range. A span alone cannot extend a payload's life.
export template <forward_byte_cursor C>
[[nodiscard]] buffer_chain retain(C input) {
  buffer_chain result;
  for (;;) {
    auto part = input.chunk();
    if (part.empty())
      break;
    if constexpr (retains_chunk<C>)
      result.append(input.retain_chunk(part.size()));
    else
      result.append(bytes::copy(part));
    (void)input.advance(part.size());
  }
  return result;
}
} // namespace mbytes
