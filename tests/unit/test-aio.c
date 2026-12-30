/*
 * AioContext tests
 *
 * Copyright Red Hat, Inc. 2012
 *
 * Authors:
 *  Paolo Bonzini    <pbonzini@redhat.com>
 *
 * This work is licensed under the terms of the GNU LGPL, version 2 or later.
 * See the COPYING.LIB file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/aio.h"
#include "qemu/aio-wait.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "qemu/sockets.h"
#include "qemu/error-report.h"
#include "qemu/coroutine-core.h"
#include "qemu/main-loop.h"
#ifdef _WIN32
#include "qemu/win32-read.h"
#endif

static AioContext *ctx;

typedef struct {
    EventNotifier e;
    int n;
    int active;
    bool auto_set;
} EventNotifierTestData;

/* Wait until event notifier becomes inactive */
static void wait_until_inactive(EventNotifierTestData *data)
{
    while (data->active > 0) {
        aio_poll(ctx, true);
    }
}

/* Simple callbacks for testing.  */

typedef struct {
    QEMUBH *bh;
    int n;
    int max;
} BHTestData;

typedef struct {
    QEMUTimer timer;
    QEMUClockType clock_type;
    int n;
    int max;
    int64_t ns;
    AioContext *ctx;
} TimerTestData;

static void bh_test_cb(void *opaque)
{
    BHTestData *data = opaque;
    if (++data->n < data->max) {
        qemu_bh_schedule(data->bh);
    }
}

static void timer_test_cb(void *opaque)
{
    TimerTestData *data = opaque;
    if (++data->n < data->max) {
        timer_mod(&data->timer,
                  qemu_clock_get_ns(data->clock_type) + data->ns);
    }
}

static void dummy_io_handler_read(EventNotifier *e)
{
}

static void bh_delete_cb(void *opaque)
{
    BHTestData *data = opaque;
    if (++data->n < data->max) {
        qemu_bh_schedule(data->bh);
    } else {
        qemu_bh_delete(data->bh);
        data->bh = NULL;
    }
}

static void event_ready_cb(EventNotifier *e)
{
    EventNotifierTestData *data = container_of(e, EventNotifierTestData, e);
    g_assert(event_notifier_test_and_clear(e));
    data->n++;
    if (data->active > 0) {
        data->active--;
    }
    if (data->auto_set && data->active) {
        event_notifier_set(e);
    }
}

/* Tests using aio_*.  */

static void set_event_notifier(AioContext *nctx, EventNotifier *notifier,
                               EventNotifierHandler *handler)
{
    aio_set_event_notifier(nctx, notifier, handler, NULL, NULL);
}

static void test_bh_schedule(void)
{
    BHTestData data = { .n = 0 };
    data.bh = aio_bh_new(ctx, bh_test_cb, &data);

    qemu_bh_schedule(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    g_assert(aio_poll(ctx, true));
    g_assert_cmpint(data.n, ==, 1);

    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);
    qemu_bh_delete(data.bh);
}

static void test_bh_schedule10(void)
{
    BHTestData data = { .n = 0, .max = 10 };
    data.bh = aio_bh_new(ctx, bh_test_cb, &data);

    qemu_bh_schedule(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    g_assert(aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);

    g_assert(aio_poll(ctx, true));
    g_assert_cmpint(data.n, ==, 2);

    while (data.n < 10) {
        aio_poll(ctx, true);
    }
    g_assert_cmpint(data.n, ==, 10);

    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 10);
    qemu_bh_delete(data.bh);
}

