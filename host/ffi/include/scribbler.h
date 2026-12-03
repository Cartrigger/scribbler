/* C interface to scribbler-core (see host/ffi). Strings are UTF-8; every char* returned by the
 * library must be released with nvm_string_free(). Functions returning JSON answer
 * {"ok":true,...} or {"ok":false,"error":"..."}. Most of them read a disk image or ask an
 * emulator, which can take a moment: call them from a worker thread. */
#ifndef SCRIBBLER_H
#define SCRIBBLER_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

void nvm_string_free(char *s);

/* {"ok":true,"work":"<where the printers are kept>","version":"..."} */
char *nvm_about_json(void);

/* Which web interface is "the printer's web page" (status's services "web", "web_port") when a
 * printer has more than one, for this program: first = "mainsail" (the default) or "fluidd";
 * "" goes back to $SCRIBBLER_WEB_UI or the default. The others stay in "pages". */
char *nvm_set_web_ui_json(const char *first);

/* The printers that can be made: {"ok":true,"models":[{"id","name","about","state","proven",
 * "screen":[w,h],"bed":[x,y,z],"firmware_at_hand":bool,"can_fetch":bool,...}],"images":["path",...]}
 * images: whole eMMC images in the work directory, to make a printer from instead of the firmware. */
char *nvm_models_json(void);

/* {"ok":true,"machines":[{"id","name","model","model_name","running":bool,"mods":["id",...]}]} */
char *nvm_machines_json(void);

/* Everything about one printer; while it runs, "printer" is the simulated machine's state
 * (x, y, z, e, hotend, bed, heating, slow, fans, filament, sensors_open, heaters_dead,
 * bed_shape, leds ...) and "paused" whether its emulators are held. */
char *nvm_status_json(const char *id);

/* Makes a printer; blocks for a minute or two. source_image NULL or "": new, from the model's
 * firmware (fetched if need be). Progress lines go to cb on the calling thread.
 * {"ok":true,"id":"..."} */
typedef void (*nvm_line_cb)(const char *line, void *user);
char *nvm_create_json(const char *name, const char *model, const char *source_image, nvm_line_cb cb, void *user);
/* The same, with what is chosen when a printer is made: options_json is an object,
 * {"boot":"nocryboot"} (the boot loader of a new image, one of the model's "boot_loaders"). */
char *nvm_create_with_json(const char *name, const char *model, const char *source_image, const char *options_json, nvm_line_cb cb, void *user);

/* What a firmware update file given for a model is, before a printer is made from it or it is
 * installed (the Snapmaker U1, which is made from update files):
 * {"ok":true,"update":true,"maker":"Snapmaker","says":"what the firmware calls itself","base":"the
 *  maker's firmware it names as built from, or empty","variant":"","maker_built":bool,
 *  "signs":["what in the file is not as the maker's builds have it",...],"warning":"..."}
 * "warning": the one line to show when the file is not the maker's own build - absent for the
 * maker's; the same line nvm_create_with_json and nvm_install_update_json pass to cb. Nothing is
 * refused: it is recognition by what the file says, not a proof either way. {"update":false}: the
 * model is not made from update files, or the file is not one. */
char *nvm_update_file_json(const char *model, const char *file);
/* Installs an update file on a switched-off printer of such a model, keeping the printer's own
 * data, as an update on the printer does (the command line's install-update). Lines go to cb.
 * {"ok":true,"firmware":"file name","firmware_version":"...","firmware_says":"..." or null} */
char *nvm_install_update_json(const char *id, const char *file, nvm_line_cb cb, void *user);

/* Switches it on (it runs in processes of its own) and waits until its board's emulator
 * answers. "note": something the user should know, or absent. The printer is tied to this
 * program: if the program goes without nvm_keep_running - it crashed, it was killed - the
 * printer is switched off, so that no emulators are left behind unasked. nvm_keep_running
 * unties every printer this program started: they run on without it. Call it wherever the
 * program ends in an orderly way. (`scribbler start` from a terminal ties nothing.) */
