#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PVU_CLI_PATH
#error "PVU_CLI_PATH must be defined"
#endif

static int run_and_capture(char *const argv[], char *err_buf, size_t err_cap, char *out_buf, size_t out_cap)
{
    int out_p[2];
    int err_p[2];
    assert(pipe(out_p) == 0);
    assert(pipe(err_p) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        close(out_p[0]);
        close(out_p[1]);
        close(err_p[0]);
        close(err_p[1]);
        execv(PVU_CLI_PATH, argv);
        _exit(127);
    }

    close(out_p[1]);
    close(err_p[1]);

    size_t out_len = 0u;
    size_t err_len = 0u;
    for (;;) {
        char tmp[1024];
        ssize_t n = read(out_p[0], tmp, sizeof(tmp));
        if (n <= 0) break;
        if (out_buf && out_len + 1u < out_cap) {
            size_t cp = ((size_t)n < out_cap - 1u - out_len) ? (size_t)n : (out_cap - 1u - out_len);
            memcpy(out_buf + out_len, tmp, cp);
            out_len += cp;
        }
    }
    for (;;) {
        char tmp[1024];
        ssize_t n = read(err_p[0], tmp, sizeof(tmp));
        if (n <= 0) break;
        if (err_buf && err_len + 1u < err_cap) {
            size_t cp = ((size_t)n < err_cap - 1u - err_len) ? (size_t)n : (err_cap - 1u - err_len);
            memcpy(err_buf + err_len, tmp, cp);
            err_len += cp;
        }
    }
    if (out_buf && out_cap > 0u) out_buf[out_len] = '\0';
    if (err_buf && err_cap > 0u) err_buf[err_len] = '\0';

    close(out_p[0]);
    close(err_p[0]);

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void test_help_and_version(void)
{
    char out[8192];
    char err[1024];

    char *argv_help[] = {PVU_CLI_PATH, "--help", NULL};
    assert(run_and_capture(argv_help, err, sizeof(err), out, sizeof(out)) == 0);
    assert(strstr(out, "--duplex-socket") != NULL);
    assert(strstr(out, "--progress-fd") != NULL);
    assert(strstr(out, "--watchfd") != NULL);

    char *argv_ver[] = {PVU_CLI_PATH, "--version", NULL};
    assert(run_and_capture(argv_ver, err, sizeof(err), out, sizeof(out)) == 0);
    assert(strstr(out, "pvui-cli") != NULL);
}

static void test_file_copy_json_and_progress_fd(void)
{
    char src_path[] = "/tmp/pvu_cli_src_XXXXXX";
    char dst_path[] = "/tmp/pvu_cli_dst_XXXXXX";
    int sfd = mkstemp(src_path);
    int dfd = mkstemp(dst_path);
    assert(sfd >= 0 && dfd >= 0);

    const size_t data_sz = 131072u;
    uint8_t *payload = malloc(data_sz);
    assert(payload != NULL);
    for (size_t i = 0; i < data_sz; ++i) {
        payload[i] = (uint8_t)((i * 31u + 7u) & 0xFFu);
    }
    assert(write(sfd, payload, data_sz) == (ssize_t)data_sz);
    close(sfd);
    close(dfd);

    char out[1024];
    char err[16384];
    char *argv_copy[] = {
        PVU_CLI_PATH, "--json", "-N", "copyjob", "-i", "0.02", "-o", dst_path, src_path, NULL
    };
    assert(run_and_capture(argv_copy, err, sizeof(err), out, sizeof(out)) == 0);
    assert(strstr(err, "\"label\":\"copyjob\"") != NULL);
    assert(strstr(err, "\"event\":\"finished\"") != NULL);
    assert(strstr(err, "\"percentage\":100.00") != NULL);

    uint8_t *verify = malloc(data_sz);
    assert(verify != NULL);
    int vfd = open(dst_path, O_RDONLY);
    assert(vfd >= 0);
    assert(read(vfd, verify, data_sz) == (ssize_t)data_sz);
    assert(memcmp(payload, verify, data_sz) == 0);
    close(vfd);
    free(verify);
    free(payload);

    /* Test --progress-fd with inherited pipe FD */
    int prog_pipe[2];
    assert(pipe(prog_pipe) == 0);
    char fd_str[16];
    snprintf(fd_str, sizeof(fd_str), "%d", prog_pipe[1]);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(prog_pipe[0]);
        char *argv_pfd[] = {
            PVU_CLI_PATH, "--json", "--progress-fd", fd_str, "-X", "-N", "pfdjob", src_path, NULL
        };
        execv(PVU_CLI_PATH, argv_pfd);
        _exit(127);
    }
    close(prog_pipe[1]);

    char pbuf[16384];
    size_t plen = 0u;
    for (;;) {
        ssize_t n = read(prog_pipe[0], pbuf + plen, sizeof(pbuf) - 1u - plen);
        if (n <= 0) break;
        plen += (size_t)n;
    }
    pbuf[plen] = '\0';
    close(prog_pipe[0]);

    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    assert(strstr(pbuf, "\"label\":\"pfdjob\"") != NULL);
    assert(strstr(pbuf, "\"event\":\"finished\"") != NULL);

    unlink(src_path);
    unlink(dst_path);
}

static void test_cli_duplex_cancel(void)
{
    char sock_path[] = "/tmp/pvu_cli_sock_XXXXXX";
    int tmp = mkstemp(sock_path);
    assert(tmp >= 0);
    close(tmp);
    unlink(sock_path);

    int srv_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(srv_fd >= 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1u);
    assert(bind(srv_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(srv_fd, 2) == 0);

    /* Empty stdin pipe stays open so pvui-cli blocks waiting for data */
    int in_pipe[2];
    assert(pipe(in_pipe) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(srv_fd);
        char *argv_dupl[] = {
            PVU_CLI_PATH, "--duplex-socket", sock_path, "-X", "-N", "remotecancel", NULL
        };
        execv(PVU_CLI_PATH, argv_dupl);
        _exit(127);
    }

    int cli_fd = accept(srv_fd, NULL, NULL);
    assert(cli_fd >= 0);

    const char *cmd = "{\"cmd\":\"cancel\"}\n";
    assert(send(cli_fd, cmd, strlen(cmd), 0) == (ssize_t)strlen(cmd));

    char sock_out[8192];
    size_t slen = 0u;
    for (;;) {
        struct pollfd pfd = {cli_fd, POLLIN, 0};
        int prc = poll(&pfd, 1, 2000);
        if (prc <= 0) break;
        ssize_t n = recv(cli_fd, sock_out + slen, sizeof(sock_out) - 1u - slen, 0);
        if (n <= 0) break;
        slen += (size_t)n;
        sock_out[slen] = '\0';
        if (strstr(sock_out, "\"event\":\"finished\"") != NULL) {
            break;
        }
    }

    assert(strstr(sock_out, "\"cmd\":\"cancel\",\"ok\":true") != NULL);
    assert(strstr(sock_out, "\"session_state\":\"cancelled\"") != NULL);

    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 3);

    close(in_pipe[0]);
    close(in_pipe[1]);
    close(cli_fd);
    close(srv_fd);
    unlink(sock_path);
}

int main(void)
{
    test_help_and_version();
    test_file_copy_json_and_progress_fd();
    test_cli_duplex_cancel();
    printf("test_cli_e2e: ALL PASSED\n");
    return 0;
}
