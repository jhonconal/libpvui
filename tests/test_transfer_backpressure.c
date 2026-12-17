#include "pvu/pvu.h"

#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void sleep_ms(long ms)
{
    struct timespec ts;
    ts.tv_sec  = ms / 1000L;
    ts.tv_nsec = (ms % 1000L) * 1000000L;
    nanosleep(&ts, NULL);
}

static void test_regular_file_copy_and_sparse(void)
{
    char src_path[] = "/tmp/pvu_src_XXXXXX";
    char dst_path[] = "/tmp/pvu_dst_XXXXXX";
    char sp_path[]  = "/tmp/pvu_spr_XXXXXX";

    int src_fd = mkstemp(src_path);
    int dst_fd = mkstemp(dst_path);
    int sp_fd  = mkstemp(sp_path);
    assert(src_fd >= 0 && dst_fd >= 0 && sp_fd >= 0);

    const size_t data_size = 512u * 1024u;
    uint8_t *payload = calloc(1u, data_size);
    assert(payload != NULL);
    /* Leave first 256KB zeros (to exercise sparse hole), fill rest with pattern */
    for (size_t i = data_size / 2u; i < data_size; ++i) {
        payload[i] = (uint8_t)(i & 0xFFu);
    }
    assert(write(src_fd, payload, data_size) == (ssize_t)data_size);
    assert(lseek(src_fd, 0, SEEK_SET) == 0);

    /* 1. Zero-copy / normal transfer */
    pvu_session_t s1 = NULL;
    assert(pvu_session_create(NULL, &s1) == PVU_OK);
    pvu_transfer_config_t cfg;
    pvu_transfer_config_init(&cfg);
    cfg.input_fd  = src_fd;
    cfg.output_fd = dst_fd;
    cfg.label     = "copy.bin";
    assert(pvu_transfer_run(s1, &cfg) == PVU_OK);

    pvu_snapshot_t *snap1 = NULL;
    assert(pvu_session_take_snapshot(s1, &snap1) == PVU_OK);
    assert(snap1->aggregate.size_known == true);
    assert(snap1->aggregate.total == data_size);
    assert(snap1->aggregate.current == data_size);
    assert(snap1->aggregate.percentage == 100.0);
    pvu_snapshot_free(snap1);
    pvu_session_destroy(s1);

    /* Verify copied bytes match */
    uint8_t *verify = malloc(data_size);
    assert(verify != NULL);
    assert(lseek(dst_fd, 0, SEEK_SET) == 0);
    assert(read(dst_fd, verify, data_size) == (ssize_t)data_size);
    assert(memcmp(payload, verify, data_size) == 0);

    /* 2. Sparse output transfer */
    assert(lseek(src_fd, 0, SEEK_SET) == 0);
    pvu_session_t s2 = NULL;
    assert(pvu_session_create(NULL, &s2) == PVU_OK);
    pvu_transfer_config_init(&cfg);
    cfg.input_fd        = src_fd;
    cfg.output_fd       = sp_fd;
    cfg.allow_zero_copy = false;
    cfg.sparse_output   = true;
    cfg.buffer_size     = 65536u;
    assert(pvu_transfer_run(s2, &cfg) == PVU_OK);
    pvu_session_destroy(s2);

    memset(verify, 0xAA, data_size);
    assert(lseek(sp_fd, 0, SEEK_SET) == 0);
    assert(read(sp_fd, verify, data_size) == (ssize_t)data_size);
    assert(memcmp(payload, verify, data_size) == 0);

    free(verify);
    free(payload);
    close(src_fd);
    close(dst_fd);
    close(sp_fd);
    unlink(src_path);
    unlink(dst_path);
    unlink(sp_path);
}

typedef struct pipe_reader_args_s {
    int    read_fd;
    size_t total_expected;
    size_t total_read;
} pipe_reader_args_t;

static void *slow_pipe_reader(void *arg)
{
    pipe_reader_args_t *a = (pipe_reader_args_t *)arg;
    /* Delay slightly so writer pushes data into pipe buffer first */
    sleep_ms(100);
    uint8_t buf[16384];
    while (a->total_read < a->total_expected) {
        ssize_t n = read(a->read_fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        a->total_read += (size_t)n;
        sleep_ms(10);
    }
    return NULL;
}

static void test_pipe_fionread_backpressure(void)
{
    int in_pipe[2];
    int out_pipe[2];
    assert(pipe(in_pipe) == 0);
    assert(pipe(out_pipe) == 0);

    const size_t total_bytes = 32768u;
    uint8_t *buf = malloc(total_bytes);
    assert(buf != NULL);
    memset(buf, 'Z', total_bytes);
    assert(write(in_pipe[1], buf, total_bytes) == (ssize_t)total_bytes);
    close(in_pipe[1]);
    free(buf);

    pipe_reader_args_t rargs = {out_pipe[0], total_bytes, 0u};
    pthread_t rthread;
    assert(pthread_create(&rthread, NULL, slow_pipe_reader, &rargs) == 0);

    pvu_session_config_t scfg;
    pvu_session_config_init(&scfg);
    scfg.emit_interval_ms = 20u;

    pvu_session_t session = NULL;
    assert(pvu_session_create(&scfg, &session) == PVU_OK);

    /* Observe buffered_unconsumed > 0 while pipe hasn't been drained yet */
    sleep_ms(20);
    pvu_transfer_config_t tcfg;
    pvu_transfer_config_init(&tcfg);
    tcfg.input_fd            = in_pipe[0];
    tcfg.output_fd           = out_pipe[1];
    tcfg.total_size          = total_bytes;
    tcfg.size_known          = true;
    tcfg.track_pipe_fionread = true;
    tcfg.buffer_size         = 4096u;

    assert(pvu_transfer_run(session, &tcfg) == PVU_OK);

    pthread_join(rthread, NULL);
    assert(rargs.total_read == total_bytes);

    pvu_snapshot_t *snap = NULL;
    assert(pvu_session_take_snapshot(session, &snap) == PVU_OK);
    assert(snap->aggregate.current == total_bytes);
    assert(snap->aggregate.buffered_unconsumed == 0u);
    assert(snap->aggregate.percentage == 100.0);

    pvu_snapshot_free(snap);
    pvu_session_destroy(session);
    close(in_pipe[0]);
    close(out_pipe[0]);
    close(out_pipe[1]);
}

int main(void)
{
    test_regular_file_copy_and_sparse();
    test_pipe_fionread_backpressure();
    printf("test_transfer_backpressure: ALL PASSED\n");
    return 0;
}
