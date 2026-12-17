#include "internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void pvu_watch_config_init(pvu_watch_config_t *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size      = (uint32_t)sizeof(pvu_watch_config_t);
    cfg->targets          = NULL;
    cfg->target_count     = 0u;
    cfg->poll_interval_ms = 100u;
    cfg->closed_linger_ms = 1000u;
}

typedef struct pvu_watched_fd_s {
    int64_t    pid;
    int32_t    fd;
    dev_t      dev;
    ino_t      ino;
    pvu_item_t item;
    uint64_t   total_size;
    bool       size_known;
    bool       closed;
    bool       retired;
    int64_t    closed_at_ns;
    bool       seen_this_scan;
} pvu_watched_fd_t;

static bool pvu_read_fdinfo_pos(int64_t pid, int32_t fd, uint64_t *out_pos)
{
    char path[128];
    snprintf(path, sizeof(path), "/proc/%lld/fdinfo/%d", (long long)pid, (int)fd);
    FILE *fp = fopen(path, "r");
    if (!fp) {
        return false;
    }
    char line[256];
    bool found = false;
    while (fgets(line, sizeof(line), fp) != NULL) {
        unsigned long long pos = 0;
        if (sscanf(line, "pos: %llu", &pos) == 1) {
            *out_pos = (uint64_t)pos;
            found = true;
            break;
        }
    }
    (void)fclose(fp);
    return found;
}

static bool pvu_inspect_target_fd(int64_t pid,
                                  int32_t fd,
                                  char *link_buf,
                                  size_t link_buf_size,
                                  dev_t *out_dev,
                                  ino_t *out_ino,
                                  uint64_t *out_size,
                                  bool *out_size_known)
{
    char fd_path[128];
    snprintf(fd_path, sizeof(fd_path), "/proc/%lld/fd/%d", (long long)pid, (int)fd);

    ssize_t len = readlink(fd_path, link_buf, link_buf_size - 1u);
    if (len < 0) {
        return false;
    }
    link_buf[len] = '\0';

    /* Skip pseudo paths / procfs itself */
    if (strncmp(link_buf, "/proc/", 6) == 0 ||
        strncmp(link_buf, "pipe:", 5) == 0 ||
        strncmp(link_buf, "socket:", 7) == 0 ||
        strncmp(link_buf, "anon_inode:", 11) == 0) {
        return false;
    }

    struct stat sb;
    if (stat(fd_path, &sb) != 0) {
        return false;
    }
    if (!S_ISREG(sb.st_mode) && !S_ISBLK(sb.st_mode)) {
        return false;
    }

    *out_dev = sb.st_dev;
    *out_ino = sb.st_ino;

    if (S_ISREG(sb.st_mode)) {
        *out_size       = (sb.st_size >= 0) ? (uint64_t)sb.st_size : 0u;
        *out_size_known = true;
    } else {
        *out_size       = 0u;
        *out_size_known = false;
        int bfd = open(link_buf, O_RDONLY);
        if (bfd >= 0) {
            off_t end = lseek(bfd, 0, SEEK_END);
            if (end >= 0) {
                *out_size       = (uint64_t)end;
                *out_size_known = true;
            }
            (void)close(bfd);
        }
    }
    return true;
}

static pvu_watched_fd_t *pvu_find_watched(pvu_watched_fd_t *arr, size_t count, int64_t pid, int32_t fd)
{
    for (size_t i = 0; i < count; ++i) {
        if (!arr[i].retired && arr[i].pid == pid && arr[i].fd == fd) {
            return &arr[i];
        }
    }
    return NULL;
}

static pvu_status_t pvu_track_or_update_fd(pvu_session_t session,
                                           pvu_watched_fd_t **arr,
                                           size_t *count,
                                           size_t *cap,
                                           int64_t pid,
                                           int32_t fd,
                                           int64_t now_ns)
{
    char link_buf[PATH_MAX];
    dev_t dev = 0;
    ino_t ino = 0;
    uint64_t size = 0u;
    bool size_known = false;

    if (!pvu_inspect_target_fd(pid, fd, link_buf, sizeof(link_buf), &dev, &ino, &size, &size_known)) {
        return PVU_ERR_NOT_FOUND;
    }

    uint64_t pos = 0u;
    if (!pvu_read_fdinfo_pos(pid, fd, &pos)) {
        return PVU_ERR_NOT_FOUND;
    }

    pvu_watched_fd_t *existing = pvu_find_watched(*arr, *count, pid, fd);
    if (existing) {
        if (existing->dev != dev || existing->ino != ino || existing->closed) {
            /* FD was reopened on a different file; retire old item */
            (void)pvu_item_set_os_meta(existing->item, pid, fd, true);
            (void)pvu_item_finish(existing->item);
            existing->retired = true;
            existing = NULL;
        }
    }

    if (!existing) {
        if (*count == *cap) {
            size_t new_cap = (*cap == 0u) ? 8u : (*cap * 2u);
            pvu_watched_fd_t *tmp = realloc(*arr, new_cap * sizeof(*tmp));
            if (!tmp) {
                return PVU_ERR_NO_MEMORY;
            }
            *arr = tmp;
            *cap = new_cap;
        }

        char label[128];
        snprintf(label, sizeof(label), "pid:%lld fd:%d", (long long)pid, (int)fd);

        pvu_item_config_t icfg;
        pvu_item_config_init(&icfg);
        icfg.label          = label;
        icfg.resource_path  = link_buf;
        icfg.unit           = PVU_UNIT_BYTES;
        icfg.total          = size;
        icfg.size_known     = size_known;
        icfg.initial_offset = pos;

        pvu_item_t item = NULL;
        pvu_status_t st = pvu_session_add_item(session, &icfg, &item);
        if (st != PVU_OK) {
            return st;
        }
        (void)pvu_item_set_os_meta(item, pid, fd, false);

        pvu_watched_fd_t *entry = &((*arr)[(*count)++]);
        memset(entry, 0, sizeof(*entry));
        entry->pid            = pid;
        entry->fd             = fd;
        entry->dev            = dev;
        entry->ino            = ino;
        entry->item           = item;
        entry->total_size     = size;
        entry->size_known     = size_known;
        entry->seen_this_scan = true;
        return PVU_OK;
    }

    (void)now_ns;
    existing->seen_this_scan = true;
    if (size_known && size != existing->total_size) {
        existing->total_size = size;
        (void)pvu_item_set_total(existing->item, size, true);
    }
    (void)pvu_item_set_current(existing->item, pos);
    return PVU_OK;
}

