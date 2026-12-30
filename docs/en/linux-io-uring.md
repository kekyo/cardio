# Implementing Asynchronous I/O With Linux io_uring

On Linux, you can implement fully asynchronous I/O using io_uring.
This feature is disabled by default.
To use it, define `CARDIO_WITH_LINUX_IO_URING=1`, install the liburing development headers and library, and link `liburing`.
For example, on Debian/Ubuntu, you can install them with APT packages as follows:

```bash
sudo apt update
sudo apt install -y liburing-dev pkg-config
```

At compile time, define `CARDIO_WITH_LINUX_IO_URING=1` and pass the liburing
compile and link options with `pkg-config`:

```bash
g++ -std=c++20 -Iinclude -DCARDIO_WITH_LINUX_IO_URING=1 app.cpp -o app $(pkg-config --cflags --libs liburing)
```

The following example copies a file asynchronously using io_uring.
To use io_uring, initialize the `cardio::io_uring` structure and use
supplemental functions in the `cardio::io_urings` namespace:

```cpp
#include <array>
#include <cstddef>
#include <fcntl.h>
#include <span>
#include <stdexcept>
#include <unistd.h>

// Asynchronous file copy using io_uring.
static cardio::promise<void> main_async() noexcept {
  // Prepare a buffer.
  auto buffer = std::array<std::byte, 4096>{};
  auto bytes = std::as_writable_bytes(std::span(buffer));

  // Prepare io_uring.
  cardio::io_uring io;

  // Open the source and destination fds.
  auto source_fd = open("input.bin", O_RDONLY);
  auto destination_fd = open("output.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);

  while (true) {
    // Read asynchronously from source_fd.
    auto read_size = co_await cardio::io_urings::read(io, source_fd, bytes);
    if (read_size == 0) {
      break;
    }

    // Write only the read range asynchronously to destination_fd.
    auto remaining = std::span<const std::byte>(bytes.data(), read_size);
    while (!remaining.empty()) {
      auto write_size =
          co_await cardio::io_urings::write(io, destination_fd, remaining);
      if (write_size == 0) {
        throw std::runtime_error("write made no progress");
      }
      remaining = remaining.subspan(write_size);
    }
  }

  close(source_fd);
  close(destination_fd);
}

int main() {
  cardio::dispatcher_host d;

  // Start asynchronous file copy.
  auto p = main_async();
  (void)p;

  // Wait for io_uring completion events in addition to promise continuations.
  d.park();

  return 0;
}
```

- `cardio::io_uring` owns the queue and coordinates with the dispatcher.
- `io.submit<T>()` and `cardio::io_urings::submit()` can be used to submit a
  single operation directly with liburing's SQE preparation functions.
