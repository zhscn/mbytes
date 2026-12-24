#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string_view>
#include <sys/uio.h>
#include <unistd.h>

import mbytes.posix;

namespace {
void check(bool ok) {
  if (!ok) {
    std::fputs("vectored I/O check failed\n", stderr);
    std::abort();
  }
}
} // namespace
int main() {
  mbytes::buffer_chain chain;
  for (std::string_view text : {"head", "body", "tail"})
    chain.append(mbytes::bytes::copy(std::as_bytes(std::span{text})));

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
