#include <cstddef>
#include <string_view>
#include <utility>
#include <vector>

#include "utils/fragment_range.hh"
#include "utils/fragmented_temporary_buffer.hh"

import mbytes;

template <FragmentedView V> class scylla_cursor {
  V pos_;

public:
  explicit scylla_cursor(V v) : pos_(std::move(v)) {
    skip_empty_fragments(pos_);
  }
  std::size_t remaining() const { return pos_.size_bytes(); }
  mbytes::byte_span chunk() const {
    if (pos_.empty())
      return {};
    return mbytes::as_byte_span(pos_.current_fragment());
  }
  bool advance(std::size_t n) {
    if (n > remaining())
      return false;
    if (n) {
      pos_.remove_prefix(n);
      skip_empty_fragments(pos_);
    }
    return true;
  }
};

int main() {
  std::vector<seastar::temporary_buffer<char>> parts;
  for (std::string_view s : {"", "a", "", "bcd"})
    parts.emplace_back(s.data(), s.size());
  fragmented_temporary_buffer owner(std::move(parts), 4);
  auto view = static_cast<fragmented_temporary_buffer::view>(owner);
  scylla_cursor input(view);
  auto prefix = mbytes::take_prefix(input, 3);
  return prefix && input.remaining() == 1 &&
                 mbytes::compare(
                     *prefix, mbytes::make_cursor(std::string_view{"abc"})) == 0
             ? 0
             : 1;
}
