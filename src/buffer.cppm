module;
#include <mbytes/ffi.h>

export module mbytes:buffer;

import std;
import :span;

namespace mbytes {
[[noreturn]] void invalid_buffer_range();

template <class F>
concept release_fn =
    std::is_nothrow_invocable_v<F &> && std::is_nothrow_move_constructible_v<F>;

// A fresh block transfers its first strong reference to an owner_ref.
// Idle pool slots start at zero and are rearmed under the pool mutex.
struct control_block {
  using disposer = void (*)(control_block *) noexcept;
  std::atomic<std::size_t> refs;
  disposer dispose;

  explicit control_block(disposer fn, std::size_t initial = 1) noexcept
      : refs(initial), dispose(fn) {}

  void retain() noexcept {
    if (refs.fetch_add(1, std::memory_order_relaxed) ==
        std::numeric_limits<std::size_t>::max())
      std::abort();
  }
};

class owner_ref {
  control_block *block_ = nullptr;

public:
  owner_ref() noexcept = default;
  explicit owner_ref(control_block *block) noexcept : block_(block) {}
  owner_ref(const owner_ref &other) noexcept : block_(other.block_) {
    if (block_)
      block_->retain();
  }
  owner_ref(owner_ref &&other) noexcept
      : block_(std::exchange(other.block_, nullptr)) {}
  owner_ref &operator=(owner_ref other) noexcept {
    std::swap(block_, other.block_);
    return *this;
  }
  ~owner_ref() {
    if (block_ && block_->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
      block_->dispose(block_);
  }
  control_block *get() const noexcept { return block_; }
  control_block *detach() noexcept { return std::exchange(block_, nullptr); }
};

template <class T> struct owner_block final : control_block {
  [[no_unique_address]] T value;
  explicit owner_block(T &&owner)
      : control_block([](control_block *p) noexcept {
          delete static_cast<owner_block *>(p);
        }),
        value(std::move(owner)) {}
};

template <class T, release_fn F>
owner_ref adopt_region(std::span<T> region, F release) {
  if (region.empty()) {
    release();
    return {};
  }
  // Arm the callback before allocation so a failed new returns the lease.
  auto dispose = [fn = std::move(release)](T *) mutable noexcept { fn(); };
  std::unique_ptr<T, decltype(dispose)> lease(region.data(),
                                              std::move(dispose));
  return owner_ref(new owner_block<decltype(lease)>(std::move(lease)));
}

// Constant evaluation rejects pointers into automatic storage. The conversion
// from void to byte happens at runtime so character arrays work in C++20.
struct static_region {
  const void *data;
  std::size_t size;
  template <byte_range R>
  consteval static_region(R &&range)
      : data(std::ranges::data(range)), size(std::ranges::size(range)) {}
};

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
  auto *block = new owner_block<T>(std::move(owner));
  owner_ref hold(block);
  std::span<B> region = std::invoke(project, block->value);
  return std::pair{region, std::move(hold)};
}

export class bytes_mut;

export class bytes {
  byte_span view_;
  owner_ref owner_;

  friend class bytes_mut;
  bytes(byte_span view, owner_ref owner) noexcept
      : view_(view), owner_(std::move(owner)) {}

public:
  bytes() noexcept = default;
  bytes(const bytes &) noexcept = default;
  bytes &operator=(const bytes &) noexcept = default;
  bytes(bytes &&other) noexcept
      : view_(std::exchange(other.view_, {})), owner_(std::move(other.owner_)) {
  }
  bytes &operator=(bytes &&other) noexcept;

  using raw_type = ::mbytes_raw;
  [[nodiscard]] raw_type into_raw() && noexcept;
  [[nodiscard]] static bytes from_raw(raw_type &&src) noexcept;

  static bytes from_static(static_region input) noexcept {
    if (!input.size)
      return {};
    return {{static_cast<const std::byte *>(input.data), input.size}, {}};
  }

  static bytes copy(byte_span input);
  static bytes copy(byte_span input, std::pmr::memory_resource &resource);