char *nvm_start_json(const char *id);
void nvm_keep_running(void);
/* Pulls the plug. */
char *nvm_stop_json(const char *id);
/* Holds its emulators still (on=1) or lets them go on. */
char *nvm_pause_json(const char *id, int on);
char *nvm_delete_json(const char *id);

/* Does something to the running simulated machine by hand: "filament0=out", "fan0=blocked",
 * "hotend_sensor=open", "bed_heater=dead", "bed_tilt_x=0.3", "bed_bow=-0.2" ... */
char *nvm_control_json(const char *id, const char *words);

/* {"ok":true,"description":{the simulator's description},"chips":[{"name","chip","firmware",...}]} */
char *nvm_hardware_json(const char *id);

/* {"ok":true,"mods":[{"id","name","group","summary","simulated","available":bool,"why_not",
 * "params":[{"key","label","kind":"pin|int|choice",...}],"installed":bool,"values":{}}],
 * "free_pins":[...],"free_analogue_pins":[...],"config_own":bool} */
char *nvm_mods_json(const char *id);
/* Fits a part (values_json: {"key":value}) or takes it off. In force from the next start. */
char *nvm_set_mod_json(const char *id, const char *mod, int install, const char *values_json);

/* settings_json: {"name":..,"network":"none|wifi|ethernet","slow":..,"busy_slow":..,
 * "probe_slow":..,"lag_slow":..}; a null value removes the setting. */
char *nvm_set_settings_json(const char *id, const char *settings_json);

/* {"ok":true,"logs":[{"id","name"}]} and the last lines of one: {"ok":true,"text":"..."} */
char *nvm_logs_json(const char *id);
char *nvm_log_json(const char *id, const char *which, int lines);

/* The G-code files on the printer: {"ok":true,"files":[{"name","bytes"}]}; and putting one
 * there (only while it is off): {"ok":true,"name":"..."} */
char *nvm_files_json(const char *id);
char *nvm_upload_json(const char *id, const char *path);

/* Something asked of the running printer over its network, as Creality Print would (it needs
 * the network setting): action "status"; "send" (arg: a G-code file of this computer, put on
 * the printer and printed); "upload"; "print" (arg: a file on the printer); "pause"; "resume";
 * "stop"; "gcode" (arg: a command); "nozzle" / "bed" (arg: degrees, 0 off).
 * {"ok":true,"job":{"state":"idle|printing|finished|failed|stopped|paused|unknown","file",
 * "progress","layer","layers","nozzle_target","bed_target","seconds","seconds_left","error"}} */
char *nvm_lan_json(const char *id, const char *action, const char *arg);
/* A G-code command to the running printer's Klipper (over its network: Moonraker where the
 * printer has it, else as Creality Print sends one): {"ok":true,"via":"moonraker|lan","answer"},
 * or {"ok":false,"error": Klipper's own message}. Waits until the command is done. */
char *nvm_gcode_json(const char *id, const char *script);
/* What Klipper said and was told after `since` (Moonraker's time, seconds; 0 for all it keeps),
 * through Moonraker's gcode_store: {"ok":true,"via":"moonraker","messages":[{"time":T,"type":
 * "command"|"response","message":TEXT,"error":BOOL},...]}, oldest first; an error where Moonraker does not answer. */
char *nvm_gcode_messages_json(const char *id, double since);
/* Klipper's output after `since` (the last message's "time"; 0 for all there is), the same shape:
   from Moonraker's store where the printer has Moonraker ("via": "moonraker"); else live from
   Klipper's own socket through our adb ("via": "adb", from the first call on, this computer's
   time; also "note" messages); else Klipper's log followed ("via": "log"). Poll it every second
   or two; the link to the printer ends a minute after the last call. */
char *nvm_klipper_messages_json(const char *id, double since);

