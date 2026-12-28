# T-Dongle S3 WiFi/USB Storage

**English** | [Русский](README.ru.md)

Custom ESP-IDF firmware for the **LilyGo T-Dongle S3** (ESP32-S3, 16 MB flash, ST7735 160x80 LCD, microSD slot on SDMMC 4-bit, BOOT button). It turns the dongle into a small portable microSD storage device with three ways to access the card:

- **WiFi mode** — SoftAP + web file manager + optional WebDAV and FTP servers + experimental BLE file upload;
- **USB drive mode** — the microSD card is exposed to the PC as a USB Mass Storage flash drive (TinyUSB composite device: CDC console + MSC);
- **LCD and BOOT button** — status display, slow scrolling (marquee) of long lines, mode switching, rescan, English/Russian UI.

> **Security notice:** HTTP, WebDAV and FTP have **no authentication and no TLS**. The firmware is intended only for a trusted, isolated WiFi network (the dongle's own AP). Do not expose it to the internet or use it on untrusted networks. See [Security](#security-notes).

---

## Contents

- [Features](#features)
- [Hardware and pinout](#hardware-and-pinout)
- [Defaults and network services](#defaults-and-network-services)
- [Operating modes and button](#operating-modes-and-button)
- [Display](#display)
- [Web interface and HTTP API](#web-interface-and-http-api)
- [WebDAV server](#webdav-server)
- [FTP server](#ftp-server)
- [Bluetooth LE file upload](#bluetooth-le-file-upload)
- [Settings and persistence](#settings-and-persistence)
- [MicroSD requirements and file rules](#microsd-requirements-and-file-rules)
- [Building](#building)
- [Flashing and serial console](#flashing-and-serial-console)
- [Project structure](#project-structure)
- [Configuration reference](#configuration-reference)
- [Security notes](#security-notes)
- [Limitations and known behaviour](#limitations-and-known-behaviour)
- [License and third-party notices](#license-and-third-party-notices)

---

## Features

- WiFi SoftAP with a configurable SSID (default `TDongle-Storage`), password (default `12345678`), address `192.168.4.1`; both are stored in NVS and edited on `/settings` (hot-applied, no reboot).
- Web file manager on port 80: directory listing, streaming multi-file upload, **drag-and-drop upload with a progress bar**, download, rename, delete, create folder, UTF-8 (including Cyrillic) file names.
- Built-in microSD formatter: the "microSD is not FAT32" error page has a **Format as FAT32** button (with a browser confirmation; erases all data) that calls `POST /format` and remounts the card without a reboot.
- WebDAV server on port 8080 (anonymous, HTTP): `OPTIONS`, `GET`, `HEAD`, `PUT`, `DELETE`, `MKCOL`, `COPY`, `MOVE`, `PROPFIND`, `LOCK`, `UNLOCK`, `PROPPATCH`.
- FTP server on port 21 (anonymous, passive mode, single client): listing, upload, download, resume, rename, delete, folders, UTF-8.
- Settings page (`/settings`): interface language (English / Russian), boot mode (WiFi / USB drive), WebDAV on/off, FTP on/off, WiFi SSID, WiFi password, experimental Bluetooth LE file upload on/off.
- English and Russian web interface and LCD text. Russian is rendered on the LCD with a built-in uppercase Cyrillic 5x7 font.
- The LCD scrolls long lines (SSID, event text) slowly as a marquee instead of cutting them off.
- Settings (including SSID, WiFi password and BLE switch) are stored in NVS and survive reboot and normal firmware re-flashing.
- BOOT button switches between WiFi and USB drive mode; holding the button rescans the card and returns to WiFi mode.
- Robust error handling: missing card, non-FAT32 card, USB mode, storage busy, no memory, full card.
- Streaming I/O with 4–8 KB buffers and tuned lwIP/WiFi/USB settings (CPU 240 MHz) for faster transfers; no PSRAM required and no full-file buffering in RAM.
- Experimental Bluetooth LE (NimBLE) GATT file upload: files are sent to the microSD root by the `tools/ble_upload.py` script (BLE replaces Classic Bluetooth, which the ESP32-S3 does not have).

## Hardware and pinout

Tested on **LilyGo T-Dongle S3**: ESP32-S3, 16 MB Quad-SPI flash, no PSRAM, ST7735 160x80 LCD, microSD slot wired to SDMMC 4-bit, side BOOT button, APA102 RGB LED (unused by firmware).

| Function | Pins / notes |
|---|---|
| microSD (SDMMC 4-bit) | CLK=12, CMD=16, D0=14, D1=17, D2=21, D3=18 |
| LCD ST7735 (SPI2) | MOSI=3, SCLK=5, CS=4, DC=2, RST=1, backlight=38 (active LOW), 40 MHz SPI |
| BOOT button | GPIO0, active LOW, internal pull-up |
| RGB LED (APA102) | DI=40, CLK=39 — not used |

All pins are defined in [`main/board.h`](main/board.h). The SD card is VFS-mounted at `/sdcard`.

## Defaults and network services

| Service | Address | Notes |
|---|---|---|
| WiFi AP | SSID `TDongle-Storage` (editable) | Default key `12345678` (editable); WPA2-PSK, channel 1, up to 4 stations; DHCP `192.168.4.x` |
| Web file manager | `http://192.168.4.1/` | Port 80, no auth, plain HTTP |
| Settings | `http://192.168.4.1/settings` | Port 80, no auth, plain HTTP |
| WebDAV | `http://192.168.4.1:8080/` | Port 8080, anonymous, plain HTTP, enabled by default |
| FTP | `ftp://192.168.4.1:21/` | Port 21 + passive data ports (PASV/EPSV), anonymous, enabled by default |
| BLE upload | Advertises as `TDongle-S3 BLE` | Custom GATT service (see below), disabled by default, toggle in `/settings` |
| JSON status | `http://192.168.4.1/api/status` | Port 80 |
| USB device | TinyUSB composite: CDC + MSC | CDC console 115200 8N1; MSC exposes the microSD card |
| Settings storage | NVS namespace `appcfg`, key `cfg` | Blob with magic/version (v2); defaults below |

Default settings: language **English**, boot mode **WiFi**, **WebDAV on**, **FTP on**, **BLE upload off**, SSID `TDongle-Storage`, password `12345678`.

## Operating modes and button

The microSD card has exactly one owner at a time: either the application (FAT mounted at `/sdcard`) or the USB host (TinyUSB MSC). All application file operations across HTTP, WebDAV and FTP are serialised with a shared recursive FreeRTOS mutex; switching modes and rescanning take the same lock, so a mode switch waits for an active transfer to finish, and new requests during a switch may receive `503` / `450 Storage busy`.

### WiFi mode

- The card is mounted at `/sdcard`; web UI, WebDAV and FTP use it concurrently (operations are serialised by the filesystem lock).
- The LCD shows the AP name, IP, **current WiFi password**, free space, clients, last event and hints.
- If the card is missing or not FAT32, the AP and web server still start and return `503` pages with hints; the LCD shows the error state.

### USB drive mode

- TinyUSB MSC exposes the physical microSD card to the PC as a removable USB drive; automatic remounting in TinyUSB is disabled (`auto_mount_off`), and switching is explicit.
- While in USB mode, `/sdcard` is unmounted in the application, the web file manager returns `503 USB drive mode`, and WebDAV/FTP refuse file operations (`503` / `421`/`450`). `/api/status` and `/settings` remain reachable.
- **Before leaving USB mode, safely eject the drive in the PC OS** so all writes are flushed. Then press BOOT once to return to WiFi mode; the card is remounted.
- If the PC only removes/ejects the volume without pressing BOOT, the dongle stays in USB mode; press BOOT to re-mount it for WiFi.

### BOOT button (GPIO0)

| Action | Behaviour |
|---|---|
| Short press in WiFi mode (card OK) | Switch to USB drive mode |
| Short press in USB mode | Switch back to WiFi mode and remount the card |
| Short press without a card / failed card | Rescan/retry the SD card |
| Hold ~2.5 s in any mode | Rescan the card and return to WiFi mode if possible |

### Boot mode setting

`Boot mode` on the settings page applies **on the next boot** after `usb_init()`:

- `WiFi` (default): start normally in WiFi mode.
- `USB drive`: if a card is detected, the card is handed to USB immediately after boot; the AP and web server still start, but file operations return `503` until BOOT is pressed. If no card is detected, the device stays in the no-card/WiFi error state.
- The BOOT button always works regardless of the configured boot mode.

### Card states

| State | Meaning |
|---|---|
| `wifi` | Card mounted and FAT32 filesystem accessible |
| `usb` | Card handed over to the USB host |
| `nosd` | No card detected or SDMMC initialisation failed (`sd_detail` has the reason) |
| `nofs` | Card detected but no usable FAT32 filesystem; format it from the web error page or on a PC via USB mode |
| `boot` | Initial startup state before the first mode sync |

The firmware does **not** auto-detect card insertion: press BOOT (short when no card, or hold ~2.5 s) to rescan after inserting/replacing a card. A card without FAT32 can be formatted directly from the web error page (`Format as FAT32`, erases all data) or on a PC in USB mode.

## Display

- ST7735 160x80 RGB565 panel, full-frame framebuffer in internal DMA-capable RAM, 5x7 pixel font (6 px advance, 8 px line height), 200 ms refresh.
- Fonts: ASCII (`font5x7.h`) plus 33 uppercase Russian Cyrillic glyphs (`font_cyr.h`: А–Я, Ё). Lowercase Russian letters are rendered with uppercase glyphs; any other non-ASCII character is shown as `?`.
- **Scrolling long text (marquee)**: a line wider than the 26 characters that fit on the screen is held for 0.7 s, then scrolled left one character every 0.4 s with a small gap before wrapping. Used for the SSID line and the last-event (`EV:`) line on the WiFi / no-FAT32 / startup screens.
- Screens:
  - **WiFi**: status badge, IP in large text, SSID (from settings), current password, free space/clients, last event (marquee), client/upload/download counters, button hints.
  - **USB**: USB drive notice, free space, hints to use Explorer and safely eject, button hints.
  - **NO SD CARD**: SD error detail, AP/URL, last event, hints.
  - **NO FAT32**: formatting hint, AP/URL, last event, button hints.
  - **Startup**: splash `Starting...` / `Запуск...` with `FW 1.0`.
- The current WiFi password and SSID are displayed on the LCD in WiFi mode and on the settings page.
- Screen text language changes immediately when saved in `/settings`; the startup splash already uses the saved language (settings are loaded before display init).

## Web interface and HTTP API

Open `http://192.168.4.1/` after connecting to the AP. The UI has a file manager, message/error banners, breadcrumbs, a **drag-and-drop upload zone** with a progress bar (files can also be selected with the file picker; without JavaScript the plain form works), and a **Settings** button. Every label, button, confirmation, hint, error page and redirect message is localised in English or Russian.

### Endpoints

| Method | URI | Parameters | Purpose |
|---|---|---|---|
| GET | `/` | `?dir=/path` | Directory listing (default `/`); also displays `msg`/`err` banners |
| POST | `/upload` | `?dir=/path`; `multipart/form-data`, file field `file` (multiple allowed) | Streaming upload of one or more files into `dir` |
| GET | `/download` | `?file=/path/file` | Download a file (chunked, `Content-Disposition: attachment`, UTF-8 filename) |
| POST | `/delete` | `?path=/path` | Delete a file or an empty folder |
| POST | `/mkdir` | form `dir=/path`, `name=FolderName` | Create a folder |
| POST | `/rename` | form `path=/path/old`, `name=newName` | Rename a file or folder |
| POST | `/format` | — (body ignored) | Format the microSD as FAT32 (erases all data); `303` to `/?dir=%2F&msg=...` on success |
| GET | `/api/status` | — | JSON status (see below) |
| GET | `/settings` | optional `msg`, `err` | Settings page |
| POST | `/settings` | form `lang=0\|1`, `boot=0\|1`, `webdav=1`, `ftp=1`, `bt=1`, `ssid=...`, `wifi_pass=...` | Save settings; `303 See Other` back to `/settings?msg=...` or `?err=...` |

Notes:

- Form/upload endpoints expect **`Content-Length`**; the ESP-IDF HTTP server used here does not accept chunked request bodies. Browsers and standard curl/requests calls satisfy this.
- Upload streaming uses a 4 KB window (+2 KB socket buffer) and file download uses an 8 KB buffer; WebDAV/FTP use 8 KB I/O buffers. Failed, malformed or full-card uploads remove the partial file and report the error in the redirect banner.
- Drag-and-drop: the browser builds a `FormData` of the dropped files and POSTs it with `XMLHttpRequest` to the same `/upload?dir=...` endpoint, showing upload percentage; on success it follows the redirect back to the directory listing.
- Uploads write **directly to the target path** (not atomically): an existing file with the same name is truncated immediately, and if the transfer fails the partial target is removed (the old content is not restored).
- `?dir`, `?path`, `?file` and form fields are URL-decoded/validated; path traversal (`..`), backslashes, control characters and invalid FAT names are rejected.
- File/folder operations return `503` pages for USB mode, no card, non-FAT32, or storage busy (>400 ms lock wait). Error pages also include HTTP status `400`, `404`, `500`.
- The "microSD is not FAT32" page (HTTP `503`) contains the **Format as FAT32** form with a JavaScript `confirm()` warning. `POST /format` is allowed only in WiFi mode with a detected card (returns `503` in USB mode, if no card is inserted, or if the filesystem lock is busy); it updates the status, free space and last event on success, and returns an error page on failure. Calling it directly also formats a card that currently has a working filesystem.
- CSRF tokens/cookies are not used; access is restricted only by the WPA2 AP.

### Settings form

- `lang`: `0` = English, `1` = Russian. Applies immediately to web pages and the LCD.
- `boot`: `0` = WiFi, `1` = USB drive. Takes effect on the **next boot** only.
- `webdav`: checkbox `1` when present, otherwise disabled. Starts/stops the WebDAV server immediately.
- `ftp`: checkbox `1` when present, otherwise disabled. Starts/stops the FTP server immediately.
- `bt`: checkbox `1` when present, otherwise disabled. Starts/stops the BLE GATT upload service immediately (starts the NimBLE stack on first enable).
- `ssid`: WiFi AP name, **1–32 bytes of valid UTF-8**, no control characters, no spaces at the ends. Default `TDongle-Storage`.
- `wifi_pass`: optional new AP password. Empty = keep current. If non-empty it must be valid (8–63 printable ASCII, no spaces at the ends).
- Validation is done before saving: an invalid SSID/password or a driver failure to apply the new AP settings aborts the whole settings update. SSID/password are stored in NVS (**no `passwd.txt` support** anymore) and applied hot via `esp_wifi_set_config`; connected WiFi clients disconnect and must reconnect to the new network name/password. All redirect messages are generated in the newly selected language after saving.
- The page shows the current SSID and the current password in plain text, marked as default or custom.

### `/api/status` JSON

Example:

```json
{
  "mode": "wifi",
  "card_ok": true,
  "fs_ok": true,
  "usb_attached": true,
  "wifi_up": true,
  "ip": "192.168.4.1",
  "ssid": "TDongle-Storage",
  "clients": 1,
  "total_kb": 15553248,
  "free_kb": 15513472,
  "up_count": 3,
  "down_count": 3,
  "del_count": 5,
  "mkdir_count": 2,
  "rename_count": 2,
  "lang": "ru",
  "boot_mode": "wifi",
  "webdav": true,
  "webdav_running": true,
  "ftp": true,
  "ftp_running": true,
  "bt": false,
  "bt_running": false,
  "bt_connected": false,
  "heap_free": 123456,
  "heap_min": 98765,
  "heap_largest": 65536,
  "wifi_pass_custom": false,
  "last_event": "Settings saved"
}
```

| Field | Meaning |
|---|---|
| `mode` | `boot`, `wifi`, `usb`, `nosd`, `nofs` |
| `card_ok`, `fs_ok` | SD card initialised; FAT mounted for the application |
| `usb_attached` | USB host is attached to the TinyUSB device |
| `wifi_up`, `ip`, `ssid`, `clients` | AP running, device IP, active AP SSID, connected station count |
| `total_kb`, `free_kb` | Filesystem capacity/free space in KiB (refreshed every ~10 s in WiFi mode) |
| `up_count`, `down_count`, `del_count`, `mkdir_count`, `rename_count` | Cumulative operation counters since boot across web, WebDAV and FTP; reset on reboot |
| `lang` | Configured language: `en` or `ru` |
| `boot_mode` | Configured boot mode: `wifi` or `usb` |
| `webdav`, `ftp`, `bt` | Configured enable flags |
| `webdav_running`, `ftp_running`, `bt_running`, `bt_connected` | Whether the server/BLE stack is actually running and a BLE client is connected |
| `heap_free`, `heap_min`, `heap_largest` | Current free heap, minimum free heap since boot and largest free internal block (bytes) |
| `wifi_pass_custom` | AP password differs from the default (`true`) or is still the default `12345678` (`false`) |
| `last_event` | Latest event text, UTF-8, in the language active when the event was generated |

## WebDAV server

- URL: `http://192.168.4.1:8080/` (plain HTTP, port 8080, no authentication).
- Independent `esp_http_server` instance with wildcard URI handling; shares the filesystem lock, path validation and counters with the web UI.
- Enabled by default; can be toggled from `/settings` (applies immediately without reboot).
- Server task stack 10 KB, 3 sockets, LRU purge enabled; requests are handled one at a time.

### Supported methods

| Method | Behaviour |
|---|---|
| `OPTIONS` | `200 OK`, `DAV: 1, 2`, `MS-Author-Via: DAV`, `Allow` header |
| `PROPFIND` | `207 Multi-Status`; reads `Depth`: `0` = resource only, anything else = resource + immediate children (not recursive); caps at 2000 child entries; returns displayname, resourcetype, size, last-modified, creationdate, content-type and supportedlock properties |
| `GET` | File body (chunked, `Content-Type` guessed from extension, `Last-Modified`); on a collection returns a simple HTML index listing |
| `HEAD` | Same as GET without body (collections return empty `200 OK`) |
| `PUT` | Streams request body to the target file; requires `Content-Length`; creates parent-required file (`409` if parent missing); returns `201 Created` or `204 No Content`; direct write, failed upload removes the target |
| `DELETE` | Removes files and folders recursively (depth limit 8); root forbidden (`403`); `204 No Content` or `404` |
| `MKCOL` | Creates one folder under an existing parent; `201 Created`; request body is rejected with `415`; existing target gives `405` |
| `COPY` | `Destination` header required (percent-encoded path or full URL); `Overwrite` (`T` default / `F`); files and folders (recursive up to depth 8); `Depth: 0` copies a folder without children; copying a folder into itself is rejected |
| `MOVE` | Like COPY via `Destination`, implemented with `rename`; copying/moving folders into themselves rejected |
| `LOCK` | Returns `200 OK` with a generated `opaquelocktoken`, `Lock-Token` and `Timeout` headers and lock discovery XML. **Locks are simulated and not enforced or stored.** |
| `UNLOCK` | Always `204 No Content` (no lock state is kept) |
| `PROPPATCH` | `207 Multi-Status` with `403 Forbidden` for properties; metadata is read-only |
| Other | `405 Method Not Allowed` |

### WebDAV notes and limitations

- **Chunked request bodies are not supported** (ESP-IDF HTTP server limitation). Clients must send `Content-Length` for `PUT`; clients that use `Transfer-Encoding: chunked` will fail. `PROPFIND`/`LOCK` bodies are read and discarded; properties are not parsed.
- No authentication/TLS: anyone on the AP has full read/write/delete access.
- Paths are normalised relative to `/sdcard`; `..`, encoded traversal, control characters and invalid names are rejected (`400`).
- File/folder names are limited to 200 bytes; relative paths to 224 bytes; full VFS path to 255 bytes.
- WebDAV returns `503` when the card is in USB mode, absent, not FAT32 or busy (lock timeout 1.5 s).
- Server is HTTP/1.1 only; it does not advertise quotas, ACLs or real locking. Many desktop/mobile clients work with this subset, but some expect enforced locks or chunked uploads — third-party clients vary.

## FTP server

- URL: `ftp://192.168.4.1:21/`; UTF-8 path names; anonymous login recommended (any `USER` is answered `331`, any `PASS` gives `230`; no credentials are checked).
- Custom lwIP socket server, one control session at a time; other clients wait until the current session ends.
- **Passive mode only** (`PASV`/`EPSV`); active `PORT`/`EPRT` return `502`.
- Enabled by default; can be toggled from `/settings` immediately. Disabling closes the listener (active session ends as soon as its blocking operation notices the flag; transfers abort).
- In USB mode a new connection receives `421 Storage is not available, try again later`; if the device switches mode mid-session, commands that need the card reply `450 Storage is not available` / `450 Storage is busy`.

### Supported commands

`USER`, `PASS`, `ACCT`, `SYST`, `FEAT`, `OPTS UTF8`, `PWD`/`XPWD`, `CWD`/`XCWD`, `CDUP`/`XCUP`, `TYPE`, `MODE`, `STRU`, `NOOP`, `CLNT`, `ALLO`, `ABOR`, `REST`, `SIZE`, `MDTM`, `MLST`, `MLSD`, `LIST`, `NLST`, `RETR`, `STOR`, `APPE`, `DELE`, `MKD`/`XMKD`, `RMD`/`XRMD`, `RNFR`/`RNTO`, `PASV`, `EPSV`, `QUIT`.

- `FEAT` advertises: `UTF8`, `EPSV`, `PASV`, `SIZE`, `MDTM`, `MLST type*;size*;modify*;`, `MLSD`, `REST STREAM`.
- `LIST` is Unix-style; `MLSD` returns `type`, `size`, `modify` facts (UTC).
- `SIZE` works for files only. `MDTM` returns UTC `YYYYMMDDHHMMSS`.
- `REST <offset>` sets a resume offset for the next `RETR`/`STOR`.
- `STOR` overwrites/creates the target file directly; failed/aborted transfers remove the partial file; `APPE` appends.
- `DELE` removes files only (directories: `RMD` for empty folders); `MKD` creates a single folder; `RNFR` + `RNTO` renames.
- `PASV`/`EPSV` opens an ephemeral listening port; data connections idle for ~15 s are aborted (`426`).
- `LIST`/`MLSD` on a file argument return that file's entry.

### FTP notes and limitations

- No FTP over TLS, no authentication, no chroot beyond path sanitisation to `/sdcard`.
- Single client, passive only, no concurrent sessions; `PORT`/`EPRT` active mode not implemented.
- Shared filesystem lock with web/WebDAV: long transfers from another interface can cause `450 Storage is busy` (1.5 s lock timeout).
- Paths are limited to 224 bytes relative; validation rejects traversal/backslashes/control characters; FAT-invalid names fail in the filesystem and return standard `550` errors.

## Bluetooth LE file upload

The ESP32-S3 has **Bluetooth LE only** — there is no Classic Bluetooth (BR/EDR), so the standard phone “Send via Bluetooth” (OBEX/OPP) cannot work, and the Web Bluetooth API is unavailable on plain-HTTP pages. Instead the firmware provides a small BLE GATT service (NimBLE) plus a Python client:

1. Open `/settings`, tick **Enable BLE file upload** and save. The dongle starts advertising as `TDongle-S3 BLE`.
2. On a PC install [`bleak`](https://pypi.org/project/bleak/): `pip install bleak`.
3. Run from the project root:

   ```powershell
   python tools/ble_upload.py photo.jpg video.mp4
   ```

   The script scans for the dongle, reads the current BLE MTU (up to 244-byte chunks with the 256-byte preferred MTU) and writes each file into the **root** of the microSD card.

GATT layout (base UUID `7d2e000X-6a4b-4c3d-9f10-54444f4e474c`):

| Characteristic | UUID | Access | Description |
|---|---|---|---|
| Service | `7d2e0001-…` | — | File upload service |
| Control | `7d2e0002-…` | Write | Text commands: `START <filename>`, `END`, `ABORT` |
| Data | `7d2e0003-…` | Write | Raw file bytes appended to the open file |
| Status | `7d2e0004-…` | Read | `IDLE`, `READY`, `RECEIVING <bytes>`, `OK <bytes> <name>`, or `ERR <reason>` |

Notes and limitations:

- BLE is **off by default** and can be toggled at runtime; one BLE connection at a time, single file at a time, files go to the microSD root only. File name rules follow the web UI validation (no `/ \ : * ? " < > |`, no control characters, no leading/trailing space/dot).
- Disabling BLE terminates the active connection and stops advertising; the NimBLE controller memory stays allocated until reboot.
- BLE transfer speed is low (tens of KB/s at best, much slower than WiFi); it is intended for small files and devices without WiFi access.
- The service has **no pairing/authentication/encryption** — anyone in BLE range can connect while it is enabled. Enable it only when needed.
- BLE requires a microSD card in WiFi mode and the filesystem lock; USB drive mode rejects uploads (`ERR USB mode` / `no SD card`).
- WiFi and BLE share the radio (software coexistence is enabled), so BLE throughput is lower while WiFi is active.

## Settings and persistence

- Stored in NVS (`nvs` partition, 24 KB) namespace `appcfg`, blob key `cfg` (struct with magic `TDCF`, **version 2**: language, boot mode, WebDAV/FTP/BLE flags, SSID, WiFi password).
- Defaults: English, WiFi boot, WebDAV on, FTP on, BLE off, SSID `TDongle-Storage`, password `12345678`. Out-of-range values are sanitised; an old version-1 settings record is migrated automatically (language, boot mode, WebDAV/FTP flags are kept; SSID/password/BLE take defaults).
- Settings survive reboots and normal app flashing. Erasing NVS (or `idf.py erase-flash`) resets them to defaults; settings do not depend on the microSD card.
- SSID and WiFi password are stored in NVS and changed on `/settings`; no files on the card are read.
- Language, server switches and BLE switch apply immediately; SSID/password hot-apply (clients disconnect); boot mode is stored now and applied on the next boot.
- `last_event` is stored as already-translated text, so switching the language does not retroactively translate the previous event until a new event is generated.

## MicroSD requirements and file rules

- Card must be formatted **FAT32** (SD-style superfloppy volume or MBR partition table with one partition). exFAT/NTFS/ext4 are not supported. The card can be formatted as FAT32 from the web error page (`POST /format`) or on a PC in USB drive mode. The built-in formatter creates an MBR partition table with a single FAT32 partition (2 FATs, 32 KiB clusters on larger cards; the cluster size is reduced on small cards so FAT32's 65,525-cluster minimum is met) and remounts `/sdcard` immediately. The firmware never auto-formats an unreadable card on boot (`do_not_format` behaviour).
- FatFS uses **512-byte sectors** (`CONFIG_WL_SECTOR_SIZE_512=y` → `FF_MAX_SS=512`), matching SD cards and keeping the per-file objects and the VFS FAT context small (the context is a single contiguous heap allocation of about 7 KB instead of ~39 KB).
- The whole card is exposed; no subfolder chroot. Files up to 4 GiB (FAT32 limit) are supported in principle; WebDAV and web UI counters use 32-bit sizes.
- FatFS is configured with **LFN heap** (`CONFIG_FATFS_LFN_HEAP=y`, `CONFIG_FATFS_MAX_LFN=255`) and **UTF-8 API**. UTF-8 names (Cyrillic etc.) work across web UI, WebDAV, FTP and USB MSC.
- Path limits in this firmware: relative path ≤ 224 bytes, VFS full path (`/sdcard` + relative) ≤ 255 bytes. Web UI and WebDAV limit each file/folder name to 200 bytes.
- Web UI/WebDAV name validation: non-empty, no leading space, no trailing space or dot, no control characters (`< 0x20`, `0x7F`), none of `/ \ : * ? " < > |`, and not `.`/`..`. FTP validates path traversal/control/backslash; FAT-invalid characters are rejected by the filesystem.
- The card is shared with the application only in WiFi mode; USB mode gives exclusive ownership to the PC. Switching modes without safely ejecting/flushing can corrupt the filesystem.

## Building

Requirements:

- **ESP-IDF v5.5.7** (ESP32-S3 support) with a working Python environment and USB serial drivers.
- Component manager fetches `espressif/esp_tinyusb` `^2.4.0` from the ESP Component Registry on the first build (`dependencies.lock` currently pins `esp_tinyusb` 2.4.0 and `espressif/tinyusb` 0.21.0~6 for IDF 5.5.7). Internet access is needed once, or pre-populate `managed_components/`.

PowerShell example (adjust paths to your ESP-IDF installation):

```powershell
Set-ExecutionPolicy -Scope Process Bypass
$env:PATH = "C:\Users\<user>\.espressif\python_env\idf5.5_py3.11_env\Scripts;$env:PATH"
$env:PYTHONIOENCODING = 'utf-8'
. 'C:\Espressif\frameworks\esp-idf-v5.5.7\export.ps1'
idf.py build
```

- `sdkconfig` is **not** committed (it is generated from `sdkconfig.defaults`). If an old local `sdkconfig` exists and the configuration seems wrong, delete it and rebuild — it will be recreated from `sdkconfig.defaults`.
- `sdkconfig.defaults` sets ESP32-S3 target, 16 MB flash at 80 MHz, custom partition table (`partitions.csv`), FatFS LFN heap + UTF-8, TinyUSB CDC+MSC with `/sdcard` and 8 KB MSC buffer, HTTPD 1024-byte header/URI limits, `CONFIG_LWIP_MAX_SOCKETS=16`, larger TCP windows/buffers (16 KB window/send buffer, bigger mailbox), WiFi RX/TX buffers and BA windows, and NimBLE (peripheral only, 1 connection, 256-byte preferred MTU, no security/persistence) with WiFi/BLE coexistence.
- Partition layout (`partitions.csv`): NVS 24 KB at `0x9000`, PHY init 4 KB at `0xF000`, single `factory` app 3 MB at `0x10000`. There is no OTA partition; the app must fit in 3 MB.
- Build output goes to `build/` (ignored by Git); generated `managed_components/` and `sdkconfig` are also ignored.

## Flashing and serial console

First flash from the factory/blank state or from the old USB-Serial-JTAG firmware:

```powershell
idf.py -p COMx flash
```

- ESP32-S3 ROM/old firmware enumerates as `USB JTAG/serial debug unit` (VID `303A`, PID `1001`). After flashing this firmware, the device re-enumerates as a **TinyUSB composite device**: CDC console + MSC.
- The old `USB-Serial/JTAG` port disappears; a new CDC COM port appears for logs (**115200 8N1**, ESP-IDF log output; `tinyusb_console_init` redirects ESP_LOG/printf). When the device is in USB drive mode, Windows also shows a removable drive letter.
- Subsequent firmware updates require ROM download mode:
  1. Unplug USB.
  2. Hold **BOOT** (GPIO0) and plug USB back in.
  3. Release BOOT. A `USB JTAG/serial debug unit` COM port appears (e.g. COM3).
  4. Run `idf.py -p COM3 flash`.
- On this board esptool's automatic hard reset via RTS may not reboot the chip after flashing (the log says `Hard resetting via RTS pin...` but the device stays in download mode). **Unplug and replug USB without holding BOOT** to boot the new firmware. If the device was configured with boot mode `USB drive`, it will boot directly into USB mode.
- There is no OTA update mechanism in this firmware.
- If the device seems stuck or the port is missing, check `Get-PnpDevice -Class Ports` (Windows) or Device Manager.

## Project structure

```text
.
├─ CMakeLists.txt            top-level ESP-IDF project
├─ partitions.csv            16 MB flash partition table (NVS + factory 3 MB)
├─ sdkconfig.defaults        reproducible build defaults
├─ dependencies.lock         locked component versions (managed_components is generated)
├─ main/
│  ├─ main.c                 app_main: NVS/config, display, storage, TinyUSB, WiFi AP, servers, button/UI tasks
│  ├─ board.h                pin map, AP defaults, FW_VERSION
│  ├─ app_config.c/.h        NVS settings (appcfg/cfg), defaults, EN/RU translation helper T()
│  ├─ app_status.c/.h        thread-safe status model, counters, UTF-8 event buffer
│  ├─ storage.c/.h           SDMMC + TinyUSB MSC, WiFi/USB switching, rescan, free space, recursive FS lock
│  ├─ wifi_ap.c/.h           WiFi SoftAP with SSID/password from NVS, validation, hot apply
│  ├─ bt_server.c/.h         NimBLE BLE GATT file upload service (runtime toggle)
│  ├─ web_server.c/.h        HTTP server on :80 — web file manager (drag-and-drop), settings page, /api/status
│  ├─ webdav_server.c/.h     HTTP server on :8080 — WebDAV protocol handler
│  ├─ ftp_server.c/.h        lwIP socket FTP server on :21 (PASV/EPSV, one client)
│  ├─ display.c/.h           ST7735 160x80 UI, UTF-8 + Cyrillic font rendering, marquee scrolling, EN/RU text
│  ├─ esp_lcd_st7735.c/.h    minimal ST7735 panel driver (SPI, RGB565)
│  ├─ font5x7.h              ASCII 5x7 bitmap font
│  ├─ font_cyr.h             33 uppercase Cyrillic 5x7 glyphs
│  ├─ idf_component.yml      espressif/esp_tinyusb ^2.4.0
│  └─ CMakeLists.txt         firmware sources and REQUIRES
├─ tools/
│  └─ ble_upload.py          Python (bleak) client for BLE file upload
├─ README.md                 English documentation
└─ README.ru.md              Russian documentation
```

Generated and ignored: `build/`, `managed_components/`, `sdkconfig`, `sdkconfig.old`, logs and temporary test output.

## Configuration reference

- **`main/board.h`**: LCD/SD/button/LED pins, `STORAGE_MOUNT` (`/sdcard`), `AP_SSID`, `AP_PASSWORD`, `FW_VERSION`.
- **`main/app_config.h`**: `CFG_LANG_EN`/`CFG_LANG_RU`, `CFG_BOOT_WIFI`/`CFG_BOOT_USB`, SSID/password limits, `app_config_t` (v2), NVS settings API, validation helpers, `T(en, ru)` macro.
- **`main/bt_server.h`**: BLE device name `TDongle-S3 BLE`, GATT UUIDs, runtime enable API documented in the header.
- **`main/webdav_server.h`**: `WEBDAV_PORT` (8080).
- **`main/ftp_server.h`**: `FTP_PORT` (21).
- **`sdkconfig.defaults`**: flash size/mode/frequency, target, partition table, FATFS, TinyUSB strings/VID/PID defaults, HTTPD limits, lwIP socket count. Changing these requires a rebuild (and deleting stale `sdkconfig` if it already exists).
- **`partitions.csv`**: partition offsets and sizes.
- Component dependency versions are pinned by `main/idf_component.yml` + `dependencies.lock`.

## Security notes

This is a **trusted-LAN device**, not an internet-facing NAS:

- Web UI, `/api/status`, `/settings`, WebDAV (8080) and FTP (21) have **no authentication, no authorization, no TLS and no CSRF protection**.
- FTP accepts any username/password (anonymous login is just the conventional way to connect); FTP control and data channels are unencrypted.
- Anyone connected to the AP can read, upload, rename and delete every file on the card, change settings, change the WiFi password, and read the current password from `/settings`, `/api/status`-adjacent pages and the **LCD screen**.
- WPA2-PSK protects only the radio link. Change the default AP password before using the dongle near other people; still treat the network as trusted-only.
- Hosts/browser clients on the AP can reach the device without any login; do not port-forward, bridge, or connect the dongle's AP to an untrusted network.
- NVS settings are not encrypted; the card is not encrypted.

## Limitations and known behaviour

- **FAT32 only**, single partition; files ≤ 4 GiB; the card can be formatted as FAT32 from the web error page or on a PC via USB mode.
- **No OTA**, no captive portal, no NTP/RTC. There is no time sync, so file timestamps and `MDTM`/WebDAV dates can be inaccurate (e.g., 1980/1970 or current power-on clock values depending on FAT/PC writes).
- **No card hot-plug detection**: after inserting/swapping a card press BOOT (short if no card is present, or hold ~2.5 s) to rescan.
- **Single USB owner**: USB mode blocks WebDAV/FTP/web file access; web file manager returns `503`, WebDAV `503`, FTP `421`/`450`. Settings and status still work over HTTP.
- **Serialised filesystem**: long uploads/downloads hold the shared lock; concurrent requests on other interfaces may receive `503` (web/WebDAV) or `450` (FTP) after the 0.4–1.5 s lock timeout; BOOT mode switching waits for the active operation.
- **Direct (non-atomic) writes**: overwriting a file truncates it immediately; an interrupted/failed upload removes the partial target and does not restore the previous content.
- **WebDAV subset**: chunked request bodies unsupported (must use `Content-Length`), `LOCK`/`UNLOCK` are simulated and not enforced, `PROPPATCH` is read-only/unimplemented, `PROPFIND` depth is effectively 0 or 1 with a 2000-child cap, recursive COPY/MOVE/DELETE depth is capped at 8. Some third-party WebDAV clients may require features outside this subset.
- **FTP subset**: passive only (`PASV`/`EPSV`), no active `PORT`/`EPRT`, no FTPS, one client at a time, no concurrent sessions, idle data connections (~15 s) abort with `426`. Windows Explorer/Finder/FileZilla use passive mode and generally work, but client-specific quirks are possible.
- **LCD text**: only ASCII + 33 Russian Cyrillic letters; lowercase Russian renders as uppercase; other Unicode on screen becomes `?`. 160x80 lines fit roughly 26 characters at scale 1; longer SSID/event lines scroll as a marquee (0.7 s hold, 2.5 characters/s), other long lines are clipped.
- **Bluetooth**: BLE only (no Classic Bluetooth/OPP, no Web Bluetooth over HTTP), experimental GATT upload has no pairing/encryption, one connection, one file at a time, root folder only; WiFi+BLE share the radio (coexistence), BLE speed is low. NimBLE memory stays reserved after the first enable even if BLE is later disabled.
- **Memory**: no PSRAM; streaming buffers are 4–8 KB (web upload/download, WebDAV, FTP, MSC), `httpd` tasks have limited stacks, WebDAV and FTP handle one request/client at a time. Very large directory listings are capped (PROPFIND 2000 entries; web listing loads entries into heap and falls back to empty on allocation failure).
- **WebDAV/FTP/web counters**: `up_count`, `down_count`, etc. are aggregate counters since boot (not per-interface) and reset on reboot.
- **Settings edge cases**: saving an invalid SSID/password or an AP apply failure rejects the whole settings save (other fields are not applied). Changing the SSID or WiFi password disconnects clients immediately; reconnect to the new network. Language changes do not retranslate the already stored `last_event`.
- **Boot mode USB with no card**: the device stays in the no-card state with AP running; insert a card and press BOOT to continue.
- **USB host removal**: the firmware stays in USB mode until BOOT is pressed; the PC's "eject" only flushes/removes the volume from the OS and does not notify the switch logic.
- Built and hardware-tested with ESP-IDF v5.5.7 (T-Dongle S3, 16 MB flash). Behaviour with other ESP32-S3 boards differs (pin map, LCD, SDMMC wiring).

## License and third-party notices

The firmware, documentation and helper scripts in this repository are released under the [MIT License](LICENSE).

Third-party files keep their original licenses (full texts in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)):

- `main/esp_lcd_st7735.c`, `main/esp_lcd_st7735.h` — from the LilyGO T-Dongle S3 examples (`Xinyuan-LilyGO/T-Dongle-S3`), MIT License, Copyright (c) 2022 Xinyuan-LilyGO.
- `main/font5x7.h` — ASCII glyph data extracted from the Adafruit GFX Library (`glcdfont.c`), BSD 2-Clause License, Copyright (c) 2012 Adafruit Industries.
- `main/font_cyr.h` — original Cyrillic glyph data (project MIT License).

Build-time dependencies are not vendored here: ESP-IDF 5.x (Apache-2.0, plus bundled components under their own licenses), `espressif/esp_tinyusb` (Apache-2.0) and `espressif/tinyusb` (MIT). The optional `tools/ble_upload.py` helper requires the `bleak` Python package (MIT).
