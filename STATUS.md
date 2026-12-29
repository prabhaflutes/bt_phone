# BaseOS v4.2 Status

- **State:** **PAUSED** — waiting for USB-OTG flashing and hardware testing (ESP32 DevKit V1, no SD card attached yet)
- **Version:** BaseOS Unified v4.2 (`4.2.0`)
- **Last Verified Commit:** `83cba65`
- **CI Build:** [Build BaseOS v4.2 #52474632787](https://github.com/prabhaflutes/bt_phone/actions/runs/52474632787) — **PASSED** (`5m44s`, zero `iram0_0_seg` / `dram0_0_seg` overflows)
- **Firmware Footprint:**
  - `BaseOS_v4.2.bin`: `0x18ac50` bytes (`1,616,976 B` / **1.54 MiB**) in `app0` (`2.5 MB`, **~981 KB free**)
  - `BaseOS_v4.2_merged.bin`: `0x19ac50` bytes (`1,682,512 B`) — flash at offset `0x0`, `115200` baud
- **Current Hardware Constraints:** See [`AGENTS.md`](AGENTS.md) (`ESP32-D0WD`, 320 KB internal SRAM, no PSRAM, 4 MB Flash, always-on BT Classic HFP @ 240 MHz, `sd_ready() == false` safe).

## Next Planned Tasks
1. Flash `BaseOS_v4.2_merged.bin` via USB-OTG and test HFP calling + Web Mirror (`/`, `/fb`, `/key`) with no SD card attached.
2. Add lightweight JSON endpoints for the BaseOS Companion Android app.
3. Test SD Voice Memos and `.bapp` apps once an SD card reader is attached.
4. Integrate E22-900M22S LoRa module.
