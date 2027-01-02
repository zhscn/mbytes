module mbytes:chain.impl;

import std;
import :span;
import :buffer;
import :protocol;
import :chain;

namespace mbytes {
buffer_chain::buffer_chain(buffer_chain &&other) noexcept
    : local_(std::move(other.local_)), heap_(std::move(other.heap_)),
      head_(std::exchange(other.head_, 0)),
      count_(std::exchange(other.count_, 0)),
      size_(std::exchange(other.size_, 0)),
      tail_(std::exchange(other.tail_, {})),
      tail_owner_(std::move(other.tail_owner_)), growth_(other.growth_),
      next_capacity_(std::exchange(other.next_capacity_, growth_.initial)),
      resource_(other.resource_), extend_(std::exchange(other.extend_, false)),
      spare_(std::move(other.spare_)),
      pending_(std::exchange(other.pending_, 0)) {}

buffer_chain &buffer_chain::operator=(buffer_chain &&other) noexcept {
  if (this != &other) {
    local_ = std::move(other.local_);
    heap_ = std::move(other.heap_);
    head_ = std::exchange(other.head_, 0);
    count_ = std::exchange(other.count_, 0);
    size_ = std::exchange(other.size_, 0);
    tail_ = std::exchange(other.tail_, {});
    tail_owner_ = std::move(other.tail_owner_);
    growth_ = other.growth_;
    next_capacity_ = std::exchange(other.next_capacity_, growth_.initial);
    extend_ = std::exchange(other.extend_, false);
    spare_ = std::move(other.spare_);
    pending_ = std::exchange(other.pending_, 0);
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
  if (pending_ || (!extend_ && !has_descriptor()))
    return {};
  return tail_.first(
      std::min(tail_.size(), std::numeric_limits<std::size_t>::max() - size_));
}

bytes_mut buffer_chain::allocate_block(std::size_t minimum) {
  auto capacity = std::max(next_capacity_, minimum);
  auto block = resource_ ? bytes_mut::allocate(capacity, *resource_)
                         : bytes_mut::allocate(capacity);
  next_capacity_ = capacity > growth_.limit / 2 ? growth_.limit : capacity * 2;
  return block;
}

void buffer_chain::use_block(bytes_mut block) noexcept {
  tail_ = block.writable_tail();
  tail_owner_ = std::move(block.owner_);
  extend_ = false;
}

mutable_byte_span buffer_chain::prepare_slow(std::size_t minimum) {
  if (pending_)
    return {};
  auto space = writable_tail();
  if (space.size() >= minimum)
    return space;
  if (minimum > std::numeric_limits<std::size_t>::max() - size_)
    invalid_buffer_range();

  // Reserve the descriptor before publishing any part of a new segment.
  if (!has_descriptor())
    grow(count_ + 1);
  if (tail_.size() < minimum) {
    if (spare_ && !spare_->empty() && spare_->front().capacity() >= minimum) {
      use_block(std::move(spare_->front()));
      spare_->pop_front();
    } else {
      use_block(allocate_block(minimum));
    }
  }
  return writable_tail();
}

std::size_t buffer_chain::reserve_windows(std::size_t slots,
                                          std::size_t maximum) {
  maximum = std::min(maximum, std::numeric_limits<std::size_t>::max() - size_);
  if (pending_ || !slots || !maximum)
    return 0;
  auto total = std::min(prepare(1).size(), maximum);
  std::size_t windows = 1;
  while (windows < slots && total < maximum) {
    if (!spare_)
      spare_ = std::make_unique<std::deque<bytes_mut>>();
    if (windows > spare_->size())
      spare_->push_back(allocate_block(1));
    total += std::min((*spare_)[windows - 1].capacity(), maximum - total);
    ++windows;
  }
  // The first window can extend an existing segment. Every subsequent
  // window needs a separate descriptor, even on a short final write.
  reserve_segments(count_ + windows - static_cast<std::size_t>(extend_));
  pending_ = total;
  extend_ = false;
  return windows;
}

std::size_t buffer_chain::prepare_many(std::span<mutable_byte_span> out,
                                       std::size_t maximum) & {
  return prepare_many(out.size(), maximum,
                      [out](std::size_t i, mutable_byte_span space) noexcept {
                        out[i] = space;
                      });
}

bool buffer_chain::commit_slow(std::size_t n) noexcept {
  if (pending_) {
    if (n > pending_)
      return false;
    pending_ = 0;
    extend_ = can_extend();
    while (n) {
      auto used = std::min(n, tail_.size());
      publish(used);
      n -= used;
    }
    return true;
  }
  if (!n)
    return true;
  if (n > writable_tail().size())
    return false;
  publish(n);
  return true;
}

void buffer_chain::publish(std::size_t n) noexcept {
  auto *parts = data();
  if (extend_) {
    auto &last = parts[count_ - 1];
    last.view_ = {last.data(), last.size() + n};
  } else {
    auto owner = n == tail_.size() ? std::move(tail_owner_) : tail_owner_;
    parts[count_++] = bytes(tail_.first(n), std::move(owner));
  }
  tail_ = tail_.subspan(n);
  extend_ = !tail_.empty();
  if (tail_.empty()) {
    tail_ = {};
    tail_owner_ = {};
    if (spare_ && !spare_->empty()) {
      use_block(std::move(spare_->front()));
      spare_->pop_front();
    }
  }
  size_ += n;
}

void buffer_chain::reserve_segments(std::size_t n) {
  require_idle();
  if (n > count_)
    grow(n);
}

bytes *buffer_chain::grow(std::size_t n) {
  const bool local = heap_.empty();
  const auto slots = local ? inline_count : heap_.size();
  if (n <= slots - head_)
    return data();

  // Compact only after consuming a substantial prefix. A queue that pops
  // one segment per append must not move the entire suffix on every append.
  if (head_ && (local || head_ >= count_ || n > heap_.max_size() - head_)) {
    if (n > slots)
      heap_.resize(n);
    auto *first = (local ? local_.data() : heap_.data()) + head_;
    auto *dst = heap_.empty() ? local_.data() : heap_.data();
    std::move(first, first + count_, dst);
    head_ = 0;
    return dst;
  }
  heap_.resize(head_ + n);
  if (local)
    std::move(local_.begin(), local_.begin() + count_, heap_.begin());
  return data();
}

// Each descriptor represents at least one byte. Checking the total length
// also bounds the descriptor count. All moves after grow() are nonthrowing.
bytes *buffer_chain::make_gap(std::size_t count, std::size_t size, bool front) {
  require_idle();
  if (size > std::numeric_limits<std::size_t>::max() - size_)
    invalid_buffer_range();
  if (front && head_ >= count) {
    head_ -= count;
    count_ += count;
    size_ += size;
    return data();
  }
  auto *p = grow(count_ + count);
  if (front)
    std::move_backward(p, p + count_, p + count_ + count);
  auto *gap = front ? p : p + count_;
  size_ += size;
  count_ += count;
  return gap;
}

void buffer_chain::insert(bytes part, bool front) {
  if (part.empty())
    return;
  *make_gap(1, part.size(), front) = std::move(part);
  extend_ = can_extend();
}

void buffer_chain::insert(const buffer_chain &parts, bool front) {
  if (parts.empty())
    return;
  // Both self-insertions repeat the original sequence. Locate its first
  // descriptor after growth, since promotion can change its address.
  auto count = parts.count_;
  auto *gap = make_gap(count, parts.size_, front && this != &parts);
  std::copy_n(parts.segments().data(), count, gap);
  extend_ = can_extend();
}

void buffer_chain::insert(buffer_chain &&parts, bool front) {
  if (this == &parts || parts.empty())
    return;
  require_idle();
  parts.require_idle();
  if (empty() && !parts.heap_.empty()) {
    heap_ = std::move(parts.heap_);
    head_ = parts.head_;
    count_ = parts.count_;
    size_ = parts.size_;
  } else {
    auto *gap = make_gap(parts.count_, parts.size_, front);
    auto *src = parts.data();
    std::move(src, src + parts.count_, gap);
  }
  extend_ = can_extend();
  // The destination keeps its write block even when it takes the vector.
  // Release the source's spare suffix so it cannot pin transferred payloads.
  parts.heap_.clear();
  parts.head_ = parts.count_ = parts.size_ = 0;
  parts.extend_ = false;
  parts.tail_ = {};
  parts.tail_owner_ = {};
  parts.spare_.reset();
  parts.next_capacity_ = parts.growth_.initial;
}

buffer_chain buffer_chain::split_to(std::size_t n) {
  require_idle();
  if (n > size_)
    invalid_buffer_range();
  if (n && n == size_)
    return std::move(*this);
  buffer_chain prefix(growth_);
  prefix.resource_ = resource_;
  if (!n)
    return prefix;
  auto *p = data();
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

  head_ += whole;
  count_ -= whole;
  size_ -= n;
  return prefix;
}

// Stage replacements before publishing them. A failed allocation leaves
// both the original segmentation and the current write window intact.
void buffer_chain::pack(std::size_t limit) {
  require_idle();
  if (count_ < 2 || limit < 2)
    return;
  auto parts = segments();
  buffer_chain packed;
  for (std::size_t first = 0; first < parts.size();) {
    auto n = parts[first].size();
    auto end = first + 1;
    while (n < limit && end < parts.size() && parts[end].size() <= limit - n) {
      n += parts[end].size();
      ++end;
    }
    if (end == first + 1) {
      if (!packed.empty())
        packed.append(parts[first]);
    } else {
      if (packed.empty())
        for (auto &part : parts.first(first))
          packed.append(part);
      packed.append(join(parts.subspan(first, end - first), n, resource_));
    }
    first = end;
  }
  if (packed.empty())
    return;
  local_ = std::move(packed.local_);
  heap_ = std::move(packed.heap_);
  head_ = 0;
  count_ = packed.count_;
  extend_ = can_extend();
}

bytes buffer_chain::join(std::span<const bytes> parts, std::size_t size,
                         std::pmr::memory_resource *resource) {
  auto joined = parts.front();
  for (const auto &part : parts.subspan(1)) {
    if (!joined.try_extend(part))
      break;
  }
  if (joined.size() == size)
    return joined;
  auto dest = resource ? bytes_mut::allocate(size, *resource)
                       : bytes_mut::allocate(size);
  for (auto &segment : parts)
    (void)dest.append(segment.view());
  return std::move(dest).freeze();
}

bytes buffer_chain::coalesce_impl(std::pmr::memory_resource *resource) const {
  if (empty())
    return {};
  return join(segments(), size_, resource);
}

bool cursor::advance_slow(std::size_t n) noexcept {
  if (n > remaining_)
    return false;
  remaining_ -= n;
  while (n) {
    auto step = std::min(n, chunk_.size());
    chunk_ = chunk_.subspan(step);
    if (chunk_.empty() && !parts_.empty()) {
      parts_ = parts_.subspan(1);
      if (!parts_.empty())
        chunk_ = parts_.front().view();
    }
    n -= step;
  }
  return true;
}

bool cursor::read_exact(std::span<std::byte> out) noexcept {
  return mbytes::read_exact(*this, out);
}
} // namespace mbytes
