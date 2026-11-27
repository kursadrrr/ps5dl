# PS5DL — Native PS5 Multi-Connection Downloader & PKG Installer

[![Build PS5DL](https://github.com/kursadrrr/ps5dl/actions/workflows/build.yml/badge.svg)](https://github.com/kursadrrr/ps5dl/actions/workflows/build.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

> **Language:** [Türkçe](README.md) | **English**

**PS5DL** is a self-contained native C payload (`.elf`) for jailbroken **PlayStation 5 / PS5 Pro** consoles that combines a **multi-connection HTTP/HTTPS download manager** with a **built-in PS4/PS5 `.pkg` installer**, controlled through an embedded dark-themed web UI on port `8787`.

Download large files directly onto your PS5 internal SSD or external USB drives at full network speed without transferring through a PC, and install downloaded `.pkg` packages with a single click.

---

## Features

- **Multi-Connection Range Downloader (1–16 connections):** Splits HTTP/HTTPS downloads into parallel byte ranges and writes directly via 256 KiB heap-buffered `pwrite()` into `.part` files — **zero post-download merge delay**.
- **Pause, Resume & Crash Persistence:** Saves job queue and per-chunk progress to `/data/ps5dl/state.dat` so downloads resume cleanly across restarts or network drops.
- **Automatic Network Switch & Rest Mode Recovery (`net_watchdog`):** Polls interface IP every 2 seconds, handles `SIGCONT` wakeups, flushes PS5 DNS cache (`sceNetClearDnsCache`), rebinds the HTTP listener, displays a TV notification with the new URL, and automatically resumes stalled downloads.
- **Built-in PS4 & PS5 `.pkg` Installer:**
  - Validates Sony PS4 (`\x7FCNT`) and PS5 (`\x7FFIH` / `\x7FLIH`) headers and extracts Content ID.
  - Lazily loads `libSceAppInstUtil.sprx` via `dlopen`/`dlsym`, uses an FW 13.60–compatible zeroed `0x70`-byte `pkg_metadata_t` structure, and streams packages at local SSD speed (~300+ MB/s) through a built-in HTTP/1.1 `keep-alive` loopback endpoint (`/pkgstream/`).
  - Polls `sceAppInstUtilGetInstallStatus` to show live installation progress in the Web UI.
- **Single Portable `.elf` (~1.3 MB):** Statically links thread-safe `mbedTLS 3.6.0` + `libcurl 8.18.0`, embeds the Mozilla CA bundle and the entire Web UI (`index.html`).

---

## Installation

Download the prebuilt **`ps5dl.elf`** from [**Releases**](https://github.com/kursadrrr/ps5dl/releases/latest) (or build from source below).

### Option 1 (Recommended): Payload Manager (`pldmgr`)
1. Open `http://<PS5_IP>:8084` in your browser.
2. Upload `ps5dl.elf` as a local payload and click **Load / Run**.
3. Wait for the PS5 notification: `PS5DL v1.1.2 hazır -> http://<PS5_IP>:8787`.
4. *(Optional Auto-Start)* Append to `/data/pldmgr/autoload.txt` via FTP:
   ```text
   !2000
   local/ps5dl
   ```

### Option 2: Direct Send via `elfldr` (Port 9021)
```bash
socat -t 99999999 - TCP:<PS5_IP>:9021 < ps5dl.elf
```

Then open **`http://<PS5_IP>:8787`** from any device on your local network.

---

## Building from Source

### Prerequisites
- **macOS:** `brew install llvm@18 python3 curl`
- **Ubuntu/Debian:** `sudo apt-get install -y clang-18 lld-18 llvm-18 build-essential make python3 curl unzip bzip2 xz-utils libcurl4-openssl-dev`

### One-Command Full Build
```bash
git clone https://github.com/kursadrrr/ps5dl.git
cd ps5dl
chmod +x scripts/build_deps.sh
./scripts/build_deps.sh
```

`scripts/build_deps.sh` automatically downloads `ps5-payload-sdk v0.50`, compiles thread-safe static `mbedTLS 3.6.0` (`MBEDTLS_THREADING_C` + `MBEDTLS_THREADING_PTHREAD`), compiles static `libcurl 8.18.0`, embeds Mozilla's CA bundle, and builds `ps5dl.elf`.

### Host Build (Local Testing on macOS / Linux)
```bash
make host
./ps5dl_host /tmp/ps5dl-data /tmp/ps5dl-downloads 8787
```

---

## Disclaimer & License

PS5DL is intended solely for open-source homebrew development and managing legally owned files/packages on your own console. Released under the [MIT License](LICENSE).