/* The tweaks engine (host/core tweaks.rs, tweaks.json): the printer window's Tweaks tab.
 * nvm_tweaks_json: {"ok", "running", "klippy", "printing", "firmware": "stock"|"simpleaf",
 * "tweaks": [{"id", "label", "description", "warning", "layer", "advanced", "value": {kind, min,
 * max, ui_max, default}, "saved", "saved_text", "state", "enabled", "why_not", "pending",
 * "read", "action": {label, enabled, why_not}}], "restart": {"needed", "items", "allowed", "why",
 * "last": {"ready", "state", "seconds"}}, "dials": {"print", "hardware"}}. Tweaks for another
 * firmware are left out. nvm_tweak_set_json: value as JSON ("off", 30, null: the default);
 * applied at once where it is live and Klipper is ready: {"notes", "applied"}.
 * nvm_tweak_prepare_json: a tweak's preparation (the flat bed mesh), staged for a restart; slow.
 * nvm_tweaks_restart_json: the staged Klipper restart, waiting until Klipper is back: {"ready",
 * "state", "message", "seconds"}. */
char *nvm_tweaks_json(const char *id);
char *nvm_tweak_set_json(const char *id, const char *tweak, const char *value_json);
char *nvm_tweak_prepare_json(const char *id, const char *tweak);
char *nvm_tweaks_restart_json(const char *id);
/* The create dialog's dials for a model: {"settings": [{key, label, dial, value, current, ...}],
 * "presets": {"print": {name: {label, about, settings}}, "print_order", "hardware": ...,
 * "hardware_order"}, "dials": {"print", "hardware"} for `settings_json`, "chips_note"}. And what
 * was chosen, onto a new printer: {"print": P, "hardware": H, "settings": {...}} -> {"notes"}. */
char *nvm_tweaks_model_json(const char *model, const char *settings_json);
char *nvm_tweaks_choose_json(const char *id, const char *choice_json);

/* The printer's screen, live. A screen keeps trying to reach its printer until closed. */
typedef struct nvm_screen nvm_screen;
nvm_screen *nvm_screen_open(const char *id);
/* Another screen of the printer, by its endpoint (status "touch_screen": the SV08's touch screen beside its LCD). */
nvm_screen *nvm_screen_open_at(const char *id, const char *endpoint);
void nvm_screen_close(nvm_screen *s);
/* Goes up with every change of the picture (also when the printer comes or goes). */
uint64_t nvm_screen_generation(const nvm_screen *s);
int nvm_screen_connected(const nvm_screen *s);
void nvm_screen_size(const nvm_screen *s, int *width, int *height);
/* Copies the picture: width*height*4 bytes, each pixel blue, green, red, unused
 * (QImage::Format_RGB32). Returns 0 if cap is too small. */
int nvm_screen_copy(const nvm_screen *s, uint8_t *to, uint64_t cap);
/* A finger at x, y (in the picture's pixels), on the glass or not. */
void nvm_screen_pointer(const nvm_screen *s, int x, int y, int down);
/* the mouse wheel at x, y: so many notches, up if above zero (a printer whose screen has a knob: its turns) */
void nvm_screen_wheel(const nvm_screen *s, int x, int y, int steps);

/* The printers' sounds: what their buzzers do, as samples for this computer's sound card. One
 * mix for the whole program: a printer is taken into it (on: heard; volume 0..1) from what its
 * buzzers do from then on, and taken out again; nvm_sound_set changes its switch and volume.
 * nvm_sound_render fills `frames` samples (one channel, -1..1, `rate` a second) that follow on
 * those of the last call - call it as often as the sound card wants more - and returns whether
 * anything is heard in them. nvm_sound_heard: whether a buzzer of the printer sounds now (also
 * when it is switched off here), and how many tones it began since it was added. A tone has
 * its real pitch and lasts as long as it did on this computer's clock, 80 ms late. */
void nvm_sound_add(const char *id, int on, float volume);
void nvm_sound_remove(const char *id);
void nvm_sound_set(const char *id, int on, float volume);
int nvm_sound_render(uint32_t rate, float *out, uint64_t frames);
int nvm_sound_heard(const char *id, uint64_t *tones);

/* What the machine did: the head's place and the plastic laid, from the running printer's record. */
typedef struct nvm_motion nvm_motion;
nvm_motion *nvm_motion_open(const char *id);
void nvm_motion_close(nvm_motion *m);
/* Takes in what happened since the last call. Fills (any pointer may be NULL): epoch (goes up
 * when the picture starts anew: forget all strands), strands (how many finished ones there
 * are), pos[7] (ms, x, y, z, e, hotend, bed; ms < 0 when unknown), used (mm of filament laid),
 * tail[7] and its return value 1 if a strand is being laid right now. */
