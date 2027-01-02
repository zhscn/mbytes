import std;
import mbytes;

int main() {
  // The resource backs the encoded fields and must outlive their slices.
  alignas(64) std::array<std::byte, 4096> storage;
  std::pmr::monotonic_buffer_resource arena(storage.data(), storage.size(),
                                            std::pmr::null_memory_resource());
  auto receive = mbytes::bytes_mut::allocate(4096);
  constexpr std::array<unsigned char, 5> packet{0, 3, 'a', 'b', 'c'};
  if (!receive.append(std::as_bytes(std::span{packet})))
    return 1;
  auto message = std::move(receive).freeze();
  auto length = mbytes::cursor(message).read_be<std::uint16_t>();
  if (!length || *length != message.size() - 2)
    return 1;
  message.remove_prefix(2);

  // Forward the payload between two fields written into the same block.
  mbytes::buffer_chain reply(arena);
  if (!mbytes::write_be(reply, *length))
    return 1;
  reply.append(std::move(message));
  if (!mbytes::write_be<std::uint8_t>(reply, 0))
    return 1;
  std::printf("reply: %zu bytes in %zu segments\n", reply.size(),
              reply.segment_count());
  auto segments = reply.segments();
  return segments.size() == 3 &&
                 segments[0].data() + segments[0].size() == segments[2].data()
             ? 0
             : 1;
}
