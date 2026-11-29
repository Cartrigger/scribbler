# How Creality Print talks to an Ender-3 V3 KE on the local network

Worked out from two sides and then tried against the emulated printer (firmware 1.1.0.12):

- Creality Print's source (github.com/CrealityOfficial/CrealityPrint, commit 9c930d8):
  `src/slic3r/GUI/print_manage/` for the upload, and the device pages it ships as bundled
  JavaScript (`resources/web/deviceMgr`, `resources/web/sendToPrinterPage`) for everything
  else;
- the printer: its program `/usr/bin/web-server` is the other end of all of it.

`tools/creality-lan.py` speaks this protocol; what is marked **tried** below was done with it.
The rest is what Creality Print sends, not yet tried here.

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

The printer answers a `set` with the text `ok` at most; its effect shows in the status. A
`get` is answered with a JSON object that has other keys than the status (below).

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

## Not looked at

How Creality Print finds printers by itself (`Device/LanDeviceProbe.cpp`), the camera, the
cloud (MQTT, `App/CloudDeviceMqtt*.cpp`), firmware updates.
