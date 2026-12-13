#define LOG_LOCAL_LEVEL ESP_LOG_DEBUG
#include "nci.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

#define TAG "nci"

// Single waiter (the nfc task) parked in nci_wait_for_irq.
static TaskHandle_t s_irq_waiter;
static nci_trace_limiter_t s_trace_lim;

// The PN7160 holds IRQ HIGH while data is pending (level-driven), so the
// ISR must quench the interrupt itself; nci_wait_for_irq re-enables it.
static void IRAM_ATTR nci_irq_isr(void *arg)
{
    (void)arg;
    gpio_intr_disable(PN7160_IRQ_PIN);
    BaseType_t woken = pdFALSE;
    if (s_irq_waiter)
        vTaskNotifyGiveFromISR(s_irq_waiter, &woken);
    portYIELD_FROM_ISR(woken);
}

static void log_hex(const char *prefix, const uint8_t *data, uint32_t len)
{
    if (esp_log_level_get(TAG) < ESP_LOG_DEBUG)
        return;
    uint32_t suppressed = 0;
    uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000);
    if (!nci_trace_allow(&s_trace_lim, now_ms, &suppressed))
        return;
    if (suppressed > 0)
        ESP_LOGD(TAG, "trace: %lu frame(s) suppressed", (unsigned long)suppressed);
    char buf[NCI_TRACE_MAX_BYTES * 3 + 8];
    nci_format_hex(data, len, NCI_TRACE_MAX_BYTES, buf, sizeof(buf));
    ESP_LOGD(TAG, "%s [%lu]: %s", prefix, (unsigned long)len, buf);
}

esp_err_t nci_init(nci_context_t *ctx, i2c_master_bus_handle_t bus)
{
    if (ctx->i2c_dev != NULL) {
        ESP_LOGI(TAG, "device already added, HW reset only");
        goto hw_reset;
    }

    memset(ctx, 0, sizeof(nci_context_t));
    ctx->i2c_bus = bus;
    if (ctx->i2c_bus == NULL) {
        ESP_LOGW(TAG, "no I2C bus");
        return ESP_ERR_INVALID_ARG;
    }

    // IRQ: input with pull-down (PN7160 drives HIGH when data ready).
    // Level-triggered interrupt; installed disabled, armed only while a
    // task waits in nci_wait_for_irq.
    gpio_config_t irq_cfg = {
        .pin_bit_mask   = (1ULL << PN7160_IRQ_PIN),
        .mode           = GPIO_MODE_INPUT,
        .pull_up_en     = GPIO_PULLUP_DISABLE,
        .pull_down_en   = GPIO_PULLDOWN_ENABLE,
        .intr_type      = GPIO_INTR_HIGH_LEVEL,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&irq_cfg), TAG, "IRQ gpio_config");

    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE)  // may exist already
        ESP_RETURN_ON_ERROR(isr_err, TAG, "gpio_install_isr_service");
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(PN7160_IRQ_PIN, nci_irq_isr, NULL),
                        TAG, "gpio_isr_handler_add");
    gpio_intr_disable(PN7160_IRQ_PIN);

    // VEN (+ DWL where the board wires it): outputs. On v2 DWL is
    // strapped low on the PCB and GPIO4 belongs to I2C SDA, so the
    // NUCULAPCB build defines no DWL pin and the mask stays VEN-only.
    uint64_t out_mask = (1ULL << PN7160_VEN_PIN);
#ifdef PN7160_DWL_PIN
    out_mask |= (1ULL << PN7160_DWL_PIN);
#endif
    gpio_config_t out_cfg = {
        .pin_bit_mask   = out_mask,
        .mode           = GPIO_MODE_OUTPUT,
        .pull_up_en     = GPIO_PULLUP_DISABLE,
        .pull_down_en   = GPIO_PULLDOWN_DISABLE,
        .intr_type      = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&out_cfg), TAG, "out gpio_config");

#ifdef PN7160_DWL_PIN
    // DWL low = NCI mode (not firmware-download mode)
    gpio_set_level(PN7160_DWL_PIN, 0);