pvu_status_t pvu_watch_run(pvu_session_t session, const pvu_watch_config_t *cfg)
{
    if (!session || !cfg || !cfg->targets || cfg->target_count == 0u) {
        return PVU_ERR_INVALID_ARG;
    }
    if (cfg->struct_size != sizeof(pvu_watch_config_t)) {
        return PVU_ERR_ABI_MISMATCH;
    }

    uint32_t poll_ms   = (cfg->poll_interval_ms > 0u) ? cfg->poll_interval_ms : 100u;
    int64_t linger_ns  = (int64_t)cfg->closed_linger_ms * 1000000LL;

    pvu_watched_fd_t *watched = NULL;
    size_t watched_count      = 0u;
    size_t watched_cap        = 0u;
    pvu_status_t ret          = PVU_OK;

    bool *target_done = calloc(cfg->target_count, sizeof(bool));
    if (!target_done) {
        return PVU_ERR_NO_MEMORY;
    }

    int wfd = pvu_session_wakeup_fd(session);

    for (;;) {
        if (pvu_session_is_cancelled(session)) {
            ret = PVU_ERR_CANCELLED;
            break;
        }
        if (pvu_session_wait_if_paused(session, -1) == PVU_ERR_CANCELLED) {
            ret = PVU_ERR_CANCELLED;
            break;
        }

        int64_t now_ns = pvu_clock_monotonic_ns();
        for (size_t i = 0; i < watched_count; ++i) {
            watched[i].seen_this_scan = false;
        }

        bool any_target_alive = false;

        for (size_t t = 0; t < cfg->target_count; ++t) {
            if (target_done[t]) {
                continue;
            }
            int64_t pid = cfg->targets[t].pid;
            int32_t fd  = cfg->targets[t].fd;

            if (pid <= 0 || kill((pid_t)pid, 0) != 0) {
                target_done[t] = true;
                continue;
            }

            if (fd >= 0) {
                pvu_status_t tst = pvu_track_or_update_fd(session,
                                                          &watched,
                                                          &watched_count,
                                                          &watched_cap,
                                                          pid,
                                                          fd,
                                                          now_ns);
                if (tst == PVU_OK) {
                    any_target_alive = true;
                } else {
                    target_done[t] = true;
                }
            } else {
                char dir_path[128];
                snprintf(dir_path, sizeof(dir_path), "/proc/%lld/fd", (long long)pid);
                DIR *dir = opendir(dir_path);
                if (!dir) {
                    target_done[t] = true;
                    continue;
                }
                any_target_alive = true;
                struct dirent *ent;
                while ((ent = readdir(dir)) != NULL) {
                    if (ent->d_name[0] == '.') {
                        continue;
                    }
                    char *endptr = NULL;
                    long parsed  = strtol(ent->d_name, &endptr, 10);
                    if (endptr == ent->d_name || *endptr != '\0' || parsed < 0 || parsed > INT32_MAX) {
                        continue;
                    }
                    (void)pvu_track_or_update_fd(session,
                                                 &watched,
                                                 &watched_count,
                                                 &watched_cap,
                                                 pid,
                                                 (int32_t)parsed,
                                                 now_ns);
                }
                (void)closedir(dir);
            }
        }

        bool any_lingering = false;
        for (size_t i = 0; i < watched_count; ++i) {
            pvu_watched_fd_t *w = &watched[i];
            if (w->retired) {
                continue;
            }
            if (!w->seen_this_scan) {
                if (!w->closed) {
                    w->closed       = true;
                    w->closed_at_ns = now_ns;
                    (void)pvu_item_set_os_meta(w->item, w->pid, w->fd, true);
                    (void)pvu_item_finish(w->item);
                }
                if ((now_ns - w->closed_at_ns) >= linger_ns) {
                    w->retired = true;
                } else {
                    any_lingering = true;
                }
            }
        }

        pvu_session_emit_tick(session);

        if (!any_target_alive && !any_lingering) {
            break;
        }

        if (wfd >= 0) {
            struct pollfd pfd;
            memset(&pfd, 0, sizeof(pfd));
            pfd.fd     = wfd;
            pfd.events = POLLIN;
            int prc    = poll(&pfd, 1, (int)poll_ms);
            if (prc > 0 && (pfd.revents & POLLIN) != 0) {
                pvu_session_wakeup_drain(session);
            }
        } else {
            pvu_sleep_ns((int64_t)poll_ms * 1000000LL);
        }
    }

    free(watched);
    free(target_done);

    if (ret == PVU_ERR_CANCELLED) {
        (void)pvu_session_finish(session);
        return PVU_ERR_CANCELLED;
    }
    (void)pvu_session_finish(session);
    return ret;
}
