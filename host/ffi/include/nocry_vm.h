/* C interface to nocry-vm-core (see host/ffi). Strings are UTF-8; every char* returned by the
 * library must be released with nvm_string_free(). Functions returning JSON answer
 * {"ok":true,...} or {"ok":false,"error":"..."}. Most of them read a disk image or ask an
 * emulator, which can take a moment: call them from a worker thread. */
#ifndef NOCRY_VM_H
#define NOCRY_VM_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

void nvm_string_free(char *s);

/* {"ok":true,"work":"<where the printers are kept>","version":"..."} */
char *nvm_about_json(void);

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

/* Switches it on (it runs in processes of its own and goes on when this program ends) and
 * waits until its board's emulator answers. "note": something the user should know, or absent. */
char *nvm_start_json(const char *id);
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

/* The printer's screen, live. A screen keeps trying to reach its printer until closed. */
typedef struct nvm_screen nvm_screen;
nvm_screen *nvm_screen_open(const char *id);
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

#ifdef __cplusplus
}
#endif
#endif
