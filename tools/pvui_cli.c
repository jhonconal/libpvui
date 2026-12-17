#include "pvu/pvu.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct cli_human_ctx_s {
    int        out_fd;
    bool       is_tty;
    pvu_unit_t unit;
} cli_human_ctx_t;

typedef struct multi_input_ctx_s {
    const char *const *paths;
    size_t             count;
    size_t             index;
    int                cur_fd;
    bool               cur_owns;
} multi_input_ctx_t;

static void write_all_fd(int fd, const char *buf, size_t len)
{
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        off += (size_t)n;
    }
}

static void on_human_event(const pvu_event_t *ev, void *user_data)
{
    cli_human_ctx_t *ctx = (cli_human_ctx_t *)user_data;
    if (!ctx || ctx->out_fd < 0 || !ev || !ev->snapshot) {
        return;
    }
    if (ev->type != PVU_EVENT_PROGRESS &&
        ev->type != PVU_EVENT_PAUSED &&
        ev->type != PVU_EVENT_RESUMED &&
        ev->type != PVU_EVENT_FINISHED &&
        ev->type != PVU_EVENT_ERROR) {
        return;
    }

    const pvu_snapshot_t *snap     = ev->snapshot;
    const pvu_item_snapshot_t *agg = &snap->aggregate;

    char bytes_buf[48];
    char total_buf[48];
    char rate_buf[48];
    char eta_buf[48];
    char line[512];

    pvu_format_bytes((double)agg->current, ctx->unit, bytes_buf, sizeof(bytes_buf));
    pvu_format_rate(agg->avg_rate, ctx->unit, rate_buf, sizeof(rate_buf));
    pvu_format_eta(agg->eta_sec, agg->eta_valid, eta_buf, sizeof(eta_buf));

    const char *state_tag = "";
    if (snap->session_state == PVU_STATE_PAUSED) {
        state_tag = " [PAUSED]";
    } else if (snap->session_state == PVU_STATE_CANCELLED) {
        state_tag = " [CANCELLED]";
    } else if (snap->session_state == PVU_STATE_FAILED) {
        state_tag = " [FAILED]";
    }

    const char *end_ch = (ctx->is_tty && !snap->is_final) ? "\r" : "\n";
    int n;
    if (agg->size_known) {
        pvu_format_bytes((double)agg->total, ctx->unit, total_buf, sizeof(total_buf));
        n = snprintf(line,
                     sizeof(line),
                     "%s: %5.1f%% (%s / %s) | %6.2fs | avg %s | ETA %s%s%s",
                     agg->label ? agg->label : "pvui",
                     agg->percentage,
                     bytes_buf,
                     total_buf,
                     agg->elapsed_sec,
                     rate_buf,
                     eta_buf,
                     state_tag,
                     end_ch);
    } else {
        n = snprintf(line,
                     sizeof(line),
                     "%s: %s | %6.2fs | avg %s%s%s",
                     agg->label ? agg->label : "pvui",
                     bytes_buf,
                     agg->elapsed_sec,
                     rate_buf,
                     state_tag,
                     end_ch);
    }

    if (n > 0) {
        size_t len = ((size_t)n < sizeof(line)) ? (size_t)n : (sizeof(line) - 1u);
        write_all_fd(ctx->out_fd, line, len);
    }
}

static bool parse_scaled_u64(const char *arg, uint64_t *out)
{
    if (!arg || arg[0] == '\0' || !out) {
        return false;
    }
    if (arg[0] == '-') {
        return false;
    }
    char *endptr = NULL;
    errno = 0;
    double val = strtod(arg, &endptr);
    if (endptr == arg || errno == ERANGE || !isfinite(val) || val < 0.0) {
        return false;
    }

    while (*endptr != '\0' && isspace((unsigned char)*endptr)) {
        endptr++;
    }

    double mult = 1.0;
    if (*endptr != '\0') {
        char c0 = (char)toupper((unsigned char)endptr[0]);
        char c1 = (char)toupper((unsigned char)endptr[1]);
        bool decimal = (c1 == 'B' && endptr[2] == '\0');
        bool binary_i = (c1 == 'I' && (endptr[2] == '\0' || (toupper((unsigned char)endptr[2]) == 'B' && endptr[3] == '\0')));
        bool bare_one = (endptr[1] == '\0');

        if (!decimal && !binary_i && !bare_one) {
            return false;
        }
        double base = decimal ? 1000.0 : 1024.0;
        switch (c0) {
        case 'K': mult = base; break;
        case 'M': mult = base * base; break;
        case 'G': mult = base * base * base; break;
        case 'T': mult = base * base * base * base; break;
        default:  return false;
        }
    }

    double scaled = val * mult;
    if (scaled > (double)UINT64_MAX) {
        return false;
    }
    *out = (uint64_t)scaled;
    return true;
}