int nvm_motion_poll(nvm_motion *m, uint32_t *epoch, uint64_t *strands, double *pos, double *used, float *tail);
/* Copies finished strands from..from+count, 7 floats each: x0, y0, x1, y1, z, lift, filament mm.
 * Returns how many were copied. */
uint64_t nvm_motion_strands(const nvm_motion *m, uint64_t from, uint64_t count, float *to);
/* Forgets the plastic laid so far. */
void nvm_motion_clear(nvm_motion *m);
/* The filament of finished strands from..from+count, one word each: bit 31 the colour is known,
 * bits 24..30 the feed (1 + 4 * box + slot of a filament box or feed unit, 65 + n a nozzle
 * changer's hot end n, 0 not known), bits 0..23 the colour 0xRRGGBB. Returns how many. */
uint64_t nvm_motion_feeds(const nvm_motion *m, uint64_t from, uint64_t count, uint32_t *to);
/* The filament in the nozzle now (of the strand being laid), as nvm_motion_feeds gives it. */
uint32_t nvm_motion_feed_now(const nvm_motion *m);
/* Tool heads that each have a dock (the Snapmaker U1): the head the carriage carries now and
 * the dock the carriage stands in, each -1 for none, as the record says (its `head` lines).
 * 0 if the record does not say (another kind of printer, or an older emulator's record). */
int nvm_motion_head(const nvm_motion *m, int *carried, int *dock);
/* Filament pushed out with the nozzle standing still (purges, as into a filament box's chute):
 * how many there are, and from..from+count of them, 4 floats each (x, y, z of the nozzle, mm of
 * filament) and, if feeds is not NULL, a feed word each. Returns how many were copied. */
uint64_t nvm_motion_purge_count(const nvm_motion *m);
uint64_t nvm_motion_purges(const nvm_motion *m, uint64_t from, uint64_t count, float *to, uint32_t *feeds);
/* The purge going on now, the nozzle still standing over it: x, y, z of the nozzle and the mm of
 * filament pushed out so far into `to` (4 floats). 1 if there is one big enough to show, else 0.
 * Its filament is nvm_motion_feed_now's. */
int nvm_motion_purge_now(const nvm_motion *m, float *to);

/* The terminals on the serial ports of a printer's board: "console" (its Linux console) always,
 * "shell" where the printer was made with our shell on the board's spare UART.
 * {"ok":true,"terminals":[{"id":"console","name":"Console"},...]} */
char *nvm_terminals_json(const char *id);

/* One terminal on a port, until closed. "console" and "shell" show the port's log as the
 * emulator writes it and take the port itself only when asked: nvm_term_attach asks once (the
 * emulator serves one client a port: `scribbler console` and scripts can have it otherwise);
 * a refusal, a printer that is off, a connection that ends or nvm_term_detach leave it alone
 * again until the next nvm_term_attach. "adb" is connected whenever its connection is.
 * The terminal itself - escape sequences, the grid, the scrollback - is in the library; a
 * window paints the cells and sends keys. */
typedef struct nvm_term nvm_term;
nvm_term *nvm_term_open(const char *id, const char *which);
void nvm_term_close(nvm_term *t);
void nvm_term_attach(const nvm_term *t);
void nvm_term_detach(const nvm_term *t);
/* Goes up with every change of what there is to show (cells, cursor, state, scrolling). */
uint64_t nvm_term_generation(const nvm_term *t);
/* 0: not connected (the log is shown), 1: connected, 2: another program has the port (for
 * "console"/"shell": had it when last asked), 3: being attached. {"ok":true,"state":2,
 * "holder":"who has it","why":"in state 0, why the last attach failed or ended, if not detached"} */
int nvm_term_state(const nvm_term *t);
char *nvm_term_state_json(const nvm_term *t);

