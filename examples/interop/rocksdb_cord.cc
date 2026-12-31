#include <absl/strings/cord.h>
#include <absl/strings/cord_buffer.h>
#include <compare>
#include <cstddef>
#include <memory>
#include <ranges>
#include <rocksdb/slice.h>
#include <span>
#include <string_view>
#include <utility>

import mbytes;

struct cord_sink {
  absl::CordBuffer &buffer;

  mbytes::mutable_byte_span writable_tail() {
    auto tail = buffer.available();
    return std::as_writable_bytes(std::span{tail.data(), tail.size()});
  }
  bool commit(std::size_t n) {
    if (n > buffer.available().size())
      return false;
    buffer.IncreaseLengthBy(n);
    return true;
  }
};

bool append(mbytes::reader_ref input, mbytes::writer_ref output) {
  return mbytes::copy_to(input, output) != 0;
}

int main() {
  // Simulate a block cache pin. In a database read, Get supplies the pin.
  constexpr std::size_t size = 65536;
  int releases = 0;
  auto data = std::make_unique<char[]>(size);
  for (std::size_t i = 0; i < size; ++i)
    data[i] = static_cast<char>(i % 83 + 33);
  auto *base = data.get();
  auto pin = std::make_unique<rocksdb::PinnableSlice>();
  pin->PinSlice(
      rocksdb::Slice(base, size),
      [](void *p, void *count) {
        ++*static_cast<int *>(count);
        delete[] static_cast<char *>(p);
      },
      data.release(), &releases);
  auto block = mbytes::bytes::from_owner(std::move(pin), [](const auto &owner) {
    return mbytes::as_byte_span(std::string_view(owner->data(), owner->size()));
  });
  auto payload = block.slice(7, size - 7);
  block = {};
  if (releases || payload.data() != reinterpret_cast<std::byte *>(base + 7))
    return 1;

  absl::Cord cord;
  {
    auto input = mbytes::make_cursor(payload);
    while (input.remaining()) {
      auto buffer = absl::CordBuffer::CreateWithDefaultLimit(input.remaining());
      cord_sink sink{buffer};
      if (!append(mbytes::reader_ref(input), mbytes::writer_ref(sink)))
        return 1;
      cord.Append(std::move(buffer));
    }
  }
  auto pieces = cord.Chunks();
  auto stream = mbytes::from_chunks(pieces);
  static_assert(mbytes::byte_input<decltype(stream)>);
  auto back = mbytes::bytes_mut::allocate(payload.size());
  if (mbytes::copy_to(stream, back) != payload.size() ||
      !stream.chunk().empty() ||
      mbytes::compare(mbytes::make_cursor(back),
                      mbytes::make_cursor(payload)) != 0)
    return 1;
  payload = {};
  return releases == 1 ? 0 : 1;
}
