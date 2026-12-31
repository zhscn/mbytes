#include <array>
#include <asio/io_context.hpp>
#include <asio/local/connect_pair.hpp>
#include <asio/local/stream_protocol.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <cstddef>
#include <cstdint>
#include <folly/io/IOBuf.h>
#include <memory>
#include <ranges>
#include <string_view>
#include <utility>

import mbytes;

using socket_type = asio::local::stream_protocol::socket;

// Asio accepts a single const_buffer as well as collections of buffers.
template <class Buffers> auto from_asio(Buffers &input) {
  auto sequence = std::ranges::subrange(asio::buffer_sequence_begin(input),
                                        asio::buffer_sequence_end(input));
  return mbytes::from_chunks(
      sequence, [](asio::const_buffer b) -> mbytes::byte_span {
        return {static_cast<const std::byte *>(b.data()), b.size()};
      });
}

// Each frame starts with a two-byte big-endian length. The final IOBuf may
// also contain bytes from the next frame.
bool send_frame(socket_type &socket, std::shared_ptr<const folly::IOBuf> owner,
                bool &complete) {
  auto input = mbytes::from_chunks(
      *owner, [](folly::ByteRange b) { return mbytes::as_byte_span(b); });
  auto length = mbytes::read_be<std::uint16_t>(input);
  if (!length)
    return false;
  auto body = mbytes::take_prefix(input, *length);
  if (!body)
    return false;

  std::array<asio::const_buffer, 16> buffers{};
  std::size_t count = 0;
  auto rest = mbytes::for_each_chunk_while(*body, [&](auto chunk) {
    if (count == buffers.size())
      return false;
    buffers[count++] = {chunk.data(), chunk.size()};
    return true;
  });
  if (!rest.chunk().empty() || mbytes::compare(from_asio(buffers), *body) != 0)
    return false;

  // Asio copies the descriptors. The completion handler keeps their payload
  // alive.
  asio::async_write(
      socket, buffers,
      [keep = std::move(owner), &complete, n = *length](auto ec, auto written) {
        complete = !ec && written == n;
      });
  return true;
}

int main() {
  asio::io_context ctx;
  socket_type tx(ctx), rx(ctx);
  asio::local::connect_pair(tx, rx);
  auto packet = folly::IOBuf::copyBuffer("\0", 1);
  packet->appendToChain(folly::IOBuf::copyBuffer("\005ab", 3));
  packet->appendToChain(folly::IOBuf::create(0));
  packet->appendToChain(folly::IOBuf::copyBuffer("cdenext", 7));
  bool sent = false;
  if (!send_frame(tx, std::move(packet), sent))
    return 1;
  auto buffer = mbytes::bytes_mut::allocate(5);
  auto tail = buffer.writable_tail();
  bool received = false;
  asio::async_read(
      rx, asio::buffer(tail.data(), tail.size()),
      [&](auto ec, auto n) { received = !ec && buffer.commit(n); });
  ctx.run();
  auto result = std::move(buffer).freeze();
  return sent && received &&
                 mbytes::compare(
                     mbytes::make_cursor(result),
                     mbytes::make_cursor(std::string_view{"abcde"})) == 0
             ? 0
             : 1;
}