static void test_bh_cancel(void)
{
    BHTestData data = { .n = 0 };
    data.bh = aio_bh_new(ctx, bh_test_cb, &data);

    qemu_bh_schedule(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    qemu_bh_cancel(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 0);
    qemu_bh_delete(data.bh);
}

static void test_bh_delete(void)
{
    BHTestData data = { .n = 0 };
    data.bh = aio_bh_new(ctx, bh_test_cb, &data);

    qemu_bh_schedule(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    qemu_bh_delete(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 0);
}

static void test_bh_delete_from_cb(void)
{
    BHTestData data1 = { .n = 0, .max = 1 };

    data1.bh = aio_bh_new(ctx, bh_delete_cb, &data1);

    qemu_bh_schedule(data1.bh);
    g_assert_cmpint(data1.n, ==, 0);

    while (data1.n < data1.max) {
        aio_poll(ctx, true);
    }
    g_assert_cmpint(data1.n, ==, data1.max);
    g_assert(data1.bh == NULL);

    g_assert(!aio_poll(ctx, false));
}

static void test_bh_delete_from_cb_many(void)
{
    BHTestData data1 = { .n = 0, .max = 1 };
    BHTestData data2 = { .n = 0, .max = 3 };
    BHTestData data3 = { .n = 0, .max = 2 };
    BHTestData data4 = { .n = 0, .max = 4 };

    data1.bh = aio_bh_new(ctx, bh_delete_cb, &data1);
    data2.bh = aio_bh_new(ctx, bh_delete_cb, &data2);
    data3.bh = aio_bh_new(ctx, bh_delete_cb, &data3);
    data4.bh = aio_bh_new(ctx, bh_delete_cb, &data4);

    qemu_bh_schedule(data1.bh);
    qemu_bh_schedule(data2.bh);
    qemu_bh_schedule(data3.bh);
    qemu_bh_schedule(data4.bh);
    g_assert_cmpint(data1.n, ==, 0);
    g_assert_cmpint(data2.n, ==, 0);
    g_assert_cmpint(data3.n, ==, 0);
    g_assert_cmpint(data4.n, ==, 0);

    g_assert(aio_poll(ctx, false));
    g_assert_cmpint(data1.n, ==, 1);
    g_assert_cmpint(data2.n, ==, 1);
    g_assert_cmpint(data3.n, ==, 1);
    g_assert_cmpint(data4.n, ==, 1);
    g_assert(data1.bh == NULL);

    while (data1.n < data1.max ||
           data2.n < data2.max ||
           data3.n < data3.max ||
           data4.n < data4.max) {
        aio_poll(ctx, true);
    }
    g_assert_cmpint(data1.n, ==, data1.max);
    g_assert_cmpint(data2.n, ==, data2.max);
    g_assert_cmpint(data3.n, ==, data3.max);
    g_assert_cmpint(data4.n, ==, data4.max);
    g_assert(data1.bh == NULL);
    g_assert(data2.bh == NULL);
    g_assert(data3.bh == NULL);
    g_assert(data4.bh == NULL);
}

static void test_bh_flush(void)
{
    BHTestData data = { .n = 0 };
    data.bh = aio_bh_new(ctx, bh_test_cb, &data);

    qemu_bh_schedule(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    g_assert(aio_poll(ctx, true));
    g_assert_cmpint(data.n, ==, 1);

    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);
    qemu_bh_delete(data.bh);
}

static void test_set_event_notifier(void)
{
    EventNotifierTestData data = { .n = 0, .active = 0 };
    event_notifier_init(&data.e, false);
    set_event_notifier(ctx, &data.e, event_ready_cb);
    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 0);

    set_event_notifier(ctx, &data.e, NULL);
    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 0);
    event_notifier_cleanup(&data.e);
}

static void test_wait_event_notifier(void)
{
    EventNotifierTestData data = { .n = 0, .active = 1 };
    event_notifier_init(&data.e, false);
    set_event_notifier(ctx, &data.e, event_ready_cb);
    while (aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 0);
    g_assert_cmpint(data.active, ==, 1);

    event_notifier_set(&data.e);
    g_assert(aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);
    g_assert_cmpint(data.active, ==, 0);

    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);
    g_assert_cmpint(data.active, ==, 0);

    set_event_notifier(ctx, &data.e, NULL);
    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);

    event_notifier_cleanup(&data.e);
}

static void test_flush_event_notifier(void)
{
    EventNotifierTestData data = { .n = 0, .active = 10, .auto_set = true };
    event_notifier_init(&data.e, false);
    set_event_notifier(ctx, &data.e, event_ready_cb);
    while (aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 0);
    g_assert_cmpint(data.active, ==, 10);

    event_notifier_set(&data.e);
    g_assert(aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);
    g_assert_cmpint(data.active, ==, 9);
    g_assert(aio_poll(ctx, false));

    wait_until_inactive(&data);
    g_assert_cmpint(data.n, ==, 10);
    g_assert_cmpint(data.active, ==, 0);
    g_assert(!aio_poll(ctx, false));

    set_event_notifier(ctx, &data.e, NULL);
    g_assert(!aio_poll(ctx, false));
    event_notifier_cleanup(&data.e);
}

static void test_wait_event_notifier_noflush(void)
{
    EventNotifierTestData data = { .n = 0 };
    EventNotifierTestData dummy = { .n = 0, .active = 1 };

    event_notifier_init(&data.e, false);
    set_event_notifier(ctx, &data.e, event_ready_cb);

    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 0);

    /* Until there is an active descriptor, aio_poll may or may not call
     * event_ready_cb.  Still, it must not block.  */
    event_notifier_set(&data.e);
    g_assert(aio_poll(ctx, true));
    data.n = 0;

    /* An active event notifier forces aio_poll to look at EventNotifiers.  */
    event_notifier_init(&dummy.e, false);
    set_event_notifier(ctx, &dummy.e, event_ready_cb);

    event_notifier_set(&data.e);
    g_assert(aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);
    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);

    event_notifier_set(&data.e);
    g_assert(aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 2);
    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 2);

    event_notifier_set(&dummy.e);
    wait_until_inactive(&dummy);
    g_assert_cmpint(data.n, ==, 2);
    g_assert_cmpint(dummy.n, ==, 1);
    g_assert_cmpint(dummy.active, ==, 0);

    set_event_notifier(ctx, &dummy.e, NULL);
    event_notifier_cleanup(&dummy.e);

    set_event_notifier(ctx, &data.e, NULL);
    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 2);

    event_notifier_cleanup(&data.e);
}

