# Linux io_uringで非同期I/Oを実装

Linuxではio_uringを使って非同期I/Oを実装できます。
この機能はデフォルトでは無効です。使用するには `CARDIO_WITH_LINUX_IO_URING=1` を定義し、liburingの開発ヘッダとライブラリを導入して、`liburing` をリンクしてください。
DebianやUbuntuではAPTで導入できます。

```bash
sudo apt update
sudo apt install -y liburing-dev pkg-config
```

コンパイル時には `CARDIO_WITH_LINUX_IO_URING=1` を定義し、`pkg-config` でliburingのコンパイルオプションとリンクオプションを渡します。

```bash
g++ -std=c++20 -Iinclude -DCARDIO_WITH_LINUX_IO_URING=1 app.cpp -o app $(pkg-config --cflags --libs liburing)
```

以下に、io_uringを使用して非同期でファイルのコピーを行う例を示します。
`cardio::io_uring` を初期化し、`cardio::io_urings` 名前空間の補助関数を使います。

```cpp
#include <array>
#include <cstddef>
#include <fcntl.h>
#include <span>
#include <stdexcept>
#include <unistd.h>

// io_uringを使用する非同期ファイルコピー
static cardio::promise<void> main_async() noexcept {
  // バッファを準備
  auto buffer = std::array<std::byte, 4096>{};
  auto bytes = std::as_writable_bytes(std::span(buffer));

  // io_uringの準備
  cardio::io_uring io;

  // コピー元とコピー先fdをオープン
  auto source_fd = open("input.bin", O_RDONLY);
  auto destination_fd = open("output.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);

  while (true) {
    // source_fdから非同期に読み取る
    auto read_size = co_await cardio::io_urings::read(io, source_fd, bytes);
    if (read_size == 0) {
      break;
    }

    // 読み取った範囲だけをdestination_fdへ非同期に書き込む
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

  // 非同期ファイルコピーを開始
  auto p = main_async();
  (void)p;

  // promiseの継続に加えて、io_uringの完了イベントも待機する
  d.park();

  return 0;
}
```

