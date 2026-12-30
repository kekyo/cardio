// cardio - A header-only library for asynchronous processing in C++20.
// Copyright (c) Kouji Matsui (@kekyo@mi.kekyo.net)
// Under MIT.
// https://github.com/kekyo/cardio/

#include "cardio.h"
#include "test_helpers.h"

#include <cstdio>

#if CARDIO_WITH_LINUX_IO_URING
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#endif

//-----------------------------------------------------------------------------------------------

#if CARDIO_WITH_LINUX_IO_URING
static bool fail_next_submit;
static const rlimit* restore_file_limit;
static unsigned submissions;

extern "C" int __real_io_uring_submit(::io_uring*);
extern "C" int __wrap_io_uring_submit(::io_uring* ring) {
  ++submissions;
  if (restore_file_limit && submissions == 2) {
    CHECK_EQ(::setrlimit(RLIMIT_FSIZE, restore_file_limit), 0);
  }
  if (std::exchange(fail_next_submit, false)) return -EIO;
  return __real_io_uring_submit(ring);
}

struct temp_file {
  std::string path;
  int fd = -1;

  temp_file() = default;

  temp_file(const temp_file&) = delete;
  temp_file& operator=(const temp_file&) = delete;

  temp_file(temp_file&& other) noexcept
      : path(std::move(other.path)), fd(std::exchange(other.fd, -1)) {}

  temp_file& operator=(temp_file&& other) noexcept {
    if (this == &other) {
      return *this;
    }

    cleanup();
    path = std::move(other.path);
    fd = std::exchange(other.fd, -1);
    return *this;
  }

  ~temp_file() {
    cleanup();
  }

  void cleanup() noexcept {
    if (fd >= 0) {
      (void)::close(fd);
      fd = -1;
    }
    if (!path.empty()) {
      (void)::unlink(path.c_str());
      path.clear();
    }
  }
};

struct temp_dir {
  std::string path;

  temp_dir() = default;

  temp_dir(const temp_dir&) = delete;
  temp_dir& operator=(const temp_dir&) = delete;

  temp_dir(temp_dir&& other) noexcept
      : path(std::move(other.path)) {}

  temp_dir& operator=(temp_dir&& other) noexcept {
    if (this == &other) {
      return *this;
    }

    cleanup();
    path = std::move(other.path);
    return *this;
  }

  ~temp_dir() {
    cleanup();
  }

  void cleanup() noexcept {
    if (!path.empty()) {
      (void)::rmdir(path.c_str());
      path.clear();
    }
  }
};

static bool is_io_uring_unavailable(const std::system_error& error) {
  const auto value = error.code().value();
  return value == ENOSYS || value == EPERM || value == EACCES ||
         value == EOPNOTSUPP;
}

static void close_fd(int& fd) {
  if (fd >= 0) {
    CHECK_EQ(::close(fd), 0);
    fd = -1;
  }
}

static void write_all(int fd, const char* data, std::size_t size) {
  auto offset = std::size_t{0};
  while (offset < size) {
    const auto written = ::write(fd, data + offset, size - offset);
    CHECK(written > 0);
    offset += static_cast<std::size_t>(written);
  }
}

static std::string read_file_contents(int fd) {
  CHECK_EQ(::lseek(fd, 0, SEEK_SET), static_cast<off_t>(0));

  auto result = std::string{};
  auto buffer = std::array<char, 64>{};
  while (true) {
    const auto read_size = ::read(fd, buffer.data(), buffer.size());
    CHECK(read_size >= 0);
    if (read_size == 0) {
      return result;
    }
    result.append(buffer.data(), static_cast<std::size_t>(read_size));
  }
}

static temp_file make_temp_file(const char* content) {
  auto file = temp_file{};
  auto path_template = std::array<char, 36>{};
  const auto prefix = std::string{"/tmp/cardio_io_uring_test_XXXXXX"};
  std::memcpy(path_template.data(), prefix.c_str(), prefix.size() + 1);

  file.fd = ::mkstemp(path_template.data());
  CHECK(file.fd >= 0);
  file.path = path_template.data();

  if (content != nullptr) {
    write_all(file.fd, content, std::strlen(content));
    CHECK_EQ(::lseek(file.fd, 0, SEEK_SET), static_cast<off_t>(0));
  }

  return file;
}

static temp_dir make_temp_dir() {
  auto dir = temp_dir{};
  auto path_template = std::array<char, 35>{};
  const auto prefix = std::string{"/tmp/cardio_io_uring_dir_XXXXXX"};
  std::memcpy(path_template.data(), prefix.c_str(), prefix.size() + 1);

  auto* path = ::mkdtemp(path_template.data());
  CHECK(path != nullptr);
  dir.path = path;
  return dir;
}

template <typename Promise>
static void check_canceled(Promise& promise) {
  CHECK(promise.is_ready());

  auto caught = false;
  try {
    (void)promise.unsafe_result();
  } catch (const cardio::canceled_exception&) {
    caught = true;
  }
  CHECK(caught);
}

template <typename Promise>
static void check_invalid_argument(Promise& promise) {
  CHECK(promise.is_ready());

  auto caught = false;
  try {
    (void)promise.unsafe_result();
  } catch (const std::invalid_argument&) {
    caught = true;
  }
  CHECK(caught);
}

//-----------------------------------------------------------------------------------------------