static bool parse_double_nonneg(const char *arg, double *out)
{
    if (!arg || arg[0] == '\0' || !out) {
        return false;
    }
    char *endptr = NULL;
    errno = 0;
    double val = strtod(arg, &endptr);
    if (endptr == arg || *endptr != '\0' || errno == ERANGE || !isfinite(val) || val < 0.0) {
        return false;
    }
    *out = val;
    return true;
}

static bool parse_unit(const char *s, pvu_unit_t *out)
{
    if (!s || !out) {
        return false;
    }
    if (strcmp(s, "bytes") == 0)   { *out = PVU_UNIT_BYTES; return true; }
    if (strcmp(s, "decimal") == 0) { *out = PVU_UNIT_DECIMAL_BYTES; return true; }
    if (strcmp(s, "bits") == 0)    { *out = PVU_UNIT_BITS; return true; }
    if (strcmp(s, "lines") == 0)   { *out = PVU_UNIT_LINES; return true; }
    if (strcmp(s, "items") == 0)   { *out = PVU_UNIT_ITEMS; return true; }
    return false;
}

static bool parse_watch_target(const char *arg, pvu_watch_target_t *out)
{
    if (!arg || arg[0] == '\0' || !out) {
        return false;
    }
    const char *colon = strchr(arg, ':');
    char *endptr = NULL;
    errno = 0;
    long long pid = strtoll(arg, &endptr, 10);
    if (endptr == arg || errno == ERANGE || pid <= 0) {
        return false;
    }
    if (!colon) {
        if (*endptr != '\0') {
            return false;
        }
        out->pid = (int64_t)pid;
        out->fd  = -1;
        return true;
    }
    if (endptr != colon || colon[1] == '\0') {
        return false;
    }
    errno = 0;
    long fd = strtol(colon + 1, &endptr, 10);
    if (endptr == colon + 1 || *endptr != '\0' || errno == ERANGE || fd < 0) {
        return false;
    }
    out->pid = (int64_t)pid;
    out->fd  = (int32_t)fd;
    return true;
}

static bool detect_path_size(const char *path, uint64_t *out_size)
{
    if (!path || !out_size) {
        return false;
    }
    int fd;
    bool owns = false;
    if (strcmp(path, "-") == 0) {
        fd = STDIN_FILENO;
    } else {
        fd = open(path, O_RDONLY);
        if (fd < 0) {
            return false;
        }
        owns = true;
    }

    struct stat sb;
    bool ok = false;
    if (fstat(fd, &sb) == 0) {
        if (S_ISREG(sb.st_mode) && sb.st_size >= 0) {
            *out_size = (uint64_t)sb.st_size;
            ok = true;
        } else if (S_ISBLK(sb.st_mode)) {
            off_t end = lseek(fd, 0, SEEK_END);
            if (end >= 0) {
                *out_size = (uint64_t)end;
                ok = true;
            }
        }
    }
    if (owns) {
        (void)close(fd);
    }
    return ok;
}

static ptrdiff_t multi_input_read(void *ctx_ptr, void *buf, size_t len, int32_t *out_errno)
{
    multi_input_ctx_t *ctx = (multi_input_ctx_t *)ctx_ptr;
    for (;;) {
        if (ctx->cur_fd < 0) {
            if (ctx->index >= ctx->count) {
                return 0; /* EOF across all files */
            }
            const char *path = ctx->paths[ctx->index++];
            if (strcmp(path, "-") == 0) {
                ctx->cur_fd   = STDIN_FILENO;
                ctx->cur_owns = false;
            } else {
                ctx->cur_fd = open(path, O_RDONLY);
                if (ctx->cur_fd < 0) {
                    if (out_errno) {
                        *out_errno = errno;
                    }
                    return -1;
                }
                ctx->cur_owns = true;
            }
        }

        ssize_t r = read(ctx->cur_fd, buf, len);
        if (r < 0) {
            if (out_errno) {
                *out_errno = errno;
            }
            return -1;
        }
        if (r == 0) {
            if (ctx->cur_owns && ctx->cur_fd >= 0) {
                (void)close(ctx->cur_fd);
            }
            ctx->cur_fd   = -1;
            ctx->cur_owns = false;
            continue;
        }
        return (ptrdiff_t)r;
    }
}

