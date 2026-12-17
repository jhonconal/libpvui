#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

void pvu_transfer_config_init(pvu_transfer_config_t *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size         = (uint32_t)sizeof(pvu_transfer_config_t);
    cfg->input_fd            = -1;
    cfg->output_fd           = -1;
    cfg->read_fn             = NULL;
    cfg->write_fn            = NULL;
    cfg->stream_ctx          = NULL;
    cfg->label               = NULL;
    cfg->total_size          = 0u;
    cfg->size_known          = false;
    cfg->buffer_size         = 0u;
    cfg->allow_zero_copy     = true;
    cfg->track_pipe_fionread = true;
    cfg->stop_at_size        = false;
    cfg->sparse_output       = false;
    cfg->sync_after_write    = false;
    cfg->discard_output      = false;
    cfg->skip_errors_limit   = 0u;
}

static bool pvu_detect_fd_size(int fd, uint64_t *out_size)
{
    if (fd < 0 || !out_size) {
        return false;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0) {
        return false;
    }
    if (S_ISREG(sb.st_mode)) {
        off_t cur = lseek(fd, 0, SEEK_CUR);
        if (cur >= 0 && sb.st_size >= cur) {
            *out_size = (uint64_t)(sb.st_size - cur);
        } else if (sb.st_size >= 0) {
            *out_size = (uint64_t)sb.st_size;
        } else {
            return false;
        }
        return true;
    }
    if (S_ISBLK(sb.st_mode)) {
        off_t cur = lseek(fd, 0, SEEK_CUR);
        off_t end = lseek(fd, 0, SEEK_END);
        if (cur >= 0) {
            (void)lseek(fd, cur, SEEK_SET);
        }
        if (end >= 0) {
            *out_size = (uint64_t)end;
            return true;
        }
    }
    return false;
}

static bool pvu_buffer_is_all_zero(const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (buf[i] != 0u) {
            return false;
        }
    }
    return true;
}

static uint64_t pvu_query_pipe_unconsumed(int output_fd)
{
#ifdef FIONREAD
    int pending = 0;
    if (output_fd >= 0 && ioctl(output_fd, FIONREAD, &pending) == 0 && pending > 0) {
        return (uint64_t)pending;
    }
#else
    (void)output_fd;
#endif
    return 0u;
}

static bool pvu_pipe_has_no_reader(int output_fd)
{
    if (output_fd < 0) {
        return true;
    }
    struct pollfd pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.fd     = output_fd;
    pfd.events = POLLOUT;
    int rc     = poll(&pfd, 1, 0);
    if (rc <= 0) {
        return false;
    }
    if ((pfd.revents & (POLLERR | POLLHUP)) != 0) {
        return true;
    }
    return false;
}

/* Wait until fd is ready for `events` or session wakeup fires or timeout elapses.
 * Returns 1 if fd is ready, 0 on timeout (progress tick), -1 on cancel, -2 on error. */
static int pvu_wait_fd_or_wakeup(pvu_session_t session, int fd, short events, int timeout_ms)
{
    int wfd = pvu_session_wakeup_fd(session);
    struct pollfd pfds[2];
    nfds_t nfds = 0;

    pfds[nfds].fd      = fd;
    pfds[nfds].events  = events;
    pfds[nfds].revents = 0;
    nfds++;

    if (wfd >= 0) {
        pfds[nfds].fd      = wfd;
        pfds[nfds].events  = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }

    int rc = poll(pfds, nfds, timeout_ms);
    if (rc < 0) {
        if (errno == EINTR) {
            return 0;
        }
        return -2;
    }
    if (nfds == 2 && (pfds[1].revents & POLLIN) != 0) {
        pvu_session_wakeup_drain(session);
        if (pvu_session_is_cancelled(session)) {
            return -1;
        }
        return 0;
    }
    if (rc == 0) {
        return 0;
    }
    if ((pfds[0].revents & (events | POLLHUP | POLLERR)) != 0) {
        return 1;
    }
    return 0;
}

