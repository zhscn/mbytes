module;
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <memory_resource>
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
    data_ = std::move(other.data_);
    size_ = std::exchange(other.size_, 0);
  }
  return *this;
}

bytes bytes::copy(std::span<const std::byte> input) {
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
  if (empty() || suffix.empty() || data_.owner_before(suffix.data_) ||
      suffix.data_.owner_before(data_) || data() + size_ != suffix.data())
    return false;
  size_ += suffix.size_;
  return true;
}

bytes bytes::slice(std::size_t offset, std::size_t length) const {
  if (offset > size_ || length > size_ - offset)
    detail::range_error();
  if (!length)
    return {};
  return {std::shared_ptr<const std::byte[]>(data_, data() + offset), length};
}

bytes bytes::split_to(std::size_t n) {
  if (n == size_)
    return std::move(*this);
  auto prefix = slice(0, n);
  remove_prefix(n);
  return prefix;
}

void bytes::remove_prefix(std::size_t n) {
  if (n > size_)
    detail::range_error();
  if (n == size_) {
    *this = {};
    return;
  }
  auto *start = data() + n;
  data_ = std::shared_ptr<const std::byte[]>(std::move(data_), start);
  size_ -= n;
}

bytes_mut &bytes_mut::operator=(bytes_mut &&other) noexcept {
  if (this != &other) {
    data_ = std::move(other.data_);
    size_ = std::exchange(other.size_, 0);
    capacity_ = std::exchange(other.capacity_, 0);
  }
  return *this;
}

bytes_mut bytes_mut::allocate(std::size_t capacity) {
  if (!capacity)
    return {};
  return {std::make_shared_for_overwrite<std::byte[]>(capacity), 0, capacity};
}

bytes_mut bytes_mut::allocate(std::size_t capacity,
                              std::pmr::memory_resource &resource,
                              std::size_t alignment) {
  if (!std::has_single_bit(alignment))
    detail::range_error();
  if (!capacity)
    return {};
  auto *base = static_cast<std::byte *>(resource.allocate(capacity, alignment));
  return adopt({base, capacity},
               [&resource, base, capacity, alignment]() noexcept {
                 resource.deallocate(base, capacity, alignment);
               });
}

bool bytes_mut::commit(std::size_t n) noexcept {
  if (n > capacity_ - size_)
    return false;
  size_ += n;
  return true;
}

bool bytes_mut::append(std::span<const std::byte> input) noexcept {
  if (input.size() > capacity_ - size_)
    return false;
  if (!input.empty())
    std::memmove(data_.get() + size_, input.data(), input.size());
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
  if (offset > capacity_)
    detail::range_error();
  if (!offset)
    return std::move(*this);
  if (offset == capacity_)
    return {};
  auto initialized = size_ > offset ? size_ - offset : 0;
  bytes_mut tail(std::shared_ptr<std::byte[]>(data_, data_.get() + offset),
                 initialized, capacity_ - offset);
  capacity_ = offset;
  size_ -= initialized;
  return tail;
}

bytes bytes_mut::freeze() && noexcept {
  capacity_ = 0;
  if (!size_) {
    data_.reset();
    return {};
  }
  return {std::move(data_), std::exchange(size_, 0)};
}
} // namespace mbytes
