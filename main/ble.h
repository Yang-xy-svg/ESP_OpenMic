#ifndef OPENMIC_BLE_H
#define OPENMIC_BLE_H

#include <stdbool.h>

typedef struct
{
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
} openmic_ble_status_t;

void openmic_ble_init (void);
void openmic_ble_status_update (const openmic_ble_status_t *status);
bool openmic_ble_wifi_on_requested (void);
bool openmic_ble_wifi_off_requested (void);
bool openmic_ble_record_start_requested (void);
bool openmic_ble_record_stop_requested (void);

#endif