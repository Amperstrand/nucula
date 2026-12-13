#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

static constexpr size_t NDEF_MAX_DATA_SIZE    = 4096;
static constexpr size_t NDEF_MAX_MESSAGE_SIZE = NDEF_MAX_DATA_SIZE - 2;

struct NdefValidation {
    bool ok = false;
    size_t record_count = 0;
    const char *error = nullptr;
};

bool ndef_encode_https_uri(const char *url,
                           std::vector<uint8_t> &msg_out,
                           const char **err_out = nullptr,
                           bool abbreviate = true);

NdefValidation ndef_validate_message(const uint8_t *msg, size_t len);

bool ndef_decode_hex(const char *hex,
                     std::vector<uint8_t> &bytes_out,
                     const char **err_out = nullptr,
                     size_t max_bytes = NDEF_MAX_MESSAGE_SIZE);
