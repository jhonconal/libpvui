#include "pvu/pvu.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct event_counts_s {
    int started;
    int paused;
    int resumed;
    int finished;
} event_counts_t;

static void sleep_ms(long ms)
{
    struct timespec ts;
    ts.tv_sec  = ms / 1000L;
    ts.tv_nsec = (ms % 1000L) * 1000000L;
    nanosleep(&ts, NULL);
}

static void on_ev(const pvu_event_t *ev, void *ctx)
{
    event_counts_t *c = (event_counts_t *)ctx;
    switch (ev->type) {
    case PVU_EVENT_STARTED:  c->started++; break;
    case PVU_EVENT_PAUSED:   c->paused++; break;
    case PVU_EVENT_RESUMED:  c->resumed++; break;
    case PVU_EVENT_FINISHED: c->finished++; break;
    default: break;
    }
}

int main(void)
{
    pvu_session_config_t cfg;
    pvu_session_config_init(&cfg);
    cfg.session_name     = "PauseTest";
    cfg.emit_interval_ms = 20u;

    pvu_session_t session = NULL;
    assert(pvu_session_create(&cfg, &session) == PVU_OK);

    event_counts_t counts = {0, 0, 0, 0};
    uint64_t lid = 0;
    assert(pvu_session_add_listener(session, on_ev, &counts, &lid) == PVU_OK);

    pvu_item_config_t icfg;
    pvu_item_config_init(&icfg);
    icfg.label      = "file.bin";
    icfg.total      = 10000u;
    icfg.size_known = true;

    pvu_item_t item = NULL;
    assert(pvu_session_add_item(session, &icfg, &item) == PVU_OK);

    /* Phase 1: run ~150ms */
    for (int i = 0; i < 5; ++i) {
        assert(pvu_item_advance(item, 1000u) == PVU_OK);
        sleep_ms(30);
    }

    /* Phase 2: pause ~350ms */
    assert(pvu_session_pause(session) == PVU_OK);
    assert(pvu_session_is_paused(session) == true);
    sleep_ms(350);

    /* Phase 3: resume and run ~150ms */
    assert(pvu_session_resume(session) == PVU_OK);
    assert(pvu_session_is_paused(session) == false);
    for (int i = 0; i < 5; ++i) {
        assert(pvu_item_advance(item, 1000u) == PVU_OK);
        sleep_ms(30);
    }

    assert(pvu_item_finish(item) == PVU_OK);
    assert(pvu_session_finish(session) == PVU_OK);

    /* Zero-heap-allocation item snapshot verification */
    pvu_item_snapshot_t isnap;
    char str_buf[256];
    assert(pvu_item_read_snapshot(item, &isnap, str_buf, sizeof(str_buf)) == PVU_OK);
    assert(isnap.current == 10000u);
    assert(strcmp(isnap.label, "file.bin") == 0);

    /* Full session snapshot verification */
    pvu_snapshot_t *snap = NULL;
    assert(pvu_session_take_snapshot(session, &snap) == PVU_OK);
    assert(snap->aggregate.current == 10000u);
    assert(snap->aggregate.percentage == 100.0);
    assert(snap->aggregate.paused_sec >= 0.28);
    assert(snap->aggregate.elapsed_sec >= 0.20);
    assert(snap->aggregate.elapsed_sec < 0.55); /* Must exclude the 350ms pause */

    /* Effective rate should be ~ 10000 / 0.30s ~= 33333, not dragged down below 20000 */
    assert(snap->aggregate.avg_rate > 18000.0);

    assert(counts.started == 1);
    assert(counts.paused == 1);
    assert(counts.resumed == 1);
    assert(counts.finished == 1);

    pvu_snapshot_free(snap);
    pvu_session_destroy(session);
    printf("test_pause_resume: ALL PASSED\n");
    return 0;
}
