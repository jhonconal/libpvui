#include "internal.h"

#include <errno.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------
 * String & Snapshot Allocation Helpers
 * ------------------------------------------------------------------------- */

static char *pvu_strdup_local(const char *s)
{
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s);
    char *copy = malloc(len + 1u);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, s, len + 1u);
    return copy;
}

static size_t pvu_align16(size_t n)
{
    return (n + 15u) & ~(size_t)15u;
}

static double pvu_welford_stddev(const pvu_calc_t *calc)
{
    if (!calc || calc->measurements_taken < 2u) {
        return 0.0;
    }
    double var = calc->welford_m2 / (double)calc->measurements_taken;
    return (var > 0.0) ? sqrt(var) : 0.0;
}

static uint64_t pvu_item_effective_current(const struct pvu_item_s *item)
{
    if (!item) {
        return 0;
    }
    if (item->reported_current > item->buffered_unconsumed) {
        return item->reported_current - item->buffered_unconsumed;
    }
    return 0;
}

static int64_t pvu_session_effective_elapsed_ns_locked(const struct pvu_session_s *s, int64_t now_ns)
{
    if (!s || !s->started) {
        return 0;
    }
    int64_t ref_ns = (s->end_ns > 0) ? s->end_ns : now_ns;
    int64_t gross  = (ref_ns > s->start_ns) ? (ref_ns - s->start_ns) : 0;
    int64_t active_pause = 0;
    if (s->state == PVU_STATE_PAUSED && s->pause_started_ns > 0 && ref_ns > s->pause_started_ns) {
        active_pause = ref_ns - s->pause_started_ns;
    }
    int64_t paused_total = s->paused_accumulated_ns + active_pause;
    return (gross > paused_total) ? (gross - paused_total) : 0;
}

static int64_t pvu_item_effective_elapsed_ns_locked(const struct pvu_session_s *s,
                                                    const struct pvu_item_s *item,
                                                    int64_t now_ns)
{
    if (!item || !item->started) {
        return 0;
    }
    int64_t ref_ns = (item->end_ns > 0) ? item->end_ns : now_ns;
    int64_t gross  = (ref_ns > item->start_ns) ? (ref_ns - item->start_ns) : 0;
    int64_t active_pause = 0;
    if (s && s->state == PVU_STATE_PAUSED && s->pause_started_ns > 0 && item->end_ns == 0) {
        int64_t pstart = (item->start_ns > s->pause_started_ns) ? item->start_ns : s->pause_started_ns;
        if (ref_ns > pstart) {
            active_pause = ref_ns - pstart;
        }
    }
    int64_t paused_total = item->paused_accumulated_ns + active_pause;
    return (gross > paused_total) ? (gross - paused_total) : 0;
}

static void pvu_fill_item_snapshot_from_calc(pvu_item_snapshot_t *dst,
                                             const struct pvu_item_s *item,
                                             const pvu_calc_t *calc,
                                             double elapsed_sec,
                                             double paused_sec)
{
    memset(dst, 0, sizeof(*dst));
    dst->struct_size         = (uint32_t)sizeof(pvu_item_snapshot_t);
    dst->item_id             = item->item_id;
    dst->state               = item->state;
    dst->unit                = item->unit;
    dst->current             = pvu_item_effective_current(item);
    dst->total               = item->size_known ? item->total : 0u;
    dst->initial_offset      = item->initial_offset;
    dst->buffered_unconsumed = item->buffered_unconsumed;
    dst->size_known          = item->size_known;
    dst->percentage          = calc->percentage;
    dst->elapsed_sec         = elapsed_sec;
    dst->paused_sec          = paused_sec;
    dst->eta_sec             = calc->eta_sec;
    dst->fin_timestamp_ms    = calc->fin_timestamp_ms;
    dst->eta_valid           = calc->eta_valid;
    dst->rate                = calc->rate;
    dst->avg_rate            = calc->avg_rate;
    dst->rate_min            = calc->rate_min;
    dst->rate_max            = calc->rate_max;
    dst->rate_stddev         = pvu_welford_stddev(calc);
    dst->measurements_taken  = calc->measurements_taken;
    dst->buffer_fill_ratio   = item->buffer_fill_ratio;
    dst->in_out_ratio        = item->in_out_ratio;
    dst->os_pid              = item->os_pid;
    dst->os_fd               = item->os_fd;
    dst->closed              = item->closed;
    dst->error_code          = item->error_code;
    dst->os_errno            = item->os_errno;
}

static size_t pvu_str_alloc_size(const char *s)
{
    return s ? (strlen(s) + 1u) : 0u;
}

static const char *pvu_arena_copy(char **cursor, const char *s, const char *fallback)
{
    const char *src = s ? s : fallback;
    if (!src) {
        return NULL;
    }
    size_t len = strlen(src);
    char *dst  = *cursor;
    memcpy(dst, src, len + 1u);
    *cursor += len + 1u;
    return dst;
}

