# Teensy KM Switch (`teensy-mouse`)

A low-latency, dual-**Teensy 4.1** hardware USB Keyboard & Mouse (KM) switch for two computers (e.g., a Windows desktop and a laptop), featuring **native relative mouse HID**, **automatic monitor-edge switching**, **bidirectional UART over-the-air (OTA) peer firmware flashing**, and a **parametric 3D-printable enclosure**.

Unlike software KVM tools (Synergy, Barrier, Mouse Without Borders), zero network connection is required—making it work cleanly across corporate VPNs, isolated VLANs, BIOS/UEFI, and lock screens. Unlike absolute-coordinate hardware switches (such as DeskHop), **mouse input remains 100% pure relative USB HID on the hot path**, preserving native OS pointer acceleration, high polling rates, 16-bit high-DPI fast flicks, MMO/RPG mouse side keypads, and Raw Input in FPS games.

---

## Architecture Overview

```text
  Physical Mouse / Keyboard / MMO Keypad (plug into either Teensy's 5-pin USB Host port)
               │                                           │
               ▼                                           ▼
     ┌───────────────────┐   1 Mbaud Full-Duplex   ┌───────────────────┐
     │     Teensy 1      │◄═══ COBS + CRC-8 UART ══►│     Teensy 2      │
     │  NODE_ID = 1      │   TX2(8) ──1kΩ──► RX4(16)│  NODE_ID = 2      │
     │  Master / Desktop │   RX2(7) ◄──1kΩ── TX4(17)│  Peer / Laptop    │
     └─────────┬─────────┘          GND ◄──► GND    └─────────┬─────────┘
               │ Micro-USB                                    │ Micro-USB
               │ (Composite HID + Serial)                     │ (Composite HID + Serial)
               ▼                                              ▼
      ┌─────────────────┐                            ┌─────────────────┐
      │   PC 1 (Desktop)│                            │   PC 2 (Laptop) │
      │ TeensyKmHelper  │                            │ TeensyKmHelper  │
      └─────────────────┘                            └─────────────────┘
```

### Key Design Choices
- **Hybrid Relative HID + Out-of-Band OS Cursor Telemetry**:
  - Ordinary mouse and keyboard reports are forwarded immediately in firmware at 480 Mbps High-Speed USB (`bInterval = 2` / 250 µs microframes; ~110 µs over 1 Mbaud UART) without ever waiting on Windows.
  - A lightweight (~32 KB, `0.00%` idle CPU) `PerMonitorV2` C# system-tray utility on each PC monitors actual OS cursor coordinates over the Teensy's composite virtual COM port (`USB_SERIAL_HID`). When the OS cursor hits a configured crossing edge, the active Teensy counts raw HID push overshoot against a configurable hysteresis threshold, switches targets, and instructs the destination PC's helper to warp the cursor (`SetCursorPos`) to the matching physical entry coordinate.
  - **Graceful Hardware Fallback**: If either helper app is closed, on a `Win+L` lock screen, or in a UAC prompt / BIOS, telemetry expires after 180 ms and the switch continues operating seamlessly via keyboard hotkeys or a physical button.
- **Lossless High-DPI Mouse & Composite Keyboard/MMO Support**:
  - Custom `TransparentMouseHost` (`USBHIDInput`) accumulates 16-bit signed X/Y deltas atomically and drains them across Teensy's 4 DMA TX buffers without `int8_t` wraparound or lost distance on fast flicks, preserving all 5 mouse buttons plus vertical and horizontal tilt/pan scrolling.
  - `LedFixKeyboardController` + `MmoKeypadHost` support 6KRO, NKRO, Consumer Media keys, composite MMO/RPG mouse side number pads (even on `bInterfaceProtocol == 2` mouse interfaces), simultaneous dual-source key merging across both Teensys, and active-PC Caps/Num/Scroll Lock LED synchronization.
- **Single-Cable Dual-Teensy UART Flashing (`PeerOta.h` + `flash-all.ps1`)**:
  - Either Teensy can reflash the other over the existing 1 Mbaud UART link (~3–5 seconds). Incoming firmware is staged in upper QSPI flash (`0x60400000`), verified against Teensy 4.1's `FCFB` FlexSPI header magic and full IEEE 802.3 CRC-32, and atomically copied to `0x60000000` from ITCM RAM (`FASTRUN`). The factory `MKL02` HalfKay bootloader chip is untouched, so the boards cannot be bricked.

