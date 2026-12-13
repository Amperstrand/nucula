#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include "driver/i2c_master.h"

enum class NfcState {
    off,
    idle,
    waiting,
    active,
    redeeming,
    success,
    error,
};

enum class NfcMode {
    none,
    request,
    url,
    ndef,
};

struct NfcInfo {
    NfcState state = NfcState::off;
    NfcMode mode = NfcMode::none;
    size_t ndef_bytes = 0;
    size_t record_count = 0;
    int remaining_s = 0;
    int ttl_s = 0;
    std::string detail;
};

// Bring up the PN7160 on the shared I2C bus. Returns false when the chip is
// absent or unresponsive; NFC commands are disabled then.
bool        nfc_init(i2c_master_bus_handle_t bus);
// Start a NUT-18 payment request for `amount` of `unit` (nullptr/"" means
// the wallet's default unit). Optional mint_url pins the request to a mint.
bool        nfc_request_start(int amount, const char *unit, const char *mint_url);
bool        nfc_url_start(const char *url, const char **err_out,
                          size_t *ndef_bytes_out = nullptr);
bool        nfc_ndef_start(const uint8_t *msg, size_t msg_len,
                           const char **err_out,
                           size_t *record_count_out = nullptr);
void        nfc_request_stop();
NfcState    nfc_state();
const char *nfc_status_str();
void        nfc_get_info(NfcInfo &out);
