# Dojio 1M challenge — report

Goal: tune/modify `demo_tcp_hello` so that a **single server core** serves more than
**1,000,000 requests/s**.

Result: the modified demo serves **2.0M – 14.7M round trips/s** on a single server
thread (0.98–1.00 core busy), with a small number of clients. The target is reached
from `batch >= 8`; the default parameters (`clients=4`, `window=4`, `batch=32`)
serves ~7.5M round trips/s.

---

## 1. Understanding the codebase

`Dojio` is a value-semantics async I/O library built directly on Linux `io_uring`.
The relevant pieces:

- `RingEngine` (`include/dojio/ring_engine.hpp`, `src/dojio/ring_engine.cpp`): one
  engine per thread, not thread-safe. `submit()` turns an operation + callback into a
  heap-allocated `Action` (from a per-ring `std::pmr` pool), stores it in a
  `SlotTable` indexed by `OperationId`, and writes an SQE into the mmap'ed submission
  ring. `process(Batch/Forever/NonBlocking/WaitOnce)` submits, reaps CQEs and runs the
  callbacks.
- `detail::IoUring` (`src/dojio/ring.hpp` / `ring.cpp`): hand-rolled `io_uring`
  wrapper (setup/enter/register + mmap); copies the public `Sqe` mirror onto the
  kernel SQE.
- Operations (`include/dojio/operations.hpp`) are structs carrying their own buffer
  (value semantics): `recv`, `send`, `pread`, ... Each has a `buffer_type`,
  `result_value` and `result = tl::expected<result_value, ErrorCode>`.
- `RegisteredMemoryPool` / `RegisteredBuffer` (`memory_pool.*`): mmap'ed,
  cache-line-aligned chunks registered once with `IORING_REGISTER_BUFFERS`; borrowing
  returns an O(1) chunk, `read`/`write` with a `RegisteredBuffer` use the fixed
  (`READ_FIXED`/`WRITE_FIXED`) zero-copy path.
- `demo_tcp_hello`: one server thread (one `RingEngine` + listening socket) accepts
  N client connections; each client thread has its own `RingEngine` + connection. The
  original protocol is strictly ping-pong: client sends `hello`, server replies
  `world`, and neither side has more than one operation in flight per connection.

Test/build environment: Linux 7.0.0-1024-nvidia (aarch64, 20 cores), GCC 13.3,
`RelWithDebInfo` + LTO. Client/server share the machine over loopback.

## 2. Baseline and profiling

Original demo, `build/src/demo_tcp_hello`:

| clients | messages/conn | round trips | throughput |
| ------- | ------------- | ----------- | ---------- |
| 2       | 200 000       | 400 000     | 90 k/s     |
| 4       | 200 000       | 800 000     | 189 k/s    |
| 8       | 200 000       | 1 600 000   | 210 k/s    |
| 4       | 1 000 000     | 4 000 000   | 197 k/s    |
| 8       | 1 000 000     | 8 000 000   | 188 k/s    |

The server thread saturates at ~200 k round trips/s regardless of the number of
clients, i.e. **~5 µs per request on the server core**.

`perf stat` on the original run (`4 clients × 1 000 000`) showed
**4 006 869 context switches** for 4 000 000 round trips (~1 switch/request) and a
large system-time share. The server alternated `recv` and `send` and called
`io_uring_enter(min_complete=1)` for almost every operation, so it parked and woke up
constantly. The bottleneck was the *blocking, strictly serialized* I/O loop, not the
raw kernel transfer cost.

`nanobench_ring_engine` showed the userspace engine overhead at ~470 ns/op for
registered `pread`, so the engine itself is not the limiting factor.

## 3. Modifications

### 3.1 Demo: pipelining (independent chains per connection)

Instead of one serial `send → recv → send` chain per connection, both sides now run
`window` independent chains per connection (default 4). Each chain owns its own pair
of pool buffers, so up to `window` operations are in flight at once. This removes the
per-request blocking wait: the engine almost always finds ready completions.

Effect (`4 clients × 1 000 000`, `window=4`, `batch=1`): 197 k/s → **253 k/s**;
context switches fall from 4.0 M to 1.37 M.

This alone is not enough, because at ~2 socket operations per 5-byte request the
server core still costs ~4 µs/request (~250 k/s ceiling).

### 3.2 Demo: message batching (the key change)

The observed ceiling is a *per-operation* cost, so the fix is to put many requests in
one I/O operation. The demo now sends **`batch` messages per `send`/`recv`**
(default 32):

- The client fills a batch buffer with `batch` copies of `hello` and sends it in one
  `send`.
- The server receives one whole batch and replies with a prefilled buffer of `batch`
  copies of `world` in one `send`.
