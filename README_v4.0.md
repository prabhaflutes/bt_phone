# BaseOS Unified v4.0 — Integrated Always-On Phone (HFP)

Full BaseOS Unified OS with **Bluetooth Classic HFP Calling built directly into the OS**—no external calling app, no rebooting!

## What's Integrated in v4.0
- **Always-On Background Phone (Core 0):** Bluetooth Classic HFP (`BaseOS Handset`) stays active 24/7 no matter which app or screen is open (Home, Map, Files, Store, `.bapp` apps, Settings, or Pocket Lock).
- **Incoming Call Override:** Incoming calls automatically wake the screen, override Pocket Lock (`ACTION` answers, `BACK` declines), and pause Wi-Fi automatically for zero-stutter `<50 ms` voice audio, then resume Wi-Fi 3 s after the call ends.
- **Feature-Phone Instant Dialing on Home:** Press `0-9`, `*`, `#` (or hold `0` for `+`) directly on the Home screen to start typing a number immediately; press `ACTION` or `OK` to call through your paired Android phone.
- **Active Earpiece & Loudspeaker + Live Mic Meter:** Pop-free switching between emerald `EARPIECE` and amber `SPEAKER`, half-duplex speaker echo trim, live 3-bar Mic-Active meter, In-Call DTMF (`0-9 * #`), and built-in Audio/Loopback tests (`MENU` in Phone).
- **Zero-Reboot `.bapp` App Store:** Keep downloading and running `.bapp` apps from your `BaseOS-apps` GitHub repo with zero reboots.

## How to Build & Flash (No PC Needed)
1. Unzip `BaseOS_Unified_v4.0_Integrated_Phone.zip` and push the contents of `BaseOS_v4/` to your `bt_phone` GitHub repo via Termux.
2. Open the **Actions** tab on GitHub -> wait ~4-5 minutes -> download **`BaseOS-v4.0-Integrated-Phone`**.
3. Flash **`BaseOS_v4.0_merged.bin`** at offset **`0x0`** (115200 baud) using your Android USB OTG ESP32 flasher!