/* A cell: ch a Unicode code point (0 in the second half of a wide character), fg and bg
 * 0xRRGGBB unless the attribute says the terminal's own colour is meant. */
typedef struct nvm_cell { uint32_t ch, fg, bg, attrs; } nvm_cell;
enum { NVM_BOLD = 1, NVM_DIM = 2, NVM_ITALIC = 4, NVM_UNDERLINE = 8, NVM_INVERSE = 16, NVM_WIDE = 32, NVM_WIDE_REST = 64,
       NVM_FG_DEFAULT = 0x100, NVM_BG_DEFAULT = 0x200 };
/* scrollback: lines above the screen; offset: by how many of them the view is scrolled back.
 * alternate: a full-screen program has the screen. */
typedef struct nvm_term_view {
    uint16_t rows, cols, cursor_row, cursor_col;
    uint8_t cursor_visible, alternate, application_cursor, bracketed_paste;
    uint32_t scrollback, offset;
} nvm_term_view;
/* The grid's size is the window's to choose (the far end is a serial line and is not told). */
void nvm_term_resize(const nvm_term *t, int rows, int cols);
/* The view and its rows*cols cells, row after row. Returns 0 (and only the view) if cap is too
 * small; cells may be NULL to ask for the view alone. */
int nvm_term_snapshot(const nvm_term *t, nvm_term_view *view, nvm_cell *cells, uint64_t cap);
void nvm_term_scroll_to(const nvm_term *t, uint32_t offset);
/* The text from (line0, col0) to (line1, col1), both included; lines are counted from the top
 * of the scrollback (the view's first row is line scrollback - offset): {"ok":true,"text":"..."} */
char *nvm_term_text_json(const nvm_term *t, uint32_t line0, uint32_t col0, uint32_t line1, uint32_t col1);
/* To the port; each returns 0 when the terminal is not connected. A key is one of NVM_KEY_...
 * (or 0 and the character ch) with NVM_SHIFT | NVM_ALT | NVM_CTRL held, sent as xterm sends it. */
enum { NVM_KEY_ENTER = 1, NVM_KEY_TAB, NVM_KEY_BACKSPACE, NVM_KEY_ESCAPE, NVM_KEY_UP, NVM_KEY_DOWN, NVM_KEY_RIGHT, NVM_KEY_LEFT,
       NVM_KEY_HOME, NVM_KEY_END, NVM_KEY_PAGE_UP, NVM_KEY_PAGE_DOWN, NVM_KEY_INSERT, NVM_KEY_DELETE, NVM_KEY_BACKTAB,
       NVM_KEY_F0 = 100 /* F1 is NVM_KEY_F0 + 1 ... F12 */ };
enum { NVM_SHIFT = 1, NVM_ALT = 2, NVM_CTRL = 4 };
int nvm_term_write(const nvm_term *t, const uint8_t *bytes, uint64_t len);
int nvm_term_key(const nvm_term *t, uint32_t key, uint32_t ch, uint32_t mods);
int nvm_term_paste(const nvm_term *t, const char *utf8);
/* Whether a line feed alone starts a new line on this port. It does on the shell of the boards
 * whose shell service leaves its serial line raw (set from the board when the terminal is
 * opened); setting it shows what the port said so far anew that way. */
int nvm_term_bare_lf(const nvm_term *t);
void nvm_term_set_bare_lf(const nvm_term *t, int on);

/* The printer's adb service (a printer made with it: its terminals then list "adb"), spoken to
 * directly - no adb program is needed. One connection for each printer in this program, made
 * only when asked: nvm_adb_connect_json blocks for some seconds at most and answers
 * {"ok":true} or the reason; after the connection ended (the printer stopped, a disconnect)
 * it stays ended until asked again. State: {"ok":true,"state":0|1|2,"why":"..."} - not
 * connected (why: the reason, empty before the first try), connecting, connected.
 * nvm_term_open(id, "adb") is a shell on that connection: there whenever the connection is. */
char *nvm_adb_connect_json(const char *id);
void nvm_adb_disconnect(const char *id);
char *nvm_adb_state_json(const char *id);
/* adb's shell was left ("exit") while the connection lives: the terminal then opens no other by
 * itself (nvm_term_ended says so) until nvm_term_again. A new connection has a new shell. */