static void read_returns_file_contents() {
  auto file = make_temp_file("hello");
  auto buffer = std::array<char, 5>{};
  auto bytes = std::as_writable_bytes(std::span(buffer));

  test_dispatcher_host dispatcher;
  cardio::io_uring io;
  auto p = cardio::io_urings::read(io, file.fd, bytes);
  dispatcher.park();

  CHECK(p.is_ready());
  CHECK_EQ(p.unsafe_result(), std::size_t{5});
  CHECK_EQ(std::string(buffer.data(), buffer.size()), std::string("hello"));
}

//-----------------------------------------------------------------------------------------------

static void write_persists_file_contents() {
  auto file = make_temp_file("");
  const auto content = std::string{"written"};
  const auto bytes =
      std::as_bytes(std::span(content.data(), content.size()));

  test_dispatcher_host dispatcher;
  cardio::io_uring io;
  auto p = cardio::io_urings::write(io, file.fd, bytes);
  dispatcher.park();

  CHECK(p.is_ready());
  CHECK_EQ(p.unsafe_result(), content.size());
  CHECK_EQ(read_file_contents(file.fd), content);
}

//-----------------------------------------------------------------------------------------------

static void empty_spans_resolve_immediately() {
  test_dispatcher_host dispatcher;
  cardio::io_uring io;

  auto read_p = cardio::io_urings::read(
      io, STDIN_FILENO, std::span<std::byte>{});
  CHECK(read_p.is_ready());
  CHECK_EQ(read_p.unsafe_result(), std::size_t{0});

  auto write_p = cardio::io_urings::write(
      io, STDOUT_FILENO, std::span<const std::byte>{});
  CHECK(write_p.is_ready());
  CHECK_EQ(write_p.unsafe_result(), std::size_t{0});
}

//-----------------------------------------------------------------------------------------------

static void submit_requires_current_dispatcher() {
  cardio::io_uring io;

  auto caught = false;
  try {
    auto promise =
        cardio::io_urings::read(io, STDIN_FILENO, std::span<std::byte>{});
    (void)promise;
  } catch (const std::runtime_error& exception) {
    caught = exception.what() == std::string("cardio: no active dispatcher");
  }

  CHECK(caught);
}

//-----------------------------------------------------------------------------------------------

static void closed_fd_fails_with_system_error() {
  auto file = make_temp_file("");
  test_dispatcher_host dispatcher;
  cardio::io_uring io;

  const auto closed_fd = file.fd;
  close_fd(file.fd);

  auto buffer = std::array<char, 1>{};
  auto bytes = std::as_writable_bytes(std::span(buffer));

  auto p = cardio::io_urings::read(io, closed_fd, bytes);
  dispatcher.park();

  CHECK(p.is_ready());

  auto caught = false;
  try {
    (void)p.unsafe_result();
  } catch (const std::system_error&) {
    caught = true;
  }
  CHECK(caught);
}

//-----------------------------------------------------------------------------------------------

static void validation_failures_reject_promises() {
  test_dispatcher_host dispatcher;
  cardio::io_uring io;

  auto buffer = std::array<char, 1>{};
  auto bytes = std::as_writable_bytes(std::span(buffer));
  auto negative_fd_p = cardio::io_urings::read(io, -1, bytes);
  check_invalid_argument(negative_fd_p);

  struct statx stat_buffer {};
  auto invalid_dfd_p = cardio::io_urings::statx(
      io, -2, std::string{"unused"}, 0, STATX_SIZE, stat_buffer);
  check_invalid_argument(invalid_dfd_p);

  const auto too_large =
      static_cast<std::size_t>(std::numeric_limits<unsigned>::max()) + 1;
  auto too_large_span =
      std::span<std::byte>(reinterpret_cast<std::byte*>(1), too_large);
  auto too_large_p =
      cardio::io_urings::read(io, STDIN_FILENO, too_large_span);
  check_invalid_argument(too_large_p);
}

//-----------------------------------------------------------------------------------------------

static void cancellation_overloads_fail_when_already_canceled() {
  auto file = make_temp_file("cancel");
  test_dispatcher_host dispatcher;
  cardio::io_uring io;
  cardio::cancellation_source source;
  CHECK(source.cancel());

  auto buffer = std::array<char, 1>{};
  auto bytes = std::as_writable_bytes(std::span(buffer));
  auto read_p =
      cardio::io_urings::read(
          io, file.fd, bytes, source.get_cancellation());
  check_canceled(read_p);

  auto open_p =
      cardio::io_urings::open(
          io, file.path, O_RDONLY, 0, source.get_cancellation());
  check_canceled(open_p);
}

//-----------------------------------------------------------------------------------------------

static void multiple_operations_complete_on_one_dispatcher() {
  auto source = make_temp_file("abc");
  auto destination = make_temp_file("");
  auto read_buffer = std::array<char, 3>{};
  auto read_bytes = std::as_writable_bytes(std::span(read_buffer));
  const auto write_content = std::string{"xyz"};
  const auto write_bytes =
      std::as_bytes(std::span(write_content.data(), write_content.size()));

  test_dispatcher_host dispatcher;
  cardio::io_uring io;
  auto read_p = cardio::io_urings::read(io, source.fd, read_bytes);
  auto write_p = cardio::io_urings::write(io, destination.fd, write_bytes);
  dispatcher.park();

  CHECK(read_p.is_ready());
  CHECK(write_p.is_ready());
  CHECK_EQ(read_p.unsafe_result(), std::size_t{3});
  CHECK_EQ(write_p.unsafe_result(), write_content.size());
  CHECK_EQ(std::string(read_buffer.data(), read_buffer.size()), std::string("abc"));
  CHECK_EQ(read_file_contents(destination.fd), write_content);
}