static void test_timer_schedule(void)
{
    TimerTestData data = { .n = 0, .ctx = ctx, .ns = SCALE_MS * 750LL,
                           .max = 2,
                           .clock_type = QEMU_CLOCK_REALTIME };
    EventNotifier e;

    /* aio_poll will not block to wait for timers to complete unless it has
     * an fd to wait on. Fixing this breaks other tests. So create a dummy one.
     */
    event_notifier_init(&e, false);
    set_event_notifier(ctx, &e, dummy_io_handler_read);
    aio_poll(ctx, false);

    aio_timer_init(ctx, &data.timer, data.clock_type,
                   SCALE_NS, timer_test_cb, &data);
    timer_mod(&data.timer,
              qemu_clock_get_ns(data.clock_type) +
              data.ns);

    g_assert_cmpint(data.n, ==, 0);

    /* timer_mod may well cause an event notifier to have gone off,
     * so clear that
     */
    do {} while (aio_poll(ctx, false));

    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 0);

    g_usleep(1 * G_USEC_PER_SEC);
    g_assert_cmpint(data.n, ==, 0);

    g_assert(aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);

    /* timer_mod called by our callback */
    do {} while (aio_poll(ctx, false));

    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 1);

    g_assert(aio_poll(ctx, true));
    g_assert_cmpint(data.n, ==, 2);

    /* As max is now 2, an event notifier should not have gone off */

    g_assert(!aio_poll(ctx, false));
    g_assert_cmpint(data.n, ==, 2);

    set_event_notifier(ctx, &e, NULL);
    event_notifier_cleanup(&e);

    timer_del(&data.timer);
}

/* Now the same tests, using the context as a GSource.  They are
 * very similar to the ones above, with g_main_context_iteration
 * replacing aio_poll.  However:
 * - sometimes both the AioContext and the glib main loop wake
 *   themselves up.  Hence, some "g_assert(!aio_poll(ctx, false));"
 *   are replaced by "while (g_main_context_iteration(NULL, false));".
 * - there is no exact replacement for a blocking wait.
 *   "while (g_main_context_iteration(NULL, true)" seems to work,
 *   but it is not documented _why_ it works.  For these tests a
 *   non-blocking loop like "while (g_main_context_iteration(NULL, false)"
 *   works well, and that's what I am using.
 */

static void test_source_flush(void)
{
    g_assert(!g_main_context_iteration(NULL, false));
    aio_notify(ctx);
    while (g_main_context_iteration(NULL, false));
    g_assert(!g_main_context_iteration(NULL, false));
}

static void test_source_bh_schedule(void)
{
    BHTestData data = { .n = 0 };
    data.bh = aio_bh_new(ctx, bh_test_cb, &data);

    qemu_bh_schedule(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    g_assert(g_main_context_iteration(NULL, true));
    g_assert_cmpint(data.n, ==, 1);

    g_assert(!g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 1);
    qemu_bh_delete(data.bh);
}

static void test_source_bh_schedule10(void)
{
    BHTestData data = { .n = 0, .max = 10 };
    data.bh = aio_bh_new(ctx, bh_test_cb, &data);

    qemu_bh_schedule(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    g_assert(g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 1);

    g_assert(g_main_context_iteration(NULL, true));
    g_assert_cmpint(data.n, ==, 2);

    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 10);

    g_assert(!g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 10);
    qemu_bh_delete(data.bh);
}

static void test_source_bh_cancel(void)
{
    BHTestData data = { .n = 0 };
    data.bh = aio_bh_new(ctx, bh_test_cb, &data);

    qemu_bh_schedule(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    qemu_bh_cancel(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 0);
    qemu_bh_delete(data.bh);
}

static void test_source_bh_delete(void)
{
    BHTestData data = { .n = 0 };
    data.bh = aio_bh_new(ctx, bh_test_cb, &data);

    qemu_bh_schedule(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    qemu_bh_delete(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 0);
}

static void test_source_bh_delete_from_cb(void)
{
    BHTestData data1 = { .n = 0, .max = 1 };

    data1.bh = aio_bh_new(ctx, bh_delete_cb, &data1);

    qemu_bh_schedule(data1.bh);
    g_assert_cmpint(data1.n, ==, 0);

    g_main_context_iteration(NULL, true);
    g_assert_cmpint(data1.n, ==, data1.max);
    g_assert(data1.bh == NULL);

    /*
     * There may be up to one more iteration due to the aio_notify
     * EventNotifier.
     */
    g_main_context_iteration(NULL, false);

    assert(!g_main_context_iteration(NULL, false));
}

static void test_source_bh_delete_from_cb_many(void)
{
    BHTestData data1 = { .n = 0, .max = 1 };
    BHTestData data2 = { .n = 0, .max = 3 };
    BHTestData data3 = { .n = 0, .max = 2 };
    BHTestData data4 = { .n = 0, .max = 4 };

    data1.bh = aio_bh_new(ctx, bh_delete_cb, &data1);
    data2.bh = aio_bh_new(ctx, bh_delete_cb, &data2);
    data3.bh = aio_bh_new(ctx, bh_delete_cb, &data3);
    data4.bh = aio_bh_new(ctx, bh_delete_cb, &data4);

    qemu_bh_schedule(data1.bh);
    qemu_bh_schedule(data2.bh);
    qemu_bh_schedule(data3.bh);
    qemu_bh_schedule(data4.bh);
    g_assert_cmpint(data1.n, ==, 0);
    g_assert_cmpint(data2.n, ==, 0);
    g_assert_cmpint(data3.n, ==, 0);
    g_assert_cmpint(data4.n, ==, 0);

    g_assert(g_main_context_iteration(NULL, false));
    g_assert_cmpint(data1.n, ==, 1);
    g_assert_cmpint(data2.n, ==, 1);
    g_assert_cmpint(data3.n, ==, 1);
    g_assert_cmpint(data4.n, ==, 1);
    g_assert(data1.bh == NULL);

    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data1.n, ==, data1.max);
    g_assert_cmpint(data2.n, ==, data2.max);
    g_assert_cmpint(data3.n, ==, data3.max);
    g_assert_cmpint(data4.n, ==, data4.max);
    g_assert(data1.bh == NULL);
    g_assert(data2.bh == NULL);
    g_assert(data3.bh == NULL);
    g_assert(data4.bh == NULL);
}

static void test_source_bh_flush(void)
{
    BHTestData data = { .n = 0 };
    data.bh = aio_bh_new(ctx, bh_test_cb, &data);

    qemu_bh_schedule(data.bh);
    g_assert_cmpint(data.n, ==, 0);

    g_assert(g_main_context_iteration(NULL, true));
    g_assert_cmpint(data.n, ==, 1);

    g_assert(!g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 1);
    qemu_bh_delete(data.bh);
}

static void test_source_set_event_notifier(void)
{
    EventNotifierTestData data = { .n = 0, .active = 0 };
    event_notifier_init(&data.e, false);
    set_event_notifier(ctx, &data.e, event_ready_cb);
    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 0);

    set_event_notifier(ctx, &data.e, NULL);
    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 0);
    event_notifier_cleanup(&data.e);
}

