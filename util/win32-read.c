/*
 * Buffered local reads on a Windows I/O ring.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/aio.h"
#include "qemu/main-loop.h"
#include "qemu/win32-read.h"

/* Ask only this header for the new declarations. The entry points are
 * optional even when building with a recent SDK. */
#if defined(NTDDI_WIN10_CO) && __has_include(<ioringapi.h>)
#pragma push_macro("NTDDI_VERSION")
#undef NTDDI_VERSION
#define NTDDI_VERSION NTDDI_WIN10_CO
#include <ioringapi.h>
#pragma pop_macro("NTDDI_VERSION")

/* No registered buffers. A coroutine owns its request until the CQE. */
typedef struct WinRead {
    Coroutine *co;
    HRESULT status;
    ULONG_PTR bytes;
    bool done;
} WinRead;

typedef struct WinReadRing {
    HIORING ring;
    __typeof__(&BuildIoRingReadFile) read;
    __typeof__(&SubmitIoRing) submit;
    __typeof__(&PopIoRingCompletion) pop;
    __typeof__(&CloseIoRing) close;
    unsigned int pending;
    bool stopped;
    int64_t retry_ns;
} WinReadRing;

/* The CQ has room for every submitted read, even if none is reaped. */
#define MAX_IN_FLIGHT 128

static bool win_read_open(AioContext *ctx, WinReadRing *r)
{
    HMODULE lib = GetModuleHandleW(L"kernel32.dll");
    __typeof__(&CreateIoRing) create;
    __typeof__(&QueryIoRingCapabilities) query;
    __typeof__(&SetIoRingCompletionEvent) bind_event;
    __typeof__(&IsIoRingOpSupported) supported;
    IORING_CREATE_FLAGS flags = { 0 };
    IORING_CAPABILITIES caps;

    if (!lib) {
        return false;
    }

#define LOAD_API(f, name) do {                                           \
    (f) = (__typeof__(f))GetProcAddress(lib, #name);                      \
    if (!(f)) {                                                           \
        return false;                                                     \
    }                                                                     \
} while (0)
    LOAD_API(query, QueryIoRingCapabilities);
    LOAD_API(create, CreateIoRing);
    LOAD_API(bind_event, SetIoRingCompletionEvent);
    LOAD_API(supported, IsIoRingOpSupported);
    LOAD_API(r->read, BuildIoRingReadFile);
    LOAD_API(r->submit, SubmitIoRing);
    LOAD_API(r->pop, PopIoRingCompletion);
    LOAD_API(r->close, CloseIoRing);
#undef LOAD_API

    if (FAILED(query(&caps)) || caps.MaxVersion < IORING_VERSION_2 ||
        !(caps.FeatureFlags & IORING_FEATURE_SET_COMPLETION_EVENT) ||
        (caps.FeatureFlags & IORING_FEATURE_UM_EMULATION) ||
        FAILED(create(IORING_VERSION_2, flags, MAX_IN_FLIGHT,
                      2 * MAX_IN_FLIGHT, &r->ring))) {
        return false;
    }

    /* The kernel duplicates the handle. Share the context's wake event,
     * keeping the number of wait objects independent of the disk count. */
    if (!supported(r->ring, IORING_OP_READ) ||
        FAILED(bind_event(r->ring, event_notifier_get_handle(&ctx->notifier)))) {
        r->close(r->ring);
        r->ring = NULL;
        return false;
    }
    return true;
}

void win_read_cleanup(AioContext *ctx)
{
    WinReadRing *r = ctx->win_reads;

    if (r) {
        assert(!r->pending);
        if (r->ring) {
            r->close(r->ring);
        }
        g_free(r);
        ctx->win_reads = NULL;
    }
}

/*
 * The ring signals only the transition from empty to nonempty. Always
 * drain the entire CQ. Never enter the caller that just submitted, and
 * make other completions visible to nested polls before waking the last.
 */
static Coroutine *win_read_pop(AioContext *ctx, WinRead *self)
{
    WinReadRing *r = ctx->win_reads;
    Coroutine *last = NULL;
    IORING_CQE cqe;

    while (r->pop(r->ring, &cqe) == S_OK) {
        WinRead *req = (WinRead *)cqe.UserData;

        assert(r->pending && !req->done);
        r->pending--;
        req->status = cqe.ResultCode;
        req->bytes = cqe.Information;
        req->done = true;
        if (req != self) {
            if (last) {
                aio_co_schedule(ctx, last);
            }
            last = req->co;
        }
    }
    return last;
}

bool win_read_dispatch(AioContext *ctx, bool defer)
{
    if (ctx->win_reads && ctx->win_reads->pending) {
        Coroutine *co = win_read_pop(ctx, NULL);

        if (co) {
            if (defer) {
                aio_co_schedule(ctx, co);
            } else {
                aio_co_wake(co);
            }
            return true;
        }
    }
    return false;
}

bool coroutine_fn win_read_try(HANDLE handle, uint64_t offset, void *dst,
                               uint32_t bytes, uint32_t *got)
{
    AioContext *ctx = qemu_get_current_aio_context();
    WinRead req = { .co = qemu_coroutine_self() };
    IORING_HANDLE_REF file = IoRingHandleRefFromHandle(handle);
    IORING_BUFFER_REF buffer = IoRingBufferRefFromPointer(dst);
    WinReadRing *r;
    Coroutine *wake;
    int64_t now, end;

    if (!ctx) {
        return false;
    }
    r = ctx->win_reads;
    if (!r) {
        ctx->win_reads = r = g_new0(WinReadRing, 1);
        r->stopped = !win_read_open(ctx, r);
    }
    if (r->stopped || r->pending == MAX_IN_FLIGHT) {
        return false;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (now < r->retry_ns) {
        return false;
    }

    /*
     * No wait and one SQE per submission. On submission failure Windows
     * leaves it queued. Retire the ring, reaping older requests normally,
     * and never submit the abandoned entry with its stale pointers.
     */
    if (FAILED(r->read(r->ring, file, buffer, bytes, offset, (UINT_PTR)&req,
                       IOSQE_FLAGS_NONE)) ||
        FAILED(r->submit(r->ring, 0, 0, NULL))) {
        r->stopped = true;
        return false;
    }
    r->pending++;
    end = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (end - now > 150 * SCALE_US) {
        /* Leave the loop to service other devices after a slow submission. */
        r->retry_ns = end + 10 * SCALE_MS;
    }
    wake = win_read_pop(ctx, &req);
    if (wake) {
        aio_co_schedule(ctx, wake);
    }
    if (!req.done) {
        qemu_coroutine_yield();
        assert(req.done);
    }
    if (req.status == HRESULT_FROM_WIN32(ERROR_HANDLE_EOF)) {
        *got = 0;
        return true;
    }
    if (FAILED(req.status) || req.bytes > bytes) {
        /* Only cached reads are eligible. Have the normal worker handle
         * resource pressure, filesystem-specific errors and retries. */
        r->retry_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + 10 * SCALE_MS;
        return false;
    }
    *got = req.bytes;
    return true;
}
#else
void win_read_cleanup(AioContext *ctx)
{
}

bool win_read_dispatch(AioContext *ctx, bool defer)
{
    return false;
}

bool coroutine_fn win_read_try(HANDLE handle, uint64_t offset, void *dst,
                               uint32_t bytes, uint32_t *got)
{
    return false;
}
#endif
