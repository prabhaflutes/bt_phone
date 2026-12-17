# bt_phone — ESP32 Classic BT HFP Retro Handset

ESP-IDF v5.5 firmware for an original ESP32 DevKit (`ESP32-D0WD`) using:
- **Microphone:** Electret mic + LM358 (5 V) -> AC-coupled 1.65 V bias -> `GPIO 34` (`adc_continuous` DMA @ 32 kHz, decimated to 8 kHz CVSD / 16 kHz mSBC)
- **Speaker:** `GPIO 25` (`dac_oneshot` via 2 MHz `gptimer` ISR) -> 1 uF DC-block -> 47 k + 10 k pot -> PAM8403 `LIN`

## Serial Bench Commands (115200 baud)
- `help` — list all commands
- `mic` — live `GPIO 34` min/max/mid/p2p/clips for 5 seconds
- `tone [hz]` — play 3 s sine tone on `GPIO 25` (default `440`)
- `ring` / `ringoff` — test dual-tone ringtone
- `mgain <1..64>` — fixed mic gain (no AGC, default `16`)
- `vol <0..15>` — speaker volume scale
- `dial <number>` / `redial` / `ans` / `hang` — call controls
- `conn` / `unpair` / `status` — Bluetooth status & pairing controls

## Build Output (GitHub Actions)
Push to `main` -> open **Actions** -> download `bt-phone-esp32-bin` -> flash `bt_phone_merged.bin` at offset `0x0`.