static void test_source_wait_event_notifier(void)
{
    EventNotifierTestData data = { .n = 0, .active = 1 };
    event_notifier_init(&data.e, false);
    set_event_notifier(ctx, &data.e, event_ready_cb);
    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 0);
    g_assert_cmpint(data.active, ==, 1);

    event_notifier_set(&data.e);
    g_assert(g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 1);
    g_assert_cmpint(data.active, ==, 0);

    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 1);
    g_assert_cmpint(data.active, ==, 0);

    set_event_notifier(ctx, &data.e, NULL);
    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 1);

    event_notifier_cleanup(&data.e);
}

static void test_source_flush_event_notifier(void)
{
    EventNotifierTestData data = { .n = 0, .active = 10, .auto_set = true };
    event_notifier_init(&data.e, false);
    set_event_notifier(ctx, &data.e, event_ready_cb);
    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 0);
    g_assert_cmpint(data.active, ==, 10);

    event_notifier_set(&data.e);
    g_assert(g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 1);
    g_assert_cmpint(data.active, ==, 9);
    g_assert(g_main_context_iteration(NULL, false));

    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 10);
    g_assert_cmpint(data.active, ==, 0);
    g_assert(!g_main_context_iteration(NULL, false));

    set_event_notifier(ctx, &data.e, NULL);
    while (g_main_context_iteration(NULL, false));
    event_notifier_cleanup(&data.e);
}

static void test_source_wait_event_notifier_noflush(void)
{
    EventNotifierTestData data = { .n = 0 };
    EventNotifierTestData dummy = { .n = 0, .active = 1 };

    event_notifier_init(&data.e, false);
    set_event_notifier(ctx, &data.e, event_ready_cb);

    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 0);

    /* Until there is an active descriptor, glib may or may not call
     * event_ready_cb.  Still, it must not block.  */
    event_notifier_set(&data.e);
    g_main_context_iteration(NULL, true);
    data.n = 0;

    /* An active event notifier forces aio_poll to look at EventNotifiers.  */
    event_notifier_init(&dummy.e, false);
    set_event_notifier(ctx, &dummy.e, event_ready_cb);

    event_notifier_set(&data.e);
    g_assert(g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 1);
    g_assert(!g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 1);

    event_notifier_set(&data.e);
    g_assert(g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 2);
    g_assert(!g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 2);

    event_notifier_set(&dummy.e);
    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 2);
    g_assert_cmpint(dummy.n, ==, 1);
    g_assert_cmpint(dummy.active, ==, 0);

    set_event_notifier(ctx, &dummy.e, NULL);
    event_notifier_cleanup(&dummy.e);

    set_event_notifier(ctx, &data.e, NULL);
    while (g_main_context_iteration(NULL, false));
    g_assert_cmpint(data.n, ==, 2);

    event_notifier_cleanup(&data.e);
}

static void test_source_timer_schedule(void)
{
    TimerTestData data = { .n = 0, .ctx = ctx, .ns = SCALE_MS * 750LL,
                           .max = 2,
                           .clock_type = QEMU_CLOCK_REALTIME };
    EventNotifier e;
    int64_t expiry;

    /* aio_poll will not block to wait for timers to complete unless it has
     * an fd to wait on. Fixing this breaks other tests. So create a dummy one.
     */
    event_notifier_init(&e, false);
    set_event_notifier(ctx, &e, dummy_io_handler_read);
    do {} while (g_main_context_iteration(NULL, false));

    aio_timer_init(ctx, &data.timer, data.clock_type,
                   SCALE_NS, timer_test_cb, &data);
    expiry = qemu_clock_get_ns(data.clock_type) +
        data.ns;
    timer_mod(&data.timer, expiry);

    g_assert_cmpint(data.n, ==, 0);

    g_usleep(1 * G_USEC_PER_SEC);
    g_assert_cmpint(data.n, ==, 0);

    g_assert(g_main_context_iteration(NULL, true));
    g_assert_cmpint(data.n, ==, 1);
    expiry += data.ns;

    while (data.n < 2) {
        g_main_context_iteration(NULL, true);
    }

    g_assert_cmpint(data.n, ==, 2);
    g_assert(qemu_clock_get_ns(data.clock_type) > expiry);

    set_event_notifier(ctx, &e, NULL);
    event_notifier_cleanup(&e);

    timer_del(&data.timer);
}

