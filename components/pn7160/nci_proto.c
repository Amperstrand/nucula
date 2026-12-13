#include "nci_proto.h"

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

const uint8_t nci_cmd_set_listen_routing[15] = {
    0x21, 0x01, 0x0C, 0x00, 0x02,
    0x01, 0x03, 0x00, 0x01, 0x04,
    0x00, 0x03, 0x00, 0x01, 0x00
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
