#include <assert.h>
#include <stdlib.h>
#include <windows.h>

#include <stdint.h>
static uint64_t test_clock(void);
#define PG_CLOCK test_clock
#define PG_DRAW_LIMIT 2
#define PG_SUBMIT_LIMIT 3
#define PG_BOUNDARY_LIMIT 6
#define PAIRED_GUEST_PROBE_IMPLEMENTATION
#include "paired_guest_probe.h"

static uint64_t test_clock(void) {
    static uint64_t ns = 100;
    return ns += 20;
}

static DWORD WINAPI record_worker(LPVOID arg) {
    const uint32_t draw = *(uint32_t *)arg;
    assert(pg_current_draw() == 0);
    assert(!pg_capture_submit(10));
    const uint32_t previous = pg_enter(draw, PG_WORKER);
    pg_stop(pg_start(), PG_DRAW_STATE);
    pg_retry();
    pg_issue(2);
    pg_boundary(PG_PASS_BEGIN, 0);
    const uint32_t worker = pg_context_only(draw, PG_NAMED_WORKER);
    pg_issue(1);
    pg_leave(worker);
    pg_issue(3);
    pg_draw_tags(33, 55);
    pg_binding(PG_BIND_LIVE_RESOLVE, 1235);
    pg_leave(previous);
    return 0;
}

int main(int argc, char **argv) {
    const int mode = argc > 1 ? atoi(argv[1]) : 0;
    const uint32_t shape[] = {3, 12, 1};
    pg_submit_begin(10, 111, 10000000);
    if (mode == 2) {
        assert(!pg_capture_submit(10));
        pg_submit_end(10);
        pg_flush_due(13500000);
        _Exit(0);
    }
    assert(pg_capture_submit(10));
    pg_original_op(10, "bind");
    pg_original_op(10, "draw-indexed");
    uint32_t first = pg_draw(10, PG_DRAW_INDEXED, shape, 3, 33, 44);
    assert(first == 1);
    uint32_t previous = pg_context_only(first, PG_OWNER);
    pg_draw_group(PG_ORDINARY_GROUP);
    pg_binding(PG_BIND_MEMO_ATTEMPT, 1234);
    pg_binding(PG_BIND_PREP_RESOLVE, 1234);
    pg_stop(pg_start(), PG_DECLARE);
    pg_leave(previous);
    HANDLE worker = CreateThread(NULL, 0, record_worker, &first, 0, NULL);
    assert(worker && WaitForSingleObject(worker, 5000) == WAIT_OBJECT_0);
    assert(CloseHandle(worker));
    assert(pg_current_draw() == 0 && pg_capture_submit(10));
    pg_boundary_at(PG_HOST_SUBMIT, 10, 741);
    pg_submit_end(10);

    pg_submit_begin(11, 120, 10120000);
    assert(!pg_capture_submit(11));
    assert(!pg_draw(11, PG_DRAW_INDEXED, shape, 3, 33, 44));
    pg_boundary_at(PG_HOST_SUBMIT_RETURN, 10, 913);
    pg_submit_end(11);

    pg_submit_begin(12, 130, 10250000);
    pg_original_op(12, "draw-indexed");
    assert(pg_draw(12, PG_DRAW_INDEXED, shape, 3, 33, 44) == 2);
    if (mode == 1)
        assert(!pg_draw(12, PG_DRAW_INDEXED, shape, 3, 33, 44));
    pg_stop(pg_start(), PG_WORKER_JOIN);
    pg_submit_end(12);

    pg_flush_due(13499999);
    pg_flush_due(13500000);
    pg_flush_due(15000000);
    pg_boundary_at(PG_HOST_SUBMIT_RETURN, 10, 999);
    _Exit(0);
}