  // The owner must keep the projected range stable until destruction.
  template <class T, class F = whole_buffer>
    requires owner_projection<T, F, const std::byte>
  static bytes from_owner(T owner, F project = {}) {
    auto [view, hold] =
        mbytes::project_owner<const std::byte>(std::move(owner), project);
    if (view.empty())
      return {};
    return {view, std::move(hold)};
  }

  template <release_fn F> static bytes adopt(byte_span region, F release) {
    auto hold = mbytes::adopt_region(region, std::move(release));
    if (region.empty())
      return {};
    return {region, std::move(hold)};
  }

  const std::byte *data() const && = delete;
  const std::byte *data() const & noexcept { return view_.data(); }
  std::size_t size() const noexcept { return view_.size(); }
  bool empty() const noexcept { return view_.empty(); }
  byte_span view() const && = delete;
  byte_span view() const & noexcept { return view_; }

  [[nodiscard]] bytes slice(std::size_t offset, std::size_t length) const;
  [[nodiscard]] bytes split_to(std::size_t n);
  void remove_prefix(std::size_t n);
  [[nodiscard]] bool try_extend(const bytes &suffix) noexcept;
};

export class bytes_mut {
  mutable_byte_span space_;
  std::size_t size_ = 0;
  owner_ref owner_;

  friend class buffer_pool;
  bytes_mut(mutable_byte_span space, std::size_t n, owner_ref owner) noexcept
      : space_(space), size_(n), owner_(std::move(owner)) {}

public:
  bytes_mut() noexcept = default;
  bytes_mut(const bytes_mut &) = delete;
  bytes_mut &operator=(const bytes_mut &) = delete;
  bytes_mut(bytes_mut &&other) noexcept
      : space_(std::exchange(other.space_, {})),
        size_(std::exchange(other.size_, 0)), owner_(std::move(other.owner_)) {}
  bytes_mut &operator=(bytes_mut &&other) noexcept;

  using raw_type = ::mbytes_mut_raw;
  [[nodiscard]] raw_type into_raw() && noexcept;
  [[nodiscard]] static bytes_mut from_raw(raw_type &&src) noexcept;

  static bytes_mut allocate(std::size_t capacity);
  static bytes_mut allocate(std::size_t capacity,
                            std::pmr::memory_resource &resource,
                            std::size_t alignment = alignof(std::max_align_t));

  // The projected range is exclusive capacity with no committed bytes.
  template <class T, class F>
    requires owner_projection<T, F, std::byte>
  static bytes_mut from_owner(T owner, F project) {
    auto [space, hold] =
        mbytes::project_owner<std::byte>(std::move(owner), project);
    if (space.empty())
      return {};
    return {space, 0, std::move(hold)};
  }

  // The caller transfers exclusive access. Only committed bytes become
  // readable.
  template <release_fn F>
  static bytes_mut adopt(mutable_byte_span region, F release) {
    auto hold = mbytes::adopt_region(region, std::move(release));
    if (region.empty())
      return {};
    return {region, 0, std::move(hold)};
  }

  std::size_t size() const noexcept { return size_; }
  std::size_t capacity() const noexcept { return space_.size(); }
  bool empty() const noexcept { return size_ == 0; }
  mutable_byte_span view() & noexcept { return space_.first(size_); }
  byte_span view() const && = delete;
  byte_span view() const & noexcept { return space_.first(size_); }
  mutable_byte_span writable_tail() & noexcept { return space_.subspan(size_); }
  [[nodiscard]] bool commit(std::size_t n) noexcept;
  [[nodiscard]] bool append(byte_span input) noexcept;
  [[nodiscard]] bytes_mut split_to(std::size_t n);
  [[nodiscard]] bytes_mut split_off(std::size_t offset);
  [[nodiscard]] bytes freeze() && noexcept;
};

export class buffer_pool {
  struct state;
  owner_ref state_;

public:
  buffer_pool(std::size_t slots, std::size_t slot_size);
  buffer_pool(bytes_mut slab, std::size_t slot_size);
  [[nodiscard]] std::optional<bytes_mut> try_acquire() const;
  std::size_t available() const;
};
} // namespace mbytes