/*
 * Check that aio_co_enter() can chain many times
 *
 * Two coroutines should be able to invoke each other via aio_co_enter() many
 * times without hitting a limit like stack exhaustion.  In other words, the
 * calls should be chained instead of nested.
 */

typedef struct {
    Coroutine *other;
    unsigned i;
    unsigned max;
} ChainData;

static void coroutine_fn chain(void *opaque)
{
    ChainData *data = opaque;

    for (data->i = 0; data->i < data->max; data->i++) {
        /* Queue up the other coroutine... */
        aio_co_enter(ctx, data->other);

        /* ...and give control to it */
        qemu_coroutine_yield();
    }
}

static void test_queue_chaining(void)
{
    /* This number of iterations hit stack exhaustion in the past: */
    ChainData data_a = { .max = 25000 };
    ChainData data_b = { .max = 25000 };

    data_b.other = qemu_coroutine_create(chain, &data_a);
    data_a.other = qemu_coroutine_create(chain, &data_b);

    qemu_coroutine_enter(data_b.other);

    g_assert_cmpint(data_a.i, ==, data_a.max);
    g_assert_cmpint(data_b.i, ==, data_b.max - 1);

    /* Allow the second coroutine to terminate */
    qemu_coroutine_enter(data_a.other);

    g_assert_cmpint(data_b.i, ==, data_b.max);
}

static void co_check_current_thread(void *opaque)
{
    QemuThread *main_thread = opaque;
    assert(qemu_thread_is_self(main_thread));
}

static void *test_aio_co_enter(void *co)
{
    /*
     * qemu_get_current_aio_context() should not to be the main thread
     * AioContext, because this is a worker thread that has not taken
     * the BQL.  So aio_co_enter will schedule the coroutine in the
     * main thread AioContext.
     */
    aio_co_enter(qemu_get_aio_context(), co);
    return NULL;
}

static void test_worker_thread_co_enter(void)
{
    QemuThread this_thread, worker_thread;
    Coroutine *co;

    qemu_thread_get_self(&this_thread);
    co = qemu_coroutine_create(co_check_current_thread, &this_thread);

    qemu_thread_create(&worker_thread, "test_aio_co_enter",
                       test_aio_co_enter,
                       co, QEMU_THREAD_JOINABLE);

    /* Test aio_co_enter from a worker thread.  */
    qemu_thread_join(&worker_thread);
    g_assert(aio_poll(ctx, true));
    g_assert(!aio_poll(ctx, false));
}

/*
 * A vCPU's thread waits for a synchronous request while the main loop sleeps,
 * with nothing to wake it but what that wait leaves behind: a timer, or
 * another request's bottom half.
 */
typedef struct {
    GPollFD fds[64];
    int n;
    int priority;
    QEMUTimer later;
    bool by_timer;
    bool done;
    bool came;
} NestedWaitData;

/* All that the main loop does until it sleeps */
static void nested_wait_sleep(NestedWaitData *data)
{
    GMainContext *main_context = g_main_context_default();
    int timeout;

    while (g_main_context_iteration(NULL, false)) {
    }
    g_assert(g_main_context_acquire(main_context));
    g_main_context_prepare(main_context, &data->priority);
    data->n = g_main_context_query(main_context, data->priority, &timeout,
                                   data->fds, ARRAY_SIZE(data->fds));
    g_assert_cmpint(data->n, <=, ARRAY_SIZE(data->fds));
    g_assert_cmpint(timeout, ==, -1);
}

/* It is only now that the main loop's thread gets a CPU. */
static void nested_wait_wake(NestedWaitData *data)
{
    GMainContext *main_context = g_main_context_default();

    g_assert(!data->came);
    g_assert_cmpint(g_poll(data->fds, data->n, 0), >, 0);
    if (g_main_context_check(main_context, data->priority, data->fds,
                             data->n)) {
        g_main_context_dispatch(main_context);
    }
    g_main_context_release(main_context);
    while (!data->came) {
        g_main_context_iteration(NULL, true);
    }
}

static void nested_later_cb(void *opaque)
{
    NestedWaitData *data = opaque;

    data->came = true;
}

/*
 * The end of the request that the vCPU's thread waits for. What it leaves
 * comes at the worst moment: behind the last look at bottom halves and
 * timers, before the event notifier is cleared.
 */
static void nested_end_cb(void *opaque)
{
    NestedWaitData *data = opaque;

    if (data->by_timer) {
        timer_mod(&data->later,
                  qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + 50 * SCALE_MS);
    } else {
        aio_bh_schedule_oneshot(ctx, nested_later_cb, data);
    }
    data->done = true;
    aio_wait_kick();
}

static void *nested_request(void *opaque)
{
    /* 1 is the main loop's, which "sleeps"; the vCPU's thread adds 2. */
    while (qatomic_read(&ctx->notify_me) < 2) {
        g_usleep(100);
    }
    g_usleep(5 * 1000);
    aio_bh_schedule_oneshot(ctx, nested_end_cb, opaque);
    return NULL;
}

