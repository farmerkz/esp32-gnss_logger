# AGENTS.md — AI Agent Instructions (ESP32 GNSS Logger & Wardriving)

Unified specification of architecture, hardware pinout, coding standards, and maintenance rules for **ESP32 GNSS Logger & Wardriving**.

---

## 1. Project Overview and Related Documentation

Embedded firmware for the **ESP32** microcontroller performing autonomous geospatial track logging (**GPX 1.0**) and Wi-Fi network scanning (**Wigle CSV v1.4**) with SPI SD card storage, a local web interface, and automatic upload of completed archives to a remote FTP server.

- **Platform & Stack**: ESP32, **ESP-IDF v6.x (Native C / CMake)** framework, **FreeRTOS** RTOS.
- **User Manual & Architecture**: [README.md](README.md)
- **Configuration Reference (`config.json` & NVS)**: [CONFIG.md](CONFIG.md)
- **Server-side Wigle Upload Scripts**: [scripts/README.md](scripts/README.md)
- **Official ESP-IDF Documentation**: `https://docs.espressif.com/projects/esp-idf/en/stable/esp32/index.html`

---

## 2. Hardware Platform and Pinout

| Peripheral / Signal | ESP32 Pin | Function and Electrical Requirements |
| :--- | :---: | :--- |
| **GNSS UART RX (ESP32)** | `GPIO 16` | Receive data from u-blox module (`TX GNSS -> GPIO 16`) |
| **GNSS UART TX (ESP32)** | `GPIO 17` | Transmit `UBX-CFG-*` configuration commands (`GPIO 17 -> RX GNSS`) |
| **SD SPI CS** | `GPIO 5` | SD card slave select |
| **SD SPI MOSI** | `GPIO 23` | Master Out Slave In data line |
| **SD SPI MISO** | `GPIO 19` | Master In Slave Out data line (**10 kOhm pull-up to 3.3V required**) |
| **SD SPI CLK** | `GPIO 18` | SPI clock line (frequency capped at `4 MHz` for noise immunity) |
| **Buzzer (LEDC PWM)** | `GPIO 25` | Audible status indication (sole indication channel; **no RGB/LED used**) |

### Buzzer Notification Codes (`app_buzzer.h`)
- **`APP_BUZZER_STARTUP`**: dual ascending tone (`1000 Hz -> 1500 Hz`).
- **`APP_BUZZER_FILE_ROTATE`**: short quiet click (`2000 Hz`, 20 ms).
- **`APP_BUZZER_FTP_SUCCESS`**: major triad (`1000 -> 1250 -> 1500 Hz`).
- **`APP_BUZZER_FATAL`**: 5 intermittent beeps (`800 Hz`) before emergency reboot.

---

## 3. Software Architecture and Module Structure

```text
esp32-gnss_logger/
├── CMakeLists.txt                  # Root CMake build script
├── partitions.csv                  # Partition table (ota_0 and ota_1, 1.875 MB each)
├── sdkconfig.defaults              # Kernel config (CPU 160 MHz, FreeRTOS 1000 Hz, LFN FATFS)
├── AGENTS.md                       # This AI agent guide
├── README.md                       # User and architecture manual
├── CONFIG.md                       # config.json and NVS specification
├── test_ubx_parser.c               # Host unit tests for UBX parser (14 test cases, GCC)
├── main/                           # Main firmware component
│   ├── main.c                      # app_main() entry point, subsystem initialization
│   ├── app_config.h / .c           # /sdcard/config.json reader (cJSON) and NVS fallback
│   ├── app_sdcard.h / .c           # VFS FAT SPI SD, (.wk/.rd) folder layout, g_sd_mutex, dir summary
│   ├── app_gnss.h / .c             # UART baud auto-detection, UBX config, and UTC time
│   ├── app_gpx.h / .c              # Incremental GPX writer and truncated-tag auto-repair
│   ├── app_wigle.h / .c            # Wi-Fi scanning and Wigle CSV v1.4 writer
│   ├── app_wifi.h / .c             # Wi-Fi Station driver management
│   ├── app_ftp.h / .c              # BSD-socket FTP client uploading closed files from .rd
│   ├── app_ota.h / .c              # Firmware OTA from SD/Web (esp_ota_ops + Rollback)
│   ├── app_log_buffer.h / .c       # 24 KB DRAM ring log buffer (RFC 5424) and /sdcard/syslog.txt flush/download rotation
│   ├── app_webserver.h / .c        # HTTP web server for diagnostics, settings, syslog download, and OTA (Basic Auth)
│   └── app_buzzer.h / .c           # LEDC-based buzzer signaling driver
└── components/
    └── ubx_parser/                 # Streaming FSM parser and generator for u-blox UBX packets
        ├── include/ubx_parser.h
        └── ubx_parser.c
```