static void print_help(const char *prog)
{
    printf(
        "Usage: %s [OPTIONS] [FILE...]\n"
        "       %s -d PID[:FD] [OPTIONS]\n\n"
        "Clean-room stream progress monitor & UI bridge powered by libpvui.\n\n"
        "General Options:\n"
        "  -h, --help                    Show this help message and exit\n"
        "  -V, --version                 Show version and ABI info and exit\n"
        "  -N, --name NAME               Set display label / session name\n"
        "  -q, --quiet                   Suppress default human-readable progress output\n\n"
        "Progress & UI Output Options:\n"
        "      --json                    Emit NDJSON events instead of human-readable text\n"
        "      --progress-fd FD          Write progress output (text or --json) to FD (default stderr)\n"
        "      --socket PATH             Stream NDJSON events to an AF_UNIX socket\n"
        "      --duplex-socket PATH      Connect AF_UNIX socket for NDJSON events + JSON control commands\n"
        "  -i, --interval SEC            Update interval in seconds (default 0.1)\n"
        "  -D, --delay-start SEC         Delay first progress emit by SEC seconds (default 0)\n"
        "  -A, --average-rate-window SEC Sliding average rate window in seconds (default 10)\n"
        "  -W, --wait                    Wait until first byte is transferred before timing/display\n"
        "      --unit UNIT               Unit: bytes (default), decimal, bits, lines, items\n\n"
        "Transfer Options:\n"
        "  -s, --size SIZE               Expected total size (supports K/M/G/T, KB/MB/GB)\n"
        "  -L, --rate-limit RATE         Limit transfer rate in bytes/sec (supports K/M/G/T suffixes)\n"
        "  -B, --buffer-size SIZE        Transfer buffer size (default auto 256KiB)\n"
        "  -o, --output FILE             Write output to FILE instead of stdout\n"
        "  -S, --stop-at-size            Stop transfer after --size bytes\n"
        "  -O, --sparse                  Seek past all-zero blocks on seekable output\n"
        "  -Y, --sync                    Call fdatasync after each write\n"
        "  -X, --discard                 Discard output (do not write to stdout/file)\n"
        "  -E, --skip-errors N           Skip up to N consecutive read errors\n"
        "      --no-zero-copy            Disable copy_file_range zero-copy optimization\n"
        "      --no-fionread             Disable pipe FIONREAD unconsumed-byte compensation\n\n"
        "Process FD Watch Options:\n"
        "  -d, --watchfd PID[:FD]        Watch open FDs of PID (or specific FD); repeatable\n"
        "      --linger SEC              Keep closed FDs visible for SEC seconds (default 1.0)\n\n"
        "Duplex Socket JSON Commands (--duplex-socket):\n"
        "  {\"cmd\":\"pause\"}                           Pause transfer and freeze timer\n"
        "  {\"cmd\":\"resume\"}                          Resume paused transfer\n"
        "  {\"cmd\":\"cancel\"}                          Abort transfer immediately\n"
        "  {\"cmd\":\"set_rate_limit\",\"value\":1048576} Dynamically adjust rate limit (0=unlimited)\n"
        "  {\"cmd\":\"set_emit_interval_ms\",\"value\":50} Change progress emit interval\n"
        "  {\"cmd\":\"snapshot\"}                        Request immediate progress event\n\n"
        "Examples:\n"
        "  cat big.iso | %s -s 4G -L 100M --json > copy.iso\n"
        "  %s -o dst.img --duplex-socket /tmp/pvui.sock src.img\n"
        "  %s -d 1234 --json --interval 0.2\n",
        prog, prog, prog, prog, prog);
}

enum {
    OPT_JSON = 1000,
    OPT_PROGRESS_FD,
    OPT_SOCKET,
    OPT_DUPLEX_SOCKET,
    OPT_UNIT,
    OPT_NO_ZERO_COPY,
    OPT_NO_FIONREAD,
    OPT_LINGER
};

