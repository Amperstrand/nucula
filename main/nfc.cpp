// Keep this file's debug-level lines in the image so the console
// `log d` command can switch them on at runtime.
#define LOG_LOCAL_LEVEL ESP_LOG_DEBUG
#include "sdkconfig.h"

// Card-emulation frontend for boards with a PN7160. The reader-mode
// boards (Atom, M5Stick + MFRC522) use nfc_reader.cpp instead.
#if !CONFIG_NUCULA_BOARD_ATOM && !CONFIG_NUCULA_BOARD_M5STICK

#include "nfc.hpp"
#include "console.h"
#include "task_config.h"
#include "ndef.hpp"
#include "nfc_common.h"
#include "cashu.hpp"
#include "cashu_json.hpp"
#include "cashu_cbor.hpp"
#include "keyset.hpp"
#include "wallet.hpp"
#include "wallet_store.hpp"
#include "unit.hpp"
#include "ui.h"
#include "wifi.h"
#include "http.h"

#include <cstring>
#include <string>
#include <vector>
#include <atomic>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "nci.h"

#define TAG "nfc"

#define PAYMENT_TIMEOUT_MS 120000

static nci_context_t s_nci;
static bool s_hw_init = false;
static std::atomic<NfcState> s_state{NfcState::off};
static std::atomic<bool> s_stop_flag{false};
static TaskHandle_t s_task_handle = nullptr;
// Given by nfc_task each time a session ends; nfc_request_stop blocks on it.
static SemaphoreHandle_t s_task_done = nullptr;
static SemaphoreHandle_t s_info_mux = nullptr;

static struct {
    NfcMode mode = NfcMode::none;
    size_t ndef_bytes = 0;
    size_t record_count = 0;
    int64_t start_us = 0;
    std::string detail;
} s_info;

static void set_session_info(NfcMode mode, size_t ndef_bytes,
                             size_t record_count, int64_t start_us,
                             const std::string &detail)
{
    if (!s_info_mux)
        s_info_mux = xSemaphoreCreateMutex();
    if (s_info_mux) xSemaphoreTake(s_info_mux, portMAX_DELAY);
    s_info.mode = mode;
    s_info.ndef_bytes = ndef_bytes;
    s_info.record_count = record_count;
    s_info.start_us = start_us;
    s_info.detail = detail;
    if (s_info_mux) xSemaphoreGive(s_info_mux);
}

static void clear_session_info()
{
    set_session_info(NfcMode::none, 0, 0, 0, "");
}

// -------------------------------------------------------------------------
// NDEF write callback
// -------------------------------------------------------------------------

// Single-task hand-off: on_ndef_written runs synchronously inside
// ndef_handle_apdu on the nfc task itself, so no synchronization is
// needed — the flag is only ever read after the call that may set it.
static struct {
    bool received;
    std::string token;
} s_rx;

static void on_ndef_written(const uint8_t *data, size_t len)
{
    ESP_LOGI(TAG, "NDEF written (%d bytes)", (int)len);

    std::string text;
    if (!ndef_parse_message(data, len, text)) {
        ESP_LOGW(TAG, "NDEF parse failed");
        return;
    }

    std::string token = ndef_extract_cashu_token(text);
    if (token.empty()) {
        ESP_LOGW(TAG, "no cashu token in: %.60s", text.c_str());
        return;
    }

    ESP_LOGI(TAG, "cashu token (%d chars)", (int)token.size());
    s_rx.token = std::move(token);
    s_rx.received = true;
}

// -------------------------------------------------------------------------
// NFC task
// -------------------------------------------------------------------------

struct NfcRequestParams {
    NfcMode mode = NfcMode::request;
    int amount = 0;
    std::string unit;
    std::string mint_url;
    // Presentation modes (url, ndef): the validated message and its line.
    std::vector<uint8_t> msg;
    size_t record_count = 0;
    std::string detail;
};

// The hand-off between the API (console, UI) and the task: idle, a session
// armed and not yet picked up, or one running.
enum class Link { idle, armed, busy };
static Link s_link = Link::idle;
static NfcRequestParams *s_pending = nullptr;
static SemaphoreHandle_t s_link_mux = nullptr;

