module;

#include <array>
#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
#include <memory_resource>
#include <optional>
#include <ranges>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

export module mbytes;
export import :protocol;

namespace mbytes::detail {
[[noreturn]] void range_error();
template <class F>
concept release_fn =
    std::is_nothrow_invocable_v<F &> && std::is_nothrow_move_constructible_v<F>;

template <class T, release_fn F>
std::shared_ptr<T[]> adopt(std::span<T> region, F release) {
  if (region.empty()) {
    release();
    return {};
  }
  return {region.data(),
          [fn = std::move(release)](T *) mutable noexcept { fn(); }};
}

struct whole_buffer {
  template <class T>
    requires(!std::ranges::view<T> && std::ranges::contiguous_range<T> &&
             std::ranges::sized_range<T> &&
             sizeof(std::ranges::range_value_t<T>) == 1 &&
             requires(T &t) { t.data(); })
  byte_span operator()(T &value) const {
    return std::as_bytes(std::span{value});
  }
};

template <class T, class F, class B>
concept owner_projection =
    !std::is_pointer_v<T> && !std::ranges::borrowed_range<T> &&
    std::ranges::borrowed_range<std::invoke_result_t<F &, T &>> &&
    std::convertible_to<std::invoke_result_t<F &, T &>, std::span<B>>;

// Project only after the last move. The range may live inside the owner.
template <class B, class T, class F> auto project_owner(T &&owner, F &project) {
  auto storage = std::make_shared<T>(std::move(owner));
  std::span<B> region = std::invoke(project, *storage);
  std::shared_ptr<B[]> data;
  if (!region.empty())
    data = std::shared_ptr<B[]>(std::move(storage), region.data());
  return std::pair{std::move(data), region.size()};
}
} // namespace mbytes::detail

export namespace mbytes {
class bytes_mut;

class bytes {
  std::shared_ptr<const std::byte[]> data_;
  std::size_t size_ = 0;

  friend class bytes_mut;
  bytes(std::shared_ptr<const std::byte[]> data, std::size_t n) noexcept
      : data_(std::move(data)), size_(n) {}

public:
  bytes() noexcept = default;
  bytes(const bytes &) noexcept = default;
  bytes &operator=(const bytes &) noexcept = default;
  bytes(bytes &&other) noexcept
      : data_(std::move(other.data_)), size_(std::exchange(other.size_, 0)) {}
  bytes &operator=(bytes &&other) noexcept;

  static bytes copy(byte_span input);
  static bytes copy(byte_span input, std::pmr::memory_resource &resource);

  // The owner must keep the projected range stable until destruction.
  template <class T, class F = detail::whole_buffer>
    requires detail::owner_projection<T, F, const std::byte>
  static bytes from_owner(T owner, F project = {}) {
    auto [data, n] =
        detail::project_owner<const std::byte>(std::move(owner), project);
    return {std::move(data), n};
  }

  template <detail::release_fn F>
  static bytes adopt(byte_span region, F release) {
    return {detail::adopt(region, std::move(release)), region.size()};
  }

  const std::byte *data() const && = delete;
  const std::byte *data() const & noexcept { return data_.get(); }
  std::size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }
  byte_span view() const && = delete;
  byte_span view() const & noexcept { return {data(), size_}; }

  [[nodiscard]] bytes slice(std::size_t offset, std::size_t length) const;
  [[nodiscard]] bytes split_to(std::size_t n);
  void remove_prefix(std::size_t n);
  [[nodiscard]] bool try_extend(const bytes &suffix) noexcept;
};

class bytes_mut {
  std::shared_ptr<std::byte[]> data_;
  std::size_t size_ = 0;
  std::size_t capacity_ = 0;

  bytes_mut(std::shared_ptr<std::byte[]> data, std::size_t n,
            std::size_t cap) noexcept
      : data_(std::move(data)), size_(n), capacity_(cap) {}

public:
  bytes_mut() noexcept = default;
  bytes_mut(const bytes_mut &) = delete;
  bytes_mut &operator=(const bytes_mut &) = delete;
  bytes_mut(bytes_mut &&other) noexcept
      : data_(std::move(other.data_)), size_(std::exchange(other.size_, 0)),
        capacity_(std::exchange(other.capacity_, 0)) {}
  bytes_mut &operator=(bytes_mut &&other) noexcept;

  static bytes_mut allocate(std::size_t capacity);
  static bytes_mut allocate(std::size_t capacity,
                            std::pmr::memory_resource &resource,
                            std::size_t alignment = alignof(std::max_align_t));

  // The projected range is exclusive capacity with no committed bytes.
  template <class T, class F>
    requires detail::owner_projection<T, F, std::byte>
  static bytes_mut from_owner(T owner, F project) {
    auto [data, capacity] =
        detail::project_owner<std::byte>(std::move(owner), project);
    return {std::move(data), 0, capacity};
  }

