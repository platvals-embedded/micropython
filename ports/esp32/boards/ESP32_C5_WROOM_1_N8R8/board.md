The following files are firmware images for ESP32-C5 modules with 8MiB of flash
(N8) and 8MiB of Quad PSRAM (R8), e.g. ESP32-C5-WROOM-1-N8R8, with a
40MHz/48MHz crystal frequency.

This build always enables PSRAM (Quad mode) and configures an 8MiB flash layout:
a 3MiB firmware region and the remaining ~5MiB as the user filesystem (LFS2).

For modules with 4MiB of flash and/or no PSRAM, use the generic ESP32_GENERIC_C5
firmware instead, which auto-detects PSRAM at startup.