#endif

hw_reset:
    // VEN power cycle
    gpio_set_level(PN7160_VEN_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PN7160_VEN_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(PN7160_VEN_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(50));

    ESP_LOGI(TAG, "PN7160 HW reset done (IRQ=%d)", gpio_get_level(PN7160_IRQ_PIN));

    // Probe before adding the device so absent hardware fails fast and
    // callers can tell "not there" from "there but misbehaving".
    if (i2c_master_probe(ctx->i2c_bus, PN7160_I2C_ADDR, 50) != ESP_OK) {
        ESP_LOGW(TAG, "no PN7160 at 0x%02X", PN7160_I2C_ADDR);
        return ESP_ERR_NOT_FOUND;
    }

    if (ctx->i2c_dev == NULL) {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address  = PN7160_I2C_ADDR,
            .scl_speed_hz    = 100000,
        };
        ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(ctx->i2c_bus, &dev_cfg, &ctx->i2c_dev),
                            TAG, "i2c_master_bus_add_device");
    }
    return ESP_OK;
}

bool nci_wait_for_irq(uint32_t timeout_ms)
{
    // TODO(hw-verify): interrupt-driven wait replaces the 10 ms GPIO poll
    // (~100 wakeups/s for the whole 120 s payment window, up to 10 ms
    // added latency per NCI exchange). Validate against a PN7160.
    if (gpio_get_level(PN7160_IRQ_PIN))
        return true;

    s_irq_waiter = xTaskGetCurrentTaskHandle();
    ulTaskNotifyTake(pdTRUE, 0);            // clear any stale notification
    gpio_intr_enable(PN7160_IRQ_PIN);       // level-trigger closes the race:
                                            // line already high -> ISR fires now
    uint32_t got = ulTaskNotifyTake(pdTRUE,
                                    timeout_ms > 0 ? pdMS_TO_TICKS(timeout_ms)
                                                   : portMAX_DELAY);
    gpio_intr_disable(PN7160_IRQ_PIN);
    s_irq_waiter = NULL;
    return got > 0 || gpio_get_level(PN7160_IRQ_PIN);
}

static esp_err_t nci_wait_and_read(nci_context_t *ctx, uint32_t timeout_ms)
{
    if (!nci_wait_for_irq(timeout_ms)) {
        ESP_LOGE(TAG, "IRQ timeout (%lums)", (unsigned long)timeout_ms);
        return ESP_ERR_TIMEOUT;
    }
    return nci_read(ctx, ctx->rx_buf, &ctx->rx_len);
}

esp_err_t nci_write(nci_context_t *ctx, const uint8_t *data, uint32_t len)
{
    log_hex("TX>>", data, len);
    esp_err_t ret = i2c_master_transmit(ctx->i2c_dev, data, len, 500);
    if (ret != ESP_OK)
        ESP_LOGE(TAG, "I2C write failed: %s", esp_err_to_name(ret));
    return ret;
}

esp_err_t nci_read(nci_context_t *ctx, uint8_t *data, uint32_t *len)
{
    // Read 3-byte NCI header
    uint8_t hdr[3];
    esp_err_t ret = i2c_master_receive(ctx->i2c_dev, hdr, 3, 500);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C read header failed: %s", esp_err_to_name(ret));
        *len = 0;
        return ret;
    }

    data[0] = hdr[0];
    data[1] = hdr[1];
    data[2] = hdr[2];
    *len = 3;

    uint8_t payload_len = hdr[2];
    if (payload_len > 0) {
        ret = i2c_master_receive(ctx->i2c_dev, &data[3], payload_len, 500);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "I2C read payload failed: %s", esp_err_to_name(ret));
            return ret;
        }
        *len = 3 + payload_len;
    }

    log_hex("RX<<", data, *len);
    return ESP_OK;
}

esp_err_t nci_transceive(nci_context_t *ctx, const uint8_t *cmd, uint32_t cmd_len,
                         uint32_t timeout_ms)
{
    esp_err_t ret = nci_write(ctx, cmd, cmd_len);
    if (ret != ESP_OK) return ret;
    ctx->rx_len = 0;
    return nci_wait_and_read(ctx, timeout_ms > 0 ? timeout_ms : 1000);
}