pvu_status_t pvu_transfer_run(pvu_session_t session, const pvu_transfer_config_t *cfg)
{
    if (!session || !cfg) {
        return PVU_ERR_INVALID_ARG;
    }
    if (cfg->struct_size != sizeof(pvu_transfer_config_t)) {
        return PVU_ERR_ABI_MISMATCH;
    }
    if (cfg->input_fd < 0 && !cfg->read_fn) {
        return PVU_ERR_INVALID_ARG;
    }
    if (!cfg->discard_output && cfg->output_fd < 0 && !cfg->write_fn) {
        return PVU_ERR_INVALID_ARG;
    }

    bool in_is_reg   = false;
    bool out_is_reg  = false;
    bool out_is_pipe = false;
    bool out_seekable = false;

    if (cfg->input_fd >= 0) {
        struct stat sb_in;
        if (fstat(cfg->input_fd, &sb_in) == 0) {
            in_is_reg = S_ISREG(sb_in.st_mode);
        }
    }
    if (!cfg->discard_output && cfg->output_fd >= 0) {
        struct stat sb_out;
        if (fstat(cfg->output_fd, &sb_out) == 0) {
            out_is_reg  = S_ISREG(sb_out.st_mode);
            out_is_pipe = S_ISFIFO(sb_out.st_mode);
        }
        if (out_is_reg && lseek(cfg->output_fd, 0, SEEK_CUR) >= 0) {
            out_seekable = true;
        }
    }

    uint64_t total_size = cfg->total_size;
    bool size_known     = cfg->size_known;
    if (!size_known && total_size == 0u) {
        uint64_t detected = 0u;
        if (cfg->input_fd >= 0 && pvu_detect_fd_size(cfg->input_fd, &detected)) {
            total_size = detected;
            size_known = true;
        } else if (!cfg->discard_output && cfg->output_fd >= 0) {
            struct stat sb_out;
            if (fstat(cfg->output_fd, &sb_out) == 0 && S_ISBLK(sb_out.st_mode)) {
                if (pvu_detect_fd_size(cfg->output_fd, &detected)) {
                    total_size = detected;
                    size_known = true;
                }
            }
        }
    }

    pvu_item_config_t icfg;
    pvu_item_config_init(&icfg);
    icfg.label      = cfg->label ? cfg->label : "transfer";
    icfg.unit       = PVU_UNIT_BYTES;
    icfg.total      = size_known ? total_size : 0u;
    icfg.size_known = size_known;

    pvu_item_t item = NULL;
    pvu_status_t st = pvu_session_add_item(session, &icfg, &item);
    if (st != PVU_OK) {
        return st;
    }

    size_t buf_size = (cfg->buffer_size > 0u) ? cfg->buffer_size : 262144u;
    if (buf_size < 4096u) {
        buf_size = 4096u;
    }

    uint8_t *buf = malloc(buf_size);
    if (!buf) {
        (void)pvu_item_fail(item, PVU_ERR_NO_MEMORY, ENOMEM, "transfer buffer allocation failed");
        (void)pvu_session_finish(session);
        return PVU_ERR_NO_MEMORY;
    }

    bool use_cfr = cfg->allow_zero_copy && !cfg->discard_output && !cfg->sparse_output &&
                   cfg->input_fd >= 0 && cfg->output_fd >= 0 && in_is_reg && out_is_reg;
    bool last_was_hole   = false;
    uint64_t total_read  = 0u;
    uint64_t total_written = 0u;
    uint32_t consec_read_errs = 0u;
    pvu_status_t final_status = PVU_OK;
    int32_t final_errno       = 0;
    const char *final_err_msg = NULL;

    for (;;) {
        if (pvu_session_is_cancelled(session)) {
            final_status = PVU_ERR_CANCELLED;
            break;
        }
        if (pvu_session_wait_if_paused(session, -1) == PVU_ERR_CANCELLED) {
            final_status = PVU_ERR_CANCELLED;
            break;
        }
        if (cfg->stop_at_size && size_known && total_read >= total_size) {
            break;
        }

        size_t want = buf_size;
        if (cfg->stop_at_size && size_known) {
            uint64_t rem = total_size - total_read;
            if (rem < want) {
                want = (size_t)rem;
            }
        }
        if (want == 0u) {
            break;
        }

        /* Optional zero-copy path via copy_file_range */
        if (use_cfr) {
            size_t cfr_chunk = (want > 65536u) ? 65536u : want;
            pvu_status_t tst = pvu_session_throttle_acquire(session, (uint64_t)cfr_chunk);
            if (tst == PVU_ERR_CANCELLED) {
                final_status = PVU_ERR_CANCELLED;
                break;
            }
            ssize_t copied = copy_file_range(cfg->input_fd, NULL, cfg->output_fd, NULL, cfr_chunk, 0u);
            if (copied > 0) {
                total_read    += (uint64_t)copied;
                total_written += (uint64_t)copied;
                (void)pvu_item_set_current(item, total_written);
                if (cfg->sync_after_write) {
                    (void)fdatasync(cfg->output_fd);
                }
                continue;
            }
            if (copied == 0) {
                break; /* EOF */
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EXDEV || errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP) {
                use_cfr = false;
                /* Fall through to standard read/write */
            } else {
                final_status  = PVU_ERR_IO;
                final_errno   = errno;
                final_err_msg = "copy_file_range failed";
                break;
            }
        }

        /* Wait for readable input if non-regular fd (pipe/socket) */
        if (cfg->input_fd >= 0 && !in_is_reg) {
            int wrc = pvu_wait_fd_or_wakeup(session, cfg->input_fd, POLLIN, 50);
            if (wrc == -1) {
                final_status = PVU_ERR_CANCELLED;
                break;
            }
            if (wrc == -2) {
                final_status  = PVU_ERR_IO;
                final_errno   = errno;
                final_err_msg = "poll input failed";
                break;
            }
            if (wrc == 0) {
                pvu_session_emit_tick(session);
                continue;
            }
        }

        ptrdiff_t nread = 0;
        int32_t rd_errno = 0;
        if (cfg->read_fn) {
            nread = cfg->read_fn(cfg->stream_ctx, buf, want, &rd_errno);
        } else {
            ssize_t r = read(cfg->input_fd, buf, want);
            if (r < 0) {
                rd_errno = errno;
            }
            nread = (ptrdiff_t)r;
        }

        if (nread < 0) {
            if (rd_errno == EINTR || rd_errno == EAGAIN || rd_errno == EWOULDBLOCK) {
                pvu_session_emit_tick(session);
                continue;
            }
            if (cfg->skip_errors_limit > 0u && consec_read_errs < cfg->skip_errors_limit) {
                consec_read_errs++;
                if (cfg->input_fd >= 0) {
                    (void)lseek(cfg->input_fd, (off_t)want, SEEK_CUR);
                }
                continue;
            }
            final_status  = PVU_ERR_IO;
            final_errno   = rd_errno;
            final_err_msg = "read failed";
            break;
        }

        consec_read_errs = 0u;
        if (nread == 0) {
            break; /* EOF */
        }

        total_read += (uint64_t)nread;

        if (cfg->discard_output) {
            pvu_status_t tst = pvu_session_throttle_acquire(session, (uint64_t)nread);
            if (tst == PVU_ERR_CANCELLED) {
                final_status = PVU_ERR_CANCELLED;
                break;
            }
            total_written += (uint64_t)nread;
            (void)pvu_item_set_current(item, total_written);
            continue;
        }

        if (cfg->sparse_output && out_seekable && cfg->output_fd >= 0 &&
            pvu_buffer_is_all_zero(buf, (size_t)nread)) {
            if (lseek(cfg->output_fd, (off_t)nread, SEEK_CUR) >= 0) {
                last_was_hole = true;
                pvu_status_t tst = pvu_session_throttle_acquire(session, (uint64_t)nread);
                if (tst == PVU_ERR_CANCELLED) {
                    final_status = PVU_ERR_CANCELLED;
                    break;
                }
                total_written += (uint64_t)nread;
                (void)pvu_item_set_current(item, total_written);
                continue;
            }
        }

        size_t written_offset = 0u;
        while (written_offset < (size_t)nread) {
            if (pvu_session_is_cancelled(session)) {
                final_status = PVU_ERR_CANCELLED;
                break;
            }
            if (pvu_session_wait_if_paused(session, -1) == PVU_ERR_CANCELLED) {
                final_status = PVU_ERR_CANCELLED;
                break;
            }

            size_t chunk = (size_t)nread - written_offset;
            if (chunk > 65536u) {
                chunk = 65536u;
            }

            if (cfg->output_fd >= 0 && !out_is_reg) {
                int wrc = pvu_wait_fd_or_wakeup(session, cfg->output_fd, POLLOUT, 50);
                if (wrc == -1) {
                    final_status = PVU_ERR_CANCELLED;
                    break;
                }
                if (wrc == -2) {
                    final_status  = PVU_ERR_IO;
                    final_errno   = errno;
                    final_err_msg = "poll output failed";
                    break;
                }
                if (wrc == 0) {
                    if (out_is_pipe && cfg->track_pipe_fionread) {
                        uint64_t pending = pvu_query_pipe_unconsumed(cfg->output_fd);
                        (void)pvu_item_set_buffered(item, pending);
                    }
                    pvu_session_emit_tick(session);
                    continue;
                }
            }

            pvu_status_t tst = pvu_session_throttle_acquire(session, (uint64_t)chunk);
            if (tst == PVU_ERR_CANCELLED) {
                final_status = PVU_ERR_CANCELLED;
                break;
            }

            ptrdiff_t nw = 0;
            int32_t wr_errno = 0;
            if (cfg->write_fn) {
                nw = cfg->write_fn(cfg->stream_ctx, buf + written_offset, chunk, &wr_errno);
            } else {
                ssize_t w = write(cfg->output_fd, buf + written_offset, chunk);
                if (w < 0) {
                    wr_errno = errno;
                }
                nw = (ptrdiff_t)w;
            }

            if (nw < 0) {
                if (wr_errno == EINTR || wr_errno == EAGAIN || wr_errno == EWOULDBLOCK) {
                    continue;
                }
                final_status  = PVU_ERR_IO;
                final_errno   = wr_errno;
                final_err_msg = "write failed";
                break;
            }
            if (nw == 0) {
                final_status  = PVU_ERR_IO;
                final_errno   = EPIPE;
                final_err_msg = "zero-byte write";
                break;
            }

            last_was_hole   = false;
            written_offset += (size_t)nw;
            total_written  += (uint64_t)nw;

            if (out_is_pipe && cfg->track_pipe_fionread) {
                uint64_t pending = pvu_query_pipe_unconsumed(cfg->output_fd);
                (void)pvu_item_set_buffered(item, pending);
            }
            (void)pvu_item_set_current(item, total_written);
        }

        if (final_status != PVU_OK) {
            break;
        }
        if (cfg->sync_after_write && cfg->output_fd >= 0) {
            (void)fdatasync(cfg->output_fd);
        }
    }

    if (final_status == PVU_OK && last_was_hole && cfg->output_fd >= 0 && out_seekable) {
        if (lseek(cfg->output_fd, -1, SEEK_CUR) >= 0) {
            uint8_t zero = 0u;
            ssize_t zw = write(cfg->output_fd, &zero, 1u);
            (void)zw;
        }
    }

    /* Wait for downstream pipe drain if tracking FIONREAD */
    if (final_status == PVU_OK && out_is_pipe && cfg->track_pipe_fionread) {
        int wfd = pvu_session_wakeup_fd(session);
        for (;;) {
            if (pvu_session_is_cancelled(session)) {
                final_status = PVU_ERR_CANCELLED;
                break;
            }
            uint64_t pending = pvu_query_pipe_unconsumed(cfg->output_fd);
            if (pending == 0u || pvu_pipe_has_no_reader(cfg->output_fd)) {
                (void)pvu_item_set_buffered(item, 0u);
                break;
            }
            (void)pvu_item_set_buffered(item, pending);
            pvu_session_emit_tick(session);

            if (wfd >= 0) {
                struct pollfd pfd;
                memset(&pfd, 0, sizeof(pfd));
                pfd.fd     = wfd;
                pfd.events = POLLIN;
                int prc    = poll(&pfd, 1, 30);
                if (prc > 0 && (pfd.revents & POLLIN) != 0) {
                    pvu_session_wakeup_drain(session);
                }
            } else {
                pvu_sleep_ns(30000000LL);
            }
        }
    }

    free(buf);

    if (final_status == PVU_ERR_CANCELLED) {
        (void)pvu_item_finish(item);
        (void)pvu_session_finish(session);
        return PVU_ERR_CANCELLED;
    }
    if (final_status != PVU_OK) {
        (void)pvu_item_fail(item, final_status, final_errno, final_err_msg);
        (void)pvu_session_finish(session);
        return final_status;
    }

    (void)pvu_item_finish(item);
    (void)pvu_session_finish(session);
    return PVU_OK;
}
