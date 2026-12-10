// PCF8591 (NXP) single-ended reads with channel auto-increment.
//
// Protocol (datasheet, "A/D conversion"): writing the control byte selects the input mode and the
// first channel; every byte of a following read starts the next conversion and returns the result
// of the PREVIOUS one. With auto-increment, a 5-byte read therefore returns
//   [stale, AIN0, AIN1, AIN2, AIN3]
// and the first byte is discarded.
#include "svc_pcf8591.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define CTRL_AUTO_INCREMENT 0x04   // bit 2; bit 6 (analog output enable) stays 0: DAC and its LED off
#define CTRL_FOUR_SINGLE    0x00   // bits 5-4: four single-ended inputs
#define TIMEOUT_MS          20

static const char *TAG = "pcf8591";
static i2c_master_dev_handle_t s_dev;
static SemaphoreHandle_t s_mu;
static int s_answered = -1;        // last read state (-1 = none yet), only to log transitions

bool svc_pcf8591_init(i2c_master_bus_handle_t bus, uint8_t addr)
{
    if (s_dev) return true;
    if (!bus) return false;
    if (!s_mu) s_mu = xSemaphoreCreateMutex();
    if (!s_mu) return false;
    const i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 100000,
    };
    if (i2c_master_bus_add_device(bus, &dc, &s_dev) != ESP_OK) {
        ESP_LOGE(TAG, "cannot add device 0x%02X", addr);
        s_dev = NULL;
        return false;
    }
    ESP_LOGI(TAG, "registered at 0x%02X (100 kHz)", addr);
    return true;
}

bool svc_pcf8591_read_all(uint8_t out[SVC_PCF8591_CHANNELS])
{
    if (!s_dev) return false;
    const uint8_t ctrl = CTRL_FOUR_SINGLE | CTRL_AUTO_INCREMENT;   // start at AIN0
    uint8_t rx[SVC_PCF8591_CHANNELS + 1];
    xSemaphoreTake(s_mu, portMAX_DELAY);
    const esp_err_t e = i2c_master_transmit_receive(s_dev, &ctrl, 1, rx, sizeof rx, TIMEOUT_MS);
    xSemaphoreGive(s_mu);

    const int ok = e == ESP_OK;
    if (ok != s_answered) {
        if (ok) ESP_LOGI(TAG, "answering");
        else ESP_LOGW(TAG, "not answering (%s)", esp_err_to_name(e));
        s_answered = ok;
    }
    if (!ok) return false;
    for (int i = 0; i < SVC_PCF8591_CHANNELS; i++) out[i] = rx[i + 1];
    return true;
}