static void test_source_nested_wait(const void *by_timer)
{
    NestedWaitData data = { .by_timer = by_timer != NULL };
    QemuThread worker;

    aio_timer_init(ctx, &data.later, QEMU_CLOCK_REALTIME, SCALE_NS,
                   nested_later_cb, &data);
    nested_wait_sleep(&data);
    qemu_thread_create(&worker, "test_nested_request", nested_request, &data,
                       QEMU_THREAD_JOINABLE);
    AIO_WAIT_WHILE_UNLOCKED(NULL, !data.done);
    qemu_thread_join(&worker);
    nested_wait_wake(&data);
}

#ifdef _WIN32
#define READ_BLOCK_SIZE 4096
#define READ_BLOCKS 256

typedef struct WritePage {
    HANDLE file;
    uint8_t bytes[READ_BLOCK_SIZE];
    uint32_t page;
    DWORD error;
    bool accepted;
    bool finished;
} WritePage;

static void coroutine_fn write_one_page(void *opaque)
{
    WritePage *p = opaque;

    p->error = UINT32_MAX;
    p->accepted = win_write_try(p->file, p->page * READ_BLOCK_SIZE,
                                p->bytes, sizeof(p->bytes), &p->error);
    g_assert_false(p->finished);
    p->finished = true;
}

static void write_page_and_wait(WritePage *page)
{
    page->finished = false;
    qemu_coroutine_enter(qemu_coroutine_create(write_one_page, page));
    while (!page->finished) {
        aio_poll(ctx, true);
    }
    if (!page->accepted) {
        g_assert_cmpuint(page->error, ==, UINT32_MAX);
    }
}

static void run_cached_writes(void)
{
    enum { PAGES = 32 };
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    g_autofree WritePage *pages = g_new0(WritePage, PAGES);
    uint8_t page[READ_BLOCK_SIZE] = { 0 };
    HANDLE control, writer, reader;
    WCHAR path[MAX_PATH];
    DWORD count;
    bool supported;

    g_assert_true(GetTempFileNameW(L".", L"qwr", 0, path) != 0);
    control = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, share, NULL,
                          TRUNCATE_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, NULL);
    g_assert_true(control != INVALID_HANDLE_VALUE);
    for (size_t i = 0; i < PAGES; i++) {
        g_assert_true(WriteFile(control, page, sizeof(page), &count, NULL));
        g_assert_cmpuint(count, ==, sizeof(page));
    }
    writer = CreateFileW(path, GENERIC_WRITE | GENERIC_READ, share, NULL,
                         OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    g_assert_true(writer != INVALID_HANDLE_VALUE);
    for (size_t i = 0; i < PAGES; i++) {
        pages[i].page = (i * 13) % PAGES;
        pages[i].file = writer;
        memset(pages[i].bytes, pages[i].page + 17, sizeof(page));
    }
    write_page_and_wait(&pages[0]);
    supported = pages[0].accepted;
    if (supported) {
        for (size_t i = 1; i < PAGES; i++) {
            qemu_coroutine_enter(qemu_coroutine_create(write_one_page,
                                                      &pages[i]));
        }
        for (size_t i = 0; i < PAGES; i++) {
            while (!pages[i].finished) {
                aio_poll(ctx, true);
            }
            if (!pages[i].accepted) {
                /* A slow submission can temporarily send a page to workers. */
                g_usleep(15000);
                write_page_and_wait(&pages[i]);
            }
            g_assert_true(pages[i].accepted);
            g_assert_cmpuint(pages[i].error, ==, ERROR_SUCCESS);
        }
        g_assert_true(FlushFileBuffers(writer));
    }
    g_assert_true(CloseHandle(writer));
    if (!supported) {
        g_assert_true(CloseHandle(control));
        g_test_skip("Cached ring writes unavailable");
        return;
    }

    /* A rejected write must not come back as a short or successful one. */
    reader = CreateFileW(path, GENERIC_READ, share, NULL, OPEN_EXISTING,
                         FILE_FLAG_OVERLAPPED, NULL);
    g_assert_true(reader != INVALID_HANDLE_VALUE);
    g_usleep(15000);
    pages[0].file = reader;
    memset(pages[0].bytes, 0xee, sizeof(page));
    write_page_and_wait(&pages[0]);
    g_assert_true(pages[0].accepted);
    g_assert_cmpuint(pages[0].error, !=, ERROR_SUCCESS);
    g_assert_true(CloseHandle(reader));

    g_assert_cmpuint(SetFilePointer(control, 0, NULL, FILE_BEGIN), ==, 0);
    for (size_t i = 0; i < PAGES; i++) {
        g_assert_true(ReadFile(control, page, sizeof(page), &count, NULL));
        g_assert_cmpuint(count, ==, sizeof(page));
        for (size_t j = 0; j < sizeof(page); j++) {
            g_assert_cmpuint(page[j], ==, i + 17);
        }
    }
    g_assert_true(CloseHandle(control));
}

static void test_cached_writes(void)
{
    run_cached_writes();
    /* Inline reaping can leave the shared completion event set. */
    while (g_main_context_iteration(NULL, false)) {
    }
}


typedef struct ReadBlock {
    HANDLE file;
    unsigned int page;
    uint8_t data[READ_BLOCK_SIZE];
    unsigned int *completed;
    bool used_ring;
} ReadBlock;

