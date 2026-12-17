#ifndef PVU_H
#define PVU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Dynamic library symbol visibility / export macro */
#if defined(_WIN32) && defined(PVU_SHARED)
#  ifdef PVU_BUILDING
#    define PVU_API __declspec(dllexport)
#  else
#    define PVU_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) && (__GNUC__ >= 4)
#  define PVU_API __attribute__((visibility("default")))
#else
#  define PVU_API
#endif

#define PVU_ABI_VERSION_MAJOR 1u
#define PVU_ABI_VERSION_MINOR 0u
#define PVU_ABI_VERSION       ((PVU_ABI_VERSION_MAJOR << 16) | PVU_ABI_VERSION_MINOR)
#define PVU_VERSION_STRING    "1.0.0"

typedef struct pvu_session_s *pvu_session_t;
typedef struct pvu_item_s    *pvu_item_t;

/* -------------------------------------------------------------------------
 * 1. Enumerations & Base Types
 * ------------------------------------------------------------------------- */

typedef enum pvu_status_e {
    PVU_OK                = 0,
    PVU_ERR_INVALID_ARG   = -1,
    PVU_ERR_NO_MEMORY     = -2,
    PVU_ERR_NOT_FOUND     = -3,
    PVU_ERR_INVALID_STATE = -4,
    PVU_ERR_IO            = -5,
    PVU_ERR_CANCELLED     = -6,
    PVU_ERR_NOT_SUPPORTED = -7,
    PVU_ERR_ABI_MISMATCH  = -8
} pvu_status_t;

typedef enum pvu_state_e {
    PVU_STATE_IDLE      = 0,
    PVU_STATE_RUNNING   = 1,
    PVU_STATE_PAUSED    = 2,
    PVU_STATE_COMPLETED = 3,
    PVU_STATE_CANCELLED = 4,
    PVU_STATE_FAILED    = 5
} pvu_state_t;

typedef enum pvu_unit_e {
    PVU_UNIT_BYTES         = 0, /* Binary bytes (KiB/MiB/GiB, 1024) */
    PVU_UNIT_DECIMAL_BYTES = 1, /* Decimal bytes (kB/MB/GB, 1000) */
    PVU_UNIT_BITS          = 2, /* Bits (bps/Kbps/Mbps) */
    PVU_UNIT_LINES         = 3, /* Lines */
    PVU_UNIT_ITEMS         = 4, /* Discrete items / files / frames */
    PVU_UNIT_CUSTOM        = 5  /* Custom unit string (see unit_label) */
} pvu_unit_t;

typedef enum pvu_event_type_e {
    PVU_EVENT_STARTED      = 1,
    PVU_EVENT_PROGRESS     = 2,
    PVU_EVENT_ITEM_ADDED   = 3,
    PVU_EVENT_ITEM_CLOSED  = 4,
    PVU_EVENT_PAUSED       = 5,
    PVU_EVENT_RESUMED      = 6,
    PVU_EVENT_RATE_CHANGED = 7,
    PVU_EVENT_FINISHED     = 8,
    PVU_EVENT_ERROR        = 9
} pvu_event_type_t;

/* -------------------------------------------------------------------------
 * 2. Snapshot Data Structures
 * ------------------------------------------------------------------------- */

typedef struct pvu_item_snapshot_s {
    uint32_t    struct_size;
    uint64_t    item_id;

    const char *label;
    const char *resource_path;
    const char *unit_label;

    pvu_state_t state;
    pvu_unit_t  unit;

    uint64_t    current;
    uint64_t    total;
    uint64_t    initial_offset;
    uint64_t    buffered_unconsumed;

    bool        size_known;
    double      percentage;

    double      elapsed_sec;
    double      paused_sec;
    double      eta_sec;
    int64_t     fin_timestamp_ms;
    bool        eta_valid;

    double      rate;
    double      avg_rate;
    double      rate_min;
    double      rate_max;
    double      rate_stddev;
    uint64_t    measurements_taken;

    double      buffer_fill_ratio;
    double      in_out_ratio;
    int64_t     os_pid;
    int32_t     os_fd;
    bool        closed;

    pvu_status_t error_code;
    int32_t      os_errno;
    const char  *error_message;
} pvu_item_snapshot_t;

