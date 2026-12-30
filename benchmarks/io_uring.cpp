// cardio - A header-only library for asynchronous processing in C++20.
// Copyright (c) Kouji Matsui (@kekyo@mi.kekyo.net)
// Under MIT.
// https://github.com/kekyo/cardio/

#include "cardio.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <ctime>
#include <netinet/in.h>
#include <string_view>

using cardio::io_uring_completion;
using cardio::promise;
namespace ur = cardio::io_urings;
using steady = std::chrono::steady_clock;

static std::size_t submissions;
static struct {
  unsigned copied, zero_copy, fallback;
  std::size_t peak_bytes;
  double wait_us, write_us, sync_us;
} transfers;

extern "C" int __real_io_uring_submit(::io_uring*);
extern "C" int __wrap_io_uring_submit(::io_uring* ring) {
  ++submissions;
  return __real_io_uring_submit(ring);
}

static int checked(int result) {
  if (result < 0) {
    throw std::system_error(-result, std::generic_category());
  }
  return result;
}

static void expect(int result, unsigned size) {
  if (static_cast<unsigned>(checked(result)) != size) {
    throw std::runtime_error("Unexpected completion size");
  }
}

template <typename Run>
static void measure(const char* name, unsigned depth, unsigned bytes,
                    unsigned rounds, Run run) {
  run();
  auto samples = std::vector<double>();
  samples.reserve(rounds);
  submissions = 0;
  transfers = {};
  const auto cpu = std::clock();
  const auto start = steady::now();
  for (unsigned i = 0; i != rounds; ++i) {
    const auto before = steady::now();
    run();
    samples.push_back(std::chrono::duration<double, std::micro>(
        steady::now() - before).count());
  }
  const auto seconds = std::chrono::duration<double>(steady::now() - start).count();
  const auto cpu_ms = 1000.0 * (std::clock() - cpu) / CLOCKS_PER_SEC;
  std::sort(samples.begin(), samples.end());
  auto percentile = [&](unsigned p) { return samples[(rounds * p - 1) / 100]; };
  std::printf("%s,%u,%u,%u,%zu,%.1f,%.1f,%.2f,%.2f,%.2f,%.2f,%u,%u,%u,%zu,%.2f,%.2f,%.2f\n",
      name, depth, bytes, rounds, submissions, rounds * depth / seconds,
      bytes * static_cast<double>(rounds) * depth / seconds / 1048576.0, cpu_ms,
      percentile(50), percentile(95), percentile(99),
      transfers.copied, transfers.zero_copy, transfers.fallback,
      transfers.peak_bytes, transfers.wait_us / rounds,
      transfers.write_us / rounds, transfers.sync_us / rounds);
}

// Isolate lookup from kernel time. Visit each outstanding id once per round.
static void lookups(unsigned rounds) {
  auto ring = cardio::internal::io_uring_ring_state(8);
  for (unsigned depth : {1, 4, 16, 64, 256}) {
    while (ring.operations.size() < depth) {
      ring.operations.push_back(
          std::make_shared<cardio::internal::io_uring_operation_state>());
    }
    measure("lookup", depth, 0, rounds, [&] {
      for (const auto& op : ring.operations) {
        if (ring.find_operation(op.get()) == ring.operations.end()) {
          throw std::runtime_error("Lost operation");
        }
      }
    });
  }
}

template <typename T>
static void finish(cardio::dispatcher_host& host, promise<T> task) {
  host.park();
  if (!task.is_ready()) throw std::runtime_error("Unfinished task");
  (void)task.try_result();
}

static promise<void> write_sync(cardio::io_uring& io, int fd,
                                std::span<const std::byte> data) {
  const auto before = steady::now();
  const auto written = co_await ur::write(io, fd, data);
  const auto after = steady::now();
  if (written != data.size()) throw std::runtime_error("Short write");
  co_await ur::fsync(io, fd);
  transfers.write_us += std::chrono::duration<double, std::micro>(after - before).count();
  transfers.sync_us += std::chrono::duration<double, std::micro>(steady::now() - after).count();
}

