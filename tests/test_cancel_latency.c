#include "pvu/pvu.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static int64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

typedef struct cancel_ctx_s {
    pvu_session_t session;
    int64_t       cancel_time_ms;
} cancel_ctx_t;

static void *cancel_trigger_thread(void *arg)
{
    cancel_ctx_t *ctx = (cancel_ctx_t *)arg;
    struct timespec ts = {0, 40000000L}; /* 40ms */
    nanosleep(&ts, NULL);
    ctx->cancel_time_ms = monotonic_ms();
    assert(pvu_session_cancel(ctx->session) == PVU_OK);
    return NULL;
}

int main(void)
{
    int pfd[2];
    assert(pipe(pfd) == 0);

    pvu_session_t session = NULL;
    assert(pvu_session_create(NULL, &session) == PVU_OK);

    cancel_ctx_t ctx = {session, 0};
    pthread_t thr;
    assert(pthread_create(&thr, NULL, cancel_trigger_thread, &ctx) == 0);

    pvu_transfer_config_t cfg;
    pvu_transfer_config_init(&cfg);
    cfg.input_fd       = pfd[0];
    cfg.discard_output = true;
    cfg.label          = "blocked_pipe";

    /* Blocking read on empty pipe (write end pfd[1] stays open) must abort quickly on cancel */
    pvu_status_t st = pvu_transfer_run(session, &cfg);
    int64_t end_ms  = monotonic_ms();

    pthread_join(thr, NULL);

    assert(st == PVU_ERR_CANCELLED);
    int64_t latency = end_ms - ctx.cancel_time_ms;
    assert(latency >= 0 && latency < 100);

    pvu_snapshot_t *snap = NULL;
    assert(pvu_session_take_snapshot(session, &snap) == PVU_OK);
    assert(snap->session_state == PVU_STATE_CANCELLED);
    assert(snap->cancel_requested == true);

    pvu_snapshot_free(snap);
    pvu_session_destroy(session);
    close(pfd[0]);
    close(pfd[1]);

    printf("test_cancel_latency: ALL PASSED (cancel_latency=%lld ms)\n", (long long)latency);
    return 0;
}