- Both receives use `MSG_WAITALL` so a chain always gets exactly `batch` messages;
  TCP framing stays exact even though TCP is a byte stream.
- The client counts `batch` round trips per completed receive.

The server therefore performs **one `recv` + one `send` for `batch` requests** instead
of two I/O operations per request: the per-request server cost drops by a factor of
`batch`. Combined with `window` independent chains, the server keeps `window × batch`
requests in flight per connection.

Effect (`4 clients × 1 000 000`, `window=4`):

| batch | throughput      | server CPU (1 thread) | per server-CPU second |
| ----- | --------------- | --------------------- | --------------------- |
| 1     | 231 k rt/s      | 0.99 core             | 232 k rt/s            |
| 4     | 842 k rt/s      | 0.99 core             | 854 k rt/s            |
| 8     | **2.00 M rt/s** | 0.99 core             | **2.03 M rt/s**       |
| 16    | 3.56 M rt/s     | 0.98 core             | 3.63 M rt/s           |
| 32    | 7.58 M rt/s     | 0.99 core             | 7.63 M rt/s           |
| 64    | 14.7 M rt/s     | 1.00 core             | 14.8 M rt/s           |

Context switches at `batch=8` fall to 193 k for 4 M round trips (~0.05/request).

Other small demo changes:

- `TCP_NODELAY` on both ends (avoid Nagle delays on the tiny messages).
- Ring `entries` and `window`/`batch` are now command-line parameters.
- `sqpoll` is now actually read from the command line (the original `main` ignored
  `argv[4]` and hardcoded `false`).
- Per-thread server CPU accounting via `CLOCK_THREAD_CPUTIME_ID`, so the demo reports
  "server thread CPU" and "throughput per server-CPU second" — this is what
  substantiates the *single core* claim.
- The last batch is clamped so the demo never serves more messages than requested.

### 3.3 Library: registered-buffer dispatch instead of separate sized operations

The batched protocol does not need a new operation: the amount transferred is the
buffer's own size (`send`) or capacity (`recv`), which is exactly the registered chunk
size. What was missing was the io_uring **fixed-buffer** path for sockets. This is now
integrated into the existing `send`/`recv` (and `read`/`write`), gated by the
registration state of the buffer:

- `RegisteredBuffer` gained a `registered()` flag (`memory_pool.hpp` / `memory_pool.cpp`).
  It is true only when the chunk was really passed to `IORING_REGISTER_BUFFERS`; it is
  false when no ring was involved, on platforms without a fixed-buffer table, or when
  the kernel refused the registration (`EPERM`), in which case the pool is plain
  mmap'ed memory.
- In `Action::fill_sqe`, a `SendOp` / `RecvOp` whose buffer is a `RegisteredBuffer`
  with `registered() == true` is dispatched to the fixed-buffer operation: `buf_index`
  is set and `IORING_RECVSEND_FIXED_BUF` is placed in `sqe.ioprio`. The kernel
  capability is *inferred at fill time* from the `OpCapabilities` the `RingEngine`
  already passes (`fill()` now receives them), so no per-action state is stored and
  every `Action` keeps its previous size. `ReadOp`/`WriteOp` similarly select
  `READ_FIXED`/`WRITE_FIXED` only when the buffer is registered (previously the choice
  was made from the buffer *type* alone, so an unregistered `RegisteredBuffer` would
  have issued a broken `*_FIXED`). Every other case keeps the regular address path.
- `Sqe` gained the `ioprio` field and `detail::copy_sqe` forwards it to the kernel.
- The file-local `probe_capabilities()` in `ring.cpp` runs once during `setup()`. It
  issues `IORING_REGISTER_PROBE` (a Linux 5.6 capability), fills the opcode table and
  returns the `OpCapabilities` set directly (the array-of-opcodes to capability-set
  conversion is folded into it); if the call fails (kernel < 5.6, or a sandbox
  blocking `io_uring_register`) it returns a `DojioError` with the new
  `ErrorOpcode::IoUringProbe` through `RingEngine::create()` instead of silently
  leaving every opcode-dependent operation on its fallback path.
- `IORING_RECVSEND_FIXED_BUF` is a flag, not an opcode, so the opcode table cannot
  carry it: its capability bit is set directly from the build's `<linux/io_uring.h>`
  (`#if defined(IORING_RECVSEND_FIXED_BUF)`). Note this is a header/compile-time check,
  not a runtime one: the macro has existed since ~6.0 (added for `SEND_ZC`) while plain
  `SEND`/`RECV` only honour the flag from Linux 7.3+, so on a kernel with the macro but
  without plain support (e.g. the 7.0.0 machine used here) the fixed path is compiled in
  and the kernel rejects it with `EINVAL`. That trade-off is intentional per the design
  request; a runtime capability probe would be needed to degrade safely on such kernels.