---

## Repository Layout

| Path | Description |
| --- | --- |
| `teensy-mouse.ino` | Unified Teensy 4.1 firmware for both `NODE_ID=1` (Master / `Serial2`) and `NODE_ID=2` (Peer / `Serial4`) |
| `LinkProtocol.h` | 1 Mbaud COBS + CRC-8 binary UART framing, HID/edge/config/OTA packet definitions |
| `PeerOta.h` | ITCM RAM-resident Teensy 4.1 FlexSPI QSPI flash staging, `FCFB` + CRC-32 verification, and atomic commit |
| `NodeConfig.h` | Node selector header (`#define NODE_ID 1` or `2`; automatically managed by `flash-all.ps1`) |
| `sketch.yaml` | Arduino CLI target profile (`teensy:avr:teensy41:usb=serialhid`) |
| `flash-all.ps1` | One-command build + USB local flash + UART OTA peer flash script |
| `helper/TeensyKmHelper.cs` | Zero-dependency Windows C# tray app & draggable monitor layout editor (`PerMonitorV2` DPI-aware) |
| `helper/app.manifest` | Win32 `PerMonitorV2` DPI awareness manifest |
| `helper/build-helper.ps1` | Generates multi-resolution `app.ico` and compiles `TeensyKmHelper.exe` using built-in Windows `csc.exe` |
| `cad/teensy_mouse_case.py` | Parametric `build123d` 3D-printable two-piece enclosure for dual Teensy 4.1s on a 50×70 mm perfboard |
| `cad/exports/` | Ready-to-print `.stl` and `.step` files (`teensy_mouse_case_bottom` and `teensy_mouse_case_top`) |

---

## Hardware Wiring

### 1. Inter-Teensy UART Link
| Teensy 1 (Desktop, `Serial2`) | Series Protection | Teensy 2 (Laptop, `Serial4`) |
| --- | --- | --- |
| `TX2` (Pin 8) | `1 kΩ` resistor | `RX4` (Pin 16) |
| `RX2` (Pin 7) | `1 kΩ` resistor | `TX4` (Pin 17) |
| `GND` | Direct wire | `GND` |

*(Optional momentary switch button: wire between **Pin 2** and **GND** on either Teensy.)*

### 2. USB Host Peripherals (Teensy 4.1 5-Pin USB Host Header)
Plug your mouse into one Teensy's 5-pin USB Host header and your keyboard into the other (or connect both via a USB hub on either board):
- `+5V` → Red (`VBUS`)
- `D-` → White (`Data -`)
- `D+` → Green (`Data +`)
- `GND` → Black (`Ground`)
- `GND` → Shield / Drain

