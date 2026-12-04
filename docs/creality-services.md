# Creality's on-printer services and their local interfaces

A map of the network services Creality's firmware runs on the printer itself, so scribbler can
detect and talk to them. It covers the K1 family (Ingenic X2000E - K1C, K1 SE) and the
Creality-OS printers on the Allwinner T113 (Hi, K2 family, K3, and the Ender-3 V3 variants).

`docs/creality-lan-protocol.md` is the detailed write-up of the one interface clients use most
(the port-9999 LAN API); this file is the wider list and the per-firmware differences. Items are
marked **confirmed** (observed on an emulated printer) or **from firmware** (read from the
binaries, not exercised).

## The service set

| Service | Port / socket | Transport | Auth | Who uses it |
| --- | --- | --- | --- | --- |
| web-server | TCP 80, 9999 (K1); + 443, 9998 (Creality-OS) | HTTP on 80, HTTPS on 443; JSON-over-WebSocket on 9999, the same with TLS on 9998 | none | Creality Print, the printer's web page, the screen |
| master-server | local only (Klipper UNIX socket + shared memory + ubus) | not a network server | none (local) | web-server, the screen |
| display-server | local only | the screen UI (LVGL) | - | the screen |
| app-server | outbound only (MQTT + HTTPS to Creality's cloud) | CrealityCloud IoT | cloud account | Creality Cloud |
| device_manager | ubus objects | ubus | none | master-server, the screen |
| webrtc / webrtc_local | TCP 8000 (+6000/1234 media) | WebRTC signalling + RTP | none | Creality Print / app camera view |
| camera / AI helpers | local UNIX sockets | MJPEG / H.264 / custom | none | webrtc, the screen |
| upgrade-server, wifi-server, audio-server, log_main, Monitor | local | various | none | the screen, procd |
| nginx (Creality-OS only) | TCP 4408 | HTTP | none | serves Fluidd, proxies Moonraker |
| Moonraker (Creality-OS stock; not K1 stock) | TCP 7125 | HTTP + JSON-RPC WebSocket | trusted LAN | Fluidd, newer Creality Print, scribbler |
| Klipper | UNIX socket (`klippy_uds`) | Klipper API server | none | master-server, Moonraker |
| dropbear SSH (Creality-OS) | TCP 22 | SSH | printer's own | - (out of scope) |

None of the LAN-facing interfaces use a login or a token on the stock firmware; TLS only on
web-server's second pair of ports (443, 9998), which carry the same as 80 and 9999.

## Per-firmware differences (confirmed)

- **K1 family (K1C, K1 SE):** monolithic Creality services; the only open ports are **80** and
  **9999**. No nginx, no Moonraker, no SSH on stock. The web page served on 80 is Creality's own.
- **Creality-OS T113 (Hi, K2, K3, Ender-3 V3 Mega/V4/Neo, mBox, i7, i8):** the same Creality
  services **plus** nginx (**4408** only; 80 and 443 are web-server's, confirmed on the Hi by the
  sockets each process holds), **Moonraker on 7125**, and dropbear SSH on 22. The default web UI
  is **Fluidd on 4408**; Moonraker is up out of the box. web-server additionally opens 443 (the
  routes of port 80 over TLS: `/info` answered over TLS 1.3) and 9998 (the WebSocket with TLS).
- **K3 and newer:** the monolith is split into several numbered "App" processes, but the classic
  web-server / master-server still run and still own 9999, so the LAN API is unchanged.

So: on a K1, reach the printer over the 9999 LAN API; on a Creality-OS printer you can also use
standard Moonraker + Fluidd.

scribbler does the same: `scribbler lan ID ...`, `status`, `wait` and the job display ask
Moonraker where the printer has it and Creality's service otherwise. A Creality-OS printer has
both and is asked through Moonraker; `scribbler lan ID --via creality ...` (or
`SCRIBBLER_LAN_VIA=creality`) asks Creality's service there, for testing that client.
Neither 443 nor 9998 is forwarded to the host: they carry nothing that 80 and 9999 do not.

## The port-9999 LAN API, in brief

- `ws://PRINTER:9999/`, RFC 6455 text frames, one JSON object per frame.
- On connect the printer pushes its full status; after that, only the keys that changed. On
  Creality-OS a small `{"connectionCount": N}` comes with it - before the status on the Hi,
  after it on the K3 - and again whenever another client connects or leaves.
- A client sends `{"method":"set","params":{...}}` to do or change something, or
  `{"method":"get","params":{...}}` to ask. A `set` is acknowledged by the printer reporting
  the status keys it changed (not a literal "ok"): `lightSw` for `lightSw`, `targetNozzleTemp`
  for `nozzleTempControl`, `state` for a job started, paused or stopped. A `set` that changes
  nothing in the status (a value the printer has already, `gcodeCmd`) gets no answer at all.
- File upload is a separate `POST /upload/{filename}` (multipart) on port 80; files come back on
  `GET /downloads/gcode|thumbnail|video/{filename}`; `GET /info` returns the model and MAC used
  to recognise the printer on the LAN.
- The G-code listing reply format **differs by firmware**: the K1 family returns a single
  delimited string; Creality-OS returns a JSON array with per-file metadata. A client must handle
  both. The on-printer G-code directory also differs (`/usr/data/printer_data/gcodes` on K1,
  `/mnt/UDISK/printer_data/gcodes` on the Hi, `/mnt/SDCARD/cxsw/printer_data/gcodes` on the K3):
  take a file's path from the listing.

The command and query key names, the status fields, and the request/response shapes are in
`docs/creality-lan-protocol.md`.

## Things worth knowing

- **Creality Print has a large command surface that only some printers answer.** Its bundled
  pages can send filament-system, nozzle-changer, dry-box and colour-match commands that do
  something only on a printer with that hardware (K2, K3, or a Hi with a CFS box); a plain K1
  ignores them.
- **web-server on Creality-OS exposes roughly forty extra HTTP routes** beyond upload/download
  (configuration, history, material, laser calibration, camera power, logs, firmware update,
  and more). They are the screen's and Creality Print's back-channel and are mostly undocumented
  publicly; this project treats them as read-with-care (several change printer state).
- **device_manager's ubus objects** (`camera`, `ethernet`, `laser`, `udisk`, `usb_keyboard`, and
  on the Hi `usb_rfid`) each take `status` / `set_state` and are an auth-free way to tell the
  firmware a peripheral was plugged or unplugged.
- **app-server is the cloud bridge** (MQTT/HTTPS to Creality). Nothing on the LAN talks to it; it
  only dials out. It can be left switched off for local use.
- The camera and AI services idle unless a camera is present.

## Not determined

- Why a TLS client is refused on port 9998 of the Hi (firmware 1.1.0.79): the port is
  web-server's WebSocket with TLS ("wss" in its own words) and answers a TLS greeting with a
  handshake-failure alert, with every TLS 1.2 cipher offered. Not followed further - 9999
  carries the same.
- The exact request/response bodies of the extra Creality-OS HTTP routes (names known from the
  firmware, not exercised).
- The cloud (app-server) message formats - deliberately not exercised.