static pvu_snapshot_t *pvu_build_snapshot_locked(struct pvu_session_s *s,
                                                   int64_t now_ns,
                                                   int64_t wall_ms,
                                                   bool is_final)
{
    /* 1. Compute updated calcs for all items and aggregate */
    uint64_t agg_current      = 0;
    uint64_t agg_total        = 0;
    uint64_t agg_init_offset  = 0;
    uint64_t agg_buffered     = 0;
    bool     agg_size_known   = (s->item_count > 0);
    pvu_unit_t agg_unit       = s->cfg.default_unit;
    bool     first_unit_set   = false;
    bool     same_unit        = true;

    for (size_t i = 0; i < s->item_count; ++i) {
        struct pvu_item_s *it = s->items[i];
        int64_t it_elapsed_ns = pvu_item_effective_elapsed_ns_locked(s, it, now_ns);
        double  it_elapsed_s  = (double)it_elapsed_ns / 1e9;
        uint64_t eff_cur      = pvu_item_effective_current(it);

        bool it_final = is_final || (it->state == PVU_STATE_COMPLETED) ||
                        (it->state == PVU_STATE_CANCELLED) || (it->state == PVU_STATE_FAILED);

        pvu_calc_update(&it->calc,
                        eff_cur,
                        it->total,
                        it->initial_offset,
                        it->size_known,
                        it_elapsed_s,
                        s->cfg.debounce_interval_sec,
                        wall_ms,
                        it_final);

        agg_current     += eff_cur;
        agg_init_offset += it->initial_offset;
        agg_buffered    += it->buffered_unconsumed;
        if (!it->size_known) {
            agg_size_known = false;
        } else {
            agg_total += it->total;
        }

        if (!first_unit_set) {
            agg_unit       = it->unit;
            first_unit_set = true;
        } else if (agg_unit != it->unit) {
            same_unit = false;
        }
    }

    if (!same_unit) {
        agg_unit = s->cfg.default_unit;
    }

    int64_t sess_elapsed_ns = pvu_session_effective_elapsed_ns_locked(s, now_ns);
    double  sess_elapsed_s  = (double)sess_elapsed_ns / 1e9;
    int64_t active_pause_ns = 0;
    if (s->state == PVU_STATE_PAUSED && s->pause_started_ns > 0 && now_ns > s->pause_started_ns) {
        active_pause_ns = now_ns - s->pause_started_ns;
    }
    double sess_paused_s = (double)(s->paused_accumulated_ns + active_pause_ns) / 1e9;

    pvu_calc_update(&s->agg_calc,
                    agg_current,
                    agg_size_known ? agg_total : 0u,
                    agg_init_offset,
                    agg_size_known,
                    sess_elapsed_s,
                    s->cfg.debounce_interval_sec,
                    wall_ms,
                    is_final);

    /* 2. Calculate total arena size for single-block snapshot allocation */
    const char *agg_label = s->session_name ? s->session_name : "Session";
    size_t items_off      = pvu_align16(sizeof(pvu_snapshot_t));
    size_t items_bytes    = s->item_count * sizeof(pvu_item_snapshot_t);
    size_t str_bytes      = pvu_str_alloc_size(agg_label);

    for (size_t i = 0; i < s->item_count; ++i) {
        const struct pvu_item_s *it = s->items[i];
        str_bytes += pvu_str_alloc_size(it->label ? it->label : "");
        str_bytes += pvu_str_alloc_size(it->resource_path);
        str_bytes += pvu_str_alloc_size(it->unit_label);
        str_bytes += pvu_str_alloc_size(it->error_message);
    }

    size_t total_alloc = items_off + items_bytes + str_bytes;
    char *block = calloc(1u, total_alloc);
    if (!block) {
        return NULL;
    }

    pvu_snapshot_t *snap      = (pvu_snapshot_t *)block;
    pvu_item_snapshot_t *arr  = (s->item_count > 0) ? (pvu_item_snapshot_t *)(block + items_off) : NULL;
    char *str_cursor          = block + items_off + items_bytes;

    s->sequence_no += 1u;

    snap->struct_size      = (uint32_t)sizeof(pvu_snapshot_t);
    snap->abi_version      = PVU_ABI_VERSION;
    snap->sequence_no      = s->sequence_no;
    snap->timestamp_ns     = now_ns;
    snap->wall_time_ms     = wall_ms;
    snap->session_state    = s->state;
    snap->is_final         = is_final;
    snap->cancel_requested = atomic_load_explicit(&s->cancel_requested, memory_order_relaxed);
    snap->rate_limit       = s->rate_limit;
    snap->item_count       = s->item_count;
    snap->items            = arr;

    /* Populate aggregate item snapshot */
    pvu_item_snapshot_t *agg = &snap->aggregate;
    agg->struct_size         = (uint32_t)sizeof(pvu_item_snapshot_t);
    agg->item_id             = 0u;
    agg->label               = pvu_arena_copy(&str_cursor, agg_label, "Session");
    agg->resource_path       = NULL;
    agg->unit_label          = NULL;
    agg->state               = s->state;
    agg->unit                = agg_unit;
    agg->current             = agg_current;
    agg->total               = agg_size_known ? agg_total : 0u;
    agg->initial_offset      = agg_init_offset;
    agg->buffered_unconsumed = agg_buffered;
    agg->size_known          = agg_size_known;
    agg->percentage          = s->agg_calc.percentage;
    agg->elapsed_sec         = sess_elapsed_s;
    agg->paused_sec          = sess_paused_s;
    agg->eta_sec             = s->agg_calc.eta_sec;
    agg->fin_timestamp_ms    = s->agg_calc.fin_timestamp_ms;
    agg->eta_valid           = s->agg_calc.eta_valid;
    agg->rate                = s->agg_calc.rate;
    agg->avg_rate            = s->agg_calc.avg_rate;
    agg->rate_min            = s->agg_calc.rate_min;
    agg->rate_max            = s->agg_calc.rate_max;
    agg->rate_stddev         = pvu_welford_stddev(&s->agg_calc);
    agg->measurements_taken  = s->agg_calc.measurements_taken;
    agg->buffer_fill_ratio   = -1.0;
    agg->in_out_ratio        = -1.0;
    agg->os_pid              = -1;
    agg->os_fd               = -1;
    agg->closed              = false;
    agg->error_code          = PVU_OK;
    agg->os_errno            = 0;
    agg->error_message       = NULL;

    /* Populate individual item snapshots */
    for (size_t i = 0; i < s->item_count; ++i) {
        const struct pvu_item_s *it = s->items[i];
        int64_t it_elapsed_ns = pvu_item_effective_elapsed_ns_locked(s, it, now_ns);
        double  it_elapsed_s  = (double)it_elapsed_ns / 1e9;
        int64_t it_pause_ns   = it->paused_accumulated_ns;
        if (s->state == PVU_STATE_PAUSED && s->pause_started_ns > 0 && it->end_ns == 0) {
            int64_t pstart = (it->start_ns > s->pause_started_ns) ? it->start_ns : s->pause_started_ns;
            if (now_ns > pstart) {
                it_pause_ns += (now_ns - pstart);
            }
        }
        double it_paused_s = (double)it_pause_ns / 1e9;

        pvu_fill_item_snapshot_from_calc(&arr[i], it, &it->calc, it_elapsed_s, it_paused_s);
        arr[i].label         = pvu_arena_copy(&str_cursor, it->label, "");
        arr[i].resource_path = pvu_arena_copy(&str_cursor, it->resource_path, NULL);
        arr[i].unit_label    = pvu_arena_copy(&str_cursor, it->unit_label, NULL);
        arr[i].error_message = pvu_arena_copy(&str_cursor, it->error_message, NULL);
    }

    return snap;
}

typedef struct pvu_dispatch_entry_s {
    pvu_listener_t *node;
    pvu_event_cb    cb;
    void           *user_data;
} pvu_dispatch_entry_t;

static void pvu_unlink_listener_locked(struct pvu_session_s *s, pvu_listener_t *target)
{
    pvu_listener_t **pp = &s->listeners;
    while (*pp) {
        if (*pp == target) {
            *pp = target->next;
            break;
        }
        pp = &((*pp)->next);
    }
    target->next = NULL;
}

static void pvu_destroy_listener_unlocked(pvu_listener_t *target)
{
    if (!target) {
        return;
    }
    if (target->cleanup) {
        target->cleanup(target->user_data);
    }
    free(target);
}

