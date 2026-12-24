module;
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <span>
#include <utility>

module mbytes;

namespace mbytes {
buffer_chain::buffer_chain(buffer_chain &&other) noexcept
    : local_(std::move(other.local_)), heap_(std::move(other.heap_)),
      count_(std::exchange(other.count_, 0)),
      size_(std::exchange(other.size_, 0)) {}

buffer_chain &buffer_chain::operator=(buffer_chain &&other) noexcept {
  if (this != &other) {
    local_ = std::move(other.local_);
    heap_ = std::move(other.heap_);
    count_ = std::exchange(other.count_, 0);
    size_ = std::exchange(other.size_, 0);
  }
  return *this;
}

bytes *buffer_chain::grow(std::size_t n) {
  if (heap_.empty() && n <= inline_count)
    return local_.data();
  const bool promote = heap_.empty();
  heap_.resize(n);
  if (promote)
    std::move(local_.begin(), local_.begin() + count_, heap_.begin());
  return heap_.data();
}

void buffer_chain::insert(bytes part, bool front) {
  if (part.empty())
    return;
  if (part.size() > std::numeric_limits<std::size_t>::max() - size_)
    detail::range_error();
  auto *p = grow(count_ + 1);
  if (front)
    std::move_backward(p, p + count_, p + count_ + 1);
  size_ += part.size();
  p[front ? 0 : count_] = std::move(part);
  ++count_;
}

buffer_chain buffer_chain::split_to(std::size_t n) {
  if (n > size_)
    detail::range_error();
  if (n == size_)
    return std::move(*this);
  buffer_chain prefix;
  if (!n)
    return prefix;
  auto *p = heap_.empty() ? local_.data() : heap_.data();
  std::size_t whole = 0, left = n;
  while (p[whole].size() <= left)
    left -= p[whole++].size();

  // Allocate the prefix descriptors before changing the source.
  auto *out = prefix.grow(whole + (left != 0));
  std::move(p, p + whole, out);
  if (left)
    out[whole] = p[whole].split_to(left);
  prefix.size_ = n;
  prefix.count_ = whole + (left != 0);

  if (whole) {
    std::move(p + whole, p + count_, p);
    count_ -= whole;
    if (!heap_.empty())
      heap_.resize(count_);
  }
  size_ -= n;
  return prefix;
}

bytes buffer_chain::coalesce() const {
  if (empty())
    return {};
  if (count_ == 1)
    return segments().front();
  auto dest = bytes_mut::allocate(size_);
  for (auto &segment : segments())
    (void)dest.append(segment.view());
  return std::move(dest).freeze();
}

void cursor::next() noexcept {
  if (!rest_.empty()) {
    chunk_ = rest_.front().view();
    rest_ = rest_.subspan(1);
  }
}

bool cursor::advance(std::size_t n) noexcept {
  if (n > remaining_)
    return false;
  remaining_ -= n;
  while (n) {
    auto step = std::min(n, chunk_.size());
    chunk_ = chunk_.subspan(step);
    if (chunk_.empty())
      next();
    n -= step;
  }
  return true;
}

bool cursor::read_exact(std::span<std::byte> out) noexcept {
  if (out.size() > remaining_)
    return false;
  while (!out.empty()) {
    auto step = std::min(out.size(), chunk_.size());
    std::memcpy(out.data(), chunk_.data(), step);
    out = out.subspan(step);
    (void)advance(step);
  }
  return true;
}
} // namespace mbytes
