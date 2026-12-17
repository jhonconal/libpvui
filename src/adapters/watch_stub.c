#include "internal.h"

#include <string.h>

void pvu_watch_config_init(pvu_watch_config_t *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size      = (uint32_t)sizeof(pvu_watch_config_t);
    cfg->poll_interval_ms = 100u;
    cfg->closed_linger_ms = 1000u;
}

pvu_status_t pvu_watch_run(pvu_session_t session, const pvu_watch_config_t *cfg)
{
    (void)session;
    (void)cfg;
    return PVU_ERR_NOT_SUPPORTED;
}
