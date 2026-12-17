#include "internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

pvu_status_t pvu_calc_init(pvu_calc_t *calc, uint32_t avg_window_sec)
{
    if (!calc) {
        return PVU_ERR_INVALID_ARG;
    }
    memset(calc, 0, sizeof(*calc));

    if (avg_window_sec < 1u) {
        avg_window_sec = 1u;
    }
    if (avg_window_sec >= 20u) {
        calc->history_len          = (size_t)(avg_window_sec / 5u + 1u);
        calc->history_interval_sec = 5u;
    } else {
        calc->history_len          = (size_t)(avg_window_sec + 1u);
        calc->history_interval_sec = 1u;
    }
    if (calc->history_len < 2u) {
        calc->history_len = 2u;
    }

    calc->history = calloc(calc->history_len, sizeof(calc->history[0]));
    if (!calc->history) {
        return PVU_ERR_NO_MEMORY;
    }

    pvu_calc_reset(calc, 0);
    return PVU_OK;
}

void pvu_calc_destroy(pvu_calc_t *calc)
{
    if (!calc) {
        return;
    }
    free(calc->history);
    calc->history = NULL;
    calc->history_len = 0;
}

void pvu_calc_reset(pvu_calc_t *calc, uint64_t initial_offset)
{
    if (!calc) {
        return;
    }
    pvu_history_entry_t *hist = calc->history;
    size_t hist_len           = calc->history_len;
    uint32_t hist_interval    = calc->history_interval_sec;

    memset(calc, 0, sizeof(*calc));
    calc->history              = hist;
    calc->history_len          = hist_len;
    calc->history_interval_sec = hist_interval;
    calc->prev_current         = initial_offset;
    calc->percentage           = -1.0;
    calc->eta_sec              = -1.0;
    calc->fin_timestamp_ms     = -1;
    calc->eta_valid            = false;

    if (calc->history && calc->history_len > 0) {
        memset(calc->history, 0, calc->history_len * sizeof(calc->history[0]));
        calc->history[0].elapsed_sec = 0.0;
        calc->history[0].current     = initial_offset;
    }
}

static void pvu_calc_update_history(pvu_calc_t *calc,
                                    uint64_t effective_current,
                                    double elapsed_sec,
                                    double inst_rate)
{
    if (!calc->history || calc->history_len == 0) {
        calc->avg_rate = inst_rate;
        return;
    }

    size_t first = calc->history_first;
    size_t last  = calc->history_last;

    if (!calc->history_started) {
        calc->history_started = true;
    }

    double last_elapsed = calc->history[last].elapsed_sec;
    if (elapsed_sec >= last_elapsed + (double)calc->history_interval_sec) {
        last = (last + 1u) % calc->history_len;
        calc->history_last = last;
        if (last == first) {
            first = (first + 1u) % calc->history_len;
            calc->history_first = first;
        }
        calc->history[last].elapsed_sec = elapsed_sec;
        calc->history[last].current     = effective_current;
    }

    uint64_t c_first = calc->history[first].current;
    double dt        = elapsed_sec - calc->history[first].elapsed_sec;
    if (dt > 1e-6) {
        double delta = (effective_current >= c_first) ? (double)(effective_current - c_first) : 0.0;
        calc->avg_rate = delta / dt;
    } else {
        calc->avg_rate = inst_rate;
    }
}

void pvu_calc_update(pvu_calc_t *calc,
                     uint64_t effective_current,
                     uint64_t total,
                     uint64_t initial_offset,
                     bool size_known,
                     double elapsed_sec,
                     double debounce_interval_sec,
                     int64_t wall_time_ms,
                     bool is_final)
{
    if (!calc) {
        return;
    }
    if (elapsed_sec < 0.0) {
        elapsed_sec = 0.0;
    }
    if (debounce_interval_sec <= 0.0) {
        debounce_interval_sec = 0.01;
    }

    uint64_t delta_units = 0;
    if (effective_current >= calc->prev_current) {
        delta_units = effective_current - calc->prev_current;
    }
    calc->prev_current = effective_current;

    double dt = elapsed_sec - calc->prev_elapsed_sec;
    double inst_rate = calc->prev_rate;

    if (dt <= debounce_interval_sec) {
        calc->pending_units += (double)delta_units;
    } else {
        inst_rate = ((double)delta_units + calc->pending_units) / dt;
        calc->pending_units    = 0.0;
        calc->prev_elapsed_sec = elapsed_sec;
        calc->prev_rate        = inst_rate;

        if (calc->measurements_taken == 0 || inst_rate < calc->rate_min) {
            calc->rate_min = inst_rate;
        }
        if (inst_rate > calc->rate_max) {
            calc->rate_max = inst_rate;
        }
        calc->measurements_taken += 1u;
        double d1 = inst_rate - calc->welford_mean;
        calc->welford_mean += d1 / (double)calc->measurements_taken;
        double d2 = inst_rate - calc->welford_mean;
        calc->welford_m2 += d1 * d2;
        if (calc->welford_m2 < 0.0) {
            calc->welford_m2 = 0.0;
        }
    }

    pvu_calc_update_history(calc, effective_current, elapsed_sec, inst_rate);

    if (is_final) {
        double total_sec = (elapsed_sec > 1e-6) ? elapsed_sec : 1e-6;
        double overall = 0.0;
        if (effective_current > initial_offset) {
            overall = (double)(effective_current - initial_offset) / total_sec;
        }
        calc->rate     = overall;
        calc->avg_rate = overall;
    } else {
        calc->rate = inst_rate;
    }

    if (!size_known) {
        calc->percentage       = -1.0;
        calc->eta_valid        = false;
        calc->eta_sec          = -1.0;
        calc->fin_timestamp_ms = -1;
        return;
    }

    if (total == 0) {
        calc->percentage = 100.0;
    } else {
        double pct = ((double)effective_current * 100.0) / (double)total;
        if (pct < 0.0) {
            pct = 0.0;
        } else if (pct > 100.0) {
            pct = 100.0;
        }
        calc->percentage = pct;
    }

    if (effective_current >= total) {
        calc->eta_valid        = true;
        calc->eta_sec          = 0.0;
        calc->fin_timestamp_ms = wall_time_ms;
    } else {
        double eta_rate = (calc->avg_rate > 1e-9) ? calc->avg_rate : calc->rate;
        if (effective_current > initial_offset && eta_rate > 1e-3) {
            double rem = (double)(total - effective_current) / eta_rate;
            if (rem < 0.0) {
                rem = 0.0;
            }
            calc->eta_valid        = true;
            calc->eta_sec          = rem;
            calc->fin_timestamp_ms = wall_time_ms + (int64_t)(rem * 1000.0);
        } else {
            calc->eta_valid        = false;
            calc->eta_sec          = -1.0;
            calc->fin_timestamp_ms = -1;
        }
    }
}