/* Must be called with s->mutex HELD; returns with s->mutex HELD */
static void pvu_dispatch_event_locked(struct pvu_session_s *s,
                                      pvu_event_type_t type,
                                      uint64_t affected_item_id,
                                      int64_t now_ns,
                                      bool is_final)
{
    if (s->destroying) {
        return;
    }

    size_t count = 0;
    for (pvu_listener_t *l = s->listeners; l; l = l->next) {
        if (l->active && l->callback) {
            count++;
        }
    }
    if (count == 0) {
        return;
    }

    pvu_dispatch_entry_t stack_buf[8];
    pvu_dispatch_entry_t *entries = stack_buf;
    if (count > 8u) {
        entries = malloc(count * sizeof(*entries));
        if (!entries) {
            return;
        }
    }

    int64_t wall_ms      = pvu_clock_wall_ms();
    pvu_snapshot_t *snap = pvu_build_snapshot_locked(s, now_ns, wall_ms, is_final);
    if (!snap) {
        if (entries != stack_buf) {
            free(entries);
        }
        return;
    }

    size_t idx = 0;
    pthread_t self = pthread_self();
    for (pvu_listener_t *l = s->listeners; l && idx < count; l = l->next) {
        if (l->active && l->callback) {
            l->in_flight++;
            l->last_thread    = self;
            entries[idx].node = l;
            entries[idx].cb   = l->callback;
            entries[idx].user_data = l->user_data;
            idx++;
        }
    }

    s->in_flight_callbacks++;
    s->last_emit_ns = now_ns;

    pthread_mutex_unlock(&s->mutex);

    pvu_event_t ev;
    ev.struct_size      = (uint32_t)sizeof(pvu_event_t);
    ev.type             = type;
    ev.affected_item_id = affected_item_id;
    ev.snapshot         = snap;

    for (size_t i = 0; i < idx; ++i) {
        entries[i].cb(&ev, entries[i].user_data);
    }

    pvu_snapshot_free(snap);

    pthread_mutex_lock(&s->mutex);

    pvu_listener_t *cleanup_stack[8];
    pvu_listener_t **to_cleanup = cleanup_stack;
    size_t cleanup_count        = 0;
    if (idx > 8u) {
        to_cleanup = malloc(idx * sizeof(*to_cleanup));
    }

    for (size_t i = 0; i < idx; ++i) {
        pvu_listener_t *l = entries[i].node;
        if (l->in_flight > 0) {
            l->in_flight--;
        }
        if (!l->active && l->in_flight == 0) {
            pvu_unlink_listener_locked(s, l);
            if (to_cleanup) {
                to_cleanup[cleanup_count++] = l;
            }
        }
    }

    if (cleanup_count > 0u) {
        /* Keep in_flight_callbacks > 0 while unlocked so session cannot be destroyed underneath */
        pthread_mutex_unlock(&s->mutex);
        for (size_t i = 0; i < cleanup_count; ++i) {
            pvu_destroy_listener_unlocked(to_cleanup[i]);
        }
        pthread_mutex_lock(&s->mutex);
    }

    if (to_cleanup && to_cleanup != cleanup_stack) {
        free(to_cleanup);
    }

    if (s->in_flight_callbacks > 0) {
        s->in_flight_callbacks--;
    }
    pthread_cond_broadcast(&s->cb_cond);

    if (entries != stack_buf) {
        free(entries);
    }
}

static void pvu_ensure_started_locked(struct pvu_session_s *s,
                                      struct pvu_item_s *item,
                                      int64_t now_ns,
                                      bool *just_started_session)
{
    if (just_started_session) {
        *just_started_session = false;
    }
    if (!s->started) {
        s->started   = true;
        s->start_ns  = now_ns;
        s->tb_last_ns = now_ns;
        if (s->state == PVU_STATE_IDLE) {
            s->state = PVU_STATE_RUNNING;
        }
        if (just_started_session) {
            *just_started_session = true;
        }
    }
    if (item && !item->started) {
        item->started  = true;
        item->start_ns = now_ns;
        if (item->state == PVU_STATE_IDLE) {
            item->state = PVU_STATE_RUNNING;
        }
    }
}

static void pvu_maybe_emit_progress_locked(struct pvu_session_s *s,
                                           uint64_t item_id,
                                           int64_t now_ns,
                                           bool just_started)
{
    if (just_started) {
        pvu_dispatch_event_locked(s, PVU_EVENT_STARTED, item_id, now_ns, false);
        return;
    }

    if (s->cfg.wait_for_first_advance && !s->first_advance_seen) {
        return;
    }

    int64_t elapsed_ns = pvu_session_effective_elapsed_ns_locked(s, now_ns);
    if (s->cfg.delay_start_ms > 0u && elapsed_ns < (int64_t)s->cfg.delay_start_ms * 1000000LL) {
        return;
    }

    int64_t interval_ns = (int64_t)s->cfg.emit_interval_ms * 1000000LL;
    if (s->last_emit_ns == 0 || (now_ns - s->last_emit_ns) >= interval_ns) {
        pvu_dispatch_event_locked(s, PVU_EVENT_PROGRESS, item_id, now_ns, false);
    }
}

/* -------------------------------------------------------------------------
 * 1. Version & Session Lifecycle
 * ------------------------------------------------------------------------- */

uint32_t pvu_abi_version(void)
{
    return PVU_ABI_VERSION;
}

const char *pvu_version_string(void)
{
    return PVU_VERSION_STRING;
}

void pvu_session_config_init(pvu_session_config_t *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size           = (uint32_t)sizeof(pvu_session_config_t);
    cfg->abi_version           = PVU_ABI_VERSION;
    cfg->session_name          = NULL;
    cfg->default_unit          = PVU_UNIT_BYTES;
    cfg->emit_interval_ms      = 100u;
    cfg->delay_start_ms        = 0u;
    cfg->avg_window_sec        = 10u;
    cfg->debounce_interval_sec = 0.01;
    cfg->initial_rate_limit    = 0.0;
    cfg->wait_for_first_advance = false;
}

pvu_status_t pvu_session_create(const pvu_session_config_t *cfg, pvu_session_t *out_session)
{
    if (!out_session) {
        return PVU_ERR_INVALID_ARG;
    }
    *out_session = NULL;

    pvu_session_config_t local_cfg;
    if (!cfg) {
        pvu_session_config_init(&local_cfg);
    } else {
        if (cfg->struct_size != sizeof(pvu_session_config_t)) {
            return PVU_ERR_ABI_MISMATCH;
        }
        if ((cfg->abi_version >> 16) != PVU_ABI_VERSION_MAJOR) {
            return PVU_ERR_ABI_MISMATCH;
        }
        local_cfg = *cfg;
    }

    if (local_cfg.avg_window_sec == 0u) {
        local_cfg.avg_window_sec = 10u;
    }
    if (local_cfg.debounce_interval_sec <= 0.0) {
        local_cfg.debounce_interval_sec = 0.01;
    }

    struct pvu_session_s *s = calloc(1u, sizeof(*s));
    if (!s) {
        return PVU_ERR_NO_MEMORY;
    }

    s->cfg = local_cfg;
    if (local_cfg.session_name) {
        s->session_name = pvu_strdup_local(local_cfg.session_name);
        if (!s->session_name) {
            free(s);
            return PVU_ERR_NO_MEMORY;
        }
    }

    if (pthread_mutex_init(&s->mutex, NULL) != 0) {
        free(s->session_name);
        free(s);
        return PVU_ERR_IO;
    }

    pthread_condattr_t cattr;
    bool cattr_ok = (pthread_condattr_init(&cattr) == 0);
#if defined(CLOCK_MONOTONIC)
    if (cattr_ok) {
        (void)pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    }
#endif
    if (pthread_cond_init(&s->state_cond, cattr_ok ? &cattr : NULL) != 0) {
        if (cattr_ok) pthread_condattr_destroy(&cattr);
        pthread_mutex_destroy(&s->mutex);
        free(s->session_name);
        free(s);
        return PVU_ERR_IO;
    }
    if (pthread_cond_init(&s->cb_cond, cattr_ok ? &cattr : NULL) != 0) {
        if (cattr_ok) pthread_condattr_destroy(&cattr);
        pthread_cond_destroy(&s->state_cond);
        pthread_mutex_destroy(&s->mutex);
        free(s->session_name);
        free(s);
        return PVU_ERR_IO;
    }
    if (cattr_ok) {
        pthread_condattr_destroy(&cattr);
    }

    if (pvu_wakeup_init(&s->wakeup) != PVU_OK) {
        pthread_cond_destroy(&s->cb_cond);
        pthread_cond_destroy(&s->state_cond);
        pthread_mutex_destroy(&s->mutex);
        free(s->session_name);
        free(s);
        return PVU_ERR_IO;
    }

    if (pvu_calc_init(&s->agg_calc, local_cfg.avg_window_sec) != PVU_OK) {
        pvu_wakeup_destroy(&s->wakeup);
        pthread_cond_destroy(&s->cb_cond);
        pthread_cond_destroy(&s->state_cond);
        pthread_mutex_destroy(&s->mutex);
        free(s->session_name);
        free(s);
        return PVU_ERR_NO_MEMORY;
    }

    s->state            = PVU_STATE_IDLE;
    s->rate_limit       = (local_cfg.initial_rate_limit > 0.0) ? local_cfg.initial_rate_limit : 0.0;
    s->next_item_id     = 1u;
    s->next_listener_id = 1u;
    atomic_init(&s->cancel_requested, false);
    atomic_init(&s->paused_flag, false);

    *out_session = s;
    return PVU_OK;
}

