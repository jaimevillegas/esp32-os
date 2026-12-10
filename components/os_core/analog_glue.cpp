// Glue between the PCF8591 driver (svc_pcf8591) and the framework (os::Analog for apps).
//
// The shared I2C bus is created when the UI starts, after the services are wired, so the device is
// registered lazily on the first read. The object always exists: a missing module only makes
// read() return false, and a module plugged in later starts working without a restart.
#include "bsp_es3c35p.h"
#include "core_internal.h"
#include "esp_log.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "svc_pcf8591.h"

namespace os::core {

namespace {

class AnalogImpl final : public Analog {
 public:
  bool read(uint8_t out[kChannels]) override {
    if (!registered_) {
      registered_ = svc_pcf8591_init(bsp_i2c_get(), CONFIG_SVC_PCF8591_ADDR);
      if (!registered_) return false;
    }
    return svc_pcf8591_read_all(out);
  }

 private:
  bool registered_ = false;
};

AnalogImpl s_analog;

#ifdef CONFIG_OS_DEBUG_ANALOG
// Bring-up aid: logs the four inputs every second. The voltage is the one at the pin, assuming
// VREF = 3.3 V (YL-40 module).
void debugAnalogTask(void*) {
  vTaskDelay(pdMS_TO_TICKS(3000));       // the I2C bus exists once the UI is up
  for (;;) {
    uint8_t v[Analog::kChannels];
    if (s_analog.read(v)) {
      ESP_LOGI("analog", "AIN0 %3u (%4u mV)  AIN1 %3u (%4u mV)  AIN2 %3u (%4u mV)  AIN3 %3u (%4u mV)",
               v[0], v[0] * 3300u / 255, v[1], v[1] * 3300u / 255, v[2], v[2] * 3300u / 255, v[3],
               v[3] * 3300u / 255);
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}
#endif

}  // namespace

Analog* analogService() { return &s_analog; }

void analogStart() {
#ifdef CONFIG_OS_DEBUG_ANALOG
  xTaskCreate(debugAnalogTask, "dbg_analog", 3072, nullptr, 2, nullptr);
#endif
}

}  // namespace os::core