static void coroutine_fn read_one_block(void *opaque)
{
    ReadBlock *block = opaque;
    uint32_t got = UINT32_MAX;

    block->used_ring = win_read_try(block->file,
                                    block->page * READ_BLOCK_SIZE,
                                    block->data, sizeof(block->data), &got);
    if (block->used_ring) {
        if (block->page == READ_BLOCKS) {
            g_assert_cmpuint(got, ==, 0);
        } else {
            g_assert_cmpuint(got, ==, sizeof(block->data));
            for (size_t i = 0; i < sizeof(block->data); i++) {
                g_assert_cmpuint(block->data[i], ==, (i ^ block->page) & 255);
            }
        }
    } else {
        g_assert_cmpuint(got, ==, UINT32_MAX);
    }
    (*block->completed)++;
}

static void run_block_reads(void *opaque)
{
    const bool glib = opaque != NULL;
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_DELETE;
    const DWORD size = READ_BLOCK_SIZE * READ_BLOCKS;
    g_autofree ReadBlock *blocks = g_new0(ReadBlock, READ_BLOCKS + 1);
    unsigned int complete = 0, accepted = 0, pending = 0;
    WCHAR path[MAX_PATH];
    DWORD written = 0;
    HANDLE file, writer;
    uint8_t *bytes;

    g_assert_true(GetTempFileNameW(L".", L"qio", 0, path) != 0);
    writer = CreateFileW(path, GENERIC_WRITE, share, NULL, TRUNCATE_EXISTING,
                         FILE_FLAG_NO_BUFFERING | FILE_FLAG_DELETE_ON_CLOSE,
                         NULL);
    if (writer == INVALID_HANDLE_VALUE) {
        DeleteFileW(path);
        g_test_skip("Unbuffered setup unavailable on this filesystem");
        return;
    }
    bytes = VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    g_assert_nonnull(bytes);
    for (unsigned int i = 0; i < size; i++) {
        bytes[i] = (i ^ (i / READ_BLOCK_SIZE)) & 255;
    }
    g_assert_true(WriteFile(writer, bytes, size, &written, NULL));
    g_assert_cmpuint(written, ==, size);
    g_assert_true(VirtualFree(bytes, 0, MEM_RELEASE));
    file = CreateFileW(path, GENERIC_READ, share | FILE_SHARE_WRITE, NULL,
                       OPEN_EXISTING, FILE_FLAG_OVERLAPPED |
                       FILE_FLAG_RANDOM_ACCESS, NULL);
    g_assert_true(file != INVALID_HANDLE_VALUE);
    g_assert_true(CloseHandle(writer));

    for (unsigned int i = 0; i < READ_BLOCKS; i++) {
        ReadBlock *b = &blocks[i];

        b->completed = &complete;
        b->file = file;
        b->page = (i * 67) % READ_BLOCKS;
        qemu_coroutine_enter(qemu_coroutine_create(read_one_block, b));
        pending = MAX(pending, i + 1 - complete);
    }
    while (complete != READ_BLOCKS) {
        if (glib) {
            g_main_context_iteration(NULL, true);
        } else {
            aio_poll(ctx, true);
        }
    }
    for (unsigned int i = 0; i < READ_BLOCKS; i++) {
        accepted += blocks[i].used_ring;
    }
    g_test_message("Ring reads %u, max unfinished coroutines %u", accepted, pending);
    if (accepted) {
        ReadBlock *eof = &blocks[READ_BLOCKS];

        /* Allow the slow-submit backoff to expire before checking EOF. */
        g_usleep(15000);
        eof->completed = &complete;
        eof->file = file;
        eof->page = READ_BLOCKS;
        qemu_coroutine_enter(qemu_coroutine_create(read_one_block, eof));
        while (complete != READ_BLOCKS + 1) {
            aio_poll(ctx, true);
        }
        g_assert_true(eof->used_ring);
    } else {
        g_test_skip("I/O rings unavailable");
    }
    g_assert_true(CloseHandle(file));
    win_read_cleanup(ctx);
    g_assert_null(ctx->win_reads);
}

static void test_glib_block_reads(void)
{
    run_block_reads(ctx);
    /* A CQE can be reaped before the shared event is dispatched. */
    while (g_main_context_iteration(NULL, false)) {
    }
}

static void test_nested_block_reads(void)
{
    aio_bh_schedule_oneshot(ctx, run_block_reads, NULL);
    g_assert_true(g_main_context_iteration(NULL, false));
    while (g_main_context_iteration(NULL, false)) {
    }
}

typedef struct FollowUp {
    unsigned int count;
    unsigned int posted;
    bool nested;
    QEMUBH *again;
} FollowUp;

static void follow_up_once(void *opaque)
{
    FollowUp *data = opaque;

    data->count++;
    if (data->nested && data->count == 1) {
        /* The rest of the captured list has to be reachable here. */
        g_assert_true(aio_poll(ctx, false));
        g_assert_cmpuint(data->count, ==, data->posted);
    }
}

static void post_follow_ups(void *opaque)
{
    FollowUp *data = opaque;

    if (data->again) {
        qemu_bh_schedule(data->again);
    }
    for (unsigned int i = 0; i < data->posted; i++) {
        aio_bh_schedule_oneshot(ctx, follow_up_once, data);
    }
}