static bool link_is(Link want)
{
    xSemaphoreTake(s_link_mux, portMAX_DELAY);
    bool same = (s_link == want);
    xSemaphoreGive(s_link_mux);
    return same;
}

// Hand a session to the task; false (and `p` deleted) when one is already
// armed or running.
static bool arm(NfcRequestParams *p)
{
    xSemaphoreTake(s_link_mux, portMAX_DELAY);
    bool ok = (s_link == Link::idle);
    if (ok) {
        // Drain a give left by a session that ended on its own (success or
        // timeout without a stop), so the next stop can't return early.
        xSemaphoreTake(s_task_done, 0);
        s_stop_flag.store(false);
        s_rx.received = false;
        s_rx.token.clear();
        s_pending = p;
        s_link = Link::armed;
        // The caller's display reads the state the moment this returns.
        s_state.store(NfcState::waiting);
    }
    xSemaphoreGive(s_link_mux);
    if (!ok) delete p;
    return ok;
}

static NfcRequestParams *take_armed()
{
    xSemaphoreTake(s_link_mux, portMAX_DELAY);
    NfcRequestParams *p = nullptr;
    if (s_link == Link::armed) {
        p = s_pending;
        s_pending = nullptr;
        s_link = Link::busy;
    }
    xSemaphoreGive(s_link_mux);
    return p;
}

// -------------------------------------------------------------------------
// The tag's link, one frame at a time. Only the nfc task touches it.
// -------------------------------------------------------------------------

static void answer_apdu(const uint8_t *frame)
{
    uint8_t apdu_len = frame[2];
    uint32_t frame_len = nci_frame_len(&s_nci);
    if ((uint32_t)apdu_len > frame_len - 3)
        apdu_len = (uint8_t)(frame_len - 3);
    static uint8_t rsp_buf[NCI_MAX_FRAME_SIZE];
    size_t rsp_len = 0;

    ndef_handle_apdu(&frame[3], apdu_len, rsp_buf, &rsp_len);
    if (nci_send_data(&s_nci, rsp_buf, rsp_len) != ESP_OK)
        ESP_LOGW(TAG, "APDU response write failed");
}

