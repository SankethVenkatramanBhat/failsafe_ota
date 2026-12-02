# Fail-Safe OTA for ESP32

An ESP-IDF project that checks a server for a newer firmware version and lets the user trigger an over-the-air update with the ESP32 BOOT button.

The project uses ESP32 OTA partitions so it can boot the updated firmware and roll back if the new image fails its first boot validation.

## Status

Personal learning project. Tested with a local HTTP firmware server. Setup details and further improvements will be added.

## Hardware

- ESP32 development board

## Project files

- `main/failsafe_ota.c` — Wi-Fi connection, version check, OTA update, rollback validation, and LED/button handling.
- `version.txt` — firmware version served alongside the update image.

## Note

Configure your own Wi-Fi credentials and server address before building. Do not commit passwords or other private credentials.