typedef struct pvu_snapshot_s {
    uint32_t                   struct_size;
    uint32_t                   abi_version;
    uint64_t                   sequence_no;
    int64_t                    timestamp_ns;
    int64_t                    wall_time_ms;

    pvu_state_t                session_state;
    bool                       is_final;
    bool                       cancel_requested;
    double                     rate_limit;

    pvu_item_snapshot_t        aggregate;
    size_t                     item_count;
    const pvu_item_snapshot_t *items;
} pvu_snapshot_t;

/* -------------------------------------------------------------------------
 * 3. Version & Session Lifecycle
 * ------------------------------------------------------------------------- */

typedef struct pvu_session_config_s {
    uint32_t    struct_size;
    uint32_t    abi_version;
    const char *session_name;
    pvu_unit_t  default_unit;
    uint32_t    emit_interval_ms;
    uint32_t    delay_start_ms;
    uint32_t    avg_window_sec;
    double      debounce_interval_sec;
    double      initial_rate_limit;
    bool        wait_for_first_advance;
} pvu_session_config_t;

PVU_API uint32_t     pvu_abi_version(void);
PVU_API const char  *pvu_version_string(void);
PVU_API void         pvu_session_config_init(pvu_session_config_t *cfg);

PVU_API pvu_status_t pvu_session_create(const pvu_session_config_t *cfg,
                                        pvu_session_t *out_session);
PVU_API void         pvu_session_destroy(pvu_session_t session);

/* -------------------------------------------------------------------------
 * 4. Item Management & Producer Reporting
 * ------------------------------------------------------------------------- */

typedef struct pvu_item_config_s {
    uint32_t    struct_size;
    const char *label;
    const char *resource_path;
    pvu_unit_t  unit;
    const char *unit_label;
    uint64_t    total;
    bool        size_known;
    uint64_t    initial_offset;
} pvu_item_config_t;

PVU_API void         pvu_item_config_init(pvu_item_config_t *cfg);

PVU_API pvu_status_t pvu_session_add_item(pvu_session_t session,
                                          const pvu_item_config_t *cfg,
                                          pvu_item_t *out_item);
PVU_API pvu_status_t pvu_session_remove_item(pvu_session_t session, pvu_item_t item);

PVU_API pvu_status_t pvu_item_set_total(pvu_item_t item, uint64_t total, bool size_known);
PVU_API pvu_status_t pvu_item_set_current(pvu_item_t item, uint64_t current);
PVU_API pvu_status_t pvu_item_advance(pvu_item_t item, uint64_t delta);
PVU_API pvu_status_t pvu_item_set_buffered(pvu_item_t item, uint64_t buffered_unconsumed);
PVU_API pvu_status_t pvu_item_set_ratios(pvu_item_t item, double buffer_fill_ratio, double in_out_ratio);
PVU_API pvu_status_t pvu_item_set_label(pvu_item_t item, const char *label);

PVU_API pvu_status_t pvu_item_finish(pvu_item_t item);
PVU_API pvu_status_t pvu_item_fail(pvu_item_t item, pvu_status_t err, int32_t os_errno, const char *msg);
PVU_API pvu_status_t pvu_session_finish(pvu_session_t session);

/* -------------------------------------------------------------------------
 * 5. Consumer UI Interface (Push & Pull)
 * ------------------------------------------------------------------------- */

typedef struct pvu_event_s {
    uint32_t              struct_size;
    pvu_event_type_t      type;
    uint64_t              affected_item_id;
    const pvu_snapshot_t *snapshot;
} pvu_event_t;

typedef void (*pvu_event_cb)(const pvu_event_t *event, void *user_data);

PVU_API pvu_status_t pvu_session_add_listener(pvu_session_t session,
                                              pvu_event_cb callback,
                                              void *user_data,
                                              uint64_t *out_listener_id);
PVU_API pvu_status_t pvu_session_remove_listener(pvu_session_t session, uint64_t listener_id);

PVU_API pvu_status_t pvu_session_take_snapshot(pvu_session_t session, pvu_snapshot_t **out_snap);
PVU_API pvu_status_t pvu_snapshot_clone(const pvu_snapshot_t *src, pvu_snapshot_t **out_clone);
PVU_API void         pvu_snapshot_free(pvu_snapshot_t *snap);

