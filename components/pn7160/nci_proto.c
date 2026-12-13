#include "nci_proto.h"
#include <stdio.h>

const uint8_t nci_cmd_set_rats_tb1[7] = {
    0x20, 0x02, 0x04, 0x01, NCI_CFG_LI_A_RATS_TB1, 0x01, 0x80
};

const uint8_t nci_cmd_set_rats_tc1[7] = {
    0x20, 0x02, 0x04, 0x01, NCI_CFG_LI_A_RATS_TC1, 0x01, 0x00
};

const uint8_t nci_cmd_set_hist_by[9] = {
    0x20, 0x02, 0x06, 0x01, NCI_CFG_LI_A_HIST_BY, 0x03, 0x80, 0x77, 0x80
};

const uint8_t nci_cmd_discover_map[7] = {
    0x21, 0x00, 0x04, 0x01, 0x04, 0x02, 0x02
};

const uint8_t nci_cmd_set_sel_info[7] = {
    0x20, 0x02, 0x04, 0x01, NCI_CFG_LA_SEL_INFO, 0x01, 0x20
};

// Unchanged from the original firmware: one protocol-based entry,
// ISO-DEP (0x04) -> NFCEE 0 (the host), battery-on power state.
const uint8_t nci_cmd_set_listen_routing[10] = {
    0x21, 0x01, 0x07, 0x00, 0x01,
    0x01, 0x03, 0x00, 0x01, 0x04
};

const uint8_t nci_cmd_discover_cardemu[6] = {
    0x21, 0x03, 0x03, 0x01, 0x80, 0x01
};

const uint8_t nci_cmd_deactivate_idle[4] = {
    0x21, 0x06, 0x01, NCI_DEACT_TYPE_IDLE
};

nci_deact_action_t nci_classify_deactivate(uint8_t dtype)
{
    switch (dtype) {
        case NCI_DEACT_TYPE_DISCOVERY:
            return NCI_DEACT_ACTION_NONE;
        case NCI_DEACT_TYPE_SLEEP:
        case NCI_DEACT_TYPE_SLEEP_AF:
            return NCI_DEACT_ACTION_WAIT_SLEEP;
        case NCI_DEACT_TYPE_IDLE:
        default:
            return NCI_DEACT_ACTION_RESTART;
    }
}

bool nci_sleep_recovery_due(uint64_t now_us, uint64_t sleep_since_us,
                            uint64_t limit_us)
{
    return sleep_since_us != 0 && now_us >= sleep_since_us &&
           (now_us - sleep_since_us) >= limit_us;
}

const char *nci_deact_type_name(uint8_t dtype)
{
    switch (dtype) {
        case NCI_DEACT_TYPE_IDLE:      return "idle";
        case NCI_DEACT_TYPE_SLEEP:     return "sleep";
        case NCI_DEACT_TYPE_SLEEP_AF:  return "sleep_af";
        case NCI_DEACT_TYPE_DISCOVERY: return "discovery";
        default:                       return "unknown";
    }
}

const char *nci_deact_reason_name(uint8_t reason)
{
    switch (reason) {
        case NCI_DEACT_REASON_DH:        return "dh";
        case NCI_DEACT_REASON_ENDPOINT:  return "endpoint";
        case NCI_DEACT_REASON_RF_LOSS:   return "rf_loss";
        case NCI_DEACT_REASON_BAD_AFI:   return "bad_afi";
        case NCI_DEACT_REASON_DH_FAILED: return "dh_fail";
        default:                         return "unknown";
    }
}

bool nci_trace_allow(nci_trace_limiter_t *lim, uint64_t now_ms,
                     uint32_t *suppressed_out)
{
    if (suppressed_out)
        *suppressed_out = 0;
    if (!lim)
        return false;

    if (!lim->initialized) {
        lim->initialized = true;
        lim->window_start_ms = now_ms;
        lim->count = 1;
        lim->suppressed = 0;
        return true;
    }

    if (now_ms < lim->window_start_ms ||
        (now_ms - lim->window_start_ms) >= NCI_TRACE_WINDOW_MS) {
        if (suppressed_out)
            *suppressed_out = lim->suppressed;
        lim->window_start_ms = now_ms;
        lim->count = 1;
        lim->suppressed = 0;
        return true;
    }

    if (lim->count < NCI_TRACE_MAX_PER_WINDOW) {
        lim->count++;
        return true;
    }

    lim->suppressed++;
    return false;
}

size_t nci_format_hex(const uint8_t *data, size_t len, size_t max_bytes,
                      char *out, size_t out_size)
{
    if (!out || out_size == 0)
        return 0;
    out[0] = '\0';
    if (!data || len == 0 || max_bytes == 0)
        return 0;

    static const char hex[] = "0123456789ABCDEF";
    size_t limit = len < max_bytes ? len : max_bytes;
    bool truncated = len > max_bytes;
    size_t pos = 0;

    for (size_t i = 0; i < limit; i++) {
        size_t need = (i > 0 ? 3 : 2);
        size_t reserve = (truncated || (i + 1 < limit)) ? 4 : 1;
        if (pos + need + reserve > out_size) {
            truncated = true;
            break;
        }
        if (i > 0)
            out[pos++] = ' ';
        out[pos++] = hex[data[i] >> 4];
        out[pos++] = hex[data[i] & 0x0F];
    }

    if (truncated && pos + 4 <= out_size) {
        out[pos++] = '.';
        out[pos++] = '.';
        out[pos++] = '.';
    }
    out[pos] = '\0';
    return pos;
}
