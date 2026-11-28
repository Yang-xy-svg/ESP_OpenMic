#ifndef OPENMIC_BLE_H
#define OPENMIC_BLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct
{
   bool ap_running;
   bool recording;
   bool sd_present;
   bool sd_mounted;
   int battery_mv;
   /* Microphone self test result, captured once at boot by mic_task().
    * mic_tested is false until that test has run, so a freshly connected phone
    * can tell "not measured yet" apart from "measured and failed". */
   bool mic_tested;
   bool mic_l_ok;
   bool mic_r_ok;
   /* Charging state from the TP4054 CHRG pin, and whether USB power is present.
    * Both are reported because "cable in" and "actually charging" differ: with a
    * full battery the cable is in but no charge current flows. */
   bool charging;
   bool usb_power;
   /* Progress of the open recording, so the phone can show a timer and say
    * which segment is being written instead of just "recording".
    * record_seg is zero when no file is open, which is also what the phone
    * sees between a size-limit rollover and the next file. */
   uint32_t record_seg;
   uint32_t record_bytes;
   uint32_t record_seconds;
   const char *record_file;
} openmic_ble_status_t;

bool recorder_files_idle(void);
size_t recorder_file_request(unsigned opcode, uint32_t arg, char *selected, uint8_t *out, size_t capacity);
void openmic_ble_init (void);
void openmic_ble_shutdown (void);
void openmic_ble_status_update (const openmic_ble_status_t *status);
int openmic_ble_take_ap_request(void);
int openmic_ble_take_record_request(void);
/* Fetches a pending wall clock time (Unix seconds, UTC) written by the phone.
 * Returns false when nothing new has been set, so the caller can poll it every
 * loop without doing anything until the phone sends a time. */
bool openmic_ble_time_pending (uint32_t *utc_seconds);

#endif
