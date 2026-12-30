/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QEMU_WIN32_READ_H
#define QEMU_WIN32_READ_H

#include "qemu/aio.h"

/*
 * One ring per AioContext, accessed only by its home thread. For buffered
 * local files opened for overlapped I/O. On false, nothing still owns the
 * buffer and the caller may retry the read through the thread pool.
 */
bool coroutine_fn win_read_try(HANDLE handle, uint64_t offset, void *dst,
                               uint32_t bytes, uint32_t *got);
/* During prepare, defer all callbacks to the dispatch phase. */
bool win_read_dispatch(AioContext *ctx, bool defer);
void win_read_cleanup(AioContext *ctx);

#endif
