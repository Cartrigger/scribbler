# How Creality Print talks to an Ender-3 V3 KE on the local network

Worked out from two sides and then tried against the emulated printer (firmware 1.1.0.12):

- Creality Print's source (github.com/CrealityOfficial/CrealityPrint, commit 9c930d8):
  `src/slic3r/GUI/print_manage/` for the upload, and the device pages it ships as bundled
  JavaScript (`resources/web/deviceMgr`, `resources/web/sendToPrinterPage`) for everything
  else;
- the printer: its program `/usr/bin/web-server` is the other end of all of it.

`tools/creality-lan.py` speaks this protocol; what is marked **tried** below was done with it.
The rest is what Creality Print sends, not yet tried here. The launcher's own client is
`host/core/src/lan.rs` (`scribbler lan ID ...`).

The same service runs on the K1 family and on the printers with Creality OS (the Hi, the K2
family, the K3). What they do differently from the KE is in "Other firmware" at the end; a
client for all of them has to follow that section.

## The three channels

| What | Where | Used for |
| --- | --- | --- |
| WebSocket, JSON text frames | `ws://PRINTER:9999/` | status, commands, questions |
| HTTP | `http://PRINTER:80/upload/NAME` | putting a G-code file on the printer |
| HTTP | `http://PRINTER:80/downloads/...`, `/info` | fetching files, pictures; identity |

No login, no token, no encryption on any of them. Port 80 also serves the printer's own web
page, which uses the same WebSocket. On the KE's firmware ports 4408, 7125 (Moonraker), 8000
and 22 are closed.

## WebSocket: what the printer sends by itself

On connecting, one message with the whole status, a flat JSON object (**tried**; values as
on an idle printer):

    {"state": 4, "deviceState": 0, "printFileName": "", "printProgress": 0, "layer": 0,
     "TotalLayer": 0, "printJobTime": 0, "printLeftTime": 0, "printStartTime": 0, "printId": "",
     "nozzleTemp": "23.980000", "targetNozzleTemp": 0, "bedTemp0": "23.980000",
     "targetBedTemp0": 0, "maxNozzleTemp": 320, "maxBedTemp": 120, "boxTemp": 0,
     "curPosition": "X:0.00 Y:0.00 Z:0.00", "autohome": "X:0 Y:0 Z:0",
     "curFeedratePct": 100, "curFlowratePct": 100, "realTimeSpeed": "0.000000",
     "realTimeFlow": "0.000000", "usedMaterialLength": 0,
     "fan": 0, "fanAuxiliary": 0, "fanCase": 0, "modelFanPct": 0, "auxiliaryFanPct": 0,
     "caseFanPct": 0, "lightSw": 1, "materialDetect": 0, "materialStatus": 0,
     "err": {"errcode": 0, "key": 0}, "connect": 1, "tfCard": 1, "video": 0, "powerLoss": 0,
     "hostname": "F005-EEFF", "model": "F005",
     "modelVersion": "printer hw ver:;printer sw ver:;DWIN hw ver:F005;DWIN sw ver:V1.1.0.12;",
     "pressureAdvance": "0.036000", "smoothTime": "0.040000", "velocityLimits": 500,
     "accelerationLimits": 8000, "accelToDecelLimits": 2500, "cornerVelocityLimits": 5,
     "enableSelfTest": 0, "withSelfTest": 0, "autoLevelResult": "", "upgradeStatus": 0,
     "aiSw": 0, "aiDetection": 0, "aiFirstFloor": 0, "aiPausePrint": 0, "repoPlrStatus": 0,
     "videoElapse": 0, "videoElapseFrame": 0, "videoElapseInterval": 0, "nozzleMoveSnapshot": 0,
     "bedTemp1": "0.000000", "bedTemp2": "0.000000", "targetBedTemp1": 0, "targetBedTemp2": 0,
     "bedTempAutoPid": 0, "nozzleTempAutoPid": 0, "dProgress": 0, "video1": 0}

After that, only what changed, as small objects of the same keys - the temperatures about
once a second (`{"nozzleTemp": "116.830000", "bedTemp0": "44.080000"}`), the rest when it
happens. A client keeps the last value of each key. Temperatures and some other numbers
come as strings.

`state`, as Creality Print reads it: 0 idle, 1 printing, 2 finished, 3 failed, 4 stopped
(also what a freshly started printer says), 5 paused. `deviceState` is 1 while a job runs.
`autohome` says which axes are homed (`"X:1 Y:1 Z:1"`). During a print `printProgress`
(per cent), `layer`, `printJobTime`, `printLeftTime` (seconds) and `curPosition` move.