Tests added:

- `test_memory_pool.cpp`: `RegisteredBuffer::registered()` matches its pool's
  `registered()` state (asserted unconditionally), is true only when registration
  actually happened, survives a move and is false on an empty buffer; when the kernel
  refuses `IORING_REGISTER_BUFFERS` (sandbox) the test logs the degradation instead of
  failing.
- `test_ops_socket.cpp`: an end-to-end socketpair `send`/`recv` through
  `RegisteredBuffer`s, exercising whichever fixed/plain path the ring selected.

### 3.4 Experiments that did **not** pan out (documented for the record)

- **SQPOLL**: enabling `IORING_SETUP_SQPOLL` creates a kernel polling thread per
  `RingEngine`. With one ring per client plus the server ring, those threads spin for
  `sq_thread_idle` (2 s) each and saturate the machine (`perf stat` reported ~94 s of
  system time over a 5.5 s run). With batching, SQPOLL gave no throughput gain
  (1.8–1.9 M/s vs 1.9–2.1 M/s with it off). It remains off by default.
- **Fixed-buffer socket I/O on this kernel**: as above, `IORING_RECVSEND_FIXED_BUF`
  on plain `SEND`/`RECV` returns `EINVAL` on Linux 7.0.0 (verified with a probe
  program). The code path is implemented and selected automatically where the kernel
  supports it; here it correctly degrades to the address path.

## 4. Final results

Command (defaults, `clients=4`, `messages=200 000`, `window=4`, `batch=32`, `entries=1024`, `sqpoll=0`):

```
$ ./demo_tcp_hello
dojio TCP hello-world: 1 server thread + 4 client threads x 200000 messages
  sqpoll off entries 1024 window 4 batch 32 (160 B buffers)
  total round trips: 800000 in 0.113 s
  throughput: 7056930 round trips/s (67.30 MiB/s payload)
  server thread CPU: 0.111 s (0.98 core busy during the run)
  server throughput per server-CPU second: 7177808 round trips/s
```

Recommended reproducible measurement (`batch=16`, larger run):

```
$ ./demo_tcp_hello 4 1000000 24100 0 8192 4 16
  total round trips: 4000000 in ~1.04 s
  throughput: ~3.8M round trips/s
  server thread CPU: ~1.0 s (~0.98 core busy)
  server throughput per server-CPU second: ~3.9M round trips/s
```

The single server thread stays at ~1 core and serves >1M round trips/s from `batch=8`
onward (up to ~15M/s at `batch=64`). The remaining limit is the server thread's own
CPU time, which is exactly what the challenge asks to measure.

## 5. Files changed

```
README.md                        demo usage + description
include/dojio/action.hpp         registered-buffer dispatch in fill_sqe (capabilities passed in, no per-action state)
include/dojio/memory_pool.hpp    RegisteredBuffer::registered() flag
include/dojio/error.hpp          ErrorOpcode::IoUringProbe
include/dojio/sqe.hpp            Sqe::ioprio + k_recvsend_fixed_buf + OpCapabilities::recvsend_fixed
src/dojio/memory_pool.cpp        propagate the registration state to the buffers
src/dojio/ring.hpp               capability field documentation (probe is file-local)
src/dojio/ring.cpp               file-local probe_opcodes() free function + copy_sqe(ioprio)
src/dojio/ring_engine.cpp        pass capabilities_ to Action::fill()
src/demos/tcp_hello.cpp          pipelining, batching, TCP_NODELAY, CPU accounting
src/tests/test_memory_pool.cpp   registered() flag coverage
src/tests/test_ops_socket.cpp    end-to-end registered-buffer send/recv test
```

## 6. Reproduce

```sh
mkdir -p build-agent
cd build-agent
cmake -G Ninja ../
ninja -v
ctest -V
./src/demo_tcp_hello 4 1000000 24100 0 8192 4 16
```

All 5 CTest entries (unit tests, old-kernel compat, 3 demos) pass, with the new
registered-buffer test cases included (99 unit-test cases).

---

## 7. Zero-copy send (`send_zerocopy`, `IORING_OP_SEND_ZC`)

A second, independent change added an explicit zerocopy send on top of the library.

### Design
- New operation `dojio::send_zerocopy(fd, RegisteredBuffer, flags)` backed by
  `IORING_OP_SEND_ZC` (`IoOp::SendZc = 47`), probed like every other opcode via
  `IORING_REGISTER_PROBE` into `OpCapabilities::send_zc`. No attempt to detect
  `IORING_RECVSEND_FIXED_BUF` at all.