- `cardio::io_uring` はキューを所有し、dispatcherとの連携を行います。
- `io.submit<T>()` と `cardio::io_urings::submit()` を使用すると、liburingのSQE準備関数を直接使って単発のoperationを投入できます。
- `cardio::io_urings::read()` と `cardio::io_urings::write()` はio_uringへI/O要求を投入し、`promise<std::size_t>` を返します。完了時に実際に読み書きしたバイト数を受け取れます。
  その他に、fsync、open/close/statx、パス変更operationを扱う関数が定義されています。[補助関数](./helpers-and-primitives.md#補助関数)を参照してください。
- パスを受け取る補助関数はパス文字列をコピーして完了まで保持します。
- 例外有効ビルドでは単発の `read()` や `write()` に `cancellation` を渡せます。
  キャンセルするとpromiseは `canceled_exception` で失敗し、cardioは可能な場合にカーネルへ取り消しを要求します。
  この時点でI/Oが終了しているとは限りません。カーネルが参照しているバッファは引き続き保持してください。
- `read()` や `write()` が失敗すると、`promise` から例外が送出されます。
  実行中のカーネルが投入したoperationをサポートせず、io_uringが負のCQE結果を返した場合も同様に扱われます。
  上記のコード例では例外処理が省略されていることに注意してください。

## 複数の要求をまとめて投入する

カーネルに渡す要求をSQE、カーネルが返す完了通知をCQEと呼びます。
独立した要求は `submit_batch()` にまとめると、1回の投入で並行して実行できます。
次の例は同じファイルの2か所から読み出す場合の書き方です。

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

全件の完了後に受け取るのは `std::vector<cardio::io_uring_completion>` です。
完了順にかかわらず、先頭の結果は1件目の要求に対応します。`result` には実際の転送量や負のエラー番号が入ります。
読み出しでは要求した長さより短い場合もあるので、受け取ったバイト数を確認してください。

要求数が実行時に決まる場合は、準備したSQEの配列や `std::vector<io_uring_sqe>` を渡せます。
個別に待つには `auto tasks = io.submit_batch_each(entries);` で投入し、必要な順に `co_await tasks[i]` を実行します。
cardioが投入時にコピーするのはSQEの配列です。各SQEが指すメモリとファイルディスクリプタは、その要求が完了するまで有効に保ってください。

## 実行順を指定する

`submit_linked()` は各要求を[順に実行します](https://man7.org/linux/man-pages/man7/io_uring_linked_requests.7.html)。
たとえば、書き込みが完了してから同じファイルを同期できます。

```cpp
auto results = co_await io.submit_linked(
    [&](io_uring_sqe* sqe) {
      io_uring_prep_write(sqe, fd, first.data(), first.size(), 0);
    },
    [&](io_uring_sqe* sqe) { io_uring_prep_fsync(sqe, fd, 0); });
```

先行する要求が失敗した場合や転送量が要求より短い場合、後続の要求には `-ECANCELED` が返ることがあります。
先行する書き込みの結果と同期の結果をそれぞれ確認してください。すでに書いた内容は元に戻りません。

現在のファイル位置から全量を書いて同期するには `co_await cardio::io_urings::write_all_and_sync(io, fd, first);` を使えます。
空のバッファを渡した場合も同期します。データの同期に限定する場合は第4引数に `IORING_FSYNC_DATASYNC` を指定してください。
処理中はほかの操作で同じファイル位置を変更しないでください。書き込みが短いときは確定した位置から残りを処理します。
位置が分からない場合や書き込みが進まない場合、同期に失敗した場合はエラーを返します。

### 一括投入と連結I/Oの共通条件

- 1件につきCQEが1件返る操作を指定します。`user_data` と連結の設定はcardioが管理します。完了通知を省略するフラグは使えません。
- 要求全体がキューに収まらなければ、投入前に `EBUSY` で失敗します。[カーネルが一部だけ受理した場合](https://man7.org/linux/man-pages/man3/io_uring_submit.3.html)は、受理済みの結果を回収し、未受理の要求には `-ECANCELED` を返します。
- 例外有効ビルドではSQEの配列に続けて `cancellation` を渡せます。投入前にキャンセル済みなら `canceled_exception` で失敗します。投入後の取り消しはベストエフォートで、各要求の完了結果を受け取れます。
- `submit_batch()`、`submit_batch_each()`、`submit_linked()` は `CARDIO_WITH_SUPPLEMENTAL=0` でも使用できます。
- このページの例では例外を有効にしています。[例外無効ビルド](./build-options.md#例外無効ビルド)ではキャンセル信号を渡しても取り消しは行われません。例外でしか通知できないエラーが起きるとプログラムは終了します。

## 送信バッファを再利用する

[SEND_ZC](https://man7.org/linux/man-pages/man3/io_uring_prep_send_zc.3.html) はソケットへの送信時にコピーを省ける操作です。
カーネルは送信量を通知した後もバッファを参照することがあります。cardioは再利用できる時点まで送信元の所有権を共有します。

送信と解放の両方を待つには `send_zc_and_wait()` を使います。

```cpp
auto data = std::make_shared<std::vector<std::byte>>(65536);
auto sent = co_await cardio::io_urings::send_zc_and_wait(io, socket_fd, data);
```

送信量を先に受け取るには `send_zc()` を使います。次の例では送信エラーが起きた場合も解放を待ってから例外を投げます。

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

- `sent()` は1回の送信量を返します。続きは `cardio::io_urings::send_buffer{data, std::span(*data).subspan(sent)}` のように所有者と未送信範囲を指定して送れます。通常送信に切り替える場合も送信済みの範囲を除きます。
- `released()` が完了するまで送信元を書き換えたり、領域を再確保したりしないでください。解放は相手が受信したことを意味しません。
- 第4引数にキャンセル信号、第5引数に送信フラグ（既定は `MSG_NOSIGNAL`）を指定できます。送信済みのバイト数はキャンセルしても変わりません。操作を破棄した場合もcardioは必要な解放通知を回収します。終了時には通知を待つことがあります。
- `send_zc()` の第6引数を `true` にすると、対応環境では `released()` が `send_zc_usage::zero_copy` または `copied` を返します。報告がない場合は `unknown` です。[ループバックではコピーが発生することがあります](https://docs.kernel.org/networking/msg_zerocopy.html#loopback)。
- 非対応の環境では送信が失敗します。通常送信への切り替えは呼び出し側で判断してください。

## 追加のio_uring operationを自分で実装する

使用したいio_uring operationに対する専用ヘルパーがcardioに存在しない場合でも、公開APIである
`cardio::io_uring::submit<T>()` を使って、小さなヘルパーを利用側で定義できます。
次の例では `IORING_OP_MADVISE` を投入するヘルパーを定義します。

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

この方法は1つのCQEで完了し、追加の `io_uring_register_*()` 設定を必要としない単発operationに適しています。
呼び出し側はSQEが指すメモリやパス文字列をカーネルの操作が完了するまで有効に保つ必要があります。

複数の通知を受け取る操作や連結した要求を単発の `submit()` に渡さないでください。multishot操作とバッファやファイルの登録には対応していません。

---

[ドキュメント一覧](../../README_ja.md#ドキュメント) · [English](../en/linux-io-uring.md)