// Sleep recovery, one poll and every notification. Returns the frame when
// it carries an APDU from the reader (conn 0), nullptr otherwise. While
// presenting, the state and the display follow the reader; while idle
// (nothing presented) they do not.
static const uint8_t *tag_poll(int64_t *sleep_since_us, bool presenting,
                               const char *ui_line1, const char *ui_line2,
                               bool keep_active)
{
    // A reader that put the tag to sleep re-selects it within
    // milliseconds. If it never does, do not rely on the chip coming
    // back by itself.
    if (nci_sleep_recovery_due((uint64_t)esp_timer_get_time(),
                               (uint64_t)*sleep_since_us,
                               (uint64_t)NCI_SLEEP_RECOVERY_MS * 1000)) {
        ESP_LOGI(TAG, "reader asleep for %u ms, restarting discovery",
                 NCI_SLEEP_RECOVERY_MS);
        *sleep_since_us = 0;
        if (nci_restart_discovery(&s_nci) != ESP_OK)
            ESP_LOGW(TAG, "restart discovery failed");
    }

    // Poll IRQ with 100 ms window so the caller can also check stop flag / timeout
    if (!nci_poll_frame(&s_nci, 100)) return nullptr;

    const uint8_t *frame = nci_frame(&s_nci);
    uint32_t frame_len = nci_frame_len(&s_nci);
    if (frame_len < 3) return nullptr;
    uint8_t mt  = frame[0];
    uint8_t oid = frame[1];

    // CORE_CONN_CREDITS_NTF — flow control, ignore
    if (mt == (NCI_MT_NTF | NCI_GID_CORE) &&
        oid == NCI_OID_CORE_CONN_CREDITS) return nullptr;

    // Reader detected
    if (mt == (NCI_MT_NTF | NCI_GID_RF) &&
        oid == NCI_RF_INTF_ACTIVATED_NTF) {
        uint8_t proto = frame_len > 5 ? frame[5] : 0xFF;
        uint8_t mode  = frame_len > 6 ? frame[6] : 0xFF;
        if (presenting)
            ESP_LOGI(TAG, "reader detected (proto=0x%02X mode=0x%02X)", proto, mode);
        else
            ESP_LOGI(TAG, "reader detected, nothing presented: answering 6A82 (proto=0x%02X mode=0x%02X)",
                     proto, mode);
        *sleep_since_us = 0;
        if (presenting)
            s_state.store(NfcState::active);
        ndef_reset_receive();
        return nullptr;
    }

    // Reader deactivated
    if (mt == (NCI_MT_NTF | NCI_GID_RF) && oid == NCI_RF_DEACTIVATE_NTF) {
        uint8_t dtype  = frame_len > 3 ? frame[3] : 0xFF;
        uint8_t reason = frame_len > 4 ? frame[4] : 0xFF;
        nci_deact_action_t act = nci_classify_deactivate(dtype);
        if (act == NCI_DEACT_ACTION_WAIT_SLEEP) {
            // The reader asked for sleep: that is its own re-select
            // step, not a departure. Discovery is still running, so
            // leave the link alone and wait to be re-activated.
            ESP_LOGI(TAG, "reader sleep (type=%u/%s reason=%u/%s)",
                     dtype, nci_deact_type_name(dtype),
                     reason, nci_deact_reason_name(reason));
            *sleep_since_us = esp_timer_get_time();
            if (presenting && !keep_active)
                s_state.store(NfcState::waiting);
            return nullptr;
        }
        *sleep_since_us = 0;
        ESP_LOGI(TAG, "reader removed (type=%u/%s reason=%u/%s)",
                 dtype, nci_deact_type_name(dtype),
                 reason, nci_deact_reason_name(reason));
        if (act == NCI_DEACT_ACTION_RESTART) {
            esp_err_t derr = (dtype == NCI_DEACT_TYPE_IDLE)
                ? nci_start_discovery_cardemu(&s_nci)
                : nci_restart_discovery(&s_nci);
            if (derr != ESP_OK)
                ESP_LOGW(TAG, "restart discovery failed");
        }
        ndef_reset_receive();
        if (presenting && !keep_active) {
            s_state.store(NfcState::waiting);
            ui_show_nfc_status(ui_line1, ui_line2);
        }
        return nullptr;
    }

    // DATA packet (conn 0) — APDU from reader
    if (mt == NCI_MT_DATA && oid == 0x00)
        return frame;

    // Discovery RSP / NTF after restart, core error NTFs — ignore
    if ((mt == (NCI_MT_RSP | NCI_GID_RF) && oid == NCI_OID_RF_DISCOVER) ||
        (mt == (NCI_MT_NTF | NCI_GID_RF) && oid == NCI_RF_DISCOVER_NTF) ||
        (mt == (NCI_MT_NTF | NCI_GID_CORE) &&
         (oid == NCI_OID_CORE_GENERIC_ERROR ||
          oid == NCI_OID_CORE_INTERFACE_ERROR))) return nullptr;

    ESP_LOGD(TAG, "unhandled NCI: %02X %02X", mt, oid);
    return nullptr;
}