int nvm_term_ended(const nvm_term *t);
void nvm_term_again(const nvm_term *t);

/* Files on the printer, over that connection (adb's "sync:" service, and shell commands for
 * what it lacks). Paths on the printer are absolute, UTF-8. These wait for the printer: not for
 * the window's own thread.
 *   list:   {"ok":true,"path":"/x","entries":[{"name":"a","name_ok":true,"kind":"dir|file|link|other",
 *            "mode":16877,"mode_text":"drwxr-xr-x","size":0,"mtime":1750325160,"target":"where a link leads"}]}
 *            (name_ok false: the name is no UTF-8 and cannot be named back to the printer)
 *   places: {"ok":true,"places":[{"name":"G-code files","path":"/mnt/UDISK/printer_data/gcodes"}]} - the
 *            board's data folders; while connected only those that are there
 *   do:     what = "mkdir" a | "rename" a b (refused when b is there) | "delete" a (a folder with all
 *            in it) | "count" a -> {"entries":N,"more":true if counting stopped} | "space" a ->
 *            {"total":bytes,"free":bytes} | "stat" a -> {"there":false} or an entry with "there":true */
char *nvm_files_list_json(const char *id, const char *path);
char *nvm_files_places_json(const char *id);
char *nvm_files_do_json(const char *id, const char *what, const char *a, const char *b);

/* A copy of files and folders (with all in them) between this computer and the printer, on a
 * thread of its own: upload != 0 - sources_json is a JSON array of paths of this computer, dest
 * a folder of the printer; else the other way round. nvm_copy_start returns at once.
 *   state: {"ok":true,"over":false,"phase":"looking|copying|done","current":"the file being copied",
 *           "bytes":N,"bytes_total":N,"files":N,"files_total":N,
 *           "items":[{"name":"a","state":"waiting|copying|done|failed|skipped|cancelled","bytes":N,
 *                     "bytes_total":N,"files":N,"files_total":N,"skipped":N,"errors":["..."],"notes":["..."]}],
 *           "asking":null or {"from":"...","to":"a file that is there already"},
 *           "cancelled":false,"left":"what a cancel left, in words","fatal":"why it ended early",
 *           "error":"why it could not begin"}   ("over": its thread is done, nothing changes any more)
 * While "asking" is set the copy waits for nvm_copy_answer (0 replace, 1 leave, 2 stop the copy;
 * for_all: the same answer to every later question). nvm_copy_cancel stops it (the stream is
 * closed under it); nvm_copy_free also does, waits up to two seconds for it to end, and ends the
 * handle. */
typedef struct nvm_copy nvm_copy;
nvm_copy *nvm_copy_start(const char *id, int upload, const char *sources_json, const char *dest);
char *nvm_copy_state_json(const nvm_copy *c);
void nvm_copy_answer(const nvm_copy *c, int answer, int for_all);
void nvm_copy_cancel(const nvm_copy *c);
void nvm_copy_free(nvm_copy *c);

/* USB sticks plugged into a printer (host/core usb.rs): the printer window's USB page.
 * nvm_usb_json: {"ok", "running", "socket" (the bus a stick goes into; null: the board has
 * none, then "note"), "sticks": [{"slot", "kind": "file"|"folder", "path", "ro", "name",
 * "plugged": true|false while it runs, else null, "last": the last copying back's report}]}.
 * nvm_usb_do_json: what = "plug" (a: a file or folder; options {"ro", "name", "size"}), "new"
 * (a: the size, "512M"; options {"name"}), "unplug" (a: the slot): {"result", "lines": what
 * was done, for a person}. Unplugging a folder's stick copies back and can take long. */
