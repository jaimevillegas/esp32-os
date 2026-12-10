#pragma once
// PCF8591 driver: 4-channel 8-bit ADC on the shared I2C bus (external expansion port).
// os_core/analog_glue.cpp is the only user.
//
// The chip only supports standard-mode I2C (100 kHz). The ESP-IDF master driver sets the clock
// per device, so the touch controller on the same bus keeps its 400 kHz.
#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SVC_PCF8591_CHANNELS 4

// Registers the device on `bus`. Idempotent; it does not need the chip to be connected, so a
// module plugged in later starts answering on the next read. Returns false on a driver error.
bool svc_pcf8591_init(i2c_master_bus_handle_t bus, uint8_t addr);

// Converts the four single-ended inputs (AIN0..AIN3) in one transaction and stores them in
// out[0..3] (0..255, full scale = VREF, which is VCC on the YL-40 module). The analog output
// stays disabled. Thread-safe. Returns false when the chip does not answer.
bool svc_pcf8591_read_all(uint8_t out[SVC_PCF8591_CHANNELS]);

#ifdef __cplusplus
}
#endif