void pvu_session_destroy(pvu_session_t session)
{
    if (!session) {
        return;
    }

    pthread_mutex_lock(&session->mutex);
    session->destroying = true;
    pthread_cond_broadcast(&session->state_cond);
    /* Wait for any in-flight callbacks on other threads to complete */
    while (session->in_flight_callbacks > 0u) {
        pthread_cond_wait(&session->cb_cond, &session->mutex);
    }

    pvu_listener_t *l = session->listeners;
    session->listeners = NULL;
    pthread_mutex_unlock(&session->mutex);

    while (l) {
        pvu_listener_t *next = l->next;
        l->next = NULL;
        pvu_destroy_listener_unlocked(l);
        l = next;
    }

    pthread_mutex_lock(&session->mutex);
    for (size_t i = 0; i < session->item_count; ++i) {
        struct pvu_item_s *it = session->items[i];
        if (it) {
            pvu_calc_destroy(&it->calc);
            free(it->label);
            free(it->resource_path);
            free(it->unit_label);
            free(it->error_message);
            free(it);
        }
    }
    free(session->items);
    session->items      = NULL;
    session->item_count = 0;
    pthread_mutex_unlock(&session->mutex);

    pvu_calc_destroy(&session->agg_calc);
    pvu_wakeup_destroy(&session->wakeup);
    pthread_cond_destroy(&session->cb_cond);
    pthread_cond_destroy(&session->state_cond);
    pthread_mutex_destroy(&session->mutex);
    free(session->session_name);
    free(session);
}

/* -------------------------------------------------------------------------
 * 2. Item Management & Producer Reporting
 * ------------------------------------------------------------------------- */

void pvu_item_config_init(pvu_item_config_t *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size    = (uint32_t)sizeof(pvu_item_config_t);
    cfg->label          = NULL;
    cfg->resource_path  = NULL;
    cfg->unit           = PVU_UNIT_BYTES;
    cfg->unit_label     = NULL;
    cfg->total          = 0u;
    cfg->size_known     = false;
    cfg->initial_offset = 0u;
}

pvu_status_t pvu_session_add_item(pvu_session_t session,
                                  const pvu_item_config_t *cfg,
                                  pvu_item_t *out_item)
{
    if (!session || !out_item) {
        return PVU_ERR_INVALID_ARG;
    }
    *out_item = NULL;

    pvu_item_config_t local_cfg;
    if (!cfg) {
        pvu_item_config_init(&local_cfg);
        local_cfg.unit = session->cfg.default_unit;
    } else {
        if (cfg->struct_size != sizeof(pvu_item_config_t)) {
            return PVU_ERR_ABI_MISMATCH;
        }
        local_cfg = *cfg;
    }

    struct pvu_item_s *it = calloc(1u, sizeof(*it));
    if (!it) {
        return PVU_ERR_NO_MEMORY;
    }

    it->session           = session;
    it->label             = pvu_strdup_local(local_cfg.label ? local_cfg.label : "Item");
    it->resource_path     = pvu_strdup_local(local_cfg.resource_path);
    it->unit_label        = pvu_strdup_local(local_cfg.unit_label);
    it->state             = PVU_STATE_IDLE;
    it->unit              = local_cfg.unit;
    it->total             = local_cfg.size_known ? local_cfg.total : 0u;
    it->size_known        = local_cfg.size_known;
    it->initial_offset    = local_cfg.initial_offset;
    it->reported_current  = local_cfg.initial_offset;
    it->buffer_fill_ratio = -1.0;
    it->in_out_ratio      = -1.0;
    it->os_pid            = -1;
    it->os_fd             = -1;
    it->error_code        = PVU_OK;

    if (!it->label ||
        (local_cfg.resource_path && !it->resource_path) ||
        (local_cfg.unit_label && !it->unit_label)) {
        free(it->label);
        free(it->resource_path);
        free(it->unit_label);
        free(it);
        return PVU_ERR_NO_MEMORY;
    }

    if (pvu_calc_init(&it->calc, session->cfg.avg_window_sec) != PVU_OK) {
        free(it->label);
        free(it->resource_path);
        free(it->unit_label);
        free(it);
        return PVU_ERR_NO_MEMORY;
    }
    pvu_calc_reset(&it->calc, it->initial_offset);

    pthread_mutex_lock(&session->mutex);
    if (session->item_count == session->item_capacity) {
        size_t new_cap = (session->item_capacity == 0u) ? 4u : (session->item_capacity * 2u);
        struct pvu_item_s **new_arr = realloc(session->items, new_cap * sizeof(*new_arr));
        if (!new_arr) {
            pthread_mutex_unlock(&session->mutex);
            pvu_calc_destroy(&it->calc);
            free(it->label);
            free(it->resource_path);
            free(it->unit_label);
            free(it);
            return PVU_ERR_NO_MEMORY;
        }
        session->items         = new_arr;
        session->item_capacity = new_cap;
    }

    it->item_id = session->next_item_id++;
    session->items[session->item_count++] = it;

    int64_t now_ns = pvu_clock_monotonic_ns();
    if (session->state == PVU_STATE_PAUSED) {
        it->started = true;
        it->start_ns = now_ns;
        it->state = PVU_STATE_RUNNING;
    }
    pvu_dispatch_event_locked(session, PVU_EVENT_ITEM_ADDED, it->item_id, now_ns, false);

    pthread_mutex_unlock(&session->mutex);
    *out_item = it;
    return PVU_OK;
}

pvu_status_t pvu_session_remove_item(pvu_session_t session, pvu_item_t item)
{
    if (!session || !item || item->session != session) {
        return PVU_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&session->mutex);
    size_t found = session->item_count;
    for (size_t i = 0; i < session->item_count; ++i) {
        if (session->items[i] == item) {
            found = i;
            break;
        }
    }
    if (found == session->item_count) {
        pthread_mutex_unlock(&session->mutex);
        return PVU_ERR_NOT_FOUND;
    }

    for (size_t i = found; i + 1u < session->item_count; ++i) {
        session->items[i] = session->items[i + 1u];
    }
    session->item_count--;
    pthread_mutex_unlock(&session->mutex);

    pvu_calc_destroy(&item->calc);
    free(item->label);
    free(item->resource_path);
    free(item->unit_label);
    free(item->error_message);
    free(item);
    return PVU_OK;
}

