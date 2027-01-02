module mbytes:chain.impl;

import std;
import :span;
import :buffer;
import :protocol;
import :chain;

namespace mbytes {
buffer_chain::buffer_chain(buffer_chain &&other) noexcept
    : local_(std::move(other.local_)), heap_(std::move(other.heap_)),
      count_(std::exchange(other.count_, 0)),
      size_(std::exchange(other.size_, 0)),
      tail_(std::exchange(other.tail_, {})),
      tail_owner_(std::move(other.tail_owner_)),
      next_capacity_(std::exchange(other.next_capacity_, initial_capacity)),
      resource_(other.resource_) {}

buffer_chain &buffer_chain::operator=(buffer_chain &&other) noexcept {
  if (this != &other) {
    local_ = std::move(other.local_);
    heap_ = std::move(other.heap_);
    count_ = std::exchange(other.count_, 0);
    size_ = std::exchange(other.size_, 0);
    tail_ = std::exchange(other.tail_, {});
    tail_owner_ = std::move(other.tail_owner_);
    next_capacity_ = std::exchange(other.next_capacity_, initial_capacity);
    resource_ = other.resource_;
  }
  return *this;
}

// An external segment can separate consecutive writes to the same allocation.
// Only the logical last segment may grow, and only into its adjacent suffix.
bool buffer_chain::can_extend() const noexcept {
  if (!count_ || tail_.empty())
    return false;
  const auto &last = segments().back();
  return last.owner_.get() == tail_owner_.get() &&
         last.data() + last.size() == tail_.data();
}

mutable_byte_span buffer_chain::writable_tail() & noexcept {
  if (!has_descriptor() && !can_extend())
    return {};
  return tail_.first(
      std::min(tail_.size(), std::numeric_limits<std::size_t>::max() - size_));
}

mutable_byte_span buffer_chain::prepare(std::size_t minimum) & {
  auto space = writable_tail();
  if (space.size() >= minimum)
    return space;
  if (minimum > std::numeric_limits<std::size_t>::max() - size_)
    invalid_buffer_range();

  // Reserve the descriptor before publishing any part of a new segment.
  if (tail_.size() < minimum) {
    constexpr std::size_t limit = 128 * 1024;
    auto capacity = std::max(next_capacity_, minimum);
    auto next = resource_ ? bytes_mut::allocate(capacity, *resource_)
                          : bytes_mut::allocate(capacity);
    if (!has_descriptor())
      grow(count_ + 1);
    tail_ = next.writable_tail();
    tail_owner_ = std::move(next.owner_);
    next_capacity_ = 2 * std::min(capacity, limit / 2);
  } else {
    grow(count_ + 1);
  }
  return writable_tail();
}

bool buffer_chain::commit(std::size_t n) & noexcept {
  if (!n)
    return true;
  if (n > tail_.size() || n > std::numeric_limits<std::size_t>::max() - size_)
    return false;
  auto *parts = heap_.empty() ? local_.data() : heap_.data();
  if (can_extend()) {
    auto &last = parts[count_ - 1];
    last.view_ = {last.data(), last.size() + n};
  } else {
    if (!has_descriptor())
      return false;
    auto owner = n == tail_.size() ? std::move(tail_owner_) : tail_owner_;
    parts[count_++] = bytes(tail_.first(n), std::move(owner));
  }
  tail_ = tail_.subspan(n);
  if (tail_.empty()) {
    tail_ = {};
    tail_owner_ = {};
  }
  size_ += n;
  return true;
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

// Each descriptor represents at least one byte. Checking the total length
// also bounds the descriptor count. All moves after grow() are nonthrowing.
bytes *buffer_chain::make_gap(std::size_t count, std::size_t size, bool front) {
  if (size > std::numeric_limits<std::size_t>::max() - size_)
    invalid_buffer_range();
  auto *p = grow(count_ + count);
  if (front)
    std::move_backward(p, p + count_, p + count_ + count);
  auto *gap = front ? p : p + count_;
  size_ += size;
  count_ += count;
  return gap;
}

void buffer_chain::insert(bytes part, bool front) {
  if (!part.empty())
    *make_gap(1, part.size(), front) = std::move(part);
}

void buffer_chain::insert(const buffer_chain &parts, bool front) {
  if (parts.empty())
    return;
  // Both self-insertions repeat the original sequence. Locate its first
  // descriptor after growth, since promotion can change its address.
  auto count = parts.count_;
  auto *gap = make_gap(count, parts.size_, front && this != &parts);
  std::copy_n(parts.segments().data(), count, gap);
}

void buffer_chain::insert(buffer_chain &&parts, bool front) {
  if (this == &parts || parts.empty())
    return;
  if (empty() && !parts.heap_.empty()) {
    heap_ = std::move(parts.heap_);
    count_ = parts.count_;
    size_ = parts.size_;
  } else {
    auto *gap = make_gap(parts.count_, parts.size_, front);
    auto *src = parts.heap_.empty() ? parts.local_.data() : parts.heap_.data();
    std::move(src, src + parts.count_, gap);
  }
  // The destination keeps its write block even when it takes the vector.
  // Release the source's spare suffix so it cannot pin transferred payloads.
  parts.heap_.clear();
  parts.count_ = parts.size_ = 0;
  parts.tail_ = {};
  parts.tail_owner_ = {};
  parts.next_capacity_ = initial_capacity;
}

buffer_chain buffer_chain::split_to(std::size_t n) {
  if (n > size_)
    invalid_buffer_range();
  if (n && n == size_)
    return std::move(*this);
  buffer_chain prefix;
  prefix.resource_ = resource_;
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

bytes buffer_chain::coalesce_impl(std::pmr::memory_resource *resource) const {
  if (empty())
    return {};
  auto joined = segments().front();
  for (const auto &part : segments().subspan(1)) {
    if (!joined.try_extend(part))
      break;
  }
  if (joined.size() == size_)
    return joined;
  auto dest = resource ? bytes_mut::allocate(size_, *resource)
                       : bytes_mut::allocate(size_);
  for (auto &segment : segments())
    (void)dest.append(segment.view());
  return std::move(dest).freeze();
}

void cursor::next() noexcept {
  if (!parts_.empty())
    parts_ = parts_.subspan(1);
  if (!parts_.empty())
    chunk_ = parts_.front().view();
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
  return mbytes::read_exact(*this, out);
}
} // namespace mbytes