### 3. Power Options
- **Independent PC power (no trace cut)**: Each PC powers its own Teensy via Micro-USB (the `1 kΩ` UART resistors limit back-feed current safely if one PC is powered down; note that whichever PC powers a Teensy must be on for that Teensy's local USB Host peripheral to stay powered).
- **Always-on Desktop power (recommended if laptop is frequently unplugged)**: Cut the bottom `VIN–VUSB` jumper pad on **Teensy 2** (verify open with a multimeter!) and power Teensy 2's `VIN` (`5V`) pin from an always-on 5 V feed from the Desktop. *(Note: Teensy 1's Micro-USB input passes through a 500 mA `F1` PTC polyfuse; for high-draw RGB keyboards + gaming mice exceeding ~450 mA combined, feed `VIN` from a separate 5 V USB cable/supply rather than chaining through Teensy 1's polyfuse.)*

---

## Building & Flashing Firmware

### Prerequisites
Install [Arduino CLI](https://arduino.github.io/arduino-cli/) and the official PJRC Teensyduino core:
```powershell
arduino-cli config add board_manager.additional_urls https://www.pjrc.com/teensy/package_teensy_index.json
arduino-cli core update-index
arduino-cli core install teensy:avr
```

### Initial Bootstrap (First Flash Only)
Flash each Teensy once over Micro-USB so both boards have the UART OTA receiver installed:
```powershell
# With Teensy 1 plugged into USB:
.\flash-all.ps1 -LocalOnly -LocalNode 1

# With Teensy 2 plugged into USB:
.\flash-all.ps1 -LocalOnly -LocalNode 2
```

### Subsequent Updates (Flash Both Boards Together from One Cable)
Once bootstrapped, keep your USB cable plugged into *either* Teensy and run:
```powershell
.\flash-all.ps1
```
`flash-all.ps1` compiles both `NODE_ID=1` and `NODE_ID=2`, auto-detects which Teensy is locally connected via USB, flashes the local Teensy over USB, and streams the peer Teensy's firmware across the 1 Mbaud UART link (~4–5 seconds) with full CRC-32 verification.

Useful flags:
- `.\flash-all.ps1 -NoBuild` — Skip recompilation and flash existing binaries in `build/`.
- `.\flash-all.ps1 -PeerOnly` — Only update the remote Teensy over UART.
- `.\flash-all.ps1 -LocalOnly` — Only update the USB-attached Teensy.

---

## Switching Controls & Diagnostics

- **Automatic Monitor-Edge Switching**: Push the cursor past the configured crossing edge while `TeensyKmHelper.exe` is running on both PCs.
- **Keyboard Hotkeys** (always active, zero OS software required):
  - Double-tap **Scroll Lock** (within 400 ms), **or**
  - Press **Right Ctrl + Right Shift**
- **Physical Button**: Momentary button between **Pin 2** and **GND** on either Teensy.
- **Onboard LED (`Pin 13`)**: **Solid ON** on the currently active PC's Teensy; **OFF** on the standby Teensy.
- **USB Serial Console (`115200` baud)**:
  - `1` / `2` / `s` — Switch to PC1, switch to PC2, or toggle active PC.
  - `i` — Print live node role, active PC, UART link status, enumerated USB Host VID:PID/interfaces, LED bitmasks, and UART `TX` / `RX` / `CRC_ERR` counters.

---

## Windows Tray Helper (`TeensyKmHelper.exe`)

Uses Windows' built-in `.NET Framework 4.x` C# compiler (`csc.exe`)—**no .NET SDK download or installer required** on either PC.

### Build
```powershell
.\helper\build-helper.ps1
```
Produces `helper\TeensyKmHelper.exe` (~32 KB standalone binary with embedded `app.ico` and `PerMonitorV2` manifest).

### Usage
1. Run `TeensyKmHelper.exe` on **PC 1 (Desktop)** and copy the single `TeensyKmHelper.exe` file to **PC 2 (Laptop)** and run it there.
2. Each instance automatically locates its Teensy 4.1 (`VID_16C0&PID_0487`), handles mixed-DPI / multi-monitor negative desktop coordinates, and reconnects automatically across sleep/resume or USB replugs.
3. Double-click the tray icon (or right-click → **Configure Monitor Layout...**):
   - Drag **PC2 (Laptop)** around **PC1 (Desktop)** to match your physical desk side (Left, Right, Top, Bottom) and stagger offset.
   - Adjust **PC2 Physical Scale %**, **Edge Overshoot (Hysteresis)**, **Switch Cooldown**, or uncheck **Enable Automatic Monitor-Edge Switching** for fullscreen gaming (**Gaming Lock**).
   - Click **Save & Synchronize All** to persist settings to Teensy 1's EEPROM and immediately live-sync both Teensys and the other PC's helper app.

---

## 3D-Printable Enclosure (`cad/`)

`cad/teensy_mouse_case.py` generates a support-free FDM 3D-printable two-piece case sized for two Teensy 4.1 boards mounted side-by-side on a standard 50×70 mm perfboard:
- **Drop-in split-line cable cutouts** so pre-soldered USB Host cables install without desoldering.
- **Top lid access** for both Program buttons, active-PC LED viewing windows, and MCU cooling vents.
- Ready-to-slice exports are included in [`cad/exports/`](cad/exports/).

---

## License

Released under the [MIT License](LICENSE).