static void test_win32_follow_ups(void)
{
    FollowUp data = { .posted = 20 };
    BHTestData regular = { 0 };

    regular.bh = data.again = aio_bh_new(ctx, bh_test_cb, &regular);
    aio_bh_schedule_oneshot(ctx, post_follow_ups, &data);
    g_assert_true(g_main_context_iteration(NULL, false));
    g_assert_cmpuint(data.count, ==, 8);
    g_assert_cmpint(regular.n, ==, 0);
    g_assert_true(g_main_context_iteration(NULL, false));
    g_assert_cmpuint(data.count, ==, data.posted);
    g_assert_cmpint(regular.n, ==, 1);
    qemu_bh_delete(regular.bh);
    aio_poll(ctx, false);
}

static void test_win32_nested_follow_ups(void)
{
    FollowUp data = { .posted = 4, .nested = true };

    aio_bh_schedule_oneshot(ctx, post_follow_ups, &data);
    g_assert_true(g_main_context_iteration(NULL, false));
    g_assert_cmpuint(data.count, ==, data.posted);
}

/* A one-shot cannot jump over an already queued reusable bottom half. */
static void post_after_once(void *opaque)
{
    FollowUp *data = opaque;

    aio_bh_schedule_oneshot(ctx, follow_up_once, data);
    qemu_bh_schedule(data->again);
}

static void test_win32_follow_up_order(void)
{
    BHTestData regular = { 0 };
    FollowUp data = { 0 };

    regular.bh = data.again = aio_bh_new(ctx, bh_test_cb, &regular);
    aio_bh_schedule_oneshot(ctx, post_after_once, &data);
    g_assert_true(g_main_context_iteration(NULL, false));
    g_assert_cmpuint(data.count, ==, 0);
    g_assert_cmpint(regular.n, ==, 0);
    g_assert_true(g_main_context_iteration(NULL, false));
    g_assert_cmpuint(data.count, ==, 1);
    g_assert_cmpint(regular.n, ==, 1);
    qemu_bh_delete(regular.bh);
    aio_poll(ctx, false);
}
#endif

/* End of tests.  */

int main(int argc, char **argv)
{
    qemu_init_main_loop(&error_fatal);
    ctx = qemu_get_aio_context();

    while (g_main_context_iteration(NULL, false));

    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/aio/bh/schedule",             test_bh_schedule);
    g_test_add_func("/aio/bh/schedule10",           test_bh_schedule10);
    g_test_add_func("/aio/bh/cancel",               test_bh_cancel);
    g_test_add_func("/aio/bh/delete",               test_bh_delete);
    g_test_add_func("/aio/bh/callback-delete/one",  test_bh_delete_from_cb);
    g_test_add_func("/aio/bh/callback-delete/many", test_bh_delete_from_cb_many);
    g_test_add_func("/aio/bh/flush",                test_bh_flush);
    g_test_add_func("/aio/event/add-remove",        test_set_event_notifier);
    g_test_add_func("/aio/event/wait",              test_wait_event_notifier);
    g_test_add_func("/aio/event/wait/no-flush-cb",  test_wait_event_notifier_noflush);
    g_test_add_func("/aio/event/flush",             test_flush_event_notifier);
    g_test_add_func("/aio/timer/schedule",          test_timer_schedule);

    g_test_add_func("/aio/coroutine/queue-chaining", test_queue_chaining);
    g_test_add_func("/aio/coroutine/worker-thread-co-enter", test_worker_thread_co_enter);

    g_test_add_func("/aio-gsource/flush",                   test_source_flush);
    g_test_add_func("/aio-gsource/bh/schedule",             test_source_bh_schedule);
    g_test_add_func("/aio-gsource/bh/schedule10",           test_source_bh_schedule10);
    g_test_add_func("/aio-gsource/bh/cancel",               test_source_bh_cancel);
    g_test_add_func("/aio-gsource/bh/delete",               test_source_bh_delete);
    g_test_add_func("/aio-gsource/bh/callback-delete/one",  test_source_bh_delete_from_cb);
    g_test_add_func("/aio-gsource/bh/callback-delete/many", test_source_bh_delete_from_cb_many);
    g_test_add_func("/aio-gsource/bh/flush",                test_source_bh_flush);
    g_test_add_func("/aio-gsource/event/add-remove",        test_source_set_event_notifier);
    g_test_add_func("/aio-gsource/event/wait",              test_source_wait_event_notifier);
    g_test_add_func("/aio-gsource/event/wait/no-flush-cb",  test_source_wait_event_notifier_noflush);
    g_test_add_func("/aio-gsource/event/flush",             test_source_flush_event_notifier);
    g_test_add_func("/aio-gsource/timer/schedule",          test_source_timer_schedule);
    g_test_add_data_func("/aio-gsource/nested-wait/timer", ctx,
                         test_source_nested_wait);
    g_test_add_data_func("/aio-gsource/nested-wait/bh", NULL,
                         test_source_nested_wait);
#ifdef _WIN32
    g_test_add_func("/aio/win32/read-nested", test_nested_block_reads);
    g_test_add_func("/aio/win32/write-cached", test_cached_writes);
    g_test_add_func("/aio-gsource/win32/read", test_glib_block_reads);
    g_test_add_func("/aio-gsource/win32/oneshot-limit",
                    test_win32_follow_ups);
    g_test_add_func("/aio-gsource/win32/oneshot-nested",
                    test_win32_nested_follow_ups);
    g_test_add_func("/aio-gsource/win32/oneshot-order",
                    test_win32_follow_up_order);
#endif
    return g_test_run();
}