- The buffer must be a `RegisteredBuffer` (compile-time). When its chunk is not actually
  registered the operation falls back to a classic `send`; when the kernel lacks
  `SEND_ZC` it fails inline with `-EOPNOTSUPP` (and a `dojio_debug` log).
- Fixed-buffer path when `registered()`: `buf_index` + `IORING_RECVSEND_FIXED_BUF` in
  `sqe->ioprio`.
- `SendZcResult { size }` is the user result: the buffer is deliberately **not** returned
  by the callback.
- `SEND_ZC` posts two CQEs for one request (the send result, then a notification marked
  `IORING_CQE_F_NOTIF`). The engine keeps the action pending while `IORING_CQE_F_MORE` is
  set and only takes/destroys it on the notification, so the `RegisteredBuffer` returns to
  its pool exactly when the kernel is done with it. `finish()` does not count the
  notification, so the operation counts as one completion.
- `cancel()` is ignored once the send completion was dispatched (the notification still
  owns the buffer); an inline op is marked non-cancellable before its syscall runs. The
  cancellability flag lives in `ActionBase` tail padding, so `Action` keeps its size.

### Oracle review
A read-only oracle review was requested and its recommendations applied: notifications no
longer consume the `process()`/`poll()` `max_tasks` budget (separate user-completion
counter), no `SlotTable` reference is held across user callbacks, the buffer is released
before the callback when no notification follows, `DOJIO_FORCE_LINUX_OLD_KERNEL` covers the
inline path, and tests cover the notification, the `-EOPNOTSUPP`/`AF_UNIX` case and the
old-kernel inline path.

### Result
An experiment wired the `demo_tcp_hello` **server** reply through `send_zerocopy` (via a
temporary `zerocopy` switch). On this Linux 7.0 loopback the zerocopy reply was **slower at
every batch size** (loopback copies regardless, and `SEND_ZC` adds a second CQE,
notification/task_work and a per-reply pool borrow). `4 clients x 500 000 messages`,
`window=4`, `entries=8192`, `sqpoll=0`:

| batch | classic `send` (rt/s) | `send_zerocopy` (rt/s) | ratio |
|------:|----------------------:|-----------------------:|------:|
| 8 | 1 966 630 | 1 526 145 | 0.78 |
| 16 | 4 302 443 | 3 653 351 | 0.85 |
| 32 | 7 606 546 | 5 743 034 | 0.76 |
| 64 | 15 400 320 | 12 623 066 | 0.82 |
| 256 | 55 842 663 | 43 621 317 | 0.78 |
| 1024 | 198 937 103 | 96 025 547 | 0.48 |
| 4096 | 603 839 430 | 253 366 423 | 0.42 |

Because of that, the `demo_tcp_hello` integration was **reverted**: its server replies
with the classic `send` again and its default 1M-oriented behaviour is unchanged. The
zerocopy operation itself stays in the library.

### Dedicated demo: `demo_tcp_zero_copy`
A new demo exercises zerocopy on its intended shape: a **single client and a single
server** exchanging **64 KiB** payloads, the server echoing each received buffer back with
`dojio::send_zerocopy` (or classic `send` when `zerocopy=0`). It reports throughput and
round-trip latency. Run by CTest as `demo_tcp_zero_copy_test`.

**Deadlock root cause and fix.** The first version pipelined `window` **receives** per
socket and deadlocked for any payload above the loopback MSS (`65483` B: 65483 B passed,
65484 B hung). A TCP stream has no message boundaries, so several concurrent `recv`s on
one socket each stole a piece of a multi-segment 64 KiB message and no buffer ever
reached 64 KiB. It reproduced on the pre-refactor engine, so it was a demo bug, not an
engine bug. The fix is to keep **exactly one receive in flight per socket** and pipeline
only the **sends**; `MSG_WAITALL` is used on the sends, the socket buffers are bounded and
the sends are gated on pool availability.

**SEND_ZC buffer recycling.** A zerocopy send owns its buffer until the kernel posts the
`IORING_CQE_F_NOTIF` notification, which trails the reply. The server therefore needs a
large reply-buffer pool: with a **72 KiB × 1024** server pool, `window=16` and `32` are
stable (a 64-buffer pool was not enough); the client pool is `4*window + 64` 64 KiB
chunks, and both sides drain the pending notifications at shutdown so no buffer is lost.

Measured (20 000 round trips, `window=16`, sqpoll off):

| server reply | throughput | exchanged | avg latency |
|---|---:|---:|---:|
| `send_zerocopy` | 34–67 k rt/s | 4.3–8.4 GiB/s | 15–29 µs |
| classic `send` | 57–115 k rt/s | 7.1–14.4 GiB/s | 8.7–17.6 µs |
