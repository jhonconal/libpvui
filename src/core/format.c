#include "pvu/pvu.h"

#include <math.h>
#include <stdio.h>

static size_t pvu_format_si(double value,
                            double base,
                            const char *const *prefixes,
                            size_t prefix_count,
                            const char *unit_suffix,
                            char *buf,
                            size_t buf_size)
{
    if (!buf || buf_size == 0) {
        return 0;
    }

    if (value < 0.0 || !isfinite(value)) {
        value = 0.0;
    }

    size_t idx = 0;
    double scaled = value;
    double cutoff = base * 0.97;

    while (scaled >= cutoff && idx + 1u < prefix_count) {
        scaled /= base;
        idx++;
    }

    int written;
    if (idx == 0) {
        written = snprintf(buf, buf_size, "%.0f %s%s", scaled, prefixes[idx], unit_suffix);
    } else if (scaled >= 100.0) {
        written = snprintf(buf, buf_size, "%.0f %s%s", scaled, prefixes[idx], unit_suffix);
    } else if (scaled >= 10.0) {
        written = snprintf(buf, buf_size, "%.1f %s%s", scaled, prefixes[idx], unit_suffix);
    } else {
        written = snprintf(buf, buf_size, "%.2f %s%s", scaled, prefixes[idx], unit_suffix);
    }

    if (written < 0) {
        buf[0] = '\0';
        return 0;
    }
    return (size_t)written < buf_size ? (size_t)written : (buf_size - 1u);
}

size_t pvu_format_bytes(double value, pvu_unit_t unit, char *buf, size_t buf_size)
{
    static const char *const bin_pfx[] = {"", "Ki", "Mi", "Gi", "Ti", "Pi", "Ei"};
    static const char *const dec_pfx[] = {"", "k", "M", "G", "T", "P", "E"};

    switch (unit) {
    case PVU_UNIT_BYTES:
        return pvu_format_si(value, 1024.0, bin_pfx, 7u, "B", buf, buf_size);
    case PVU_UNIT_DECIMAL_BYTES:
        return pvu_format_si(value, 1000.0, dec_pfx, 7u, "B", buf, buf_size);
    case PVU_UNIT_BITS:
        return pvu_format_si(value * 8.0, 1000.0, dec_pfx, 7u, "b", buf, buf_size);
    case PVU_UNIT_LINES:
        return pvu_format_si(value, 1000.0, dec_pfx, 7u, "lines", buf, buf_size);
    case PVU_UNIT_ITEMS:
        return pvu_format_si(value, 1000.0, dec_pfx, 7u, "items", buf, buf_size);
    case PVU_UNIT_CUSTOM:
    default:
        return pvu_format_si(value, 1000.0, dec_pfx, 7u, "", buf, buf_size);
    }
}

size_t pvu_format_rate(double rate_per_sec, pvu_unit_t unit, char *buf, size_t buf_size)
{
    static const char *const bin_pfx[] = {"", "Ki", "Mi", "Gi", "Ti", "Pi", "Ei"};
    static const char *const dec_pfx[] = {"", "k", "M", "G", "T", "P", "E"};

    switch (unit) {
    case PVU_UNIT_BYTES:
        return pvu_format_si(rate_per_sec, 1024.0, bin_pfx, 7u, "B/s", buf, buf_size);
    case PVU_UNIT_DECIMAL_BYTES:
        return pvu_format_si(rate_per_sec, 1000.0, dec_pfx, 7u, "B/s", buf, buf_size);
    case PVU_UNIT_BITS:
        return pvu_format_si(rate_per_sec * 8.0, 1000.0, dec_pfx, 7u, "b/s", buf, buf_size);
    case PVU_UNIT_LINES:
        return pvu_format_si(rate_per_sec, 1000.0, dec_pfx, 7u, "L/s", buf, buf_size);
    case PVU_UNIT_ITEMS:
        return pvu_format_si(rate_per_sec, 1000.0, dec_pfx, 7u, "it/s", buf, buf_size);
    case PVU_UNIT_CUSTOM:
    default:
        return pvu_format_si(rate_per_sec, 1000.0, dec_pfx, 7u, "/s", buf, buf_size);
    }
}

size_t pvu_format_eta(double eta_sec, bool eta_valid, char *buf, size_t buf_size)
{
    if (!buf || buf_size == 0) {
        return 0;
    }
    if (!eta_valid || eta_sec < 0.0 || !isfinite(eta_sec)) {
        int n = snprintf(buf, buf_size, "--:--:--");
        return (n > 0 && (size_t)n < buf_size) ? (size_t)n : (buf_size - 1u);
    }

    uint64_t total_sec = (uint64_t)(eta_sec + 0.5);
    uint64_t days      = total_sec / 86400u;
    uint64_t hours     = (total_sec % 86400u) / 3600u;
    uint64_t mins      = (total_sec % 3600u) / 60u;
    uint64_t secs      = total_sec % 60u;

    int written;
    if (days > 0) {
        written = snprintf(buf, buf_size, "%llud %02llu:%02llu:%02llu",
                           (unsigned long long)days,
                           (unsigned long long)hours,
                           (unsigned long long)mins,
                           (unsigned long long)secs);
    } else {
        written = snprintf(buf, buf_size, "%02llu:%02llu:%02llu",
                           (unsigned long long)hours,
                           (unsigned long long)mins,
                           (unsigned long long)secs);
    }
    if (written < 0) {
        buf[0] = '\0';
        return 0;
    }
    return (size_t)written < buf_size ? (size_t)written : (buf_size - 1u);
}