PVU_API pvu_status_t pvu_item_read_snapshot(pvu_item_t item,
                                            pvu_item_snapshot_t *out_snap,
                                            char *string_buf,
                                            size_t string_buf_size);

/* -------------------------------------------------------------------------
 * 6. Bidirectional Control Interface
 * ------------------------------------------------------------------------- */

PVU_API pvu_status_t pvu_session_pause(pvu_session_t session);
PVU_API pvu_status_t pvu_session_resume(pvu_session_t session);
PVU_API pvu_status_t pvu_session_cancel(pvu_session_t session);
PVU_API bool         pvu_session_is_cancelled(pvu_session_t session);
PVU_API bool         pvu_session_is_paused(pvu_session_t session);

PVU_API pvu_status_t pvu_session_set_rate_limit(pvu_session_t session, double limit_per_sec);
PVU_API pvu_status_t pvu_session_set_emit_interval_ms(pvu_session_t session, uint32_t interval_ms);

PVU_API pvu_status_t pvu_session_wait_if_paused(pvu_session_t session, int32_t timeout_ms);
PVU_API pvu_status_t pvu_session_throttle_acquire(pvu_session_t session, uint64_t units);

/* -------------------------------------------------------------------------
 * 7. Built-in Adapters (Stream Transfer & Process FD Watcher)
 * ------------------------------------------------------------------------- */

typedef ptrdiff_t (*pvu_stream_read_fn)(void *ctx, void *buf, size_t len, int32_t *out_errno);
typedef ptrdiff_t (*pvu_stream_write_fn)(void *ctx, const void *buf, size_t len, int32_t *out_errno);

typedef struct pvu_transfer_config_s {
    uint32_t            struct_size;
    int                 input_fd;
    int                 output_fd;
    pvu_stream_read_fn  read_fn;
    pvu_stream_write_fn write_fn;
    void               *stream_ctx;

    const char         *label;
    uint64_t            total_size;
    bool                size_known;
    size_t              buffer_size;
    bool                allow_zero_copy;
    bool                track_pipe_fionread;
    bool                stop_at_size;
    bool                sparse_output;
    bool                sync_after_write;
    bool                discard_output;
    uint32_t            skip_errors_limit;
} pvu_transfer_config_t;

PVU_API void         pvu_transfer_config_init(pvu_transfer_config_t *cfg);
PVU_API pvu_status_t pvu_transfer_run(pvu_session_t session, const pvu_transfer_config_t *cfg);

typedef struct pvu_watch_target_s {
    int64_t pid;
    int32_t fd;
} pvu_watch_target_t;

typedef struct pvu_watch_config_s {
    uint32_t                  struct_size;
    const pvu_watch_target_t *targets;
    size_t                    target_count;
    uint32_t                  poll_interval_ms;
    uint32_t                  closed_linger_ms;
} pvu_watch_config_t;

PVU_API void         pvu_watch_config_init(pvu_watch_config_t *cfg);
PVU_API pvu_status_t pvu_watch_run(pvu_session_t session, const pvu_watch_config_t *cfg);

/* -------------------------------------------------------------------------
 * 8. Formatting Utilities & NDJSON Sink
 * ------------------------------------------------------------------------- */

PVU_API size_t pvu_format_bytes(double value, pvu_unit_t unit, char *buf, size_t buf_size);
PVU_API size_t pvu_format_rate(double rate_per_sec, pvu_unit_t unit, char *buf, size_t buf_size);
PVU_API size_t pvu_format_eta(double eta_sec, bool eta_valid, char *buf, size_t buf_size);

PVU_API pvu_status_t pvu_sink_ndjson_attach_fd(pvu_session_t session, int fd, uint64_t *out_listener_id);
PVU_API pvu_status_t pvu_sink_ndjson_attach_socket(pvu_session_t session,
                                                   const char *unix_socket_path,
                                                   uint64_t *out_listener_id);
PVU_API pvu_status_t pvu_sink_ndjson_attach_duplex_socket(pvu_session_t session,
                                                          const char *unix_socket_path,
                                                          uint64_t *out_listener_id);

#ifdef __cplusplus
}
#endif

#endif /* PVU_H */