esp_err_t nci_core_reset(nci_context_t *ctx)
{
    const uint8_t cmd[] = {0x20, 0x00, 0x01, 0x01};
    ESP_LOGI(TAG, "CORE_RESET");
    esp_err_t ret = nci_transceive(ctx, cmd, sizeof(cmd), 1000);
    if (ret != ESP_OK) return ret;

    if (ctx->rx_len < 4 || ctx->rx_buf[0] != (NCI_MT_RSP | NCI_GID_CORE) ||
        ctx->rx_buf[1] != NCI_OID_CORE_RESET) {
        ESP_LOGE(TAG, "Invalid CORE_RESET_RSP");
        return ESP_ERR_INVALID_RESPONSE;
    }

    // NCI 2.0: CORE_RESET_NTF follows RSP
    if (nci_wait_for_irq(200)) {
        nci_read(ctx, ctx->rx_buf, &ctx->rx_len);
        if (ctx->rx_buf[0] == (NCI_MT_NTF | NCI_GID_CORE) &&
            ctx->rx_buf[1] == NCI_OID_CORE_RESET)
            ESP_LOGI(TAG, "CORE_RESET_NTF ok");
        else if (ctx->rx_buf[0] == (NCI_MT_NTF | NCI_GID_CORE) &&
                 ctx->rx_buf[1] == NCI_OID_CORE_GENERIC_ERROR)
            ESP_LOGW(TAG, "CORE_GENERIC_ERROR_NTF (anti-tearing)");
        else
            ESP_LOGI(TAG, "post-reset NTF %02X %02X", ctx->rx_buf[0], ctx->rx_buf[1]);
    }
    return ESP_OK;
}

esp_err_t nci_core_init(nci_context_t *ctx)
{
    // NCI 2.0 CORE_INIT requires 2 parameter bytes
    const uint8_t cmd[] = {0x20, 0x01, 0x02, 0x00, 0x00};
    ESP_LOGI(TAG, "CORE_INIT");

    // Flush any stale NTFs from reset
    for (int i = 0; i < 3; i++) {
        if (nci_wait_for_irq(30))
            nci_read(ctx, ctx->rx_buf, &ctx->rx_len);
        else
            break;
    }

    esp_err_t ret = nci_transceive(ctx, cmd, sizeof(cmd), 1000);
    if (ret != ESP_OK) return ret;

    if (ctx->rx_len < 4 || ctx->rx_buf[0] != (NCI_MT_RSP | NCI_GID_CORE) ||
        ctx->rx_buf[1] != NCI_OID_CORE_INIT || ctx->rx_buf[3] != 0x00) {
        ESP_LOGE(TAG, "CORE_INIT_RSP bad (status=0x%02X)",
                 ctx->rx_len > 3 ? ctx->rx_buf[3] : 0xFF);
        return ESP_ERR_INVALID_RESPONSE;
    }

    ESP_LOGI(TAG, "CORE_INIT ok");
    return ESP_OK;
}