int main(int argc, char **argv)
{
    (void)signal(SIGPIPE, SIG_IGN);

    const char *name          = NULL;
    const char *output_path   = NULL;
    const char *socket_path   = NULL;
    const char *duplex_path   = NULL;
    bool quiet                = false;
    bool json_mode            = false;
    int  progress_fd          = -1;
    double interval_sec       = 0.1;
    double delay_start_sec    = 0.0;
    uint32_t avg_window_sec   = 10u;
    bool wait_first           = false;
    pvu_unit_t unit           = PVU_UNIT_BYTES;

    uint64_t total_size       = 0u;
    bool size_specified       = false;
    uint64_t rate_limit       = 0u;
    uint64_t buffer_size      = 0u;
    bool stop_at_size         = false;
    bool sparse_output        = false;
    bool sync_after_write     = false;
    bool discard_output       = false;
    uint32_t skip_errors      = 0u;
    bool allow_zero_copy      = true;
    bool track_fionread       = true;
    double linger_sec         = 1.0;

    pvu_watch_target_t *watch_targets = NULL;
    size_t watch_count                = 0u;
    size_t watch_cap                  = 0u;

    static const struct option long_opts[] = {
        {"help",                no_argument,       NULL, 'h'},
        {"version",             no_argument,       NULL, 'V'},
        {"name",                required_argument, NULL, 'N'},
        {"quiet",               no_argument,       NULL, 'q'},
        {"json",                no_argument,       NULL, OPT_JSON},
        {"progress-fd",         required_argument, NULL, OPT_PROGRESS_FD},
        {"socket",              required_argument, NULL, OPT_SOCKET},
        {"duplex-socket",       required_argument, NULL, OPT_DUPLEX_SOCKET},
        {"interval",            required_argument, NULL, 'i'},
        {"delay-start",         required_argument, NULL, 'D'},
        {"average-rate-window", required_argument, NULL, 'A'},
        {"wait",                no_argument,       NULL, 'W'},
        {"unit",                required_argument, NULL, OPT_UNIT},
        {"size",                required_argument, NULL, 's'},
        {"rate-limit",          required_argument, NULL, 'L'},
        {"buffer-size",         required_argument, NULL, 'B'},
        {"output",              required_argument, NULL, 'o'},
        {"stop-at-size",        no_argument,       NULL, 'S'},
        {"sparse",              no_argument,       NULL, 'O'},
        {"sync",                no_argument,       NULL, 'Y'},
        {"discard",             no_argument,       NULL, 'X'},
        {"skip-errors",         required_argument, NULL, 'E'},
        {"no-zero-copy",        no_argument,       NULL, OPT_NO_ZERO_COPY},
        {"no-fionread",         no_argument,       NULL, OPT_NO_FIONREAD},
        {"watchfd",             required_argument, NULL, 'd'},
        {"linger",              required_argument, NULL, OPT_LINGER},
        {NULL, 0, NULL, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "hVN:qi:D:A:Ws:L:B:o:SOYXE:d:", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'h':
            print_help(argv[0]);
            free(watch_targets);
            return 0;
        case 'V':
            printf("pvui-cli %s (libpvui ABI %u.%u)\n",
                   pvu_version_string(),
                   PVU_ABI_VERSION_MAJOR,
                   PVU_ABI_VERSION_MINOR);
            free(watch_targets);
            return 0;
        case 'N':
            name = optarg;
            break;
        case 'q':
            quiet = true;
            break;
        case OPT_JSON:
            json_mode = true;
            break;
        case OPT_PROGRESS_FD: {
            char *endp = NULL;
            long fd = strtol(optarg, &endp, 10);
            if (endp == optarg || *endp != '\0' || fd < 0) {
                fprintf(stderr, "Invalid --progress-fd: %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            progress_fd = (int)fd;
            break;
        }
        case OPT_SOCKET:
            socket_path = optarg;
            break;
        case OPT_DUPLEX_SOCKET:
            duplex_path = optarg;
            break;
        case 'i':
            if (!parse_double_nonneg(optarg, &interval_sec)) {
                fprintf(stderr, "Invalid --interval: %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            break;
        case 'D':
            if (!parse_double_nonneg(optarg, &delay_start_sec)) {
                fprintf(stderr, "Invalid --delay-start: %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            break;
        case 'A': {
            char *endp = NULL;
            unsigned long w = strtoul(optarg, &endp, 10);
            if (endp == optarg || *endp != '\0' || w == 0ul) {
                fprintf(stderr, "Invalid --average-rate-window: %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            avg_window_sec = (uint32_t)w;
            break;
        }
        case 'W':
            wait_first = true;
            break;
        case OPT_UNIT:
            if (!parse_unit(optarg, &unit)) {
                fprintf(stderr, "Invalid --unit: %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            break;
        case 's':
            if (!parse_scaled_u64(optarg, &total_size)) {
                fprintf(stderr, "Invalid --size: %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            size_specified = true;
            break;
        case 'L':
            if (!parse_scaled_u64(optarg, &rate_limit)) {
                fprintf(stderr, "Invalid --rate-limit: %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            break;
        case 'B':
            if (!parse_scaled_u64(optarg, &buffer_size)) {
                fprintf(stderr, "Invalid --buffer-size: %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            break;
        case 'o':
            output_path = optarg;
            break;
        case 'S':
            stop_at_size = true;
            break;
        case 'O':
            sparse_output = true;
            break;
        case 'Y':
            sync_after_write = true;
            break;
        case 'X':
            discard_output = true;
            break;
        case 'E': {
            char *endp = NULL;
            unsigned long n = strtoul(optarg, &endp, 10);
            if (endp == optarg || *endp != '\0') {
                fprintf(stderr, "Invalid --skip-errors: %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            skip_errors = (uint32_t)n;
            break;
        }
        case OPT_NO_ZERO_COPY:
            allow_zero_copy = false;
            break;
        case OPT_NO_FIONREAD:
            track_fionread = false;
            break;
        case 'd': {
            pvu_watch_target_t tgt;
            if (!parse_watch_target(optarg, &tgt)) {
                fprintf(stderr, "Invalid --watchfd target (expected PID or PID:FD): %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            if (watch_count == watch_cap) {
                size_t nc = (watch_cap == 0u) ? 4u : (watch_cap * 2u);
                pvu_watch_target_t *tmp = realloc(watch_targets, nc * sizeof(*tmp));
                if (!tmp) {
                    free(watch_targets);
                    return 1;
                }
                watch_targets = tmp;
                watch_cap     = nc;
            }
            watch_targets[watch_count++] = tgt;
            break;
        }
        case OPT_LINGER:
            if (!parse_double_nonneg(optarg, &linger_sec)) {
                fprintf(stderr, "Invalid --linger: %s\n", optarg);
                free(watch_targets);
                return 2;
            }
            break;
        default:
            free(watch_targets);
            return 2;
        }
    }

    pvu_session_config_t scfg;
    pvu_session_config_init(&scfg);
    scfg.session_name          = name ? name : (watch_count > 0u ? "watchfd" : "transfer");
    scfg.default_unit          = unit;
    scfg.emit_interval_ms      = (uint32_t)(interval_sec * 1000.0);
    if (scfg.emit_interval_ms == 0u) {
        scfg.emit_interval_ms = 1u;
    }
    scfg.delay_start_ms        = (uint32_t)(delay_start_sec * 1000.0);
    scfg.avg_window_sec        = avg_window_sec;
    scfg.initial_rate_limit    = (double)rate_limit;
    scfg.wait_for_first_advance = wait_first;

    pvu_session_t session = NULL;
    pvu_status_t st = pvu_session_create(&scfg, &session);
    if (st != PVU_OK) {
        fprintf(stderr, "pvu_session_create failed: %d\n", (int)st);
        free(watch_targets);
        return 1;
    }

    cli_human_ctx_t human_ctx;
    human_ctx.out_fd = (progress_fd >= 0) ? progress_fd : STDERR_FILENO;
    human_ctx.is_tty = (isatty(human_ctx.out_fd) != 0);
    human_ctx.unit   = unit;

    if (json_mode) {
        st = pvu_sink_ndjson_attach_fd(session, human_ctx.out_fd, NULL);
        if (st != PVU_OK) {
            fprintf(stderr, "Failed to attach NDJSON fd %d: %d\n", human_ctx.out_fd, (int)st);
            pvu_session_destroy(session);
            free(watch_targets);
            return 1;
        }
    } else if (!quiet && (progress_fd >= 0 || (!socket_path && !duplex_path))) {
        st = pvu_session_add_listener(session, on_human_event, &human_ctx, NULL);
        if (st != PVU_OK) {
            fprintf(stderr, "Failed to attach progress listener: %d\n", (int)st);
            pvu_session_destroy(session);
            free(watch_targets);
            return 1;
        }
    }

    if (socket_path) {
        st = pvu_sink_ndjson_attach_socket(session, socket_path, NULL);
        if (st != PVU_OK) {
            fprintf(stderr, "Failed to connect socket %s: %d\n", socket_path, (int)st);
            pvu_session_destroy(session);
            free(watch_targets);
            return 1;
        }
    }

    if (duplex_path) {
        st = pvu_sink_ndjson_attach_duplex_socket(session, duplex_path, NULL);
        if (st != PVU_OK) {
            fprintf(stderr, "Failed to connect duplex socket %s: %d\n", duplex_path, (int)st);
            pvu_session_destroy(session);
            free(watch_targets);
            return 1;
        }
    }

    pvu_status_t run_st = PVU_OK;

    if (watch_count > 0u) {
        pvu_watch_config_t wcfg;
        pvu_watch_config_init(&wcfg);
        wcfg.targets          = watch_targets;
        wcfg.target_count     = watch_count;
        wcfg.poll_interval_ms = scfg.emit_interval_ms;
        wcfg.closed_linger_ms = (uint32_t)(linger_sec * 1000.0);
        run_st = pvu_watch_run(session, &wcfg);
    } else {
        const char *default_in[1] = {"-"};
        const char *const *in_paths = (optind < argc) ? (const char *const *)&argv[optind] : default_in;
        size_t in_count             = (optind < argc) ? (size_t)(argc - optind) : 1u;

        int out_fd     = STDOUT_FILENO;
        bool owns_out  = false;
        if (!discard_output && output_path && strcmp(output_path, "-") != 0) {
            out_fd = open(output_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out_fd < 0) {
                perror(output_path);
                pvu_session_destroy(session);
                free(watch_targets);
                return 1;
            }
            owns_out = true;
        }

        pvu_transfer_config_t tcfg;
        pvu_transfer_config_init(&tcfg);
        tcfg.output_fd           = discard_output ? -1 : out_fd;
        tcfg.label               = name ? name : ((in_count == 1u) ? in_paths[0] : "stdin/multi");
        tcfg.buffer_size         = (size_t)buffer_size;
        tcfg.allow_zero_copy     = allow_zero_copy;
        tcfg.track_pipe_fionread = track_fionread;
        tcfg.stop_at_size        = stop_at_size;
        tcfg.sparse_output       = sparse_output;
        tcfg.sync_after_write    = sync_after_write;
        tcfg.discard_output      = discard_output;
        tcfg.skip_errors_limit   = skip_errors;

        int single_in_fd  = -1;
        bool owns_in_fd   = false;
        multi_input_ctx_t mctx = {in_paths, in_count, 0u, -1, false};

        if (in_count == 1u) {
            if (strcmp(in_paths[0], "-") == 0) {
                single_in_fd = STDIN_FILENO;
            } else {
                single_in_fd = open(in_paths[0], O_RDONLY);
                if (single_in_fd < 0) {
                    perror(in_paths[0]);
                    if (owns_out) (void)close(out_fd);
                    pvu_session_destroy(session);
                    free(watch_targets);
                    return 1;
                }
                owns_in_fd = true;
            }
            tcfg.input_fd = single_in_fd;
            if (size_specified) {
                tcfg.total_size = total_size;
                tcfg.size_known = true;
            }
        } else {
            uint64_t sum_size = 0u;
            bool all_known    = true;
            if (size_specified) {
                sum_size  = total_size;
                all_known = true;
            } else {
                for (size_t i = 0; i < in_count; ++i) {
                    uint64_t fsz = 0u;
                    if (!detect_path_size(in_paths[i], &fsz)) {
                        all_known = false;
                        break;
                    }
                    sum_size += fsz;
                }
            }
            tcfg.input_fd   = -1;
            tcfg.read_fn    = multi_input_read;
            tcfg.stream_ctx = &mctx;
            tcfg.total_size = all_known ? sum_size : 0u;
            tcfg.size_known = all_known;
        }

        run_st = pvu_transfer_run(session, &tcfg);

        if (owns_in_fd && single_in_fd >= 0) {
            (void)close(single_in_fd);
        }
        if (mctx.cur_owns && mctx.cur_fd >= 0) {
            (void)close(mctx.cur_fd);
        }
        if (owns_out && out_fd >= 0) {
            (void)close(out_fd);
        }
    }

    pvu_session_destroy(session);
    free(watch_targets);

    if (run_st == PVU_ERR_CANCELLED) {
        return 3;
    }
    return (run_st == PVU_OK) ? 0 : 1;
}
