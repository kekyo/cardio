// cardio - A header-only library for asynchronous processing in C++20.
// Copyright (c) Kouji Matsui (@kekyo@mi.kekyo.net)
// Under MIT.
// https://github.com/kekyo/cardio/

#include "cardio.h"
#include "../test_helpers.h"

int main() {
  auto probe = ::io_uring{};
  if (::io_uring_queue_init(2, &probe, 0) < 0) {
    std::puts("cardio_io_uring_config: SKIP");
    return 0;
  }
  ::io_uring_queue_exit(&probe);

  test_dispatcher_host host;
  cardio::io_uring io(4);
  auto batch = io.submit_batch(io_uring_prep_nop, io_uring_prep_nop);
  auto linked = io.submit_linked(io_uring_prep_nop, io_uring_prep_nop);
  host.park();
  for (auto* result : {batch.try_result(), linked.try_result()}) {
    CHECK(result && result->size() == 2);
    CHECK_EQ(result->front().result, 0);
    CHECK_EQ(result->back().result, 0);
  }
  std::puts("cardio_io_uring_config: PASS");
}
