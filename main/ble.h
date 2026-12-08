#ifndef OPENMIC_BLE_H
#define OPENMIC_BLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct
{
   bool recording;
   bool sd_present;
   bool sd_mounted;
   int battery_mv;
   int sound_db;
   int vad_db;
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
   /* Whether the radio is running at all. An empty IP on its own cannot tell
    * "WiFi deliberately off" from "still connecting", and the phone needs to
    * know which, because only the first one wants a WIFI_ON command. */
   bool wifi_running;
   bool ap_running;
   /* Progress of the open recording, so the phone can show a timer and say
    * which segment is being written instead of just "recording".
    * record_seg is zero when no file is open, which is also what the phone
    * sees between a size-limit rollover and the next file. */
   uint32_t record_seg;
   uint32_t record_bytes;
   uint32_t record_seconds;
   const char *record_file;
} openmic_ble_status_t;

bool openmic_set_vad_db (int db);
void openmic_ble_init (void);
void openmic_ble_status_update (const openmic_ble_status_t *status);
bool openmic_ble_wifi_on_requested (void);
bool openmic_ble_wifi_off_requested (void);
bool openmic_ble_record_start_requested (void);
bool openmic_ble_record_stop_requested (void);
bool openmic_ble_ap_on_requested (void);
bool openmic_ble_ap_off_requested (void);

/* File requests are executed by sd_task, never by the NimBLE host. */
#define OPENMIC_FILE_REQUEST_MAX 87
#define OPENMIC_FILE_RESPONSE_MAX 495
bool openmic_ble_file_request (uint8_t *request, size_t *length);
void openmic_ble_file_response (const uint8_t *response, size_t length);

/* Fetches the WiFi credentials the phone sent, if any. The buffers are only
 * written when the function returns true. */
bool openmic_ble_wifi_credentials (char *ssid, size_t ssid_len, char *pass, size_t pass_len);

/* Fetches a pending wall clock time (Unix seconds, UTC) written by the phone.
 * Returns false when nothing new has been set, so the caller can poll it every
 * loop without doing anything until the phone sends a time. */
bool openmic_ble_time_pending (uint32_t *utc_seconds);

#endif