static void files(cardio::dispatcher_host& host, cardio::io_uring& io,
                  unsigned rounds, unsigned bytes) {
  using file = std::unique_ptr<std::FILE, int (*)(std::FILE*)>;
  auto inputs = std::vector<file>();
  auto data = std::vector<std::byte>(bytes, std::byte{42});
  for (unsigned depth : {1, 4, 16, 64, 256}) {
    while (inputs.size() < depth) {
      auto& input = inputs.emplace_back(std::tmpfile(), &std::fclose);
      if (!input) throw std::system_error(errno, std::generic_category());
      finish(host, ur::write(io, fileno(input.get()), data));
    }
    auto buffers = std::vector<std::byte>(depth * bytes);
    auto entries = std::vector<io_uring_sqe>(depth);
    for (bool read : {false, true}) {
      for (unsigned i = 0; i < depth; ++i) {
        if (read) {
          io_uring_prep_read(&entries[i], fileno(inputs[i].get()),
                             buffers.data() + i * bytes, bytes, 0);
        } else {
          io_uring_prep_nop(&entries[i]);
        }
      }
      auto results = std::vector<promise<io_uring_completion>>();
      results.reserve(depth);
      measure(read ? "read" : "nop", depth, read ? bytes : 0, rounds, [&] {
        for (const auto& entry : entries) {
          results.push_back(ur::submit(io, [&](io_uring_sqe* sqe) { *sqe = entry; }));
        }
        host.park();
        for (auto& p : results) expect(p.try_result()->result, read ? bytes : 0);
        results.clear();
      });
      measure(read ? "read-batch" : "nop-batch", depth, read ? bytes : 0, rounds, [&] {
        auto all = io.submit_batch(entries);
        host.park();
        for (const auto& cqe : *all.try_result()) expect(cqe.result, read ? bytes : 0);
      });
      measure(read ? "read-each" : "nop-each", depth, read ? bytes : 0, rounds, [&] {
        auto each = io.submit_batch_each(entries);
        host.park();
        for (auto& p : each) expect(p.try_result()->result, read ? bytes : 0);
      });
    }
  }
  const int fd = fileno(inputs.front().get());
  measure("write+sync", 1, bytes, rounds, [&] {
    finish(host, write_sync(io, fd, data));
  });
  measure("write+sync-linked", 1, bytes, rounds, [&] {
    finish(host, ur::write_all_and_sync(io, fd, data));
  });
}

struct socket_handle {
  int fd;
  explicit socket_handle(int value) : fd(value) {
    if (fd < 0) throw std::system_error(errno, std::generic_category());
  }
  socket_handle(const socket_handle&) = delete;
  ~socket_handle() { ::close(fd); }
};

static promise<void> receive(cardio::io_uring& io, int fd, std::size_t size) {
  auto buffer = std::array<std::byte, 64 * 1024>{};
  while (size) {
    const auto cqe = co_await ur::submit(io, [&](io_uring_sqe* sqe) {
      io_uring_prep_recv(sqe, fd, buffer.data(), std::min(buffer.size(), size), 0);
    });
    const auto n = checked(cqe.result);
    if (!n || !std::all_of(buffer.begin(), buffer.begin() + n,
                            [](std::byte b) { return b == std::byte{42}; })) {
      throw std::runtime_error("TCP data mismatch");
    }
    size -= n;
  }
}

enum class method { ordinary, wait, split };
using storage = std::shared_ptr<std::vector<std::byte>>;