pvu_status_t pvu_item_set_total(pvu_item_t item, uint64_t total, bool size_known)
{
    if (!item || !item->session) {
        return PVU_ERR_INVALID_ARG;
    }
    struct pvu_session_s *s = item->session;
    pthread_mutex_lock(&s->mutex);
    item->size_known = size_known;
    item->total      = size_known ? total : 0u;
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

pvu_status_t pvu_item_set_current(pvu_item_t item, uint64_t current)
{
    if (!item || !item->session) {
        return PVU_ERR_INVALID_ARG;
    }
    struct pvu_session_s *s = item->session;
    int64_t now_ns = pvu_clock_monotonic_ns();

    pthread_mutex_lock(&s->mutex);
    bool advanced = (current > item->reported_current);
    if (advanced) {
        s->first_advance_seen = true;
    }
    item->reported_current = current;

    bool just_started = false;
    if (!s->cfg.wait_for_first_advance || s->first_advance_seen) {
        pvu_ensure_started_locked(s, item, now_ns, &just_started);
        pvu_maybe_emit_progress_locked(s, item->item_id, now_ns, just_started);
    }
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

pvu_status_t pvu_item_advance(pvu_item_t item, uint64_t delta)
{
    if (!item || !item->session) {
        return PVU_ERR_INVALID_ARG;
    }
    struct pvu_session_s *s = item->session;
    int64_t now_ns = pvu_clock_monotonic_ns();

    pthread_mutex_lock(&s->mutex);
    if (delta > 0u) {
        s->first_advance_seen = true;
        if (UINT64_MAX - item->reported_current < delta) {
            item->reported_current = UINT64_MAX;
        } else {
            item->reported_current += delta;
        }
    }

    bool just_started = false;
    if (!s->cfg.wait_for_first_advance || s->first_advance_seen) {
        pvu_ensure_started_locked(s, item, now_ns, &just_started);
        pvu_maybe_emit_progress_locked(s, item->item_id, now_ns, just_started);
    }
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

pvu_status_t pvu_item_set_buffered(pvu_item_t item, uint64_t buffered_unconsumed)
{
    if (!item || !item->session) {
        return PVU_ERR_INVALID_ARG;
    }
    struct pvu_session_s *s = item->session;
    pthread_mutex_lock(&s->mutex);
    item->buffered_unconsumed = buffered_unconsumed;
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

pvu_status_t pvu_item_set_ratios(pvu_item_t item, double buffer_fill_ratio, double in_out_ratio)
{
    if (!item || !item->session) {
        return PVU_ERR_INVALID_ARG;
    }
    struct pvu_session_s *s = item->session;
    pthread_mutex_lock(&s->mutex);
    item->buffer_fill_ratio = buffer_fill_ratio;
    item->in_out_ratio      = in_out_ratio;
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

pvu_status_t pvu_item_set_label(pvu_item_t item, const char *label)
{
    if (!item || !item->session || !label) {
        return PVU_ERR_INVALID_ARG;
    }
    char *copy = pvu_strdup_local(label);
    if (!copy) {
        return PVU_ERR_NO_MEMORY;
    }
    struct pvu_session_s *s = item->session;
    pthread_mutex_lock(&s->mutex);
    free(item->label);
    item->label = copy;
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

pvu_status_t pvu_item_set_os_meta(pvu_item_t item, int64_t os_pid, int32_t os_fd, bool closed)
{
    if (!item || !item->session) {
        return PVU_ERR_INVALID_ARG;
    }
    struct pvu_session_s *s = item->session;
    pthread_mutex_lock(&s->mutex);
    item->os_pid = os_pid;
    item->os_fd  = os_fd;
    item->closed = closed;
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

pvu_status_t pvu_item_set_resource_path(pvu_item_t item, const char *path)
{
    if (!item || !item->session) {
        return PVU_ERR_INVALID_ARG;
    }
    char *copy = pvu_strdup_local(path);
    if (path && !copy) {
        return PVU_ERR_NO_MEMORY;
    }
    struct pvu_session_s *s = item->session;
    pthread_mutex_lock(&s->mutex);
    free(item->resource_path);
    item->resource_path = copy;
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

pvu_status_t pvu_item_finish(pvu_item_t item)
{
    if (!item || !item->session) {
        return PVU_ERR_INVALID_ARG;
    }
    struct pvu_session_s *s = item->session;
    int64_t now_ns = pvu_clock_monotonic_ns();

    pthread_mutex_lock(&s->mutex);
    pvu_ensure_started_locked(s, item, now_ns, NULL);
    if (item->state == PVU_STATE_RUNNING || item->state == PVU_STATE_PAUSED || item->state == PVU_STATE_IDLE) {
        item->state = atomic_load_explicit(&s->cancel_requested, memory_order_relaxed)
                          ? PVU_STATE_CANCELLED
                          : PVU_STATE_COMPLETED;
        item->end_ns = now_ns;
    }
    pvu_dispatch_event_locked(s, PVU_EVENT_ITEM_CLOSED, item->item_id, now_ns, false);
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

pvu_status_t pvu_item_fail(pvu_item_t item, pvu_status_t err, int32_t os_errno, const char *msg)
{
    if (!item || !item->session) {
        return PVU_ERR_INVALID_ARG;
    }
    char *msg_copy = pvu_strdup_local(msg);
    if (msg && !msg_copy) {
        return PVU_ERR_NO_MEMORY;
    }

    struct pvu_session_s *s = item->session;
    int64_t now_ns = pvu_clock_monotonic_ns();

    pthread_mutex_lock(&s->mutex);
    pvu_ensure_started_locked(s, item, now_ns, NULL);
    item->state      = PVU_STATE_FAILED;
    item->end_ns     = now_ns;
    item->error_code = (err == PVU_OK) ? PVU_ERR_IO : err;
    item->os_errno   = os_errno;
    free(item->error_message);
    item->error_message = msg_copy;

    pvu_dispatch_event_locked(s, PVU_EVENT_ERROR, item->item_id, now_ns, false);
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

pvu_status_t pvu_session_finish(pvu_session_t session)
{
    if (!session) {
        return PVU_ERR_INVALID_ARG;
    }
    int64_t now_ns = pvu_clock_monotonic_ns();

    pthread_mutex_lock(&session->mutex);
    if (!session->started) {
        session->started  = true;
        session->start_ns = now_ns;
    }
    if (session->state == PVU_STATE_PAUSED && session->pause_started_ns > 0 && now_ns > session->pause_started_ns) {
        session->paused_accumulated_ns += (now_ns - session->pause_started_ns);
        session->pause_started_ns = 0;
        atomic_store_explicit(&session->paused_flag, false, memory_order_release);
    }

    bool any_failed = false;
    bool cancelled  = atomic_load_explicit(&session->cancel_requested, memory_order_relaxed);
    for (size_t i = 0; i < session->item_count; ++i) {
        struct pvu_item_s *it = session->items[i];
        if (!it->started) {
            it->started  = true;
            it->start_ns = now_ns;
        }
        if (it->state == PVU_STATE_FAILED) {
            any_failed = true;
        } else if (it->state == PVU_STATE_IDLE || it->state == PVU_STATE_RUNNING || it->state == PVU_STATE_PAUSED) {
            it->state  = cancelled ? PVU_STATE_CANCELLED : PVU_STATE_COMPLETED;
            it->end_ns = now_ns;
        }
    }

    if (cancelled) {
        session->state = PVU_STATE_CANCELLED;
    } else if (any_failed) {
        session->state = PVU_STATE_FAILED;
    } else {
        session->state = PVU_STATE_COMPLETED;
    }
    session->end_ns = now_ns;
    pthread_cond_broadcast(&session->state_cond);

    if (!session->finished_emitted) {
        session->finished_emitted = true;
        pvu_dispatch_event_locked(session, PVU_EVENT_FINISHED, 0u, now_ns, true);
    }
    pthread_mutex_unlock(&session->mutex);
    return PVU_OK;
}

/* -------------------------------------------------------------------------
 * 3. Consumer UI Interface (Push & Pull)
 * ------------------------------------------------------------------------- */

pvu_status_t pvu_session_add_listener_ex(pvu_session_t session,
                                         pvu_event_cb callback,
                                         void *user_data,
                                         pvu_listener_cleanup_fn cleanup,
                                         uint64_t *out_listener_id)
{
    if (!session || !callback) {
        return PVU_ERR_INVALID_ARG;
    }

    pvu_listener_t *node = calloc(1u, sizeof(*node));
    if (!node) {
        return PVU_ERR_NO_MEMORY;
    }
    node->callback  = callback;
    node->user_data = user_data;
    node->cleanup   = cleanup;
    node->active    = true;

    pthread_mutex_lock(&session->mutex);
    node->id           = session->next_listener_id++;
    node->next         = session->listeners;
    session->listeners = node;
    uint64_t assigned  = node->id;
    pthread_mutex_unlock(&session->mutex);

    if (out_listener_id) {
        *out_listener_id = assigned;
    }
    return PVU_OK;
}

pvu_status_t pvu_session_add_listener(pvu_session_t session,
                                      pvu_event_cb callback,
                                      void *user_data,
                                      uint64_t *out_listener_id)
{
    return pvu_session_add_listener_ex(session, callback, user_data, NULL, out_listener_id);
}

pvu_status_t pvu_session_remove_listener(pvu_session_t session, uint64_t listener_id)
{
    if (!session || listener_id == 0u) {
        return PVU_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&session->mutex);
    if (session->destroying) {
        pthread_mutex_unlock(&session->mutex);
        return PVU_ERR_INVALID_STATE;
    }
    pvu_listener_t *found = NULL;
    for (pvu_listener_t *l = session->listeners; l; l = l->next) {
        if (l->id == listener_id) {
            found = l;
            break;
        }
    }
    if (!found) {
        pthread_mutex_unlock(&session->mutex);
        return PVU_ERR_NOT_FOUND;
    }

    found->active = false;
    pthread_t self = pthread_self();
    while (found->in_flight > 0u) {
        if (found->in_flight == 1u && pthread_equal(found->last_thread, self)) {
            /* Self-removal from inside callback: defer actual free to dispatch epilogue */
            pthread_mutex_unlock(&session->mutex);
            return PVU_OK;
        }
        pthread_cond_wait(&session->cb_cond, &session->mutex);
    }

    pvu_unlink_listener_locked(session, found);
    pthread_mutex_unlock(&session->mutex);

    pvu_destroy_listener_unlocked(found);
    return PVU_OK;
}

pvu_status_t pvu_session_take_snapshot(pvu_session_t session, pvu_snapshot_t **out_snap)
{
    if (!session || !out_snap) {
        return PVU_ERR_INVALID_ARG;
    }
    *out_snap = NULL;

    int64_t now_ns  = pvu_clock_monotonic_ns();
    int64_t wall_ms = pvu_clock_wall_ms();

    pthread_mutex_lock(&session->mutex);
    bool is_final = (session->state == PVU_STATE_COMPLETED ||
                     session->state == PVU_STATE_CANCELLED ||
                     session->state == PVU_STATE_FAILED);
    pvu_snapshot_t *snap = pvu_build_snapshot_locked(session, now_ns, wall_ms, is_final);
    pthread_mutex_unlock(&session->mutex);

    if (!snap) {
        return PVU_ERR_NO_MEMORY;
    }
    *out_snap = snap;
    return PVU_OK;
}

pvu_status_t pvu_snapshot_clone(const pvu_snapshot_t *src, pvu_snapshot_t **out_clone)
{
    if (!src || !out_clone) {
        return PVU_ERR_INVALID_ARG;
    }
    *out_clone = NULL;

    size_t items_off   = pvu_align16(sizeof(pvu_snapshot_t));
    size_t items_bytes = src->item_count * sizeof(pvu_item_snapshot_t);
    size_t str_bytes   = pvu_str_alloc_size(src->aggregate.label) +
                         pvu_str_alloc_size(src->aggregate.resource_path) +
                         pvu_str_alloc_size(src->aggregate.unit_label) +
                         pvu_str_alloc_size(src->aggregate.error_message);

    for (size_t i = 0; i < src->item_count; ++i) {
        str_bytes += pvu_str_alloc_size(src->items[i].label);
        str_bytes += pvu_str_alloc_size(src->items[i].resource_path);
        str_bytes += pvu_str_alloc_size(src->items[i].unit_label);
        str_bytes += pvu_str_alloc_size(src->items[i].error_message);
    }

    char *block = calloc(1u, items_off + items_bytes + str_bytes);
    if (!block) {
        return PVU_ERR_NO_MEMORY;
    }

    pvu_snapshot_t *dst     = (pvu_snapshot_t *)block;
    pvu_item_snapshot_t *arr = (src->item_count > 0) ? (pvu_item_snapshot_t *)(block + items_off) : NULL;
    char *str_cursor         = block + items_off + items_bytes;

    *dst       = *src;
    dst->items = arr;

    dst->aggregate.label         = pvu_arena_copy(&str_cursor, src->aggregate.label, NULL);
    dst->aggregate.resource_path = pvu_arena_copy(&str_cursor, src->aggregate.resource_path, NULL);
    dst->aggregate.unit_label    = pvu_arena_copy(&str_cursor, src->aggregate.unit_label, NULL);
    dst->aggregate.error_message = pvu_arena_copy(&str_cursor, src->aggregate.error_message, NULL);

    for (size_t i = 0; i < src->item_count; ++i) {
        arr[i]               = src->items[i];
        arr[i].label         = pvu_arena_copy(&str_cursor, src->items[i].label, NULL);
        arr[i].resource_path = pvu_arena_copy(&str_cursor, src->items[i].resource_path, NULL);
        arr[i].unit_label    = pvu_arena_copy(&str_cursor, src->items[i].unit_label, NULL);
        arr[i].error_message = pvu_arena_copy(&str_cursor, src->items[i].error_message, NULL);
    }

    *out_clone = dst;
    return PVU_OK;
}

void pvu_snapshot_free(pvu_snapshot_t *snap)
{
    free(snap);
}

static const char *pvu_buf_copy(char **cursor, size_t *rem, const char *s)
{
    if (!s || !cursor || !rem || *rem == 0u) {
        return NULL;
    }
    size_t len = strlen(s);
    if (len >= *rem) {
        len = *rem - 1u;
    }
    char *dst = *cursor;
    memcpy(dst, s, len);
    dst[len] = '\0';
    *cursor += len + 1u;
    *rem    -= len + 1u;
    return dst;
}

pvu_status_t pvu_item_read_snapshot(pvu_item_t item,
                                    pvu_item_snapshot_t *out_snap,
                                    char *string_buf,
                                    size_t string_buf_size)
{
    if (!item || !item->session || !out_snap) {
        return PVU_ERR_INVALID_ARG;
    }
    struct pvu_session_s *s = item->session;
    int64_t now_ns  = pvu_clock_monotonic_ns();
    int64_t wall_ms = pvu_clock_wall_ms();

    pthread_mutex_lock(&s->mutex);
    int64_t elapsed_ns = pvu_item_effective_elapsed_ns_locked(s, item, now_ns);
    double  elapsed_s  = (double)elapsed_ns / 1e9;
    int64_t pause_ns   = item->paused_accumulated_ns;
    if (s->state == PVU_STATE_PAUSED && s->pause_started_ns > 0 && item->end_ns == 0) {
        int64_t pstart = (item->start_ns > s->pause_started_ns) ? item->start_ns : s->pause_started_ns;
        if (now_ns > pstart) {
            pause_ns += (now_ns - pstart);
        }
    }
    double paused_s = (double)pause_ns / 1e9;

    bool is_final = (item->state == PVU_STATE_COMPLETED ||
                     item->state == PVU_STATE_CANCELLED ||
                     item->state == PVU_STATE_FAILED);
    pvu_calc_update(&item->calc,
                    pvu_item_effective_current(item),
                    item->total,
                    item->initial_offset,
                    item->size_known,
                    elapsed_s,
                    s->cfg.debounce_interval_sec,
                    wall_ms,
                    is_final);

    pvu_fill_item_snapshot_from_calc(out_snap, item, &item->calc, elapsed_s, paused_s);

    if (string_buf && string_buf_size > 0u) {
        char *cur  = string_buf;
        size_t rem = string_buf_size;
        out_snap->label         = pvu_buf_copy(&cur, &rem, item->label ? item->label : "");
        out_snap->resource_path = pvu_buf_copy(&cur, &rem, item->resource_path);
        out_snap->unit_label    = pvu_buf_copy(&cur, &rem, item->unit_label);
        out_snap->error_message = pvu_buf_copy(&cur, &rem, item->error_message);
    }
    pthread_mutex_unlock(&s->mutex);
    return PVU_OK;
}

/* -------------------------------------------------------------------------
 * 4. Bidirectional Control Interface
 * ------------------------------------------------------------------------- */

pvu_status_t pvu_session_pause(pvu_session_t session)
{
    if (!session) {
        return PVU_ERR_INVALID_ARG;
    }
    int64_t now_ns = pvu_clock_monotonic_ns();

    pthread_mutex_lock(&session->mutex);
    if (session->destroying ||
        session->state == PVU_STATE_COMPLETED ||
        session->state == PVU_STATE_CANCELLED ||
        session->state == PVU_STATE_FAILED) {
        pthread_mutex_unlock(&session->mutex);
        return PVU_ERR_INVALID_STATE;
    }
    if (session->state != PVU_STATE_PAUSED) {
        if (!session->started) {
            session->started  = true;
            session->start_ns = now_ns;
        }
        session->state            = PVU_STATE_PAUSED;
        session->pause_started_ns = now_ns;
        atomic_store_explicit(&session->paused_flag, true, memory_order_release);
        pvu_wakeup_signal(&session->wakeup);
        pthread_cond_broadcast(&session->state_cond);
        pvu_dispatch_event_locked(session, PVU_EVENT_PAUSED, 0u, now_ns, false);
    }
    pthread_mutex_unlock(&session->mutex);
    return PVU_OK;
}

pvu_status_t pvu_session_resume(pvu_session_t session)
{
    if (!session) {
        return PVU_ERR_INVALID_ARG;
    }
    int64_t now_ns = pvu_clock_monotonic_ns();

    pthread_mutex_lock(&session->mutex);
    if (session->destroying) {
        pthread_mutex_unlock(&session->mutex);
        return PVU_ERR_INVALID_STATE;
    }
    if (session->state == PVU_STATE_PAUSED) {
        int64_t pause_dur = 0;
        if (session->pause_started_ns > 0 && now_ns > session->pause_started_ns) {
            pause_dur = now_ns - session->pause_started_ns;
            session->paused_accumulated_ns += pause_dur;

            for (size_t i = 0; i < session->item_count; ++i) {
                struct pvu_item_s *it = session->items[i];
                if (it->started && it->end_ns == 0) {
                    int64_t pstart = (it->start_ns > session->pause_started_ns)
                                         ? it->start_ns
                                         : session->pause_started_ns;
                    if (now_ns > pstart) {
                        it->paused_accumulated_ns += (now_ns - pstart);
                    }
                }
            }
        }
        session->pause_started_ns = 0;
        session->tb_last_ns       = now_ns;
        session->state            = PVU_STATE_RUNNING;
        atomic_store_explicit(&session->paused_flag, false, memory_order_release);
        pvu_wakeup_signal(&session->wakeup);
        pthread_cond_broadcast(&session->state_cond);
        pvu_dispatch_event_locked(session, PVU_EVENT_RESUMED, 0u, now_ns, false);
    }
    pthread_mutex_unlock(&session->mutex);
    return PVU_OK;
}

pvu_status_t pvu_session_cancel(pvu_session_t session)
{
    if (!session) {
        return PVU_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&session->mutex);
    if (session->destroying) {
        pthread_mutex_unlock(&session->mutex);
        return PVU_ERR_INVALID_STATE;
    }
    atomic_store_explicit(&session->cancel_requested, true, memory_order_release);
    pvu_wakeup_signal(&session->wakeup);
    pthread_cond_broadcast(&session->state_cond);
    pthread_mutex_unlock(&session->mutex);
    return PVU_OK;
}

bool pvu_session_is_cancelled(pvu_session_t session)
{
    if (!session) {
        return false;
    }
    return atomic_load_explicit(&session->cancel_requested, memory_order_acquire);
}

bool pvu_session_is_paused(pvu_session_t session)
{
    if (!session) {
        return false;
    }
    return atomic_load_explicit(&session->paused_flag, memory_order_acquire);
}

pvu_status_t pvu_session_set_rate_limit(pvu_session_t session, double limit_per_sec)
{
    if (!session || limit_per_sec < 0.0 || !isfinite(limit_per_sec)) {
        return PVU_ERR_INVALID_ARG;
    }
    int64_t now_ns = pvu_clock_monotonic_ns();
    pthread_mutex_lock(&session->mutex);
    if (session->destroying) {
        pthread_mutex_unlock(&session->mutex);
        return PVU_ERR_INVALID_STATE;
    }
    session->rate_limit = limit_per_sec;
    session->tb_last_ns = now_ns;
    if (session->tb_tokens > limit_per_sec) {
        session->tb_tokens = limit_per_sec;
    }
    pvu_wakeup_signal(&session->wakeup);
    pthread_cond_broadcast(&session->state_cond);
    pvu_dispatch_event_locked(session, PVU_EVENT_RATE_CHANGED, 0u, now_ns, false);
    pthread_mutex_unlock(&session->mutex);
    return PVU_OK;
}

pvu_status_t pvu_session_set_emit_interval_ms(pvu_session_t session, uint32_t interval_ms)
{
    if (!session) {
        return PVU_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&session->mutex);
    if (session->destroying) {
        pthread_mutex_unlock(&session->mutex);
        return PVU_ERR_INVALID_STATE;
    }
    session->cfg.emit_interval_ms = interval_ms;
    pthread_mutex_unlock(&session->mutex);
    return PVU_OK;
}

static void pvu_add_ns_to_timespec(struct timespec *ts, int64_t add_ns)
{
    int64_t total_ns = (int64_t)ts->tv_nsec + add_ns;
    ts->tv_sec      += (time_t)(total_ns / 1000000000LL);
    ts->tv_nsec      = (long)(total_ns % 1000000000LL);
}

pvu_status_t pvu_session_wait_if_paused(pvu_session_t session, int32_t timeout_ms)
{
    if (!session) {
        return PVU_ERR_INVALID_ARG;
    }
    if (atomic_load_explicit(&session->cancel_requested, memory_order_acquire)) {
        return PVU_ERR_CANCELLED;
    }
    if (!atomic_load_explicit(&session->paused_flag, memory_order_acquire)) {
        return PVU_OK;
    }

    pthread_mutex_lock(&session->mutex);
    struct timespec deadline;
    bool has_deadline = (timeout_ms >= 0);
    if (has_deadline) {
#if defined(CLOCK_MONOTONIC)
        clock_gettime(CLOCK_MONOTONIC, &deadline);
#else
        clock_gettime(CLOCK_REALTIME, &deadline);
#endif
        pvu_add_ns_to_timespec(&deadline, (int64_t)timeout_ms * 1000000LL);
    }

    while (session->state == PVU_STATE_PAUSED &&
           !atomic_load_explicit(&session->cancel_requested, memory_order_acquire)) {
        if (!has_deadline) {
            pthread_cond_wait(&session->state_cond, &session->mutex);
        } else {
            int rc = pthread_cond_timedwait(&session->state_cond, &session->mutex, &deadline);
            if (rc == ETIMEDOUT) {
                break;
            }
        }
    }

    bool cancelled = atomic_load_explicit(&session->cancel_requested, memory_order_acquire);
    pthread_mutex_unlock(&session->mutex);
    return cancelled ? PVU_ERR_CANCELLED : PVU_OK;
}

pvu_status_t pvu_session_throttle_acquire(pvu_session_t session, uint64_t units)
{
    if (!session) {
        return PVU_ERR_INVALID_ARG;
    }
    if (atomic_load_explicit(&session->cancel_requested, memory_order_acquire)) {
        return PVU_ERR_CANCELLED;
    }

    pvu_status_t pst = pvu_session_wait_if_paused(session, -1);
    if (pst != PVU_OK) {
        return pst;
    }
    if (units == 0u) {
        return PVU_OK;
    }

    pthread_mutex_lock(&session->mutex);
    for (;;) {
        if (atomic_load_explicit(&session->cancel_requested, memory_order_acquire)) {
            pthread_mutex_unlock(&session->mutex);
            return PVU_ERR_CANCELLED;
        }
        while (session->state == PVU_STATE_PAUSED &&
               !atomic_load_explicit(&session->cancel_requested, memory_order_acquire)) {
            pthread_cond_wait(&session->state_cond, &session->mutex);
        }
        if (atomic_load_explicit(&session->cancel_requested, memory_order_acquire)) {
            pthread_mutex_unlock(&session->mutex);
            return PVU_ERR_CANCELLED;
        }
        if (session->rate_limit <= 0.0) {
            pthread_mutex_unlock(&session->mutex);
            return PVU_OK;
        }

        int64_t now_ns = pvu_clock_monotonic_ns();
        if (session->tb_last_ns == 0) {
            session->tb_last_ns = now_ns;
        }
        double dt = (now_ns > session->tb_last_ns) ? ((double)(now_ns - session->tb_last_ns) / 1e9) : 0.0;
        session->tb_last_ns = now_ns;

        double max_burst = session->rate_limit * 0.25;
        if (max_burst < (double)units) {
            max_burst = (double)units;
        }
        session->tb_tokens += dt * session->rate_limit;
        if (session->tb_tokens > max_burst) {
            session->tb_tokens = max_burst;
        }

        if (session->tb_tokens >= (double)units) {
            session->tb_tokens -= (double)units;
            pthread_mutex_unlock(&session->mutex);
            return PVU_OK;
        }

        double needed_sec = ((double)units - session->tb_tokens) / session->rate_limit;
        int64_t wait_ns   = (int64_t)(needed_sec * 1e9);
        if (wait_ns < 1000000LL) {
            wait_ns = 1000000LL;
        } else if (wait_ns > 50000000LL) {
            wait_ns = 50000000LL;
        }

        struct timespec dl;
#if defined(CLOCK_MONOTONIC)
        clock_gettime(CLOCK_MONOTONIC, &dl);
#else
        clock_gettime(CLOCK_REALTIME, &dl);
#endif
        pvu_add_ns_to_timespec(&dl, wait_ns);
        (void)pthread_cond_timedwait(&session->state_cond, &session->mutex, &dl);
    }
}

/* -------------------------------------------------------------------------
 * Internal Helpers for Adapters
 * ------------------------------------------------------------------------- */

int pvu_session_wakeup_fd(pvu_session_t session)
{
    return session ? pvu_wakeup_fd(&session->wakeup) : -1;
}

void pvu_session_wakeup_drain(pvu_session_t session)
{
    if (session) {
        pvu_wakeup_drain(&session->wakeup);
    }
}

void pvu_session_emit_tick(pvu_session_t session)
{
    if (!session) {
        return;
    }
    int64_t now_ns = pvu_clock_monotonic_ns();
    pthread_mutex_lock(&session->mutex);
    if (!session->destroying && session->started && session->state == PVU_STATE_RUNNING) {
        pvu_maybe_emit_progress_locked(session, 0u, now_ns, false);
    }
    pthread_mutex_unlock(&session->mutex);
}

void pvu_session_emit_snapshot_now(pvu_session_t session)
{
    if (!session) {
        return;
    }
    int64_t now_ns = pvu_clock_monotonic_ns();
    pthread_mutex_lock(&session->mutex);
    if (!session->destroying) {
        bool is_final = (session->state == PVU_STATE_COMPLETED ||
                         session->state == PVU_STATE_CANCELLED ||
                         session->state == PVU_STATE_FAILED);
        pvu_dispatch_event_locked(session, PVU_EVENT_PROGRESS, 0u, now_ns, is_final);
    }
    pthread_mutex_unlock(&session->mutex);
}