- `cardio::io_urings::read()` and `cardio::io_urings::write()` submit I/O requests to
  io_uring and return `promise<std::size_t>`, which returns the actual read or
  write size on completion.
  Other supplemental functions cover fsync, open/close/statx, and path mutation
  operations. See [Supplemental Functions](./helpers-and-primitives.md#supplemental-functions).
- Path-based helpers copy path strings and keep them alive until completion.
- In exception-enabled builds, `cancellation` can be passed to single-shot
  helpers such as `read()` and `write()`.
  On cancellation, the returned promise is completed as a failure with
  `canceled_exception`, and a cancel request is submitted to io_uring if possible.
  Native I/O may still be in progress. Keep any memory the kernel still
  accesses alive.
- When `read()` or `write()` fails, the `promise` throws an exception.
  This also applies when the running kernel does not support a submitted
  operation and io_uring reports a negative CQE result.
  Note that exception handling is omitted in the code example above.

## Submitting independent operations together

A submission queue entry (SQE) describes a request. The kernel returns its
result in a completion queue entry (CQE). Use `submit_batch()` to submit
independent operations in one call. For example, give each read its own
offset when reading two regions of the same file.

```cpp
std::array<std::byte, 4096> first{}, second{};
auto results = co_await io.submit_batch(
    [&](io_uring_sqe* sqe) {
      io_uring_prep_read(sqe, fd, first.data(), first.size(), 0);
    },
    [&](io_uring_sqe* sqe) {
      io_uring_prep_read(sqe, fd, second.data(), second.size(), 8192);
    });
for (const auto& cqe : results) {
  if (cqe.result < 0) {
    throw std::system_error(-cqe.result, std::generic_category());
  }
}
```

Once every request has finished, the result is a
`std::vector<cardio::io_uring_completion>` in input order. Each `result`
contains the actual transfer count or a negative error code. Check the byte
counts as well as the errors, since a successful read can be short.

For a dynamic number of requests, pass a prepared array or
`std::vector<io_uring_sqe>`. To await individual results, use
`auto tasks = io.submit_batch_each(entries);` and `co_await tasks[i]` in
any order. cardio copies the SQEs on submission. Keep each descriptor and
the memory referenced by its SQE valid until that request finishes.

## Running operations in order

Use `submit_linked()` to [execute requests in sequence](https://man7.org/linux/man-pages/man7/io_uring_linked_requests.7.html).
This example synchronizes a file after writing to it.

```cpp
auto results = co_await io.submit_linked(
    [&](io_uring_sqe* sqe) {
      io_uring_prep_write(sqe, fd, first.data(), first.size(), 0);
    },
    [&](io_uring_sqe* sqe) { io_uring_prep_fsync(sqe, fd, 0); });
```

An error or a short transfer can cause later operations to return
`-ECANCELED`. Check the write count and the sync result separately.
Earlier writes remain in effect.

To write the entire buffer at the current file offset and synchronize the
file, use `co_await cardio::io_urings::write_all_and_sync(io, fd, first);`.
This synchronizes even for an empty buffer. Pass `IORING_FSYNC_DATASYNC`
as the fourth argument for a data-only sync. Serialize access to the file
offset. After a short write the helper resumes at the known position. It
fails if it cannot determine that position, the write makes no progress,
or the sync fails.

### Requirements for batches and chains

- Each request must produce exactly one CQE. cardio sets `user_data` and
  link flags. Do not suppress successful completions.
- The entire group must fit in the submission queue. Otherwise it fails
  with `EBUSY` before submission. If the kernel [accepts only a prefix](https://man7.org/linux/man-pages/man3/io_uring_submit.3.html),
  cardio collects those completions and reports `-ECANCELED` for the rest.
- In exception-enabled builds, pass a `cancellation` signal after the SQE
  array. An already canceled signal rejects the operation with
  `canceled_exception`. After submission, cancellation is best effort.
  Each submitted request retains its native result.
- `submit_batch()`, `submit_batch_each()`, and `submit_linked()` are also
  available with `CARDIO_WITH_SUPPLEMENTAL=0`.
- The examples on this page use exceptions. In [exception-disabled builds](./build-options.md#exception-disabled-builds)
  cancellation signals are ignored by these operations. Errors that require
  an exception terminate the program.

## Reusing send buffers

[SEND_ZC](https://man7.org/linux/man-pages/man3/io_uring_prep_send_zc.3.html)
can avoid copying socket data. The kernel can still reference the source
after reporting the send count. cardio shares ownership of the storage until
it can be reused.

Use `send_zc_and_wait()` to wait for both transfer and release.

```cpp
auto data = std::make_shared<std::vector<std::byte>>(65536);
auto sent = co_await cardio::io_urings::send_zc_and_wait(io, socket_fd, data);
```

Use `send_zc()` to obtain the send result earlier. In this example, the
caller waits for release even when the send fails, then rethrows the error.

```cpp
auto op = cardio::io_urings::send_zc(io, socket_fd, data, {}, MSG_NOSIGNAL, true);
std::size_t sent = 0;
std::exception_ptr error;
try {
  sent = co_await op.sent();
} catch (...) {
  error = std::current_exception();
}
auto usage = co_await op.released();
if (error) std::rethrow_exception(error);
```

- `sent()` reports the byte count for one send. To continue after a short
  send, pass the owner and the remaining range using
  `cardio::io_urings::send_buffer{data, std::span(*data).subspan(sent)}`.
  Skip the same prefix if switching to an ordinary send.
- Keep the bytes unchanged and their addresses stable until `released()`
  completes. Release does not imply receipt by the peer.
- The fourth argument is a cancellation signal. The fifth sets socket
  flags and defaults to `MSG_NOSIGNAL`. Cancellation cannot undo a transfer.
  cardio collects any required notification even if you drop the operation.
  Shutdown can wait for this notification.
- Set the sixth argument to `true` to request a copy report where supported.
  `released()` then returns `send_zc_usage::zero_copy` or `copied`.
  Without a report, the result is `unknown`. [Loopback can involve copying](https://docs.kernel.org/networking/msg_zerocopy.html#loopback).
- Unsupported sends fail. The caller decides whether to use ordinary sends.

## Implementing Additional io_uring Operations

If cardio does not provide a dedicated helper for an io_uring operation you
want to use, you can still build a small helper with the public
`cardio::io_uring::submit<T>()` API.
For example, the following user-defined helper submits `IORING_OP_MADVISE`:

```cpp
#include <cstddef>
#include <system_error>
#include <sys/mman.h>

static cardio::promise<void> madvise_async(
    cardio::io_uring& io,
    void* address,
    std::size_t length,
    int advice) {
  return io.submit<void>(
    [address, length, advice](::io_uring_sqe* sqe) {
      io_uring_prep_madvise(
          sqe,
          address,
          static_cast<off_t>(length),
          advice);
    },
    [](cardio::io_uring_completion completion) {
      if (completion.result < 0) {
        throw std::system_error(
            -completion.result,
            std::generic_category(),
            "io_uring madvise failed");
      }
    });
}
```

This pattern works well for single-shot operations that complete with one CQE
and do not require extra `io_uring_register_*()` setup. The caller must keep
any memory, path strings, or other pointers used by the SQE valid until the
native operation completes.

Do not pass operations that require multiple CQEs or linked SQEs to
single-shot `submit()`. Multishot operations and buffer or file registration
are unsupported.

---

[All guides](../../README.md#documentation) · [日本語](../ja/linux-io-uring.md)
