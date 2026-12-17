#ifndef PVU_INTERNAL_H
#define PVU_INTERNAL_H

#include "pvu/pvu.h"

#include <pthread.h>
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Clock helpers (clock.c)
 * ------------------------------------------------------------------------- */

int64_t pvu_clock_monotonic_ns(void);
int64_t pvu_clock_wall_ms(void);
void    pvu_sleep_ns(int64_t ns);

/* -------------------------------------------------------------------------
 * Wakeup handle without signals (wakeup.c)
 * ------------------------------------------------------------------------- */

typedef struct pvu_wakeup_s {
    int read_fd;
    int write_fd;
    bool is_eventfd;
} pvu_wakeup_t;

pvu_status_t pvu_wakeup_init(pvu_wakeup_t *w);
void         pvu_wakeup_destroy(pvu_wakeup_t *w);
void         pvu_wakeup_signal(pvu_wakeup_t *w);
void         pvu_wakeup_drain(pvu_wakeup_t *w);
int          pvu_wakeup_fd(const pvu_wakeup_t *w);

/* -------------------------------------------------------------------------
 * Rate / Sliding Window / Welford Variance Calculator (calc.c)
 * ------------------------------------------------------------------------- */

typedef struct pvu_history_entry_s {
    double   elapsed_sec;
    uint64_t current;
} pvu_history_entry_t;

typedef struct pvu_calc_s {
    double   rate;
    double   avg_rate;
    double   prev_rate;
    double   prev_elapsed_sec;
    double   pending_units;
    uint64_t prev_current;

    double   rate_min;
    double   rate_max;
    double   welford_mean;
    double   welford_m2;
    uint64_t measurements_taken;

    pvu_history_entry_t *history;
    size_t   history_len;
    size_t   history_first;
    size_t   history_last;
    uint32_t history_interval_sec;
    bool     history_started;

    double   percentage;
    double   eta_sec;
    int64_t  fin_timestamp_ms;
    bool     eta_valid;
} pvu_calc_t;

pvu_status_t pvu_calc_init(pvu_calc_t *calc, uint32_t avg_window_sec);
void         pvu_calc_destroy(pvu_calc_t *calc);
void         pvu_calc_reset(pvu_calc_t *calc, uint64_t initial_offset);
void         pvu_calc_update(pvu_calc_t *calc,
                             uint64_t effective_current,
                             uint64_t total,
                             uint64_t initial_offset,
                             bool size_known,
                             double elapsed_sec,
                             double debounce_interval_sec,
                             int64_t wall_time_ms,
                             bool is_final);

/* -------------------------------------------------------------------------
 * Session & Item Internal Structures (session.c)
 * ------------------------------------------------------------------------- */

typedef void (*pvu_listener_cleanup_fn)(void *user_data);

typedef struct pvu_listener_s {
    uint64_t                id;
    pvu_event_cb            callback;
    void                   *user_data;
    pvu_listener_cleanup_fn cleanup;
    bool                    active;
    uint32_t                in_flight;
    pthread_t               last_thread;
    struct pvu_listener_s  *next;
} pvu_listener_t;

struct pvu_item_s {
    pvu_session_t session;
    uint64_t      item_id;

    char         *label;
    char         *resource_path;
    char         *unit_label;

    pvu_state_t   state;
    pvu_unit_t    unit;

    uint64_t      reported_current;
    uint64_t      total;
    uint64_t      initial_offset;
    uint64_t      buffered_unconsumed;
    bool          size_known;

    double        buffer_fill_ratio;
    double        in_out_ratio;
    int64_t       os_pid;
    int32_t       os_fd;
    bool          closed;

    int64_t       start_ns;
    int64_t       end_ns;
    int64_t       paused_accumulated_ns;
    bool          started;

    pvu_status_t  error_code;
    int32_t       os_errno;
    char         *error_message;

    pvu_calc_t    calc;
};

struct pvu_session_s {
    pthread_mutex_t mutex;
    pthread_cond_t  state_cond;
    pthread_cond_t  cb_cond;

    pvu_session_config_t cfg;
    char         *session_name;

    pvu_state_t   state;
    atomic_bool   cancel_requested;
    atomic_bool   paused_flag;
    atomic_uint_fast64_t rate_limit_bits; /* stored bits of double if needed, protected by mutex for exactness */

    int64_t       start_ns;
    int64_t       end_ns;
    int64_t       pause_started_ns;
    int64_t       paused_accumulated_ns;
    int64_t       last_emit_ns;
    bool          started;
    bool          first_advance_seen;
    bool          finished_emitted;
    uint64_t      sequence_no;

    double        rate_limit;
    double        tb_tokens;
    int64_t       tb_last_ns;

    pvu_wakeup_t  wakeup;

    struct pvu_item_s **items;
    size_t        item_count;
    size_t        item_capacity;
    uint64_t      next_item_id;

    pvu_calc_t    agg_calc;

    pvu_listener_t *listeners;
    uint64_t      next_listener_id;
    uint32_t      in_flight_callbacks;
    bool          destroying;
};

/* Internal helpers exposed to adapters & sinks */
int          pvu_session_wakeup_fd(pvu_session_t session);
void         pvu_session_wakeup_drain(pvu_session_t session);
void         pvu_session_emit_tick(pvu_session_t session);
void         pvu_session_emit_snapshot_now(pvu_session_t session);
pvu_status_t pvu_item_set_os_meta(pvu_item_t item, int64_t os_pid, int32_t os_fd, bool closed);
pvu_status_t pvu_item_set_resource_path(pvu_item_t item, const char *path);
pvu_status_t pvu_session_add_listener_ex(pvu_session_t session,
                                         pvu_event_cb callback,
                                         void *user_data,
                                         pvu_listener_cleanup_fn cleanup,
                                         uint64_t *out_listener_id);

#ifdef __cplusplus
}
#endif

#endif /* PVU_INTERNAL_H */