static esp_err_t nci_set_config_cmd(nci_context_t *ctx, const char *name,
                                    const uint8_t *cmd, size_t len,
                                    bool warn_only)
{
    esp_err_t ret = nci_transceive(ctx, cmd, len, 500);
    if (ret != ESP_OK) return ret;
    if (ctx->rx_len < 4 || ctx->rx_buf[0] != (NCI_MT_RSP | NCI_GID_CORE) ||
        ctx->rx_buf[1] != NCI_OID_CORE_SET_CONFIG || ctx->rx_buf[3] != 0x00) {
        uint8_t st = ctx->rx_len > 3 ? ctx->rx_buf[3] : 0xFF;
        if (warn_only) {
            ESP_LOGW(TAG, "SET_CONFIG %s rejected (status=0x%02X)", name, st);
            return ESP_OK;
        }
        ESP_LOGE(TAG, "SET_CONFIG %s failed (status=0x%02X)", name, st);
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

// Diagnostic only: report what the chip powered up with for the two
// RATS bytes the firmware overrides below. Never fatal. Logged at
// warning level on purpose: it happens during boot, before the console
// can raise the log level, and at info level it would never be seen.
static void nci_log_rats_defaults(nci_context_t *ctx)
{
    const uint8_t cmd[] = {0x20, NCI_OID_CORE_GET_CONFIG, 0x03, 0x02,
                           NCI_CFG_LI_A_RATS_TB1, NCI_CFG_LI_A_RATS_TC1};
    if (nci_transceive(ctx, cmd, sizeof(cmd), 200) != ESP_OK)
        return;

    const uint8_t *r = ctx->rx_buf;
    uint32_t n = ctx->rx_len;
    if (n < 5 || r[0] != (NCI_MT_RSP | NCI_GID_CORE) ||
        r[1] != NCI_OID_CORE_GET_CONFIG || r[3] != 0x00)
        return;

    char tb1[8] = "n/a", tc1[8] = "n/a";
    uint32_t pos = 5;                        // past Num_of_Parameters
    for (uint32_t i = 0; i < r[4] && pos + 2 <= n; i++) {
        uint8_t id = r[pos], len = r[pos + 1];
        if (pos + 2 + len > n)
            break;
        if (len == 1) {
            if (id == NCI_CFG_LI_A_RATS_TB1) snprintf(tb1, sizeof(tb1), "0x%02X", r[pos + 2]);
            if (id == NCI_CFG_LI_A_RATS_TC1) snprintf(tc1, sizeof(tc1), "0x%02X", r[pos + 2]);
        }
        pos += 2 + len;
    }
    ESP_LOGW(TAG, "chip RATS defaults: TB1=%s TC1=%s (firmware sends TB1=0x80)",
             tb1, tc1);
}

esp_err_t nci_configure_settings(nci_context_t *ctx)
{
    ESP_LOGI(TAG, "configure settings");
    esp_err_t ret;

    nci_log_rats_defaults(ctx);

    const uint8_t total_dur[] = {0x20, 0x02, 0x05, 0x01, 0x00, 0x02, 0xFE, 0x01};
    ret = nci_set_config_cmd(ctx, "TOTAL_DURATION", total_dur, sizeof(total_dur), true);
    if (ret != ESP_OK) return ret;

    const uint8_t standby[] = {0x2F, 0x00, 0x01, 0x01};
    ret = nci_transceive(ctx, standby, sizeof(standby), 500);
    if (ret != ESP_OK) return ret;

    const uint8_t tag_det[] = {0x20, 0x02, 0x05, 0x01, 0xA0, 0x40, 0x01, 0x00};
    ret = nci_set_config_cmd(ctx, "TAG_DETECTOR_CFG", tag_det, sizeof(tag_det), true);
    if (ret != ESP_OK) return ret;

    const uint8_t nfc_profile[] = {0x20, 0x02, 0x05, 0x01, 0xA0, 0x44, 0x01, 0x01};
    ret = nci_set_config_cmd(ctx, "NFC_PROFILE", nfc_profile, sizeof(nfc_profile), true);
    if (ret != ESP_OK) return ret;

    ret = nci_set_config_cmd(ctx, "LI_A_RATS_TB1", nci_cmd_set_rats_tb1,
                             sizeof(nci_cmd_set_rats_tb1), true);
    if (ret != ESP_OK) return ret;

    ret = nci_set_config_cmd(ctx, "LI_A_RATS_TC1", nci_cmd_set_rats_tc1,
                             sizeof(nci_cmd_set_rats_tc1), true);
    if (ret != ESP_OK) return ret;

    ret = nci_set_config_cmd(ctx, "LI_A_HIST_BY", nci_cmd_set_hist_by,
                             sizeof(nci_cmd_set_hist_by), true);
    if (ret != ESP_OK) return ret;

    ESP_LOGI(TAG, "settings ok");
    return ESP_OK;
}

esp_err_t nci_configure_cardemu_mode(nci_context_t *ctx)
{
    ESP_LOGI(TAG, "configure card-emulation mode");
    esp_err_t ret;

    ret = nci_transceive(ctx, nci_cmd_discover_map, sizeof(nci_cmd_discover_map), 500);
    if (ret != ESP_OK) return ret;
    if (ctx->rx_len < 4 || ctx->rx_buf[0] != (NCI_MT_RSP | NCI_GID_RF) ||
        ctx->rx_buf[1] != NCI_OID_RF_DISCOVER_MAP || ctx->rx_buf[3] != 0x00) {
        ESP_LOGE(TAG, "RF_DISCOVER_MAP failed");
        return ESP_ERR_INVALID_RESPONSE;
    }

    ret = nci_set_config_cmd(ctx, "LA_SEL_INFO", nci_cmd_set_sel_info,
                             sizeof(nci_cmd_set_sel_info), false);
    if (ret != ESP_OK) return ret;

    ret = nci_transceive(ctx, nci_cmd_set_listen_routing,
                         sizeof(nci_cmd_set_listen_routing), 500);
    if (ret != ESP_OK) return ret;
    if (ctx->rx_len < 4 || ctx->rx_buf[0] != (NCI_MT_RSP | NCI_GID_RF) ||
        ctx->rx_buf[1] != NCI_OID_RF_SET_ROUTING || ctx->rx_buf[3] != 0x00) {
        ESP_LOGE(TAG, "RF_SET_ROUTING failed (status=0x%02X)",
                 ctx->rx_len > 3 ? ctx->rx_buf[3] : 0xFF);
        return ESP_ERR_INVALID_RESPONSE;
    }

    ESP_LOGI(TAG, "card-emu mode ok");
    return ESP_OK;
}

static void nci_drain_pending(nci_context_t *ctx, int max_frames, uint32_t wait_ms)
{
    for (int i = 0; i < max_frames; i++) {
        if (!nci_wait_for_irq(wait_ms))
            break;
        if (nci_read(ctx, ctx->rx_buf, &ctx->rx_len) != ESP_OK)
            break;
    }
}

// Wait for the response to an RF command; notifications queued ahead
// of it are discarded.
static esp_err_t nci_await_rsp(nci_context_t *ctx, uint8_t oid, uint32_t timeout_ms)
{
    for (int i = 0; i < 4; i++) {
        if (!nci_wait_for_irq(timeout_ms))
            return ESP_ERR_TIMEOUT;
        esp_err_t ret = nci_read(ctx, ctx->rx_buf, &ctx->rx_len);
        if (ret != ESP_OK)
            return ret;
        if (ctx->rx_len >= 4 &&
            ctx->rx_buf[0] == (NCI_MT_RSP | NCI_GID_RF) &&
            ctx->rx_buf[1] == oid)
            return ESP_OK;
    }
    return ESP_ERR_INVALID_RESPONSE;
}

esp_err_t nci_stop_discovery(nci_context_t *ctx)
{
    esp_err_t ret = nci_write(ctx, nci_cmd_deactivate_idle,
                              sizeof(nci_cmd_deactivate_idle));
    if (ret != ESP_OK)
        return ret;
    ret = nci_await_rsp(ctx, NCI_OID_RF_DEACTIVATE, 50);
    if (ret != ESP_OK)
        ESP_LOGW(TAG, "RF_DEACTIVATE: no response (%s)", esp_err_to_name(ret));
    // The matching RF_DEACTIVATE_NTF (type idle) must not leak into the
    // event loop, where it would read as a reader-driven deactivation.
    nci_drain_pending(ctx, 2, 10);
    return ESP_OK;
}

static esp_err_t nci_send_discover(nci_context_t *ctx, uint8_t *status_out)
{
    *status_out = 0xFF;
    esp_err_t ret = ESP_FAIL;
    for (int attempt = 1; attempt <= 3; attempt++) {
        ret = nci_write(ctx, nci_cmd_discover_cardemu,
                        sizeof(nci_cmd_discover_cardemu));
        if (ret == ESP_OK)
            ret = nci_await_rsp(ctx, NCI_OID_RF_DISCOVER, 100);
        if (ret == ESP_OK) {
            *status_out = ctx->rx_buf[3];
            return ESP_OK;
        }
        // The NFCC can refuse a frame while it wakes from standby
        // (enabled above), so send the whole frame again.
        ESP_LOGW(TAG, "RF_DISCOVER attempt %d: %s", attempt, esp_err_to_name(ret));
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return ret;
}

esp_err_t nci_start_discovery_cardemu(nci_context_t *ctx)
{
    ESP_LOGI(TAG, "start discovery");

    memcpy(ctx->discovery_cmd, nci_cmd_discover_cardemu,
           sizeof(nci_cmd_discover_cardemu));
    ctx->discovery_cmd_len = sizeof(nci_cmd_discover_cardemu);

    nci_drain_pending(ctx, 8, 5);

    uint8_t status = 0xFF;
    esp_err_t ret = nci_send_discover(ctx, &status);
    if (ret != ESP_OK)
        return ret;

    if (status == 0x03) {
        ESP_LOGW(TAG, "RF_DISCOVER semantic error, deactivating to idle and retrying");
        nci_stop_discovery(ctx);
        ret = nci_send_discover(ctx, &status);
        if (ret != ESP_OK)
            return ret;
    }

    if (status != 0x00) {
        ESP_LOGE(TAG, "RF_DISCOVER failed (status=0x%02X)", status);
        return ESP_ERR_INVALID_RESPONSE;
    }

    ESP_LOGI(TAG, "listening for NFC readers");
    return ESP_OK;
}

esp_err_t nci_setup_cardemu(nci_context_t *ctx, i2c_master_bus_handle_t bus)
{
    esp_err_t ret;
    if ((ret = nci_init(ctx, bus))              != ESP_OK) return ret;
    if ((ret = nci_core_reset(ctx))             != ESP_OK) return ret;
    if ((ret = nci_core_init(ctx))              != ESP_OK) return ret;
    if ((ret = nci_configure_settings(ctx))     != ESP_OK) return ret;
    if ((ret = nci_configure_cardemu_mode(ctx)) != ESP_OK) return ret;
    if ((ret = nci_start_discovery_cardemu(ctx)) != ESP_OK) return ret;
    return ESP_OK;
}

// --- Steady-state API ------------------------------------------------------

// Discard whatever the NFCC still has queued for the host. The tag keeps
// listening between presentations, so frames from a reader that tapped
// while nothing was running can be waiting when a presentation starts.
void nci_flush(nci_context_t *ctx)
{
    nci_drain_pending(ctx, 16, 5);
}

bool nci_poll_frame(nci_context_t *ctx, uint32_t timeout_ms)
{
    if (!nci_wait_for_irq(timeout_ms))
        return false;
    ctx->rx_len = 0;
    return nci_read(ctx, ctx->rx_buf, &ctx->rx_len) == ESP_OK && ctx->rx_len > 0;
}

const uint8_t *nci_frame(const nci_context_t *ctx)
{
    return ctx->rx_buf;
}

uint32_t nci_frame_len(const nci_context_t *ctx)
{
    return ctx->rx_len;
}

esp_err_t nci_send_data(nci_context_t *ctx, const uint8_t *payload, size_t len)
{
    // Single frame buffer: only one task drives the NCI link (the same
    // contract the whole context relies on).
    static uint8_t frame[NCI_MAX_FRAME_SIZE];
    if (len > sizeof(frame) - 3)
        return ESP_ERR_INVALID_SIZE;
    frame[0] = NCI_MT_DATA;          // MT=data, PBF=0, conn id 0
    frame[1] = (len >> 8) & 0xFF;    // RFU (len fits one frame, so 0)
    frame[2] = len & 0xFF;
    if (len > 0)
        memcpy(&frame[3], payload, len);
    return nci_write(ctx, frame, 3 + len);
}

esp_err_t nci_restart_discovery(nci_context_t *ctx)
{
    esp_err_t ret = nci_stop_discovery(ctx);
    if (ret != ESP_OK)
        return ret;
    return nci_start_discovery_cardemu(ctx);
}
