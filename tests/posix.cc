#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

import std;
import mbytes.posix;

namespace {
void check(bool ok) {
  if (!ok) {
    std::cerr << "vectored I/O check failed\n";
    std::abort();
  }
}

void receive() {
  using namespace std::literals;
  int fd[2];
  check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
  std::array<iovec, 6> vec{};
  std::pmr::monotonic_buffer_resource resource;
  mbytes::buffer_chain input(resource, {.initial = 4, .limit = 4});
  input.append(mbytes::bytes::from_static("prefix"sv));
  check(!mbytes::prepare_iov(input, {}).size);
  check(!mbytes::prepare_iov(input, vec, 0).count);
  auto batch = mbytes::prepare_iov(input, vec, 21);
  check(batch.count == 6 && batch.size == 21 && vec.back().iov_len == 1);
  auto *second = static_cast<std::byte *>(vec[1].iov_base);
  check(!mbytes::prepare_iov(input, vec).count && !input.commit(22));
  check(::write(fd[0], "abcdef", 6) == 6);
  auto n = ::readv(fd[1], vec.data(), static_cast<int>(batch.count));
  check(n == 6);
  check(input.commit(n) && input.size() == 12 && input.segment_count() == 3);
  check(input.segments()[2].data() == second);
  auto first = input.split_to(9);
  check(first.size() == 9 && input.size() == 3);
  batch = mbytes::prepare_iov(input, vec, 20);
  check(batch.count == 6 && vec[0].iov_base == second + 2 &&
        vec[0].iov_len == 2 && vec[5].iov_len == 2);
  check(::write(fd[0], "0123456789abcdefghij", 20) == 20);
  msghdr message{};
  message.msg_iov = vec.data();
  message.msg_iovlen = batch.count;
  n = ::recvmsg(fd[1], &message, MSG_WAITALL);
  check(n == 20);
  check(input.commit(n) && input.size() == 23 && input.segment_count() == 7);
  check(input.segments()[1].data() == second &&
        input.segments()[1].size() == 4);
  check(mbytes::compare(mbytes::make_cursor(first),
                        mbytes::make_cursor("prefixabc"sv)) == 0);
  check(mbytes::compare(mbytes::make_cursor(input),
                        mbytes::make_cursor("def0123456789abcdefghij"sv)) == 0);
  auto *last = static_cast<std::byte *>(vec.back().iov_base);
  check(mbytes::prepare_iov(input, vec, 1).size == 1 &&
        vec[0].iov_base == last + 2);
  check(!input.commit(2) && input.commit(0));
  check(mbytes::prepare_iov(input, vec, 2).size == 2 &&
        vec[0].iov_base == last + 2);
  check(input.commit(0) && input.size() == 23);
  check(::close(fd[0]) == 0 && ::close(fd[1]) == 0);
}
} // namespace
int main() {
  receive();
  mbytes::buffer_chain chain, prefix, trailer;
  using namespace std::literals;
  check(mbytes::write_exact(prefix, mbytes::as_byte_span("head"sv)));
  chain.append(mbytes::bytes::from_static("body"sv));
  check(mbytes::write_exact(trailer, mbytes::as_byte_span("tail"sv)));
  chain.prepend(prefix);
  chain.append(std::move(trailer));
  check(chain.segments().front().data() == prefix.segments().front().data());

  mbytes::cursor input(chain);
  std::array<iovec, 2> vec{};
  check(mbytes::fill_iov(input, {}).count == 0);
  auto batch = mbytes::fill_iov(input, vec);
  check(batch.count == 2 && batch.size == 8 && input.remaining() == 12);
  check(vec[0].iov_base == chain.segments()[0].data());
  auto partial = input;
  check(partial.advance(5));
  auto rest = mbytes::fill_iov(partial, vec);
  check(rest.count == 2 && rest.size == 7 && vec[0].iov_len == 3);
  check(vec[0].iov_base == chain.segments()[1].data() + 1);

  std::array<std::string_view, 5> segments{"", "ab", "", "cdef", "next"};
  auto projected = mbytes::from_chunks(segments);
  auto frame = mbytes::take_prefix(projected, 5);
  check(frame && projected.chunk().size() == 1);
  auto one = mbytes::fill_iov(*frame, std::span{vec}.first(1));
  check(one.count == 1 && one.size == 2 && frame->remaining() == 5);
  check(frame->advance(1));
  auto suffix = mbytes::fill_iov(*frame, vec);
  check(suffix.count == 2 && suffix.size == 4 && vec[1].iov_len == 3);
  check(vec[1].iov_base == segments[3].data());

  int fd[2];
  check(::pipe(fd) == 0);
  while (input.remaining()) {
    auto ready = mbytes::fill_iov(input, vec);
    auto written = ::writev(fd[1], vec.data(), static_cast<int>(ready.count));
    check(written > 0 && input.advance(static_cast<std::size_t>(written)));
  }
  check(mbytes::fill_iov(input, vec).count == 0);
  check(::close(fd[1]) == 0);
  std::array<char, 12> received{};
  check(::read(fd[0], received.data(), received.size()) == 12);
  check(std::string_view(received.data(), received.size()) == "headbodytail");
  check(::close(fd[0]) == 0);
}
