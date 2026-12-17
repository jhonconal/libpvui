#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/eventfd.h>
#endif

pvu_status_t pvu_wakeup_init(pvu_wakeup_t *w)
{
    if (!w) {
        return PVU_ERR_INVALID_ARG;
    }
    w->read_fd    = -1;
    w->write_fd   = -1;
    w->is_eventfd = false;

#if defined(__linux__)
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd >= 0) {
        w->read_fd    = efd;
        w->write_fd   = efd;
        w->is_eventfd = true;
        return PVU_OK;
    }
#endif

    int fds[2] = {-1, -1};
    if (pipe(fds) != 0) {
        return PVU_ERR_IO;
    }
    for (int i = 0; i < 2; ++i) {
        int flags = fcntl(fds[i], F_GETFL);
        if (flags >= 0) {
            (void)fcntl(fds[i], F_SETFL, flags | O_NONBLOCK);
        }
        int fdflags = fcntl(fds[i], F_GETFD);
        if (fdflags >= 0) {
            (void)fcntl(fds[i], F_SETFD, fdflags | FD_CLOEXEC);
        }
    }
    w->read_fd  = fds[0];
    w->write_fd = fds[1];
    return PVU_OK;
}

void pvu_wakeup_destroy(pvu_wakeup_t *w)
{
    if (!w) {
        return;
    }
    if (w->is_eventfd) {
        if (w->read_fd >= 0) {
            (void)close(w->read_fd);
        }
    } else {
        if (w->read_fd >= 0) {
            (void)close(w->read_fd);
        }
        if (w->write_fd >= 0) {
            (void)close(w->write_fd);
        }
    }
    w->read_fd  = -1;
    w->write_fd = -1;
}

void pvu_wakeup_signal(pvu_wakeup_t *w)
{
    if (!w || w->write_fd < 0) {
        return;
    }
    if (w->is_eventfd) {
        uint64_t val = 1;
        ssize_t n;
        do {
            n = write(w->write_fd, &val, sizeof(val));
        } while (n < 0 && errno == EINTR);
    } else {
        uint8_t byte = 1;
        ssize_t n;
        do {
            n = write(w->write_fd, &byte, sizeof(byte));
        } while (n < 0 && errno == EINTR);
    }
}

void pvu_wakeup_drain(pvu_wakeup_t *w)
{
    if (!w || w->read_fd < 0) {
        return;
    }
    if (w->is_eventfd) {
        uint64_t val = 0;
        ssize_t n;
        do {
            n = read(w->read_fd, &val, sizeof(val));
        } while ((n > 0) || (n < 0 && errno == EINTR));
    } else {
        uint8_t buf[64];
        ssize_t n;
        do {
            n = read(w->read_fd, buf, sizeof(buf));
        } while ((n > 0) || (n < 0 && errno == EINTR));
    }
}

int pvu_wakeup_fd(const pvu_wakeup_t *w)
{
    return w ? w->read_fd : -1;
}