static promise<void> transmit(cardio::io_uring& io, int fd, method mode,
                              const std::vector<storage>& buffers) {
  auto pending = std::vector<ur::send_zc_operation>();
  auto outstanding = std::size_t{0};
  try {
    for (const auto& buffer : buffers) {
      if (mode == method::split) outstanding += buffer->size();
      auto data = std::span<const std::byte>(*buffer);
      while (!data.empty()) {
        std::size_t n = 0;
        if (mode != method::ordinary) {
          try {
            if (mode == method::wait) {
              n = co_await ur::send_zc_and_wait(io, fd, {buffer, data});
              transfers.peak_bytes = buffer->size();
            } else {
              pending.push_back(ur::send_zc(io, fd, {buffer, data}, {},
                                            MSG_NOSIGNAL, true));
              transfers.peak_bytes = std::max(transfers.peak_bytes, outstanding);
              n = co_await pending.back().sent();
            }
          } catch (const std::system_error& error) {
            if (error.code().value() != EOPNOTSUPP && error.code().value() != EINVAL) throw;
            ++transfers.fallback;
            mode = method::ordinary;
          }
        }
        if (mode == method::ordinary) {
          const auto cqe = co_await ur::submit(io, [&](io_uring_sqe* sqe) {
            io_uring_prep_send(sqe, fd, data.data(), data.size(), MSG_NOSIGNAL);
          });
          n = checked(cqe.result);
        }
        if (!n || n > data.size()) throw std::runtime_error("Invalid send progress");
        data = data.subspan(n);
      }
    }
    if (!pending.empty()) {
      const auto before = steady::now();
      for (auto& send : pending) {
        const auto usage = co_await send.released();
        if (usage == ur::send_zc_usage::zero_copy) ++transfers.zero_copy;
        if (usage == ur::send_zc_usage::copied) ++transfers.copied;
      }
      transfers.wait_us += std::chrono::duration<double, std::micro>(
          steady::now() - before).count();
    }
  } catch (...) {
    ::shutdown(fd, SHUT_WR);
    throw;
  }
}

static void tcp(cardio::dispatcher_host& host, cardio::io_uring& io,
                unsigned rounds, unsigned bytes) {
  auto listener = socket_handle(::socket(AF_INET, SOCK_STREAM, 0));
  auto client = socket_handle(::socket(AF_INET, SOCK_STREAM, 0));
  auto addr = sockaddr_in{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  auto* address = reinterpret_cast<sockaddr*>(&addr);
  socklen_t length = sizeof(addr);
  if (::bind(listener.fd, address, length) || ::listen(listener.fd, 1) ||
      ::getsockname(listener.fd, address, &length) ||
      ::connect(client.fd, address, length)) {
    throw std::system_error(errno, std::generic_category());
  }
  auto server = socket_handle(::accept(listener.fd, nullptr, nullptr));
  for (unsigned depth : {1, 4}) {
    auto buffers = std::vector<storage>();
    for (unsigned i = 0; i < depth; ++i) {
      buffers.push_back(std::make_shared<std::vector<std::byte>>(bytes, std::byte{42}));
    }
    for (auto mode : {method::ordinary, method::wait, method::split}) {
      const auto* name = mode == method::ordinary ? "tcp" :
                         mode == method::wait ? "tcp-zc-wait" : "tcp-zc-split";
      measure(name, depth, bytes, rounds, [&] {
        auto reader = receive(io, server.fd, bytes * depth);
        finish(host, transmit(io, client.fd, mode, buffers));
        if (!reader.try_result()) throw std::runtime_error("Unfinished receive");
      });
    }
  }
}

int main(int argc, char** argv) {
  const auto rounds = argc > 1 ? std::stoul(argv[1]) : 50;
  const auto bytes = argc > 2 ? std::stoul(argv[2]) : 4096;
  if (!rounds || rounds > 100000 || !bytes || bytes > 1048576) return 2;
  cardio::dispatcher_host host;
  cardio::io_uring io(256);
  std::puts("operation,depth,bytes,rounds,submits,ops/s,MiB/s,cpu_ms,p50_us,p95_us,p99_us,"
            "copied,zero_copy,fallback,retained_bytes,release_wait_us,write_us,sync_us");
  if (argc < 4 || std::string_view(argv[3]) != "tcp") {
    lookups(rounds);
    files(host, io, rounds, bytes);
  }
  tcp(host, io, rounds, bytes);
}