// One presentation or payment request: serves the tag until it is stopped,
// times out, or the payment is done.
static void run_session(NfcRequestParams *params)
{
    const bool is_request = (params->mode == NfcMode::request);

    int64_t start = 0;
    char amt_str[24] = {};
    const char *ui_line1 = is_request ? "tap to pay" : "tap NFC";
    const char *ui_line2 = (params->mode == NfcMode::url) ? "URL" : "NDEF";

    if (is_request) {
        // Build payment request and load into NDEF layer. NUT-18: `u` MUST be
        // set when an amount is set.
        cashu::PaymentRequest req;
        req.amount     = params->amount;
        req.unit       = params->unit;
        req.single_use = true;
        if (!params->mint_url.empty())
            req.mints = std::vector<std::string>{params->mint_url};

        // Offline-receive: ask the sender to lock the proofs to our P2PK pubkey
        // so we can swap them once WiFi returns. Online we skip the lock for
        // privacy (single static key would link receives).
        if (!wifi_is_connected() && cashu::Wallet::ensure_p2pk_keypair(wallet_store_ctx())) {
            cashu::NUT10Option opt;
            opt.kind = "P2PK";
            opt.data = cashu::Wallet::p2pk_pubkey_hex();
            req.nut10 = std::move(opt);
            ESP_LOGI(TAG, "offline: requesting P2PK lock to %s",
                     cashu::Wallet::p2pk_pubkey_hex());
        }

        std::string creq = cashu::serialize_payment_request(req);
        ESP_LOGI(TAG, "creq: %s", creq.c_str());

        if (creq.empty() || !ndef_set_message(creq.c_str())) {
            ESP_LOGE(TAG, "payment request encode/NDEF failed");
            s_state.store(NfcState::error);
            ui_show_nfc_status("nfc error", "request too large");
            delete params;
            return;
        }

        ndef_set_receive_callback(on_ndef_written);

        // Full radio responsiveness while a payment is in flight; restored on
        // every exit path below.
        wifi_set_low_latency(true);

        // Prime the TLS connection to the expected mint while the user is
        // still tapping: the post-tap swap then reuses it.
        if (wifi_is_connected()) {
            if (!params->mint_url.empty()) {
                http_prewarm(params->mint_url.c_str());
            } else {
                wallet_store_guard guard;
                for (int i = 0; i < MAX_MINTS; i++) {
                    auto *w = wallet_store_get(i);
                    if (w) { http_prewarm(w->mint_url().c_str()); break; }
                }
            }
        }

        start = esp_timer_get_time();
        cashu::format_amount(amt_str, sizeof(amt_str), params->amount,
                             params->unit.c_str());
        ui_line2 = amt_str;
        set_session_info(NfcMode::request, ndef_message_len(), 1, start, amt_str);
    } else {
        // The caller validated the message (nfc_url_start, nfc_ndef_start);
        // this installs it for READ BINARY.
        if (!ndef_set_raw_message(params->msg.data(), params->msg.size(),
                                  nullptr, nullptr)) {
            ESP_LOGE(TAG, "NDEF message rejected");
            s_state.store(NfcState::error);
            delete params;
            return;
        }
        ndef_set_receive_callback(nullptr);
        start = esp_timer_get_time();
        set_session_info(params->mode, params->msg.size(), params->record_count,
                         start, params->detail);
    }

    // The tag keeps listening when nothing is presented, so a reader may
    // have left frames queued since the last run: drop them.
    nci_flush(&s_nci);

    s_state.store(NfcState::waiting);
    ui_show_nfc_status(ui_line1, ui_line2);

    int64_t sleep_since_us = 0;

    while (!s_stop_flag.load()) {
        // Timeout check
        if ((esp_timer_get_time() - start) > (int64_t)PAYMENT_TIMEOUT_MS * 1000) {
            if (is_request) {
                ESP_LOGW(TAG, "payment timeout");
                s_state.store(NfcState::error);
                ui_show_nfc_status("nfc timeout", "");
            } else {
                ESP_LOGI(TAG, "NDEF presentation timeout");
                s_state.store(NfcState::idle);
                ui_refresh();
            }
            break;
        }
        const uint8_t *frame = tag_poll(&sleep_since_us, true, ui_line1, ui_line2,
                                        is_request && s_rx.received);
        if (!frame) continue;
        answer_apdu(frame);

        // Check if a token arrived via the callback
        if (is_request && s_rx.received) {
            s_state.store(NfcState::redeeming);
            ui_show_nfc_status("redeeming...", amt_str);

            // Show what was actually received (unit may differ from
            // the request); fall back to the requested amount.
            char recv_str[32];
            snprintf(recv_str, sizeof(recv_str), "%s", amt_str);
            int rc = nfc_redeem_or_stash(s_rx.token,
                                           params->unit.c_str(),
                                           recv_str, sizeof(recv_str));
            if (rc == 1) {
                s_state.store(NfcState::success);
                console_notify("\r\nNFC payment received: %s\r\n", recv_str);
                ui_show_nfc_status("paid!", recv_str);
                ui_refresh();
            } else if (rc == 0) {
                s_state.store(NfcState::success);
                console_notify("\r\nNFC token queued: %s (offline; redemption pending)\r\n",
                               recv_str);
                ui_show_nfc_status("queued", recv_str);
                ui_refresh();
            } else {
                s_state.store(NfcState::error);
                ui_show_nfc_status("redeem failed", "");
            }
            break;
        }
    }

    if (is_request)
        wifi_set_low_latency(false);
    ndef_set_receive_callback(nullptr);
    ndef_clear_message();
    clear_session_info();
    delete params;
}

