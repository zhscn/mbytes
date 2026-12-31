module;
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>

module mbytes;

namespace mbytes {
void detail::range_error() {
#ifdef __cpp_exceptions
  throw std::out_of_range("mbytes: invalid buffer range");
#else
  std::abort();
#endif
}

bytes &bytes::operator=(bytes &&other) noexcept {
  if (this != &other) {
    view_ = std::exchange(other.view_, {});
    owner_ = std::move(other.owner_);
  }
  return *this;
}

bytes bytes::copy(byte_span input) {
  auto out = bytes_mut::allocate(input.size());
  (void)out.append(input);
  return std::move(out).freeze();
}

bytes bytes::copy(byte_span input, std::pmr::memory_resource &resource) {
  auto out = bytes_mut::allocate(input.size(), resource);
  (void)out.append(input);
  return std::move(out).freeze();
}

bool bytes::try_extend(const bytes &suffix) noexcept {
  // Two unrelated static arrays may be adjacent. Only a shared block
  // establishes that both ranges belong to one contiguous allocation.
  if (!owner_.get() || owner_.get() != suffix.owner_.get() ||
      data() + size() != suffix.data())
    return false;
  view_ = {data(), size() + suffix.size()};
  return true;
}

bytes bytes::slice(std::size_t offset, std::size_t length) const {
  if (offset > size() || length > size() - offset)
    detail::range_error();
  if (!length)
    return {};
  return {view_.subspan(offset, length), owner_};
}

bytes bytes::split_to(std::size_t n) {
  if (n == size())
    return std::move(*this);
  auto prefix = slice(0, n);
  remove_prefix(n);
  return prefix;
}

void bytes::remove_prefix(std::size_t n) {
  if (n > size())
    detail::range_error();
  if (n == size())
    *this = {};
  else
    view_ = view_.subspan(n);
}

bytes_mut &bytes_mut::operator=(bytes_mut &&other) noexcept {
  if (this != &other) {
    space_ = std::exchange(other.space_, {});
    size_ = std::exchange(other.size_, 0);
    owner_ = std::move(other.owner_);
  }
  return *this;
}

namespace {
using detail::control_block;

std::size_t allocation_size(std::size_t capacity, std::size_t extra) {
  if (capacity > std::numeric_limits<std::size_t>::max() - extra)
    detail::range_error();
  return capacity + extra;
}

// Put the PMR header after the payload so even page-aligned requests only
// need padding up to the header alignment.
struct resource_block final : control_block {
  std::pmr::memory_resource &resource;
  void *base;
  std::size_t total, alignment;

  resource_block(std::pmr::memory_resource &mr, void *p, std::size_t bytes,
                 std::size_t align) noexcept
      : control_block(destroy), resource(mr), base(p), total(bytes),
        alignment(align) {}

  static void destroy(control_block *p) noexcept {
    auto *block = static_cast<resource_block *>(p);
    auto &resource = block->resource;
    auto *base = block->base;
    const auto total = block->total, alignment = block->alignment;
    std::destroy_at(block);
    resource.deallocate(base, total, alignment);
  }
};
} // namespace

bytes_mut bytes_mut::allocate(std::size_t capacity) {
  if (!capacity)
    return {};
  constexpr auto offset = sizeof(control_block) +
                          (-sizeof(control_block)) % alignof(std::max_align_t);
  auto *base = static_cast<std::byte *>(
      ::operator new(allocation_size(capacity, offset)));
  auto *block = ::new (base) control_block([](control_block *p) noexcept {
    std::destroy_at(p);
    ::operator delete(p);
  });
  return {{base + offset, capacity}, 0, detail::owner_ref(block)};
}

bytes_mut bytes_mut::allocate(std::size_t capacity,
                              std::pmr::memory_resource &resource,
                              std::size_t alignment) {
  if (!std::has_single_bit(alignment))
    detail::range_error();
  if (!capacity)
    return {};
  alignment = std::max(alignment, alignof(resource_block));
  auto padding = (-capacity) % alignof(resource_block);
  auto total = allocation_size(capacity, padding + sizeof(resource_block));
  auto *base = static_cast<std::byte *>(resource.allocate(total, alignment));
  auto *block = ::new (base + capacity + padding)
      resource_block(resource, base, total, alignment);
  return {{base, capacity}, 0, detail::owner_ref(block)};
}

bool bytes_mut::commit(std::size_t n) noexcept {
  if (n > capacity() - size_)
    return false;
  size_ += n;
  return true;
}

bool bytes_mut::append(byte_span input) noexcept {
  if (input.size() > capacity() - size_)
    return false;
  if (!input.empty())
    std::memmove(space_.data() + size_, input.data(), input.size());
  size_ += input.size();
  return true;
}

bytes_mut bytes_mut::split_to(std::size_t n) {
  if (n > size_)
    detail::range_error();
  if (!n)
    return {};
  auto tail = split_off(n);
  auto prefix = std::move(*this);
  *this = std::move(tail);
  return prefix;
}

bytes_mut bytes_mut::split_off(std::size_t offset) {
  if (offset > capacity())
    detail::range_error();
  if (!offset)
    return std::move(*this);
  if (offset == capacity())
    return {};
  auto initialized = size_ > offset ? size_ - offset : 0;
  bytes_mut tail(space_.subspan(offset), initialized, owner_);
  space_ = space_.first(offset);
  size_ -= initialized;
  return tail;
}

bytes bytes_mut::freeze() && noexcept {
  auto initialized = view();
  space_ = {};
  size_ = 0;
  if (initialized.empty()) {
    owner_ = {};
    return {};
  }
  return {initialized, std::move(owner_)};
}
} // namespace mbytes