Pausing (**tried**): `state` 1 -> 0 -> 5 within a second, the nozzle's target drops to
140 and the head parks. Going on: 5 -> 0 while the nozzle heats up again, and 1 once it
prints. **Do not send `stop` in that 0 after going on**: the targets went to 0, `state`
stayed 0 with `deviceState` 1, the pad's job page stayed up with dead buttons, and neither
another `stop`, `CANCEL_PRINT` nor heating again got it out - only switching the printer
off and on. A stop while it prints or is paused is what Creality Print's pages offer.

Seen in a three-layer test print (**tried**): `state` 4 -> 1 at once, target temperatures
set, `autohome` going to 1 axis by axis, `printProgress` counting up, `layer` 1..3,
then targets to 0, `printProgress` 100, `state` 2, `deviceState` 0.

## WebSocket: what a client sends

Always one of two shapes:

    {"method": "set", "params": {KEY: VALUE, ...}}      do or change something
    {"method": "get", "params": {KEY: 1, ...}}          ask for something

The printer does not answer a `set`: its acknowledgement is the status message with the keys
the `set` changed. `set {"lightSw": 0}` is followed by `{"lightSw": 0}` (0.1 s later on a K1C,
0.4 s on a Hi), `set {"nozzleTempControl": 40}` by `{"targetNozzleTemp": 40}`,
`set {"bedTempControl": {"num": 0, "val": 30}}` by `{"targetBedTemp0": 30}` (up to 1.3 s later
on a Hi, in one message with a temperature), a started job by `{"deviceState": 1, "state": 1}`.
A `set` to the value the printer has already, and one that changes nothing in the status
(`gcodeCmd`), is followed by nothing at all - no `ok` either, on the K1C (1.3.3.5) and the Hi
(1.1.0.79). A `get` is answered with a JSON object that has other keys than the status
(below): `retGcodeFileInfo`, `retGcodeFileInfo2`, the history's.

### Files and jobs

| Send | Meaning | |
| --- | --- | --- |
| `set {"opGcodeFile": "printprt:/usr/data/printer_data/gcodes/NAME", "enableSelfTest": 0}` | print a file that is on the printer (`enableSelfTest` 1: level the bed first) | **tried** |
| `set {"opGcodeFile": "deleteprt:/usr/data/printer_data/gcodes/NAME"}` | delete a file; answered with the new list | **tried** |
| `set {"pause": 1}` / `set {"pause": 0}` | pause / go on | **tried** |
| `set {"stop": 1}` | abandon the job | **tried**, see below |
| `get {"reqGcodeFile": 1}` | list the files | **tried** |
| `get {"reqHistory": 1}` | past jobs | **tried** |
| `set {"deleteHistory": [ID, ...]}` | forget past jobs | |
| `set {"cleanErr": 1}` | acknowledge an error | |
| `set {"repoPlrStatus": 1}` / `0` | after a power cut: go on with the job / drop it | |

Answers:

    { "retGcodeFileInfo": { "totalNum": 1, "fileInfo":
      "/usr/data/printer_data/gcodes:square.gcode:8324:0.000000:1795904559:0:/tmp/creality/local_gcode/humbnail/square.png;" } }

`fileInfo` is one string, an entry per file ending in `;`, its fields separated by `:` -
directory, name, bytes, layer height in mm, time of upload (Unix), filament in mm, thumbnail
on the printer. The two numbers are 0 for a file whose comments the printer cannot read them
from (this hand-made one); for a file from a slicer they read `0.200000` and `3783`.

    { "totalJob": 3, "totalUsageTime": 360, "totalUsageMaterial": 348, "historyList": [
      { "id": 1795905077, "filename": "/usr/data/printer_data/gcodes/square.gcode", "size": 8324,
        "ctime": 1795904635, "starttime": 1795905077, "startway": 11, "usagetime": 120,
        "usagematerial": 116.41379999999998, "printfinish": 1, "thumbnail": "..." }, ... ] }

`usagematerial` is millimetres of filament, `usagetime` seconds, `startway` 11 for a job
started over this protocol.

On this firmware `get` of `spaceInfo`, `reqMaterials`, `reqGcodeList`, `pFileList` and
`getToken` got no answer (**tried**); Creality Print asks newer printers for them.

### Moving, heating, the rest