---

## 4. Critical Project Invariants and Coding Rules

1. **Pure Native C (ESP-IDF)**:
   - Arduino and PlatformIO frameworks are strictly forbidden. Use only native ESP-IDF drivers (`driver/uart.h`, `driver/sdspi_host.h`, `esp_wifi`, `cJSON`, `esp_ota_ops`, `nvs_flash`, `driver/ledc.h`).
2. **Mandatory Cross-Module Impact Analysis**:
   - Before modifying any module, check impact on adjacent FreeRTOS tasks, header contracts, `g_network_event_group` event bits, and mutexes.
3. **SD Card Thread Safety (`g_sd_mutex`), Safe Rename, and `.wk` ➔ `.rd` Pipeline**:
   - All VFS calls (`fopen`, `fwrite`, `fread`, `fseek`, `ftell`, `ferror`, `fclose`, `rename`, `unlink`, `opendir`, `stat`, `ftruncate`) must execute **strictly under `g_sd_mutex`** and guard with `app_sdcard_is_mounted()`.
   - Because FatFs `f_rename()` fails with `EEXIST` when the destination exists, use `app_sdcard_safe_rename()` (under `g_sd_mutex`) for moving files across `.wk`/`.rd`/`.sd`, syslog rotation, and atomic `config.json.tmp` commits.
   - Active writes go only to `/sdcard/gps.wk` and `/sdcard/wifi.wk`. Upon closing and rotation, files move to `/sdcard/gps.rd` and `/sdcard/wifi.rd`.
   - The FTP client (`app_ftp.c`) reads and uploads **exclusively from `.rd` directories**, preventing corruption of open files.
   - Any software reboot or OTA rollback must call `app_system_safe_reboot()` (or `app_system_prepare_reboot()` before rollback) to stop writers and `app_ftp` (`app_ftp_shutdown()`), flush/`fsync`/close active files, and unmount the SD card before resetting.
4. **GPX & CSV Power-Loss Self-Recovery (`app_gpx_repair_and_close`, `app_wigle_repair_csv`)**:
   - Each GPX `<trkpt>` is flushed via `fflush()` every 1 s and synced to physical media via `fsync()` every 30 points (plus header, rotation, and shutdown). Wigle CSV calls `fsync()` every 64 lines and sanitizes SSID values against CSV delimiters/control chars.
   - Repair functions scan backwards in 1024-byte blocks (no byte-by-byte `fseek`/`fgetc`), call `ftruncate()` at most once after finding a valid boundary, delete GPX files with corrupted headers, and close with `fsync()`.
5. **Deterministic GNSS Initialization & Atomic Fix Queries (`app_gnss.c`)**:
   - Auto-baud cycle `[115200, 9600, 38400, 57600, 19200]` detecting binary `UBX` packets and valid NMEA talker sentences (`$GP`/`$GN`/`$GL`/`$GA`/`$BD` terminated with CR/LF).
   - Always send `UBX-CFG-PRT` (switch to `115200` baud and `outProtoMask = 0x0001` UBX-only) and verify a UBX response, then `UBX-CFG-MSG` to enable `NAV-PVT` and `NAV-DOP`, `UBX-CFG-NAV5` (`applyMask = 0x0010`, `pDop = pdop_mask * 10` clamped to `uint16_t`, `pAcc = pacc_mask` in meters), followed by `ubx_parser_init()`.
   - Consumers must use `app_gnss_get_valid_pvt(&pvt, max_age_ms)` (single mutex lock + freshness check) and deduplicate GPX points by `iTOW`. System clock stores true UTC with POSIX `TZ` and resyncs hourly.