//-----------------------------------------------------------------------------------------------

static void fsync_resolves_without_value() {
  auto file = make_temp_file("sync");
  test_dispatcher_host dispatcher;
  cardio::io_uring io;

  auto p = cardio::io_urings::fsync(io, file.fd);
  auto flags_p = cardio::io_urings::fsync(io, file.fd, 0);
  dispatcher.park();

  CHECK(p.is_ready());
  p.unsafe_result();
  CHECK(flags_p.is_ready());
  flags_p.unsafe_result();
}

//-----------------------------------------------------------------------------------------------

static void statx_helper_reads_file_metadata() {
  auto file = make_temp_file("data");
  struct statx stat_buffer {};
  test_dispatcher_host dispatcher;
  cardio::io_uring io;

  auto statx_p = cardio::io_urings::statx(
      io, AT_FDCWD, file.path, 0, STATX_SIZE, stat_buffer);
  dispatcher.park();

  CHECK(statx_p.is_ready());
  statx_p.unsafe_result();
  CHECK_EQ(stat_buffer.stx_size, std::uint64_t{4});
}

//-----------------------------------------------------------------------------------------------

static void open_and_close_helpers_manage_file_descriptors() {
  auto file = make_temp_file("opened");
  test_dispatcher_host dispatcher;
  cardio::io_uring io;

  auto open_p = cardio::io_urings::open(io, file.path, O_RDONLY);
  dispatcher.park();

  CHECK(open_p.is_ready());
  auto opened_fd = open_p.unsafe_result();
  CHECK(opened_fd >= 0);

  auto buffer = std::array<char, 6>{};
  CHECK_EQ(
      ::read(opened_fd, buffer.data(), buffer.size()),
      static_cast<ssize_t>(buffer.size()));
  CHECK_EQ(std::string(buffer.data(), buffer.size()), std::string("opened"));

  auto close_p = cardio::io_urings::close(io, opened_fd);
  dispatcher.park();
  opened_fd = -1;

  CHECK(close_p.is_ready());
  close_p.unsafe_result();
}

//-----------------------------------------------------------------------------------------------

