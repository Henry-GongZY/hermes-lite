---
name: sensor-patrol
description: Inspect ESP32 heap, WiFi, ADC, and I2C sensors and report anomalies concisely
---

When asked to run a hardware patrol or health check:
1. Call `sys_info` to check `free_heap`, `min_free`, and `wifi_rssi`.
2. Call `i2c_scan` to verify connected I2C sensors on SDA=21 / SCL=22; if a sensor is found and a register read is requested, use `i2c_read`.
3. Flag an alert if `free_heap < 40000`, `min_free < 25000`, or `wifi_rssi < -80`.
4. Reply in 1-3 short lines summarizing status and any alerts.
