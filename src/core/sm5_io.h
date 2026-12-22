/* ============================================================================
 * sm5_io.h - Shared lockless OVERLAPPED pread & atomic file helpers
 * ============================================================================ */
#ifndef SM5_IO_H
#define SM5_IO_H

#include "sm5_core.h"

/* Thread-safe positional read using OVERLAPPED offset (synchronous handle).
 * Returns 1 if exact `len` bytes were read, 0 on short read or I/O error. */
int sm5_io_pread_exact(HANDLE hf, uint64_t offset, void *dst, uint32_t len);

/* Thread-safe positional read for handles opened with FILE_FLAG_OVERLAPPED.
 * Uses a pooled manual-reset event and handles ERROR_IO_PENDING + chunking.
 * Returns 1 if exact `len` bytes were read, 0 on short read or I/O error. */
int sm5_io_pread_overlapped_exact(HANDLE hf, uint64_t offset, void *dst, uint32_t len);

/* Releases internal pooled I/O events on DLL unload (no-op when process_terminating != 0). */
void sm5_io_shutdown(int process_terminating);

/* Atomically replaces `dst_path` with `buf[0..len]` using a sibling .tmp file
 * and MoveFileExA(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH). Returns 1 on success. */
int sm5_io_write_atomic(const char *dst_path, const void *buf, uint32_t len);

/* Wide-character variant for arbitrary Unicode paths (e.g. non-ANSI Windows usernames). */
int sm5_io_write_atomic_w(const wchar_t *dst_path, const void *buf, uint32_t len);

#endif /* SM5_IO_H */
