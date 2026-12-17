#include "internal.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void test_welford_high_rate_stability(void)
{
    pvu_calc_t calc;
    assert(pvu_calc_init(&calc, 10u) == PVU_OK);

    /* Simulate 10 GiB/s +/- variations over 100 samples to verify Welford stability */
    const double samples[] = {
        10.0e9, 10.2e9, 9.8e9, 10.1e9, 9.9e9,
        10.3e9, 9.7e9, 10.0e9, 10.4e9, 9.6e9
    };
    const size_t n_samples = sizeof(samples) / sizeof(samples[0]);

    double t = 0.0;
    uint64_t total_bytes = 0u;
    for (size_t i = 0; i < n_samples; ++i) {
        double dt = 0.1;
        t += dt;
        total_bytes += (uint64_t)(samples[i] * dt);
        pvu_calc_update(&calc,
                        total_bytes,
                        20000000000ULL,
                        0u,
                        true,
                        t,
                        0.01,
                        1000 + (int64_t)(t * 1000.0),
                        false);
    }

    assert(calc.measurements_taken == n_samples);
    assert(calc.welford_m2 >= 0.0);

    /* Exact offline mean & population stddev */
    double sum = 0.0;
    for (size_t i = 0; i < n_samples; ++i) {
        sum += samples[i];
    }
    double expected_mean = sum / (double)n_samples;
    double sq_diff = 0.0;
    for (size_t i = 0; i < n_samples; ++i) {
        double d = samples[i] - expected_mean;
        sq_diff += d * d;
    }
    double expected_std = sqrt(sq_diff / (double)n_samples);
    double got_std      = sqrt(calc.welford_m2 / (double)calc.measurements_taken);

    double rel_err = fabs(got_std - expected_std) / expected_std;
    assert(rel_err < 1e-4);
    assert(fabs(calc.rate_min - 9.6e9) / 9.6e9 < 1e-4);
    assert(fabs(calc.rate_max - 10.4e9) / 10.4e9 < 1e-4);

    pvu_calc_destroy(&calc);
}

static void test_large_file_over_4gib_and_zero_byte(void)
{
    pvu_calc_t calc;
    assert(pvu_calc_init(&calc, 10u) == PVU_OK);

    /* 100 GiB total, 50 GiB transferred */
    const uint64_t total_100g = 100ULL * 1024ULL * 1024ULL * 1024ULL;
    const uint64_t cur_50g    = 50ULL * 1024ULL * 1024ULL * 1024ULL;
    pvu_calc_update(&calc, cur_50g, total_100g, 0u, true, 5.0, 0.01, 10000, false);

    assert(fabs(calc.percentage - 50.0) < 1e-6);
    assert(calc.eta_valid == true);
    assert(fabs(calc.eta_sec - 5.0) < 0.1);
    assert(calc.fin_timestamp_ms > 10000);

    /* Zero-byte known-size file */
    pvu_calc_reset(&calc, 0u);
    pvu_calc_update(&calc, 0u, 0u, 0u, true, 0.05, 0.01, 2000, true);
    assert(fabs(calc.percentage - 100.0) < 1e-6);
    assert(calc.eta_valid == true);
    assert(fabs(calc.eta_sec - 0.0) < 1e-6);

    pvu_calc_destroy(&calc);
}

static void test_unknown_size_semantics_and_debounce(void)
{
    pvu_calc_t calc;
    assert(pvu_calc_init(&calc, 10u) == PVU_OK);

    /* First measurement at t=0.05 */
    pvu_calc_update(&calc, 1000u, 0u, 0u, false, 0.05, 0.01, 1000, false);
    assert(calc.percentage == -1.0);
    assert(calc.eta_valid == false);
    assert(calc.eta_sec == -1.0);
    assert(calc.fin_timestamp_ms == -1);
    assert(calc.measurements_taken == 1u);

    /* Sub-debounce update (dt=0.002 <= 0.01): should accumulate without dividing by 0.002 */
    double prev_rate = calc.rate;
    pvu_calc_update(&calc, 2000u, 0u, 0u, false, 0.052, 0.01, 1002, false);
    assert(calc.measurements_taken == 1u);
    assert(fabs(calc.rate - prev_rate) < 1e-9);
    assert(calc.percentage == -1.0);

    /* Post-debounce update picks up accumulated pending units */
    pvu_calc_update(&calc, 3000u, 0u, 0u, false, 0.15, 0.01, 1100, false);
    assert(calc.measurements_taken == 2u);
    assert(fabs(calc.rate - 20000.0) < 1e-3); /* 2000 bytes / 0.10 sec */

    pvu_calc_destroy(&calc);
}

static void test_formatting_helpers(void)
{
    char buf[64];

    assert(pvu_format_bytes(1024.0 * 1024.0 * 1.5, PVU_UNIT_BYTES, buf, sizeof(buf)) > 0u);
    assert(strcmp(buf, "1.50 MiB") == 0);

    assert(pvu_format_bytes(1500000.0, PVU_UNIT_DECIMAL_BYTES, buf, sizeof(buf)) > 0u);
    assert(strcmp(buf, "1.50 MB") == 0);

    assert(pvu_format_rate(1024.0 * 1024.0 * 2.0, PVU_UNIT_BYTES, buf, sizeof(buf)) > 0u);
    assert(strcmp(buf, "2.00 MiB/s") == 0);

    assert(pvu_format_eta(3661.0, true, buf, sizeof(buf)) > 0u);
    assert(strcmp(buf, "01:01:01") == 0);

    assert(pvu_format_eta(-1.0, false, buf, sizeof(buf)) > 0u);
    assert(strcmp(buf, "--:--:--") == 0);
}

int main(void)
{
    test_welford_high_rate_stability();
    test_large_file_over_4gib_and_zero_byte();
    test_unknown_size_semantics_and_debounce();
    test_formatting_helpers();
    printf("test_calc_welford: ALL PASSED\n");
    return 0;
}