char *nvm_usb_json(const char *id);
char *nvm_usb_do_json(const char *id, const char *what, const char *a, const char *options_json);
/* The same, telling what it is at as it goes: cb gets one JSON object a call, on the thread the
 * work runs on - a step {"slot", "step": "reading" {"files"} | "making" {"done", "total"} |
 * "finishing" | "plugging" | "plugged" | "remembered" | "asking" | "pulling" | "pulled" |
 * "checking" | "comparing" {"done", "total", "written"} | "out"}, or a line as it is said
 * {"say"} (the lines are in the answer too).
 * nvm_usb_mounts_json: what the running printer's Linux made of the sticks, asked through adb:
 * {"ok", "asked": true, "sticks": {SLOT: {"disk", "mount" (null: not mounted)}}} or {"asked":
 * false, "why"}.
 * nvm_usb_wait_json: waits until the printer's Linux has mounted that stick, seconds at most;
 * steps to cb: "waiting" (its kernel has no disk yet), "mounting" {"disk"}, and the last, also
 * the answer's "end": "mounted" {"disk", "mount", "waited"} | "not-mounted" {"seen", "disk",
 * "waited"} | "not-asked" {"why"}. */
char *nvm_usb_do_steps_json(const char *id, const char *what, const char *a, const char *options_json, nvm_line_cb cb, void *user);
char *nvm_usb_mounts_json(const char *id);
char *nvm_usb_wait_json(const char *id, const char *slot, double seconds, nvm_line_cb cb, void *user);
/* This computer's own USB devices for a printer (host/core usbhost.rs). nvm_usb_pc_json:
 * {"ok", "devices": [{"id": "154b:1006", "name", "bus", "port", "at": "2.8", "speed", "kinds",
 * "cannot" (why this user cannot take it), "remedy", "refuse" (why it is not plugged in unless
 * forced), "slot"/"plugged"/"keep" where this printer has it}], "plugged", "error", "note"}.
 * Not for a timer: on Windows and macOS it starts an emulator to ask. Plugging in and out:
 * nvm_usb_do_json "plug" with a = "pc:BUS.PORT" (options {"keep", "force"}), "unplug" with the
 * slot ("pc1"). */
char *nvm_usb_pc_json(const char *id);
/* "Allow access…" (Linux; host/core usbaccess.rs): a device this user has no permission on is
 * given to this user through the desktop's password dialog (pkexec; argument vectors only).
 * mode "once" (an ACL until it is unplugged) | "always" (a udev rule for its vendor:product),
 * what = "pc:BUS.PORT": act 0 - {"ok", "device", "node", "can" (false: open to this user
 * already), "commands" (as typed by hand, with sudo), "asks" (password questions), "elevate"
 * (pkexec's path, null: none), "what"}; act 1 - done (blocks until the dialog is answered):
 * {"ok", "outcome": "done"|"cancelled"|"refused"|"failed", "said", "access", "ran", "by_hand",
 * "lines"}; "ok" false: refused before anything was asked ("error"). mode "forget", what =
 * "VENDOR:PRODUCT", act 1: our rule for it taken out. mode "list": {"ok", "file", "devices"}.
 * nvm_usb_pc_json's devices have "node" and "allow" (whether this can be offered), and the
 * answer "allowed" (the devices allowed always). */
char *nvm_usb_access_json(const char *what, const char *mode, int act);

/* Adapters and units a user attached to a printer (host/core attach.rs): the USB page's second part.
 * nvm_attach_json: {"ok", "running", "socket", "kernel" {"kernel", "drivers", "unknown"}, "adapters"
 * [{"name", "type", "chip", "chip_name", "usb", "driver", "driven", "plugged", "node", "node_note",
 * "line", "tap", "units" [{"name", "type", "kind", "number", "control", "slots", "console"}]}],
 * "catalogue" (attachments.json)}; ask_printer: also what the running printer's Linux made of each
 * adapter (through adb: seconds).
 * nvm_attach_do_json: what = an adapter or unit of the catalogue ("usb-rs485", "cfs") with the
 * command line's words ("chip=ch340 name=x", "to=rs485a kind=model"), or "detach" with a name:
 * {"ok", "result", "lines"}. */
char *nvm_attach_json(const char *id, int ask_printer);
char *nvm_attach_do_json(const char *id, const char *what, const char *words);

#ifdef __cplusplus
}
#endif
#endif
