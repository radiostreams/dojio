#pragma once

#include <bitset>
#include <cstddef>
#include <cstdint>

namespace dojio {

/// io_uring opcode values used by dojio.
///
/// These are the stable kernel uapi ABI values of the io_uring opcodes; the library
/// maps them onto the real kernel SQE, so no <linux/io_uring.h> is needed here.
enum class IoOp : std::uint8_t {
  Fsync = 3,        // IORING_OP_FSYNC
  ReadFixed = 4,    // IORING_OP_READ_FIXED
  WriteFixed = 5,   // IORING_OP_WRITE_FIXED
  Timeout = 11,     // IORING_OP_TIMEOUT
  Accept = 13,      // IORING_OP_ACCEPT
  AsyncCancel = 14, // IORING_OP_ASYNC_CANCEL
  Connect = 16,     // IORING_OP_CONNECT
  OpenAt = 18,      // IORING_OP_OPENAT
  Close = 19,       // IORING_OP_CLOSE
  Statx = 21,       // IORING_OP_STATX
  Read = 22,        // IORING_OP_READ
  Write = 23,       // IORING_OP_WRITE
  Send = 26,        // IORING_OP_SEND
  Recv = 27,        // IORING_OP_RECV
  UnlinkAt = 36,    // IORING_OP_UNLINKAT
  MkdirAt = 37,     // IORING_OP_MKDIRAT
  Ftruncate = 55,   // IORING_OP_FTRUNCATE
  Bind = 56,        // IORING_OP_BIND
  Listen = 57,      // IORING_OP_LISTEN
  Pipe = 62,        // IORING_OP_PIPE
};

/// Plain-old-data mirror of the kernel io_uring SQE fields used by dojio.
///
/// Actions fill this struct at submit time; the library copies it field by field
/// onto the real kernel SQE (see detail::copy_sqe in the library). Keeping this
/// mirror in the public header lets the public API stay free of any Linux
/// internal type.
struct Sqe {
  std::uint8_t opcode = 0;    // IoOp
  std::int32_t fd = -1;       // target file descriptor (k_at_fdcwd for open(2)-style open_at)
  std::uint64_t off = 0;      // file offset (-1 for the current position)
  std::uint64_t addr = 0;     // buffer / path / timespec pointer
  std::uint64_t addr2 = 0;    // secondary pointer (statx buffer, accept addr_len)
  std::uint32_t len = 0;      // buffer length / mode / timeout count / statx mask
  std::uint32_t op_flags = 0; // open_flags / statx_flags / accept_flags / msg_flags / timeout_flags
  std::uint64_t user_data = 0;
  std::uint16_t buf_index = 0; // fixed buffer index for READ_FIXED / WRITE_FIXED
};

/// The opcodes of the syscall-backed operations the running kernel actually
/// exposes, discovered with IORING_REGISTER_PROBE (io_uring_register(2)).
///
/// Enterprise / LTS kernels backport opcodes and io_uring restrictions can hide
/// them, so this is queried once when the ring is created instead of guessing
/// from the kernel version. A capability left false makes the matching operation
/// fall back to its synchronous syscall.
struct OpCapabilities {
  /// Bit offsets into supported: one per operation whose io_uring opcode may be
  /// missing on older kernels. These are hardcoded positions, not a runtime lookup.
  static constexpr std::uint8_t bind_listen = 0; ///< IORING_OP_BIND / IORING_OP_LISTEN
  static constexpr std::uint8_t ftruncate = 1;   ///< IORING_OP_FTRUNCATE
  static constexpr std::uint8_t pipe = 2;        ///< IORING_OP_PIPE
  static constexpr std::uint8_t mkdir = 3;       ///< IORING_OP_MKDIRAT
  static constexpr std::uint8_t unlink = 4;      ///< IORING_OP_UNLINKAT

  /// Number of tracked capabilities (bitset width). std::bitset requires std::size_t.
  static constexpr std::size_t count = 5;

  /// One bit per capability, indexed by the offsets above.
  std::bitset<count> supported{};

  /// True when the running kernel exposes the opcode backing the given offset.
  [[nodiscard]] bool has(std::uint8_t offset) const noexcept { return supported[offset]; }
  /// Marks the opcode backing the given offset as exposed.
  void set(std::uint8_t offset) noexcept { supported[offset] = true; }
};

/// AT_FDCWD (stable kernel uapi value).
inline constexpr std::int32_t k_at_fdcwd = -100;
/// AT_EMPTY_PATH (stable kernel uapi value), used for the Fstat operation.
inline constexpr std::uint32_t k_at_empty_path = 0x1000;
/// AT_REMOVEDIR (stable kernel uapi value): unlinkat removes an empty directory
/// instead of a file.
inline constexpr std::uint32_t k_at_removedir = 0x200;
/// STATX_BASIC_STATS (stable kernel uapi value), used for the Fstat operation.
inline constexpr std::uint32_t k_statx_basic_stats = 0x7ff;
/// IORING_FSYNC_DATASYNC (stable kernel uapi value), used for the Fsync operation.
inline constexpr std::uint32_t k_fsync_datasync = 1;

} // namespace dojio