| Send | Meaning | |
| --- | --- | --- |
| `set {"gcodeCmd": "G28 X Y"}` | run a G-code line (several separated by newlines) | **tried** (`M104 S50`) |
| `set {"nozzleTempControl": 200}` | nozzle target, 0 is off | **tried** |
| `set {"bedTempControl": {"num": 0, "val": 60}}` | bed target | |
| `set {"autohome": "X Y"}` / `"Z"` | home | |
| `set {"setPosition": "X10 F3000"}` | move by that much (`"Z-1 F600"` ...) | |
| `set {"fan": 1}`, `{"fanAuxiliary": 1}`, `{"fanCase": 1}` | fans on/off | |
| `set {"modelFanPct": 50}`, `{"auxiliaryFanPct": 50}`, `{"caseFanPct": 50}` | fan speeds, per cent | |
| `set {"lightSw": 1}` | light | **tried** |
| `set {"setFeedratePct": 100}` | speed, per cent | |
| `set {"enableSelfTest": 1}` | level before the next jobs | |
| `set {"hostname": "..."}` | the printer's name | |
| `set {"videoElapse": 1}` | time-lapse on | |

Creality Print's pages hold many more for other machines (filament boxes "CFS", chamber
heaters, nozzle changers, object exclusion); the full list of keys it can send is in the
bundle: every `method:"set",params:{...}` and `method:"get",params:{...}`.

## Uploading a file

    POST /upload/NAME HTTP/1.1                      (NAME URL-encoded)
    Content-Type: multipart/form-data; boundary=...

    one part: name="file"; filename="NAME"; the file's bytes

The file becomes `/usr/data/printer_data/gcodes/NAME`; the printer answers 200 when it has
it and keeps the connection open (read the announced length, do not wait for the close).
**Tried.** Creality Print then starts it with `printprt:` over the WebSocket.

## Fetching

| URL | |
| --- | --- |
| `/info` | `{"mac": "AABBCCDDEEFF", "model": "F005"}` - how a printer is recognised (**tried**) |
| `/downloads/gcode/NAME` | a G-code file back (**tried**) |
| `/downloads/humbnail/NAME.png` | its preview picture - spelt like that (**tried**) |
| `/downloads/original/current_print_image.png` | the running job's picture |
| `/downloads/video/NAME` | time-lapse films |

## Other firmware: the K1 family and Creality OS

Seen on emulated printers on 2026-12-03 with `scribbler lan` and a recorder of the WebSocket's
messages: a K1C (firmware 1.3.3.5), a Hi (1.1.0.79) and a K3 (4.0.3.3.17). The Hi and the K3
stand for the printers with Creality OS here; no K2 was run.

| | KE, K1 family | Creality OS (Hi, K2 family, K3) |
| --- | --- | --- |
| on connecting | one message: the whole status | two: the whole status (which has `connectionCount` too) and `{"connectionCount": N}` - the count first on the Hi, the status first on the K3 |
| later | what changed | what changed; and `{"connectionCount": N}` to every client whenever another connects or leaves |
| `get {"reqGcodeFile": 1}` | `retGcodeFileInfo`: one text | `retGcodeFileInfo2`: a list of objects |
| G-code folder | `/usr/data/printer_data/gcodes/` | `/mnt/UDISK/printer_data/gcodes/` on the Hi, `/mnt/SDCARD/cxsw/printer_data/gcodes/` on the K3 |
| `model` in the status and `/info` | `K1C` on the K1 family, `F005` on the KE | the board's number: `F018` on the Hi, `F039` on the K3 |
| ports of `web-server` | 80, 9999 | 80, 9999, and with TLS 443 and 9998 |
| other services | none on the stock firmware | Moonraker on 7125, Fluidd on 4408 (nginx) |

**The status in two messages.** A client that takes the first message for the status has a
status of one key on a Hi; one that takes the second has it on a K3 (whose whole status says
`"connectionCount": 0`, the count before this client). The whole status is the first message
with `state` in it.
The count of connections changes under every client (the launcher looks at the port every few
seconds), so it must not be taken for an answer to anything.

