module;

#include <array>
#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

export module mbytes;

namespace mbytes::detail {
[[noreturn]] void range_error();
template <class T>
concept integer = std::unsigned_integral<T> && !std::same_as<T, bool>;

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

  static bytes copy(std::span<const std::byte> input);

  // The owner must keep its byte range stable until destruction.
  template <class T>
    requires(!std::ranges::borrowed_range<T> && !std::ranges::view<T> &&
             std::ranges::contiguous_range<T> && std::ranges::sized_range<T> &&
             sizeof(std::ranges::range_value_t<T>) == 1 &&
             requires(T &t) { t.data(); })
  static bytes from_owner(T owner) {
    auto storage = std::make_shared<T>(std::move(owner));
    auto view = std::as_bytes(std::span{*storage});
    if (view.empty())
      return {};
    return {std::shared_ptr<const std::byte[]>(std::move(storage), view.data()),
            view.size()};
  }

  template <detail::release_fn F>
  static bytes adopt(std::span<const std::byte> region, F release) {
    return {detail::adopt(region, std::move(release)), region.size()};
  }

  const std::byte *data() const && = delete;
  const std::byte *data() const & noexcept { return data_.get(); }
  std::size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }
  std::span<const std::byte> view() const && = delete;
  std::span<const std::byte> view() const & noexcept { return {data(), size_}; }

  [[nodiscard]] bytes slice(std::size_t offset, std::size_t length) const;
  [[nodiscard]] bytes split_to(std::size_t n);
  void remove_prefix(std::size_t n);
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

  // The caller transfers exclusive access. Only committed bytes become
  // readable.
  template <detail::release_fn F>
  static bytes_mut adopt(std::span<std::byte> region, F release) {
    return {detail::adopt(region, std::move(release)), 0, region.size()};
  }

  std::size_t size() const noexcept { return size_; }
  std::size_t capacity() const noexcept { return capacity_; }
  bool empty() const noexcept { return size_ == 0; }
  std::span<std::byte> view() & noexcept { return {data_.get(), size_}; }
  std::span<const std::byte> view() const && = delete;
  std::span<const std::byte> view() const & noexcept {
    return {data_.get(), size_};
  }
  std::span<std::byte> writable_tail() & noexcept {
    return std::span{data_.get(), capacity_}.subspan(size_);
  }
  [[nodiscard]] bool commit(std::size_t n) noexcept;
  [[nodiscard]] bool append(std::span<const std::byte> input) noexcept;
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
  [[nodiscard]] bytes coalesce() const;
};

// A cursor borrows a stable source. Copies track their positions independently.
class cursor {
  std::span<const std::byte> chunk_;
  std::span<const bytes> rest_;
  std::size_t remaining_ = 0;

  void next() noexcept;
  template <detail::integer T> std::optional<T> read(bool little) noexcept {
    if (remaining_ < sizeof(T))
      return std::nullopt;
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
      const auto shift = 8 * (little ? i : sizeof(T) - i - 1);
      value |= static_cast<T>(std::to_integer<T>(chunk_.front()) << shift);
      chunk_ = chunk_.subspan(1);
      if (chunk_.empty())
        next();
    }
    remaining_ -= sizeof(T);
    return value;
  }

public:
  explicit cursor(std::span<const std::byte> input) noexcept
      : chunk_(input), remaining_(input.size()) {}
  explicit cursor(const bytes &input) noexcept : cursor(input.view()) {}
  explicit cursor(const buffer_chain &input) noexcept
      : rest_(input.segments()), remaining_(input.size()) {
    next();
  }
  cursor(const bytes &&) = delete;
  cursor(const buffer_chain &&) = delete;

  std::size_t remaining() const noexcept { return remaining_; }
  std::span<const std::byte> chunk() const noexcept { return chunk_; }
  [[nodiscard]] bool advance(std::size_t n) noexcept;
  [[nodiscard]] bool read_exact(std::span<std::byte> out) noexcept;

  template <detail::integer T> std::optional<T> read_be() noexcept {
    return read<T>(false);
  }
  template <detail::integer T> std::optional<T> read_le() noexcept {
    return read<T>(true);
  }
};

class buffer_pool {
  struct state;
  std::shared_ptr<state> state_;

public:
  buffer_pool(std::size_t slots, std::size_t slot_size);
  [[nodiscard]] std::optional<bytes_mut> try_acquire() const;
  std::size_t available() const;
};
} // namespace mbytes