// Nothing is presented. The tag still activates for a reader, so every
// APDU is answered at once — 6A82 from ndef_handle_apdu, which has no
// message loaded — instead of leaving the reader on a mute tag
// (Amperstrand/nucula#57 item 1).
static void idle_until_armed()
{
    int64_t sleep_since_us = 0;
    while (!link_is(Link::armed)) {
        const uint8_t *frame = tag_poll(&sleep_since_us, false, nullptr, nullptr, false);
        if (frame) answer_apdu(frame);
    }
}

// The one task that drives the NCI link: it answers readers while nothing
// is presented and runs every presentation, for the life of the board.
static void nfc_task(void *)
{
    for (;;) {
        idle_until_armed();
        run_session(take_armed());
        xSemaphoreTake(s_link_mux, portMAX_DELAY);
        s_link = Link::idle;
        xSemaphoreGive(s_link_mux);
        xSemaphoreGive(s_task_done);
    }
}

// -------------------------------------------------------------------------
// Public API
// -------------------------------------------------------------------------

bool nfc_init(i2c_master_bus_handle_t bus)
{
    ndef_init();
    if (!s_info_mux)
        s_info_mux = xSemaphoreCreateMutex();
    clear_session_info();
    memset(&s_nci, 0, sizeof(s_nci));
    if (!s_link_mux)
        s_link_mux = xSemaphoreCreateMutex();
    if (!s_task_done)
        s_task_done = xSemaphoreCreateBinary();
    if (!s_link_mux || !s_task_done) {
        ESP_LOGE(TAG, "nfc_init: out of memory, NFC disabled");
        s_state.store(NfcState::off);
        return false;
    }

    int retries = 3;
    while (retries-- > 0) {
        esp_err_t err = nci_setup_cardemu(&s_nci, bus);
        if (err == ESP_OK) {
            if (xTaskCreate(nfc_task, "nfc", NUCULA_TASK_STACK_NFC, nullptr,
                            NUCULA_TASK_PRIO_NFC, &s_task_handle) != pdPASS) {
                ESP_LOGE(TAG, "nfc task create failed, NFC disabled");
                s_state.store(NfcState::off);
                return false;
            }
            s_hw_init = true;
            s_state.store(NfcState::idle);
            ESP_LOGI(TAG, "PN7160 ready");
            return true;
        }
        if (err == ESP_ERR_NOT_FOUND || err == ESP_ERR_INVALID_ARG) {
            // Chip absent (or no bus) — retrying won't make it appear.
            break;
        }
        ESP_LOGW(TAG, "NCI setup failed, retrying... (%d left)", retries);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    ESP_LOGW(TAG, "PN7160 unavailable, NFC disabled");
    s_state.store(NfcState::off);
    return false;
}

bool nfc_request_start(int amount, const char *unit, const char *mint_url)
{
    if (!s_hw_init || !s_task_handle) return false;

    auto *p = new NfcRequestParams();
    p->mode = NfcMode::request;
    p->amount = amount;
    p->unit = (unit && unit[0]) ? unit : cashu::Wallet::default_unit();
    if (mint_url) p->mint_url = mint_url;

    if (!arm(p)) {
        ESP_LOGW(TAG, "already running");
        return false;
    }
    return true;
}

static bool nfc_present_start(NfcMode mode, const uint8_t *msg, size_t msg_len,
                               size_t record_count, const std::string &detail,
                               const char **err_out)
{
    if (!s_hw_init) {
        if (err_out) *err_out = "NFC not available";
        return false;
    }
    if (s_state.load() == NfcState::redeeming) {
        if (err_out) *err_out = "NFC redemption in progress";
        return false;
    }

    // A running session is stopped first, as a new presentation always did.
    if (!link_is(Link::idle))
        nfc_request_stop();

    auto *p = new NfcRequestParams();
    p->mode = mode;
    p->msg.assign(msg, msg + msg_len);
    p->record_count = record_count;
    p->detail = detail;

    if (!arm(p)) {
        if (err_out) *err_out = "already running";
        return false;
    }
    return true;
}

bool nfc_url_start(const char *url, const char **err_out, size_t *ndef_bytes_out)
{
    std::vector<uint8_t> msg;
    if (!ndef_encode_https_uri(url, msg, err_out, true))
        return false;
    if (!nfc_present_start(NfcMode::url, msg.data(), msg.size(), 1, url, err_out))
        return false;
    if (ndef_bytes_out) *ndef_bytes_out = msg.size();
    return true;
}

bool nfc_ndef_start(const uint8_t *msg, size_t msg_len,
                    const char **err_out, size_t *record_count_out)
{
    NdefValidation v = ndef_validate_message(msg, msg_len);
    if (!v.ok) {
        if (err_out) *err_out = v.error;
        return false;
    }
    if (!nfc_present_start(NfcMode::ndef, msg, msg_len, v.record_count, "", err_out))
        return false;
    if (record_count_out) *record_count_out = v.record_count;
    return true;
}

void nfc_request_stop()
{
    s_stop_flag.store(true);
    // The task gives s_task_done once the session has ended; a stuck task
    // is abandoned after 5 s as before, but the common case returns as
    // soon as the session is actually over instead of on a 100 ms poll grid.
    bool running = !link_is(Link::idle);
    if (running && s_task_done &&
        xSemaphoreTake(s_task_done, pdMS_TO_TICKS(5000)) != pdTRUE)
        ESP_LOGW(TAG, "nfc task did not stop within 5s");
    clear_session_info();
    s_state.store(s_hw_init ? NfcState::idle : NfcState::off);
}

NfcState nfc_state() { return s_state.load(); }

const char *nfc_status_str()
{
    switch (s_state.load()) {
        case NfcState::off:       return "off";
        case NfcState::idle:      return "idle";
        case NfcState::waiting:   return "waiting";
        case NfcState::active:    return "active";
        case NfcState::redeeming: return "redeeming";
        case NfcState::success:   return "success";
        case NfcState::error:     return "error";
    }
    return "?";
}

void nfc_get_info(NfcInfo &out)
{
    out = NfcInfo{};
    out.state = s_state.load();

    int64_t start_us = 0;
    if (s_info_mux) xSemaphoreTake(s_info_mux, portMAX_DELAY);
    out.mode = s_info.mode;
    out.ndef_bytes = s_info.ndef_bytes;
    out.record_count = s_info.record_count;
    start_us = s_info.start_us;
    out.detail = s_info.detail;
    if (s_info_mux) xSemaphoreGive(s_info_mux);

    if (out.mode != NfcMode::none) {
        const int ttl_s = PAYMENT_TIMEOUT_MS / 1000;
        int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000;
        if (elapsed_ms < 0) elapsed_ms = 0;
        int64_t rem_ms = (int64_t)PAYMENT_TIMEOUT_MS - elapsed_ms;
        if (rem_ms < 0) rem_ms = 0;
        int rem_s = (int)((rem_ms + 999) / 1000);
        if (rem_s > ttl_s) rem_s = ttl_s;
        out.remaining_s = rem_s;
        out.ttl_s = ttl_s;
    }
}

#endif // !CONFIG_NUCULA_BOARD_ATOM && !CONFIG_NUCULA_BOARD_M5STICK