6. **Network Synchronization (FSM)**:
   - `app_wigle` is the single source of truth for home Wi-Fi visibility.
   - `app_wifi` keeps Wi-Fi connected while the target AP remains visible (regardless of `webserver_enable`), and waits for `BIT_WIFI_DISCONNECTED` before raising `BIT_WIFI_FAILED`.
   - `app_ftp` does not control the Wi-Fi driver directly; it synchronizes via `g_network_event_group`.
7. **OTA Safety and Backward Compatibility**:
   - When changing `config.json` format, NVS keys, or SD card directory layout, verify that OTA updates over previous versions will not trigger a bootloop.

---

## 5. Build, Unit Testing, and Flashing

### 5.1. Firmware Build (ESP-IDF)
Run all `idf.py` commands after sourcing the ESP-IDF environment in `~/` or `~/.espressif/`:
```bash
# Activate current ESP-IDF v6.x environment
. $(ls -d ~/.espressif/v*/esp-idf/export.sh | tail -n 1)

# Build project
idf.py build
```
After any code change, the agent **must** verify a clean `idf.py build`.

### 5.2. Host UBX Parser Unit Tests
After any change in `components/ubx_parser/`, compile and run the host unit tests (14 test cases):
```bash
gcc -Icomponents/ubx_parser/include test_ubx_parser.c components/ubx_parser/ubx_parser.c -o test_ubx_parser && ./test_ubx_parser && rm -f test_ubx_parser
```

### 5.3. Strict Device Flashing Policy
- **No autonomous flashing**: the agent **never** runs `idf.py flash` or `esptool` on its own initiative — only upon explicit user instruction.
- Flashing uses UART (auto-detecting `/dev/cu.usbserial*` / `/dev/cu.wchusbserial*` if unspecified) and writes the full image (bootloader + partition table + application).

---

## 6. Documentation, Git Workflow, and Release Management

1. **Documentation Updates & Language**: any change to config parameters, module APIs, or algorithms requires synchronously updating [README.md](README.md), [CONFIG.md](CONFIG.md), and this [AGENTS.md](AGENTS.md). Keep user-facing documentation ([README.md](README.md), [CONFIG.md](CONFIG.md), `scripts/README.md`) and code comments in Russian; keep agent files ([AGENTS.md](AGENTS.md)) in English.
2. **Branching Strategy & GitHub MCP**:
   - Feature/fix/chore branches (`feat/...`, `fix/...`, `chore/...`) branch off `dev`.
   - All GitHub operations (PRs, Issues, releases, branches, CI status) go through the `github-mcp-server` MCP server.
3. **Commits & Version Prediction (`git-release-workflow`)**:
   - `git commit` and `git push` are executed **only upon explicit user request**.
   - Before every commit, strictly follow the global `git-release-workflow` skill via `release-manager` MCP:
     `analyze_staged_changes_for_commit` ➔ generate Conventional Commit ➔ `validate_commit_message` ➔ `git commit` ➔ `predict_next_version`.

---

## Agent Routing

Follow global delegation rules in `~/.gemini/config/rules/AGENTS.md`:
- **Commits & releases** → `release-worker` (`git-release-workflow`, profile P5, `flash`).
- **Builds, tests & code edits** → P4 subagent (`flash` for 1–2 files, `pro` for cross-module changes), `BypassSandbox: false`.
- **Datasheet lookups** → `datasheet-worker` (`datasheet-librarian`, profile P3, `flash_lite`).
