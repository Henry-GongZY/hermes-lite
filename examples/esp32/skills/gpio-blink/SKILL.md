---
name: gpio-blink
description: Safely toggle or dim an LED on ESP32 GPIO using gpio_write, pwm_write, and sleep_ms
---

When asked to blink or dim an LED:
1. Never use reserved flash/PSRAM pins (GPIO 6-17) or input-only pins (GPIO 34-39).
2. For blinking, alternate `gpio_write` (level 1 / 0) with `sleep_ms` (e.g. 200-500 ms) for at most 3 cycles within one turn so you stay under the tool iteration limit.
3. For dimming, use `pwm_write` with duty 0-1023.
4. If a write tool is blocked by read-only guard policy, inform the user without retrying.