**The list of files on Creality OS** (the first of a Hi's five; **tried**):

    { "retGcodeFileInfo2": [ { "custom_types": 1, "type": 8, "name": "block_PLA_17m.gcode",
        "path": "/mnt/UDISK/printer_data/gcodes/block_PLA_17m.gcode", "file_size": 610666,
        "create_time": 1750325216, "timeCost": 1078, "consumables": 3326, "floorHeight": 20,
        "modelX": 0, "modelY": 0, "modelZ": 0, "material": "PLA", "nozzleTemp": 22000,
        "bedTemp": 6000, "software": "Creality",
        "thumbnail": "/mnt/UDISK/creality/local_gcode/humbnail/block_PLA_17m.png",
        "preview": "/mnt/UDISK/creality/local_gcode/original/block_PLA_17m.png",
        "startPixel": 0, "endPixel": 0, "modelHeight": 0, "layerHeight": 0,
        "materialColors": "#ffffff", "materialIds": "01001", "filamentWeight": "4.96",
        "materialUsed": "1663.23", "fileCheckResult": 0, "validation_completed": true,
        "match": "T1A=T1D ", ... }, ... ] }

`file_size` in bytes, `create_time` Unix, `timeCost` the slicer's seconds, `materialUsed`
millimetres of filament (as text), `filamentWeight` grams, `nozzleTemp` and `bedTemp` in
hundredths of a degree, `floorHeight` in hundredths of a millimetre, `match` which slot of
the filament box each tool of the file gets. On the K3 the values of its four tools come in
one text: `"materialUsed": "3749.92,0.00,0.00,0.00"`, `"material": "PLA;PLA;PLA;PLA"`, and
`path` is in its own folder (`/mnt/SDCARD/cxsw/printer_data/gcodes/Benchy_PLA.gcode`).

On the K1C the list comes as on the KE (`retGcodeFileInfo`). A file's name may hold spaces and
`:`; the four numbers after it tell where it ends. Both firmwares also send the list unasked
to every client when a file was uploaded, so an answer to something else may come with lists
around it.

**The folder.** `opGcodeFile` takes the whole path, so `printprt:` and `deleteprt:` need
`/mnt/UDISK/printer_data/gcodes/NAME` on a Hi and `/mnt/SDCARD/cxsw/printer_data/gcodes/NAME`
on a K3. `POST /upload/NAME` needs no folder on
either. A client can take a file's path from the list (`path`, or the directory and the name
of the K1's text) and need not know the folder at all; `host/core/src/lan.rs` does, and falls
back to the firmware's folder (the K3 by its `model`; else Creality OS: the status has
`connectionCount`) when the printer lists nothing.

**A job on a K1C** (**tried**): `printprt:` is followed within 0.5 s by `printStartTime` and
`printFileName` (the whole path), then `{"deviceState": 1, "state": 1}`. With `enableSelfTest`
0 the K1C still prepares as its screen's setting says: `withSelfTest` counts 2, 3, 4, 5 while
it homes, wipes the nozzle and probes the bed (minutes), `state` 1 all the while; the file's
own lines start after that.

**A job on a Hi** (**tried**, through `scribbler lan ID --via creality`): `printprt:` is
followed by `state` 9 after 0.7 s and 1 five seconds later; then the Hi prepares for about
ten minutes (homing, its bed mesh), `state` 1, while its Moonraker still says `standby`.
`state` has more values than on the KE: **6** pausing (then 5 after 6 s), **8** going on (then
1 after 18 s, the nozzle hot again), **7** stopping (then 4 a second later), **9** starting.
Where the KE and the K1 family say 0 on the way, Creality OS says which way. The error
`{"errcode": 500, "key": 116}` ("rackMaterial blanking" in the firmware's log: no filament on
the spool holder) came up in the status during the preparation and did not stop the job.

**A job on a K1C, paused** (**tried**): `pause` 1 -> `state` 0 at once, 5 when the head is
parked (44 s later while the printer was heating, with `targetNozzleTemp` 140); `pause` 0 ->
0, then 1 after 17 s; `stop` -> 0, the targets 0, then 4 after 18 s with `deviceState` 0.

**Ports 443 and 9998** (Creality OS only; looked at on the Hi from inside the printer, as
neither is forwarded to this computer). 443 is the same HTTP server with TLS: `GET /info`
over TLS 1.3 gave the answer of port 80 (`Server: libhv/1.3.3`). 9998 is opened by the same
program where it logs "start wss websocket port": the WebSocket with TLS. It answers a TLS
greeting with a TLS alert (handshake failure at TLS 1.2, protocol version at TLS 1.3 only)
and resets a plain WebSocket request, so on this firmware nothing was got out of it. Neither
is needed: 80 and 9999 carry the same without TLS, and that is what Creality Print uses.

## Not looked at

How Creality Print finds printers by itself (`Device/LanDeviceProbe.cpp`), the camera, the
cloud (MQTT, `App/CloudDeviceMqtt*.cpp`), firmware updates.
