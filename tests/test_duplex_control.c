#include "pvu/pvu.h"

#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

typedef struct transfer_job_s {
    pvu_session_t session;
    int           read_fd;
    pvu_status_t  result;
    int64_t       done_ms;
} transfer_job_t;

static void *run_blocked_transfer(void *arg)
{
    transfer_job_t *job = (transfer_job_t *)arg;
    pvu_transfer_config_t cfg;
    pvu_transfer_config_init(&cfg);
    cfg.input_fd       = job->read_fd;
    cfg.discard_output = true;
    cfg.label          = "duplex_pipe";
    job->result        = pvu_transfer_run(job->session, &cfg);
    job->done_ms       = monotonic_ms();
    return NULL;
}

typedef struct line_reader_s {
    int    fd;
    char   buf[8192];
    size_t len;
} line_reader_t;

static bool read_line_timeout(line_reader_t *lr, char *out, size_t out_size, int timeout_ms)
{
    int64_t deadline = monotonic_ms() + timeout_ms;
    for (;;) {
        char *nl = memchr(lr->buf, '\n', lr->len);
        if (nl) {
            size_t line_len = (size_t)(nl - lr->buf);
            size_t copy_len = (line_len < out_size - 1u) ? line_len : (out_size - 1u);
            memcpy(out, lr->buf, copy_len);
            out[copy_len] = '\0';
            size_t consume = line_len + 1u;
            memmove(lr->buf, lr->buf + consume, lr->len - consume);
            lr->len -= consume;
            return true;
        }

        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) {
            return false;
        }
        struct pollfd pfd = {lr->fd, POLLIN, 0};
        int prc = poll(&pfd, 1, (int)rem);
        if (prc <= 0) {
            if (prc < 0 && errno == EINTR) continue;
            return false;
        }
        if (lr->len + 1u >= sizeof(lr->buf)) {
            return false;
        }
        ssize_t n = recv(lr->fd, lr->buf + lr->len, sizeof(lr->buf) - 1u - lr->len, 0);
        if (n <= 0) {
            return false;
        }
        lr->len += (size_t)n;
    }
}

static bool wait_for_two_substrings(line_reader_t *lr, const char *s1, const char *s2, int timeout_ms)
{
    bool got1 = (s1 == NULL);
    bool got2 = (s2 == NULL);
    char line[4096];
    int64_t deadline = monotonic_ms() + timeout_ms;

    while (!got1 || !got2) {
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) {
            return false;
        }
        if (!read_line_timeout(lr, line, sizeof(line), (int)rem)) {
            return false;
        }
        if (s1 && strstr(line, s1) != NULL) got1 = true;
        if (s2 && strstr(line, s2) != NULL) got2 = true;
    }
    return true;
}

static void send_cmd(int fd, const char *cmd)
{
    size_t len = strlen(cmd);
    assert(send(fd, cmd, len, 0) == (ssize_t)len);
}

int main(void)
{
    char sock_path[] = "/tmp/pvu_duplex_XXXXXX";
    int tmp_fd = mkstemp(sock_path);
    assert(tmp_fd >= 0);
    close(tmp_fd);
    unlink(sock_path);

    int srv_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(srv_fd >= 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1u);
    assert(bind(srv_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(srv_fd, 2) == 0);

    pvu_session_config_t scfg;
    pvu_session_config_init(&scfg);
    scfg.session_name     = "DuplexTest";
    scfg.emit_interval_ms = 50u;

    pvu_session_t session = NULL;
    assert(pvu_session_create(&scfg, &session) == PVU_OK);

    uint64_t lid = 0;
    assert(pvu_sink_ndjson_attach_duplex_socket(session, sock_path, &lid) == PVU_OK);

    int cli_fd = accept(srv_fd, NULL, NULL);
    assert(cli_fd >= 0);

    int pfd[2];
    assert(pipe(pfd) == 0);

    transfer_job_t job = {session, pfd[0], PVU_OK, 0};
    pthread_t thr;
    assert(pthread_create(&thr, NULL, run_blocked_transfer, &job) == 0);

    line_reader_t lr;
    memset(&lr, 0, sizeof(lr));
    lr.fd = cli_fd;

    /* 1. Pause */
    send_cmd(cli_fd, "{\"cmd\":\"pause\"}\n");
    assert(wait_for_two_substrings(&lr,
                                   "\"cmd\":\"pause\",\"ok\":true",
                                   "\"event\":\"paused\"",
                                   2000));
    assert(pvu_session_is_paused(session) == true);

    /* 2. Dynamic rate limit */
    send_cmd(cli_fd, "{\"cmd\":\"set_rate_limit\",\"value\":1048576}\n");
    assert(wait_for_two_substrings(&lr,
                                   "\"cmd\":\"set_rate_limit\",\"ok\":true",
                                   "\"event\":\"rate_changed\"",
                                   2000));

    /* 3. Dynamic emit interval */
    send_cmd(cli_fd, "{\"cmd\":\"set_emit_interval_ms\",\"value\":30}\n");
    assert(wait_for_two_substrings(&lr,
                                   "\"cmd\":\"set_emit_interval_ms\",\"ok\":true",
                                   NULL,
                                   2000));

    /* 4. Resume */
    send_cmd(cli_fd, "{\"cmd\":\"resume\"}\n");
    assert(wait_for_two_substrings(&lr,
                                   "\"cmd\":\"resume\",\"ok\":true",
                                   "\"event\":\"resumed\"",
                                   2000));
    assert(pvu_session_is_paused(session) == false);

    /* 5. Snapshot */
    send_cmd(cli_fd, "{\"cmd\":\"snapshot\"}\n");
    assert(wait_for_two_substrings(&lr,
                                   "\"cmd\":\"snapshot\",\"ok\":true",
                                   "\"event\":\"progress\"",
                                   2000));

    /* 6. Unknown command returns ok:false */
    send_cmd(cli_fd, "{\"cmd\":\"unknown_xyz\"}\n");
    assert(wait_for_two_substrings(&lr,
                                   "\"cmd\":\"unknown_xyz\",\"ok\":false",
                                   NULL,
                                   2000));

    /* 7. Cancel */
    int64_t cancel_sent_ms = monotonic_ms();
    send_cmd(cli_fd, "{\"cmd\":\"cancel\"}\n");
    assert(wait_for_two_substrings(&lr,
                                   "\"cmd\":\"cancel\",\"ok\":true",
                                   "\"event\":\"finished\"",
                                   2000));

    pthread_join(thr, NULL);
    assert(job.result == PVU_ERR_CANCELLED);
    assert((job.done_ms - cancel_sent_ms) < 200);

    pvu_session_destroy(session);
    close(pfd[0]);
    close(pfd[1]);
    close(cli_fd);
    close(srv_fd);
    unlink(sock_path);

    printf("test_duplex_control: ALL PASSED\n");
    return 0;
}
