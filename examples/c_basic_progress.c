#include "pvu/pvu.h"

#include <stdio.h>
#include <time.h>

static void on_progress_event(const pvu_event_t *ev, void *user_data)
{
    (void)user_data;
    if (!ev || !ev->snapshot) {
        return;
    }

    const pvu_item_snapshot_t *agg = &ev->snapshot->aggregate;
    char bytes_buf[48];
    char rate_buf[48];
    char eta_buf[48];

    pvu_format_bytes((double)agg->current, agg->unit, bytes_buf, sizeof(bytes_buf));
    pvu_format_rate(agg->avg_rate, agg->unit, rate_buf, sizeof(rate_buf));
    pvu_format_eta(agg->eta_sec, agg->eta_valid, eta_buf, sizeof(eta_buf));

    printf("[event=%d] %s: %.1f%% (%s) | avg=%s | eta=%s\n",
           (int)ev->type,
           agg->label ? agg->label : "",
           agg->size_known ? agg->percentage : 0.0,
           bytes_buf,
           rate_buf,
           eta_buf);
}

int main(void)
{
    pvu_session_config_t scfg;
    pvu_session_config_init(&scfg);
    scfg.session_name     = "DemoCopy";
    scfg.emit_interval_ms = 50u;

    pvu_session_t session = NULL;
    if (pvu_session_create(&scfg, &session) != PVU_OK) {
        fprintf(stderr, "Failed to create session\n");
        return 1;
    }

    uint64_t lid = 0;
    (void)pvu_session_add_listener(session, on_progress_event, NULL, &lid);

    pvu_item_config_t icfg;
    pvu_item_config_init(&icfg);
    icfg.label      = "archive.tar";
    icfg.total      = 10u * 1024u * 1024u;
    icfg.size_known = true;

    pvu_item_t item = NULL;
    if (pvu_session_add_item(session, &icfg, &item) != PVU_OK) {
        pvu_session_destroy(session);
        return 1;
    }

    struct timespec ts = {0, 20000000L}; /* 20 ms */
    for (int i = 0; i < 10; ++i) {
        (void)pvu_item_advance(item, 1024u * 1024u);
        nanosleep(&ts, NULL);
    }

    (void)pvu_item_finish(item);
    (void)pvu_session_finish(session);
    pvu_session_destroy(session);
    return 0;
}