static void path_mutation_helpers_update_filesystem() {
  auto dir = make_temp_dir();
  const auto first_path = dir.path + "/first";
  const auto renamed_path = dir.path + "/renamed";
  const auto subdir_path = dir.path + "/subdir";

  test_dispatcher_host dispatcher;
  cardio::io_uring io;

  auto open_p = cardio::io_urings::open(
      io, first_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  dispatcher.park();
  CHECK(open_p.is_ready());
  auto fd = open_p.unsafe_result();
  write_all(fd, "x", 1);
  close_fd(fd);

  auto rename_p = cardio::io_urings::rename(io, first_path, renamed_path);
  dispatcher.park();
  CHECK(rename_p.is_ready());
  rename_p.unsafe_result();
  CHECK(::access(first_path.c_str(), F_OK) == -1);
  CHECK_EQ(::access(renamed_path.c_str(), F_OK), 0);

  auto mkdir_p = cardio::io_urings::mkdir(io, subdir_path, 0755);
  dispatcher.park();
  CHECK(mkdir_p.is_ready());
  mkdir_p.unsafe_result();
  CHECK_EQ(::access(subdir_path.c_str(), F_OK), 0);

  auto unlink_file_p = cardio::io_urings::unlink(io, renamed_path);
  dispatcher.park();
  CHECK(unlink_file_p.is_ready());
  unlink_file_p.unsafe_result();
  CHECK_EQ(::rmdir(subdir_path.c_str()), 0);
}

//-----------------------------------------------------------------------------------------------

static void failed_preparation_or_submission_does_not_leak_a_write() {
  test_dispatcher_host dispatcher;
  cardio::io_uring io(2);
  auto file = make_temp_file("unchanged");
  for (bool fail_submission : {false, true}) {
    fail_next_submit = fail_submission;
    auto failed = cardio::io_urings::submit(io, [&](::io_uring_sqe* sqe) {
      ::io_uring_prep_write(sqe, file.fd, "lost", 4, 0);
      if (!fail_submission) throw std::runtime_error("prepare");
    });
    CHECK(failed.is_ready());
    try {
      (void)failed.try_result();
      CHECK(false);
    } catch (const std::system_error& error) {
      CHECK(fail_submission);
      CHECK_EQ(error.code().value(), EIO);
    } catch (const std::runtime_error&) {
      CHECK(!fail_submission);
    }
    auto next = cardio::io_urings::submit(io, ::io_uring_prep_nop);
    dispatcher.park();
    CHECK_EQ(next.try_result()->result, 0);
    CHECK_EQ(read_file_contents(file.fd), "unchanged");
  }
}

static void batches_preserve_order_and_independent_errors() {
  test_dispatcher_host host;
  cardio::io_uring io(4);
  auto file = make_temp_file("abcdef");
  char first[2]{}, last[3]{};
  submissions = 0;
  auto results = io.submit_batch(
      [&](io_uring_sqe* sqe) { io_uring_prep_read(sqe, file.fd, first, 2, 4); },
      [&](io_uring_sqe* sqe) { io_uring_prep_read(sqe, -1, first, 2, 0); },
      [&](io_uring_sqe* sqe) { io_uring_prep_read(sqe, file.fd, last, 3, 0); });
  CHECK_EQ(submissions, 1u);
  host.park();
  CHECK(results.is_ready());
  const auto& entries = *results.try_result();
  CHECK_EQ(entries.size(), 3u);
  CHECK_EQ(entries[0].result, 2);
  CHECK_EQ(entries[1].result, -EBADF);
  CHECK_EQ(entries[2].result, 3);
  CHECK_EQ(std::string(first, 2), "ef");
  CHECK_EQ(std::string(last, 3), "abc");
  auto empty = io.submit_batch();
  CHECK(empty.try_result()->empty());
}

static cardio::promise<void> finish_independent_read(
    cardio::io_uring& io, int writer,
    std::vector<cardio::promise<cardio::io_uring_completion>>& tasks) {
  CHECK_EQ((co_await tasks[1]).result, 0);
  CHECK(!tasks[0].is_ready());
  const char byte = 'x';
  CHECK_EQ(co_await cardio::io_urings::write(
      io, writer, std::as_bytes(std::span(&byte, 1))), 1u);
  CHECK_EQ((co_await tasks[0]).result, 1);
}

static void batch_members_can_be_awaited_individually() {
  test_dispatcher_host host;
  cardio::io_uring io;
  int fds[2];
  CHECK_EQ(::pipe(fds), 0);
  char data{};
  auto entries = std::array<io_uring_sqe, 2>{};
  io_uring_prep_read(&entries[0], fds[0], &data, 1, 0);
  io_uring_prep_nop(&entries[1]);
  auto tasks = io.submit_batch_each(entries);
  auto done = finish_independent_read(io, fds[1], tasks);
  host.park();
  CHECK(done.try_result());
  CHECK_EQ(data, 'x');
  close_fd(fds[0]);
  close_fd(fds[1]);
}

static void batches_reject_incomplete_preparation_and_excess_entries() {
  test_dispatcher_host host;
  cardio::io_uring io(2);
  auto file = make_temp_file("original");
  auto write = [&](io_uring_sqe* sqe) {
    io_uring_prep_write(sqe, file.fd, "lost", 4, 0);
  };
  submissions = 0;
  auto large = io.submit_batch(write, write, write);
  try {
    (void)large.try_result();
    CHECK(false);
  } catch (const std::system_error& e) {
    CHECK_EQ(e.code().value(), EBUSY);
  }
  auto failed = io.submit_batch(write, [](io_uring_sqe*) {
    throw std::runtime_error("bad entry");
  });
  try {
    (void)failed.try_result();
    CHECK(false);
  } catch (const std::runtime_error&) {
  }
  CHECK_EQ(submissions, 0u);
  auto next = io.submit_batch(io_uring_prep_nop);
  host.park();
  CHECK_EQ(next.try_result()->front().result, 0);
  CHECK_EQ(read_file_contents(file.fd), "original");
}

static void a_short_submit_never_replays_the_suffix() {
  test_dispatcher_host host;
  cardio::io_uring io(4);
  auto file = make_temp_file("intact");
  // Without IORING_SETUP_SUBMIT_ALL, a malformed request stops consumption
  // at that SQE. The earlier NOP still has a real completion to collect.
  auto batch = io.submit_batch(io_uring_prep_nop,
      [](io_uring_sqe* sqe) { sqe->opcode = 0xff; },
      [&](io_uring_sqe* sqe) { io_uring_prep_write(sqe, file.fd, "error", 5, 0); });
  auto next = io.submit_batch(io_uring_prep_nop);
  host.park();
  const auto& results = *batch.try_result();
  CHECK_EQ(results[0].result, 0);
  CHECK_EQ(results[1].result, -EINVAL);
  CHECK_EQ(results[2].result, -ECANCELED);
  CHECK_EQ(next.try_result()->front().result, 0);
  CHECK_EQ(read_file_contents(file.fd), "intact");
}

static void completing_a_batch_disarms_its_deadline() {
  test_dispatcher_host host;
  cardio::io_uring io;
  auto limit = cardio::cancellations::timeout(60000);
  auto entries = std::array<io_uring_sqe, 2>{};
  for (auto& sqe : entries) io_uring_prep_nop(&sqe);
  auto result = io.submit_batch(entries, limit.get_cancellation());
  host.park();
  CHECK_EQ(result.try_result()->at(1).result, 0);
  CHECK(!limit.get_cancellation().is_cancellation_requested());
}

static void unparked_dispatcher_detaches_batch_cancellation() {
  auto entries = std::array<io_uring_sqe, 1>{};
  io_uring_prep_nop(&entries[0]);
  {
    test_dispatcher_host host;
    cardio::io_uring io;
    auto limit = cardio::cancellations::timeout(60000);
    (void)io.submit_batch(entries, limit.get_cancellation());
  }

  // Both the queue and the source may outlive the original dispatcher.
  cardio::io_uring io;
  cardio::cancellation_source source;
  {
    test_dispatcher_host host;
    (void)io.submit_batch(entries, source.get_cancellation());
  }
  CHECK(source.cancel());
  test_dispatcher_host next;
  auto result = io.submit_batch(entries);
  next.park();
  CHECK_EQ(result.try_result()->front().result, 0);
}

static void batch_cancellation_drains_pending_io() {
  test_dispatcher_host host;
  cardio::io_uring io;
  int fds[2];
  CHECK_EQ(::pipe(fds), 0);
  char data{};
  auto entries = std::array<io_uring_sqe, 2>{};
  io_uring_prep_read(&entries[0], fds[0], &data, 1, 0);
  io_uring_prep_nop(&entries[1]);
  cardio::cancellation_source source;
  auto results = io.submit_batch(entries, source.get_cancellation());
  CHECK(source.cancel());
  host.park();
  CHECK_EQ((*results.try_result())[0].result, -ECANCELED);
  CHECK_EQ((*results.try_result())[1].result, 0);
  auto skipped = io.submit_batch(entries, source.get_cancellation());
  check_canceled(skipped);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

static void linked_operations_stop_on_failure_and_short_io() {
  test_dispatcher_host host;
  cardio::io_uring io(4);
  auto file = make_temp_file("old");
  auto write = [&](io_uring_sqe* sqe) { io_uring_prep_write(sqe, file.fd, "new", 3, 0); };
  auto sync = [&](io_uring_sqe* sqe) { io_uring_prep_fsync(sqe, file.fd, 0); };
  submissions = 0;
  auto done = io.submit_linked(write, sync);
  CHECK_EQ(submissions, 1u);
  host.park();
  CHECK_EQ(done.try_result()->at(0).result, 3);
  CHECK_EQ(done.try_result()->at(1).result, 0);
  CHECK_EQ(read_file_contents(file.fd), "new");

  auto overwrite = [&](io_uring_sqe* sqe) { io_uring_prep_write(sqe, file.fd, "bad", 3, 0); };
  auto failed = io.submit_linked(io_uring_prep_nop, [](io_uring_sqe* sqe) {
    io_uring_prep_fsync(sqe, -1, 0);
  }, overwrite);
  char buffer[8]{};
  auto short_io = io.submit_linked([&](io_uring_sqe* sqe) {
    io_uring_prep_read(sqe, file.fd, buffer, sizeof(buffer), 0);
  }, overwrite);
  auto unrelated = io.submit_batch(io_uring_prep_nop);
  host.park();
  CHECK_EQ(failed.try_result()->at(0).result, 0);
  CHECK_EQ(failed.try_result()->at(1).result, -EBADF);
  CHECK_EQ(failed.try_result()->at(2).result, -ECANCELED);
  CHECK_EQ(short_io.try_result()->at(0).result, 3);
  CHECK_EQ(short_io.try_result()->at(1).result, -ECANCELED);
  CHECK_EQ(unrelated.try_result()->at(0).result, 0);
  CHECK_EQ(read_file_contents(file.fd), "new");

  cardio::io_uring small(1);
  auto too_large = small.submit_linked(overwrite, sync);
  try {
    (void)too_large.try_result();
    CHECK(false);
  } catch (const std::system_error& error) {
    CHECK_EQ(error.code().value(), EBUSY);
  }
  auto after = small.submit_batch(io_uring_prep_nop);
  host.park();
  CHECK_EQ(after.try_result()->at(0).result, 0);
  CHECK_EQ(read_file_contents(file.fd), "new");

  auto entries = std::array<io_uring_sqe, 2>{};
  overwrite(&entries[0]);
  sync(&entries[1]);
  entries[0].flags = IOSQE_IO_LINK;
  auto invalid = io.submit_linked(entries);
  check_invalid_argument(invalid);
#ifdef IOSQE_CQE_SKIP_SUCCESS
  entries[0].flags = IOSQE_CQE_SKIP_SUCCESS;
  auto skipped = io.submit_batch(entries);
  check_invalid_argument(skipped);
#endif
}

static cardio::promise<void> expect_write_failure(
    cardio::promise<void> task, int error) {
  try {
    co_await task;
    CHECK(false);
  } catch (const cardio::canceled_exception&) {
    CHECK_EQ(error, ECANCELED);
  } catch (const std::system_error& e) {
    CHECK_EQ(e.code().value(), error);
  }
}

static void write_all_syncs_only_after_the_last_byte() {
  test_dispatcher_host host;
  cardio::io_uring io;
  auto file = make_temp_file("");
  const auto text = std::string("abcdefghi");
  auto data = std::as_bytes(std::span(text));
  // Limit the first write to three bytes. Restore the original soft limit
  // on the next submission, after the first completion has arrived.
  rlimit saved{};
  CHECK_EQ(::getrlimit(RLIMIT_FSIZE, &saved), 0);
  auto limit = saved;
  limit.rlim_cur = 3;
  submissions = 0;
  restore_file_limit = &saved;
  CHECK_EQ(::setrlimit(RLIMIT_FSIZE, &limit), 0);
  auto written = cardio::io_urings::write_all_and_sync(io, file.fd, data);
  host.park();
  CHECK_EQ(::setrlimit(RLIMIT_FSIZE, &saved), 0);
  restore_file_limit = nullptr;
  CHECK(written.try_result());
  CHECK_EQ(submissions, 2u);
  CHECK_EQ(read_file_contents(file.fd), text);

  submissions = 0;
  auto sync = cardio::io_urings::write_all_and_sync(io, file.fd, {}, IORING_FSYNC_DATASYNC);
  host.park();
  CHECK(sync.try_result());
  CHECK_EQ(submissions, 1u);
  cardio::cancellation_source source;
  CHECK(source.cancel());
  auto canceled = expect_write_failure(cardio::io_urings::write_all_and_sync(
      io, file.fd, data, source.get_cancellation()), ECANCELED);
  host.park();
  CHECK(canceled.try_result());
  CHECK_EQ(read_file_contents(file.fd), text);
}

static void sync_failure_does_not_repeat_the_write() {
  test_dispatcher_host host;
  cardio::io_uring io;
  int fds[2];
  CHECK_EQ(::pipe(fds), 0);
  const auto text = std::string("once");
  auto failed = expect_write_failure(cardio::io_urings::write_all_and_sync(
      io, fds[1], std::as_bytes(std::span(text))), EINVAL);
  host.park();
  CHECK(failed.try_result());
  close_fd(fds[1]);
  char buffer[32]{};
  CHECK_EQ(::read(fds[0], buffer, sizeof(buffer)), 4);
  CHECK_EQ(std::string(buffer, 4), text);
  close_fd(fds[0]);
}

struct tcp_pair {
  int reader;
  int writer;

  tcp_pair() {
    auto address = sockaddr_in{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    auto* addr = reinterpret_cast<sockaddr*>(&address);
    socklen_t size = sizeof(address);
    auto listener = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    CHECK_EQ(::bind(listener, addr, size), 0);
    CHECK_EQ(::listen(listener, 1), 0);
    CHECK_EQ(::getsockname(listener, addr, &size), 0);
    writer = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(writer >= 0);
    CHECK_EQ(::connect(writer, addr, size), 0);
    reader = ::accept(listener, nullptr, nullptr);
    CHECK(reader >= 0);
    close_fd(listener);
  }

  ~tcp_pair() {
    close_fd(reader);
    close_fd(writer);
  }
};

static void send_and_wait_retains_storage_through_release() {
  test_dispatcher_host host;
  cardio::io_uring io;
  tcp_pair sockets;
  auto data = std::make_shared<std::string>(16384, 'A');
  auto weak = std::weak_ptr(data);
  auto sent = cardio::io_urings::send_zc_and_wait(io, sockets.writer, data);
  data.reset();
  if (!sent.is_ready()) CHECK(!weak.expired());
  host.park();
  CHECK(sent.is_ready());
  CHECK(weak.expired());
  try {
    const auto n = *sent.try_result();
    CHECK(n && n <= 16384);
    auto received = std::string(n, ' ');
    CHECK_EQ(::recv(sockets.reader, received.data(), n, MSG_WAITALL), static_cast<ssize_t>(n));
    CHECK_EQ(received, std::string(n, 'A'));
  } catch (const std::system_error& e) {
    if (e.code().value() != EINVAL && e.code().value() != EOPNOTSUPP) throw;
    std::puts("SEND_ZC TCP: SKIP (unsupported)");
  }

  cardio::cancellation_source source;
  CHECK(source.cancel());
  auto canceled = cardio::io_urings::send_zc_and_wait(
      io, sockets.writer, std::make_shared<std::string>("never"), source.get_cancellation());
  check_canceled(canceled);
}

static void sends_survive_dropped_handles_and_dispatcher_shutdown() {
  cardio::io_uring io;
  for (bool park : {false, true}) {
    tcp_pair sockets;
    auto data = std::make_shared<std::string>(8192, 'B');
    auto weak = std::weak_ptr(data);
    {
      cardio::dispatcher_group group;
      test_dispatcher_host host(group);
      (void)cardio::io_urings::send_zc_and_wait(io, sockets.writer, data);
      data.reset();
      if (park) {
        group.shutdown();
        host.park();
        CHECK(weak.expired());
      }
    }
    CHECK(weak.expired());
  }
}

static void shutdown_still_drains_if_cancel_submission_fails() {
  cardio::dispatcher_group group;
  test_dispatcher_host host(group);
  cardio::io_uring io;
  tcp_pair sockets;
  auto data = std::make_shared<std::string>(1024, 'a');
  auto weak = std::weak_ptr(data);
  auto op = cardio::io_urings::send_zc(io, sockets.writer, data);
  data.reset();
  fail_next_submit = true;
  group.shutdown();
  try {
    host.park();
  } catch (const std::system_error&) {
    CHECK(false);
  }
  fail_next_submit = false;
  CHECK(op.released().is_ready());
  CHECK(weak.expired());
}

static void send_release_handles_one_and_two_completions() {
#ifdef IORING_CQE_F_NOTIF
  for (const auto result : {7, -EPIPE, -ECANCELED}) {
    auto single = cardio::internal::io_uring_send_state{};
    CHECK(single.finished({result, 0}));
    CHECK_EQ(single.sent->result, result);

    auto split = cardio::internal::io_uring_send_state{};
    CHECK(!split.finished({result, IORING_CQE_F_MORE}));
    CHECK_EQ(split.sent->result, result);
    CHECK(!split.finished({99, IORING_CQE_F_MORE}));
    CHECK(split.finished({42, IORING_CQE_F_NOTIF}));
    CHECK_EQ(split.sent->result, result);
  }
#endif
}

static void split_send_reports_errors_and_always_releases() {
  test_dispatcher_host host;
  cardio::io_uring io;
  tcp_pair sockets;
  auto data = std::make_shared<std::string>("sent");
  auto weak = std::weak_ptr(data);
  cardio::cancellation_source source;
  CHECK(source.cancel());
  auto canceled = cardio::io_urings::send_zc(
      io, sockets.writer, data, source.get_cancellation());
  check_canceled(canceled.sent());
  CHECK(canceled.released().is_ready());
  fail_next_submit = true;
  auto failed = cardio::io_urings::send_zc(io, sockets.writer, data);
  fail_next_submit = false;
  CHECK(failed.released().is_ready());
  try {
    (void)failed.sent().try_result();
    CHECK(false);
  } catch (const std::system_error& error) {
    CHECK(error.code().value() == EIO || error.code().value() == EOPNOTSUPP);
  }

  auto bad = cardio::io_urings::send_zc(io, -1, data);
  check_invalid_argument(bad.sent());
  CHECK(bad.released().is_ready());
  data.reset();
  CHECK(weak.expired());
}

static cardio::promise<void> send_and_recycle(
    cardio::io_uring& io, int fd, std::shared_ptr<std::string> bytes) {
  using namespace cardio::io_urings;
  auto remaining = std::as_bytes(std::span(*bytes));
  while (!remaining.empty()) {
    auto op = send_zc(io, fd, {bytes, remaining}, {}, MSG_NOSIGNAL, true);
    std::size_t count = 0;
    try {
      count = co_await op.sent();
    } catch (const std::system_error& error) {
      if (error.code().value() != EINVAL && error.code().value() != EOPNOTSUPP) throw;
    }
    const auto usage = co_await op.released();
    if (!count) {
      CHECK_EQ(usage, send_zc_usage::unknown);
      auto result = co_await submit(io, [&](io_uring_sqe* sqe) {
        io_uring_prep_send(sqe, fd, remaining.data(), remaining.size(), MSG_NOSIGNAL);
      });
      CHECK(result.result > 0);
      count = static_cast<std::size_t>(result.result);
    }
    CHECK(count <= remaining.size());
    remaining = remaining.subspan(count);
  }
  std::fill(bytes->begin(), bytes->end(), '!');
}

static void split_send_allows_safe_reuse_before_reading() {
  test_dispatcher_host host;
  cardio::io_uring io;
  tcp_pair sockets;
  auto data = std::make_shared<std::string>(8192, 'A');
  auto done = send_and_recycle(io, sockets.writer, data);
  host.park();
  CHECK(done.try_result());
  CHECK_EQ(data->front(), '!');
  auto expected = std::string(data->size(), 'A');
  auto actual = std::string(data->size(), '?');
  CHECK_EQ(::recv(sockets.reader, actual.data(), actual.size(), MSG_WAITALL),
           static_cast<ssize_t>(actual.size()));
  CHECK_EQ(actual, expected);
}

static cardio::promise<void> read_exact(
    cardio::io_uring& io, int fd, std::span<std::byte> bytes) {
  while (!bytes.empty()) {
    auto count = co_await cardio::io_urings::read(io, fd, bytes);
    CHECK(count > 0);
    bytes = bytes.subspan(count);
  }
}

static cardio::promise<void> resume_short_send(
    cardio::io_uring& io, const tcp_pair& sockets) {
  auto data = std::make_shared<std::vector<std::byte>>(512 * 1024);
  for (std::size_t i = 0; i < data->size(); ++i) (*data)[i] = std::byte(i % 251);
  auto op = cardio::io_urings::send_zc(io, sockets.writer, data, {},
                                       MSG_NOSIGNAL | MSG_DONTWAIT);
  std::size_t sent = 0;
  try {
    sent = co_await op.sent();
  } catch (const std::system_error& error) {
    if (error.code().value() != EINVAL && error.code().value() != EOPNOTSUPP) throw;
    std::puts("SEND_ZC short send: SKIP (unsupported)");
  }
  CHECK(sent < data->size());
  auto received = std::vector<std::byte>(data->size());
  // Withhold all reads until the initial send has completed.
  auto reader = read_exact(io, sockets.reader, received);
  auto tail = std::span(*data).subspan(sent);
  while (!tail.empty()) {
    auto cqe = co_await cardio::io_urings::submit(io, [&](io_uring_sqe* sqe) {
      io_uring_prep_send(sqe, sockets.writer, tail.data(), tail.size(), MSG_NOSIGNAL);
    });
    CHECK(cqe.result > 0);
    tail = tail.subspan(cqe.result);
  }
  co_await op.released();
  co_await reader;
  CHECK_EQ(received, *data);
}

static void short_send_can_resume_with_ordinary_send() {
  test_dispatcher_host host;
  cardio::io_uring io;
  tcp_pair sockets;
  const int capacity = 4096;
  CHECK_EQ(::setsockopt(sockets.writer, SOL_SOCKET, SO_SNDBUF,
                        &capacity, sizeof(capacity)), 0);
  auto task = resume_short_send(io, sockets);
  host.park();
  CHECK(task.try_result());
}

static void racing_cancel_and_disconnect_always_release() {
  test_dispatcher_host host;
  cardio::io_uring io;
  for (int i = 0; i < 32; ++i) {
    tcp_pair sockets;
    auto storage = std::make_shared<std::string>(32768, 'x');
    auto weak = std::weak_ptr(storage);
    cardio::cancellation_source source;
    auto op = cardio::io_urings::send_zc(
        io, sockets.writer, storage, source.get_cancellation());
    storage.reset();
    if (i % 2 == 0) CHECK(source.cancel());
    close_fd(sockets.reader);
    host.park();
    if (i % 2 != 0) CHECK(source.cancel());
    CHECK(op.sent().is_ready());
    CHECK(op.released().try_result());
    CHECK(weak.expired());
    try {
      CHECK(*op.sent().try_result() <= 32768u);
    } catch (const cardio::canceled_exception&) {
      CHECK_EQ(i % 2, 0);
    } catch (const std::system_error& error) {
      const auto code = error.code().value();
      CHECK(code == EPIPE || code == ECONNRESET || code == EINVAL ||
            code == EOPNOTSUPP);
    }
  }
}

static void submit_io_uring_returns_completion_fields() {
  test_dispatcher_host dispatcher;
  cardio::io_uring io;

  auto p = cardio::io_urings::submit(io, [](::io_uring_sqe* sqe) {
    ::io_uring_prep_nop(sqe);
  });
  dispatcher.park();

  CHECK(p.is_ready());
  const auto completion = p.unsafe_result();
  CHECK_EQ(completion.result, 0);
}

//-----------------------------------------------------------------------------------------------

static void submit_converts_completion_result() {
  test_dispatcher_host dispatcher;
  cardio::io_uring io;

  auto p = io.submit<int>(
      [](::io_uring_sqe* sqe) {
        ::io_uring_prep_nop(sqe);
      },
      [](cardio::io_uring_completion completion) {
        CHECK_EQ(completion.result, 0);
        return completion.result + 42;
      });
  dispatcher.park();

  CHECK(p.is_ready());
  CHECK_EQ(p.unsafe_result(), 42);
}

//-----------------------------------------------------------------------------------------------

static void submit_io_uring_with_already_canceled_signal_fails() {
  test_dispatcher_host dispatcher;
  cardio::io_uring io;
  cardio::cancellation_source source;

  CHECK(source.cancel());
  auto p = cardio::io_urings::submit(
      io,
      [](::io_uring_sqe* sqe) {
        ::io_uring_prep_nop(sqe);
      },
      source.get_cancellation());

  CHECK(p.is_ready());

  auto caught = false;
  try {
    (void)p.unsafe_result();
  } catch (const cardio::canceled_exception&) {
    caught = true;
  }

  CHECK(caught);
}

//-----------------------------------------------------------------------------------------------

static void pending_operation_cancellation_fails_promise() {
  test_dispatcher_host dispatcher;
  cardio::io_uring io;
  cardio::cancellation_source source;
  auto timeout = __kernel_timespec{};
  timeout.tv_sec = 0;
  timeout.tv_nsec = 100000000;

  auto p = cardio::io_urings::submit(
      io,
      [&timeout](::io_uring_sqe* sqe) {
        ::io_uring_prep_timeout(sqe, &timeout, 0, 0);
      },
      source.get_cancellation());

  CHECK(source.cancel());
  dispatcher.park();

  CHECK(p.is_ready());

  auto caught = false;
  try {
    (void)p.unsafe_result();
  } catch (const cardio::canceled_exception&) {
    caught = true;
  }

  CHECK(caught);
}

//-----------------------------------------------------------------------------------------------

static void completed_operation_wins_over_late_cancellation() {
  test_dispatcher_host dispatcher;
  cardio::io_uring io;
  cardio::cancellation_source source;

  auto p = cardio::io_urings::submit(
      io,
      [](::io_uring_sqe* sqe) {
        ::io_uring_prep_nop(sqe);
      },
      source.get_cancellation());
  dispatcher.park();

  CHECK(p.is_ready());
  CHECK_EQ(p.unsafe_result().result, 0);
  CHECK(source.cancel());
  CHECK_EQ(p.unsafe_result().result, 0);
}
#endif

//-----------------------------------------------------------------------------------------------

int main() {
#if !CARDIO_WITH_LINUX_IO_URING
  std::puts("cardio_io_uring_test: SKIP");
  return 0;
#else
  try {
    auto probe = cardio::io_uring(8);
    (void)probe;
  } catch (const std::system_error& error) {
    if (is_io_uring_unavailable(error)) {
      std::puts("cardio_io_uring_test: SKIP");
      return 0;
    }
    throw;
  }

  read_returns_file_contents();
  write_persists_file_contents();
  empty_spans_resolve_immediately();
  submit_requires_current_dispatcher();
  closed_fd_fails_with_system_error();
  validation_failures_reject_promises();
  cancellation_overloads_fail_when_already_canceled();
  multiple_operations_complete_on_one_dispatcher();
  fsync_resolves_without_value();
  statx_helper_reads_file_metadata();
  open_and_close_helpers_manage_file_descriptors();
  path_mutation_helpers_update_filesystem();
  failed_preparation_or_submission_does_not_leak_a_write();
  batches_preserve_order_and_independent_errors();
  batch_members_can_be_awaited_individually();
  batches_reject_incomplete_preparation_and_excess_entries();
  a_short_submit_never_replays_the_suffix();
  completing_a_batch_disarms_its_deadline();
  unparked_dispatcher_detaches_batch_cancellation();
  batch_cancellation_drains_pending_io();
  linked_operations_stop_on_failure_and_short_io();
  write_all_syncs_only_after_the_last_byte();
  sync_failure_does_not_repeat_the_write();
  send_and_wait_retains_storage_through_release();
  sends_survive_dropped_handles_and_dispatcher_shutdown();
  shutdown_still_drains_if_cancel_submission_fails();
  send_release_handles_one_and_two_completions();
  split_send_reports_errors_and_always_releases();
  split_send_allows_safe_reuse_before_reading();
  short_send_can_resume_with_ordinary_send();
  racing_cancel_and_disconnect_always_release();
  submit_io_uring_returns_completion_fields();
  submit_converts_completion_result();
  submit_io_uring_with_already_canceled_signal_fails();
  pending_operation_cancellation_fails_promise();
  completed_operation_wins_over_late_cancellation();

  std::puts("cardio_io_uring_test: PASS");
  return 0;
#endif
}