  // The caller transfers exclusive access. Only committed bytes become
  // readable.
  template <detail::release_fn F>
  static bytes_mut adopt(mutable_byte_span region, F release) {
    return {detail::adopt(region, std::move(release)), 0, region.size()};
  }

  std::size_t size() const noexcept { return size_; }
  std::size_t capacity() const noexcept { return capacity_; }
  bool empty() const noexcept { return size_ == 0; }
  mutable_byte_span view() & noexcept { return {data_.get(), size_}; }
  byte_span view() const && = delete;
  byte_span view() const & noexcept { return {data_.get(), size_}; }
  mutable_byte_span writable_tail() & noexcept {
    return std::span{data_.get(), capacity_}.subspan(size_);
  }
  [[nodiscard]] bool commit(std::size_t n) noexcept;
  [[nodiscard]] bool append(byte_span input) noexcept;
  [[nodiscard]] bytes_mut split_to(std::size_t n);
  [[nodiscard]] bytes_mut split_off(std::size_t offset);
  [[nodiscard]] bytes freeze() && noexcept;
};

class buffer_chain {
  static constexpr std::size_t inline_count = 4;
  std::array<bytes, inline_count> local_;
  std::vector<bytes> heap_;
  std::size_t count_ = 0;
  std::size_t size_ = 0;

  bytes *grow(std::size_t n);
  void insert(bytes part, bool front);
  bytes coalesce_impl(std::pmr::memory_resource *resource) const;

public:
  buffer_chain() = default;
  buffer_chain(const buffer_chain &) = delete;
  buffer_chain &operator=(const buffer_chain &) = delete;
  buffer_chain(buffer_chain &&other) noexcept;
  buffer_chain &operator=(buffer_chain &&other) noexcept;

  std::span<const bytes> segments() const && = delete;
  std::span<const bytes> segments() const & noexcept {
    return {heap_.empty() ? local_.data() : heap_.data(), count_};
  }
  std::size_t segment_count() const noexcept { return count_; }
  std::size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }

  void append(bytes part) { insert(std::move(part), false); }
  void prepend(bytes part) { insert(std::move(part), true); }
  [[nodiscard]] buffer_chain split_to(std::size_t n);
  [[nodiscard]] bytes coalesce() const { return coalesce_impl(nullptr); }
  [[nodiscard]] bytes coalesce(std::pmr::memory_resource &resource) const {
    return coalesce_impl(&resource);
  }
};

// A cursor borrows a stable source. Copies track their positions independently.
class cursor {
  byte_span chunk_;
  std::span<const bytes> rest_;
  std::size_t remaining_ = 0;

  void next() noexcept;

public:
  explicit cursor(byte_span input) noexcept
      : chunk_(input), remaining_(input.size()) {}
  explicit cursor(const bytes &input) noexcept : cursor(input.view()) {}
  explicit cursor(const buffer_chain &input) noexcept
      : rest_(input.segments()), remaining_(input.size()) {
    next();
  }
  template <std::ranges::contiguous_range R>
    requires(!std::ranges::borrowed_range<R>)
  cursor(R &&) = delete;
  cursor(const bytes &&) = delete;
  cursor(const buffer_chain &&) = delete;

  std::size_t remaining() const noexcept { return remaining_; }
  byte_span chunk() const noexcept { return chunk_; }
  [[nodiscard]] bool advance(std::size_t n) noexcept;
  [[nodiscard]] bool read_exact(mutable_byte_span out) noexcept;

  template <detail::integer T> std::optional<T> read_be() noexcept {
    return mbytes::read_be<T>(*this);
  }
  template <detail::integer T> std::optional<T> read_le() noexcept {
    return mbytes::read_le<T>(*this);
  }
};

[[nodiscard]] inline cursor make_cursor(const bytes &b) noexcept {
  return cursor(b);
}
[[nodiscard]] inline cursor make_cursor(const bytes_mut &b) noexcept {
  return cursor(b.view());
}
[[nodiscard]] inline cursor make_cursor(const buffer_chain &b) noexcept {
  return cursor(b);
}
cursor make_cursor(const bytes &&) = delete;
cursor make_cursor(const bytes_mut &&) = delete;
cursor make_cursor(const buffer_chain &&) = delete;
template <byte_range R> [[nodiscard]] cursor make_cursor(R &&r) {
  return cursor(as_byte_span(std::forward<R>(r)));
}

class buffer_pool {
  struct state;
  std::shared_ptr<state> state_;

public:
  buffer_pool(std::size_t slots, std::size_t slot_size);
  buffer_pool(bytes_mut slab, std::size_t slot_size);
  [[nodiscard]] std::optional<bytes_mut> try_acquire() const;
  std::size_t available() const;
};
} // namespace mbytes
