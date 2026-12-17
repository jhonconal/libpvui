#include "pvu/pvu.h"

#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static void sleep_ms(long ms)
{
    struct timespec ts;
    ts.tv_sec  = ms / 1000L;
    ts.tv_nsec = (ms % 1000L) * 1000000L;
    nanosleep(&ts, NULL);
}

static void test_ndjson_fd_and_socket(void)
{
    int pipefd[2];
    assert(pipe(pipefd) == 0);

    /* Create Unix domain socket server */
    char sock_path[] = "/tmp/pvu_sock_XXXXXX";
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

    pvu_session_config_t cfg;
    pvu_session_config_init(&cfg);
    cfg.session_name     = "Ndjson\"Test";
    cfg.emit_interval_ms = 10u;

    pvu_session_t session = NULL;
    assert(pvu_session_create(&cfg, &session) == PVU_OK);

    uint64_t lid_pipe = 0;
    uint64_t lid_sock = 0;
    assert(pvu_sink_ndjson_attach_fd(session, pipefd[1], &lid_pipe) == PVU_OK);
    assert(pvu_sink_ndjson_attach_socket(session, sock_path, &lid_sock) == PVU_OK);

    int client_fd = accept(srv_fd, NULL, NULL);
    assert(client_fd >= 0);

    pvu_item_config_t icfg;
    pvu_item_config_init(&icfg);
    icfg.label      = "item\\1";
    icfg.total      = 1000u;
    icfg.size_known = true;

    pvu_item_t item = NULL;
    assert(pvu_session_add_item(session, &icfg, &item) == PVU_OK);
    assert(pvu_item_advance(item, 500u) == PVU_OK);
    sleep_ms(20);
    assert(pvu_item_advance(item, 500u) == PVU_OK);
    assert(pvu_item_finish(item) == PVU_OK);
    assert(pvu_session_finish(session) == PVU_OK);

    /* Destroy session to ensure socket sink closes cleanly */
    pvu_session_destroy(session);
    close(pipefd[1]);

    char pipe_buf[8192];
    ssize_t pn = read(pipefd[0], pipe_buf, sizeof(pipe_buf) - 1u);
    assert(pn > 0);
    pipe_buf[pn] = '\0';
    assert(strstr(pipe_buf, "\"event\":\"item_added\"") != NULL);
    assert(strstr(pipe_buf, "\"event\":\"finished\"") != NULL);
    assert(strstr(pipe_buf, "\"label\":\"Ndjson\\\"Test\"") != NULL);
    assert(strstr(pipe_buf, "\"label\":\"item\\\\1\"") != NULL);

    char sock_buf[8192];
    size_t sock_total = 0u;
    for (;;) {
        ssize_t sn = read(client_fd, sock_buf + sock_total, sizeof(sock_buf) - 1u - sock_total);
        if (sn <= 0) {
            break;
        }
        sock_total += (size_t)sn;
    }
    sock_buf[sock_total] = '\0';
    assert(strstr(sock_buf, "\"event\":\"finished\"") != NULL);

    close(pipefd[0]);
    close(client_fd);
    close(srv_fd);
    unlink(sock_path);
}

#if PVU_HAS_ADAPTERS && defined(__linux__)
typedef struct reader_job_s {
    int    fd;
    size_t total;
} reader_job_t;

static void *read_file_gradually(void *arg)
{
    reader_job_t *j = (reader_job_t *)arg;
    uint8_t buf[16384];
    size_t done = 0u;
    sleep_ms(50);
    while (done < j->total) {
        ssize_t n = read(j->fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        done += (size_t)n;
        sleep_ms(20);
    }
    close(j->fd);
    return NULL;
}

static void test_linux_watch_self_fd(void)
{
    char fpath[] = "/tmp/pvu_watch_XXXXXX";
    int wfd = mkstemp(fpath);
    assert(wfd >= 0);

    const size_t total = 65536u;
    uint8_t *data = malloc(total);
    assert(data != NULL);
    memset(data, 'W', total);
    assert(write(wfd, data, total) == (ssize_t)total);
    free(data);
    close(wfd);

    int rfd = open(fpath, O_RDONLY);
    assert(rfd >= 0);

    pvu_session_config_t scfg;
    pvu_session_config_init(&scfg);
    scfg.emit_interval_ms = 20u;

    pvu_session_t session = NULL;
    assert(pvu_session_create(&scfg, &session) == PVU_OK);

    reader_job_t job = {rfd, total};
    pthread_t thr;
    assert(pthread_create(&thr, NULL, read_file_gradually, &job) == 0);

    pvu_watch_target_t target;
    target.pid = (int64_t)getpid();
    target.fd  = (int32_t)rfd;

    pvu_watch_config_t wcfg;
    pvu_watch_config_init(&wcfg);
    wcfg.targets          = &target;
    wcfg.target_count     = 1u;
    wcfg.poll_interval_ms = 20u;
    wcfg.closed_linger_ms = 60u;

    assert(pvu_watch_run(session, &wcfg) == PVU_OK);
    pthread_join(thr, NULL);

    pvu_snapshot_t *snap = NULL;
    assert(pvu_session_take_snapshot(session, &snap) == PVU_OK);
    assert(snap->item_count == 1u);
    assert(snap->items[0].os_pid == (int64_t)getpid());
    assert(snap->items[0].os_fd == (int32_t)rfd);
    assert(snap->items[0].closed == true);
    assert(snap->items[0].current == total);

    pvu_snapshot_free(snap);
    pvu_session_destroy(session);
    unlink(fpath);
}
#endif

int main(void)
{
    test_ndjson_fd_and_socket();
#if PVU_HAS_ADAPTERS && defined(__linux__)
    test_linux_watch_self_fd();
#endif
    printf("test_ndjson_and_watch: ALL PASSED\n");
    return 0;
}
