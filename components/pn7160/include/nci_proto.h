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

#ifdef __cplusplus
extern "C" {
#endif

extern const uint8_t nci_cmd_set_rats_tb1[7];
extern const uint8_t nci_cmd_set_rats_tc1[7];
extern const uint8_t nci_cmd_set_hist_by[9];
extern const uint8_t nci_cmd_discover_map[7];
extern const uint8_t nci_cmd_set_sel_info[7];
extern const uint8_t nci_cmd_set_listen_routing[15];
extern const uint8_t nci_cmd_discover_cardemu[6];
extern const uint8_t nci_cmd_deactivate_idle[4];

nci_deact_action_t nci_classify_deactivate(uint8_t dtype);
const char *nci_deact_type_name(uint8_t dtype);
const char *nci_deact_reason_name(uint8_t reason);

#ifdef __cplusplus
}
#endif
