#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define NCI_CFG_TOTAL_DURATION   0x00
#define NCI_CFG_LA_SEL_INFO      0x32
#define NCI_CFG_LI_A_RATS_TB1    0x58
#define NCI_CFG_LI_A_HIST_BY     0x59
#define NCI_CFG_LI_A_RATS_TC1    0x5C

#define NCI_DEACT_TYPE_IDLE      0x00
#define NCI_DEACT_TYPE_SLEEP     0x01
#define NCI_DEACT_TYPE_SLEEP_AF  0x02
#define NCI_DEACT_TYPE_DISCOVERY 0x03

#define NCI_DEACT_REASON_DH          0x00
#define NCI_DEACT_REASON_ENDPOINT    0x01
#define NCI_DEACT_REASON_RF_LOSS     0x02
#define NCI_DEACT_REASON_BAD_AFI     0x03
#define NCI_DEACT_REASON_DH_FAILED   0x04

typedef enum {
    NCI_DEACT_ACTION_NONE = 0,
    NCI_DEACT_ACTION_WAIT_SLEEP,
    NCI_DEACT_ACTION_RESTART,
} nci_deact_action_t;

#define NCI_TRACE_WINDOW_MS      1000u
#define NCI_TRACE_MAX_PER_WINDOW 32u
#define NCI_TRACE_MAX_BYTES      64u

typedef struct {
    uint64_t window_start_ms;
    uint32_t count;
    uint32_t suppressed;
    bool     initialized;
} nci_trace_limiter_t;

#ifdef __cplusplus
extern "C" {
#endif

extern const uint8_t nci_cmd_set_rats_tb1[7];
extern const uint8_t nci_cmd_set_rats_tc1[7];
extern const uint8_t nci_cmd_set_hist_by[9];
extern const uint8_t nci_cmd_discover_map[7];
extern const uint8_t nci_cmd_set_sel_info[7];
extern const uint8_t nci_cmd_set_listen_routing[10];
extern const uint8_t nci_cmd_discover_cardemu[6];
extern const uint8_t nci_cmd_deactivate_idle[4];

// A reader that put the tag to sleep normally re-selects it within
// milliseconds. If nothing has been heard for this long, discovery is
// restarted so a tag that never woke up cannot stay deaf.
#define NCI_SLEEP_RECOVERY_MS 2000u

nci_deact_action_t nci_classify_deactivate(uint8_t dtype);
bool nci_sleep_recovery_due(uint64_t now_us, uint64_t sleep_since_us,
                            uint64_t limit_us);
const char *nci_deact_type_name(uint8_t dtype);
const char *nci_deact_reason_name(uint8_t reason);

bool nci_trace_allow(nci_trace_limiter_t *lim, uint64_t now_ms,
                     uint32_t *suppressed_out);
size_t nci_format_hex(const uint8_t *data, size_t len, size_t max_bytes,
                      char *out, size_t out_size);

#ifdef __cplusplus
}
#endif
