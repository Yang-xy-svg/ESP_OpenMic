#include "ble.h"
#include "board_test.h"
#include "driver/usb_serial_jtag.h"
#include "revk.h"

#include "esp_log.h"
#include <stdatomic.h>
#include "esp_timer.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "store/config/ble_store_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void ble_store_config_init (void);

#define OPENMIC_BLE_SVC_UUID      0xFFF0
#define OPENMIC_BLE_CHR_STATUS    0xFFF1
#define OPENMIC_BLE_CHR_FILE   0xFFF5
#define OPENMIC_BLE_CHR_COMMAND   0xFFF3
#define OPENMIC_BLE_CHR_TIME      0xFFF4

#define OPENMIC_BLE_STATUS_MAX    320
#define OPENMIC_BLE_COMMAND_MAX   128
#define OPENMIC_BLE_NAME_MAX      24
/* Legacy advertising packet is 31 bytes: 3 for flags, 4 for the 16-bit UUID
 * and 2 for the name header leave 22 bytes for the name itself. */
#define OPENMIC_BLE_ADV_NAME_MAX  22

/* How long the device advertises quickly before settling into the slow
 * interval. Long enough to cover picking the phone up and opening the app,
 * short enough that leaving it switched on does not cost the fast rate all day.
 */
#define OPENMIC_BLE_FAST_ADV_MS   (180000)
/* A failed start is retried, because nothing else would bring advertising
 * back: with no advertisement there is no connection, and the retry is only
 * otherwise reached from the disconnect and advertise-complete events. */
#define OPENMIC_BLE_RETRY_MS      (1000)
#define OPENMIC_BLE_RETRY_MAX     (5)
/* After the quick retries, keep trying at this interval instead of stopping:
 * a device that has stopped advertising can only be recovered by power cycling
 * it, which is worse than a slow retry that costs almost nothing. */
#define OPENMIC_BLE_RETRY_SLOW_MS (60000)

static const char TAG[] = "OpenMicBLE";

static uint16_t status_handle;
static uint16_t file_handle;
static uint16_t command_handle;
static uint16_t time_handle;
static uint16_t connection = BLE_HS_CONN_HANDLE_NONE;
static uint8_t own_addr_type;
static esp_timer_handle_t adv_timer;
static atomic_bool adv_retry_running;
static atomic_bool ble_stopping;
static bool ble_host_started;
static uint8_t adv_attempts;
/* Which interval the current advertising instance uses, so a retry resumes the
 * same phase instead of dropping a device that had already settled back to
 * fast advertising. */
static bool adv_slow;
static atomic_int ap_request = ATOMIC_VAR_INIT(-1);
int openmic_ble_take_ap_request(void) { return atomic_exchange(&ap_request, -1); }
static atomic_int record_request = ATOMIC_VAR_INIT(-1);

/* The app task consumes the latest phone time in Unix seconds UTC. Zero means
 * there is no pending time, so consuming one update cannot clear a newer one. */
static _Atomic uint32_t time_set_value;

/* Recording transitions bypass the progress throttle. */
static atomic_bool status_subscribed;
static atomic_bool status_sync_requested;
static char selected_file[81];
static uint8_t file_reply[480] = {3};
static size_t reply_length = 1;
static bool notify_pending;
static bool notified_recording;
static int64_t last_notify_us;

static char status_value[OPENMIC_BLE_STATUS_MAX];
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static int battery_filtered;
static int battery_reported;
static char command_value[OPENMIC_BLE_COMMAND_MAX];

static int openmic_ble_gap_event (struct ble_gap_event *event, void *arg);
static int openmic_ble_access (uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg);

static const struct ble_gatt_svc_def openmic_ble_svcs[] = {
   {
      .type = BLE_GATT_SVC_TYPE_PRIMARY,
      .uuid = BLE_UUID16_DECLARE (OPENMIC_BLE_SVC_UUID),
      .characteristics = (struct ble_gatt_chr_def[])
      {
         {
            .uuid = BLE_UUID16_DECLARE (OPENMIC_BLE_CHR_STATUS),
            .access_cb = openmic_ble_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            .val_handle = &status_handle,
         },
         {
            .uuid = BLE_UUID16_DECLARE (OPENMIC_BLE_CHR_FILE),
            .access_cb = openmic_ble_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            .val_handle = &file_handle,
         },
         {
            .uuid = BLE_UUID16_DECLARE (OPENMIC_BLE_CHR_COMMAND),
            .access_cb = openmic_ble_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            .val_handle = &command_handle,
         },
         {
            /* Wall clock, 4 bytes little endian Unix seconds (UTC). Write only:
             * the device never needs to report time back, and status already
             * tells the phone what it needs to know. */
            .uuid = BLE_UUID16_DECLARE (OPENMIC_BLE_CHR_TIME),
            .access_cb = openmic_ble_access,
            .flags = BLE_GATT_CHR_F_WRITE,
            .val_handle = &time_handle,
         },
         {
            0,
         },
      },
   },
   {
      0,
   },
};

/* RevK defaults the hostname to the raw 12 hex digit chip id, which is not
 * something a user can recognise in a phone's Bluetooth list, so give such
 * names a 录音豆 prefix. Custom hostnames are advertised unchanged.
 *
 * The suffix is the last four hex digits of the chip id, which is what tells
 * two recorders apart in a scan list. Keep it: the app matches on the prefix
 * but the user picks by the suffix. */
static void
openmic_ble_device_name (char *out, size_t size)
{
   const char *host = (hostname && *hostname) ? hostname : revk_id;
   size_t length = strlen (host);

   if (length >= 8 && strspn (host, "0123456789abcdefABCDEF") == length)
      snprintf (out, size, "录音豆-%s", host + length - 4);
   else if (length)
      snprintf (out, size, "%s", host);
   else
      snprintf (out, size, "录音豆");
}

static void openmic_ble_advertise (bool slow);

/* Retry a failed advertising start. Runs in the timer task, so the host task is
 * free; the start itself is safe from here, unlike a stop-and-restart, because
 * nothing is advertising when this fires. */
static void
openmic_ble_adv_retry (void *arg)
{
   atomic_store (&adv_retry_running, true);
   if (!atomic_load (&ble_stopping) && connection == BLE_HS_CONN_HANDLE_NONE)
      openmic_ble_advertise (adv_slow);
   atomic_store (&adv_retry_running, false);
}

static void
openmic_ble_advertise (bool slow)
{
   if (atomic_load (&ble_stopping))
      return;
   struct ble_gap_adv_params adv_params = { 0 };
   struct ble_hs_adv_fields fields = { 0 };
   char name[OPENMIC_BLE_NAME_MAX];
   size_t name_len;

   openmic_ble_device_name (name, sizeof (name));
   name_len = strlen (name);
   if (name_len > OPENMIC_BLE_ADV_NAME_MAX)
      name_len = OPENMIC_BLE_ADV_NAME_MAX;
   fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
   fields.name = (uint8_t *) name;
   fields.name_len = name_len;
   fields.name_is_complete = 1;
   fields.uuids16 = (ble_uuid16_t[])
   {
      BLE_UUID16_INIT (OPENMIC_BLE_SVC_UUID)
   };
   fields.num_uuids16 = 1;
   fields.uuids16_is_complete = 1;

   adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
   adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
   /* The interval is fixed for the life of one advertising instance, which is
    * why the phase change is done by starting again rather than by adjusting
    * these in place. Fast while someone is likely to be looking, slow once
    * they are not. */
   adv_params.itvl_min = slow ? BLE_GAP_ADV_ITVL_MS (1000) : BLE_GAP_ADV_ITVL_MS (30);
   adv_params.itvl_max = slow ? BLE_GAP_ADV_ITVL_MS (1200) : BLE_GAP_ADV_ITVL_MS (60);

   int rc = ble_gap_adv_set_fields (&fields);
   if (rc)
   {
      ESP_LOGE (TAG, "advertise fields failed rc=%d", rc);
      return;
   }

   /* A bounded duration is what moves the device to the slow interval: when it
    * expires the stack reports ADV_COMPLETE, and the handler starts again slow.
    * Doing it that way keeps every start and stop inside the host task, rather
    * than stopping and restarting an advertisement from a timer callback while
    * a connection may be arriving. */
   rc = ble_gap_adv_start (own_addr_type, NULL,
                           slow ? BLE_HS_FOREVER : OPENMIC_BLE_FAST_ADV_MS,
                           &adv_params, openmic_ble_gap_event, NULL);
   if (rc == BLE_HS_EALREADY)
      rc = 0;                   /* Already advertising is the wanted state */
   if (rc)
   {
      if (atomic_load (&ble_stopping))
         return;
      ESP_LOGE (TAG, "advertise failed rc=%d", rc);
      /* Without advertising the device can never be found, and no later event
       * will try again: with no advertisement there is no connection, and the
       * start is only otherwise reached from the disconnect and
       * advertise-complete events. So keep trying, backing off rather than
       * giving up, because a device that has stopped advertising is a device
       * the user has to power cycle. */
      if (adv_attempts < 255)
         adv_attempts++;
      uint32_t delay = (adv_attempts <= OPENMIC_BLE_RETRY_MAX) ? OPENMIC_BLE_RETRY_MS
         : OPENMIC_BLE_RETRY_SLOW_MS;
      if (adv_attempts == OPENMIC_BLE_RETRY_MAX + 1)
         ESP_LOGE (TAG, "advertise keeps failing, backing off to %lu ms", (unsigned long) delay);
      ESP_LOGW (TAG, "advertise retry %d in %lu ms", adv_attempts, (unsigned long) delay);
      if (adv_timer)
      {
         esp_timer_stop (adv_timer);
         esp_timer_start_once (adv_timer, (uint64_t) delay * 1000);
      }
      return;
   }
   adv_attempts = 0;
   adv_slow = slow;
   ESP_LOGI (TAG, "advertising name=%s service=0x%04X interval=%s", name,
             OPENMIC_BLE_SVC_UUID, slow ? "slow" : "fast");
}

static int
openmic_ble_gap_event (struct ble_gap_event *event, void *arg)
{
   switch (event->type)
   {
   case BLE_GAP_EVENT_CONNECT:
      if (!event->connect.status)
      {
         connection = event->connect.conn_handle;
         // Negotiate larger link-layer packets for the existing ATT replies.
         int rc = ble_gap_set_data_len(connection, 251, 2120);
         if (rc) ESP_LOGD(TAG, "data length request rc=%d", rc);
         ESP_LOGI (TAG, "connected");
      } else
         connection = BLE_HS_CONN_HANDLE_NONE;
      return 0;

   case BLE_GAP_EVENT_DISCONNECT:
      connection = BLE_HS_CONN_HANDLE_NONE;
      status_subscribed = false;
      selected_file[0] = 0;
      file_reply[0] = 3;
      reply_length = 1;
      ESP_LOGI (TAG, "disconnected rc=%d", event->disconnect.reason);
      /* Fast again: the phone rescans within a second or two of losing the
       * link, so this is exactly when quick advertising helps. */
      openmic_ble_advertise (false);
      return 0;

   case BLE_GAP_EVENT_ADV_COMPLETE:
      /* This fires both on an advertising timeout and when advertising stopped
       * because a phone connected. Only restart it in the first case: leaving
       * it running while connected would let a second phone join, and the code
       * tracks a single connection handle, so the second one would redirect
       * notifications away from the first. It also keeps the radio busy for no
       * reason, which costs power and WiFi airtime. */
      /* Reaching here with nobody connected means the fast window ran out,
       * not that a phone joined, so continue at the slow interval. */
      if (connection == BLE_HS_CONN_HANDLE_NONE)
         openmic_ble_advertise (true);
      return 0;

   case BLE_GAP_EVENT_MTU:
      /* The status JSON is around 90 bytes, so a small MTU would truncate it. */
      ESP_LOGI (TAG, "mtu=%d", event->mtu.value);
      return 0;

   case BLE_GAP_EVENT_SUBSCRIBE:
      if (event->subscribe.attr_handle == status_handle)
      {
         status_subscribed = event->subscribe.cur_notify;
         if (event->subscribe.cur_notify)
            status_sync_requested = true;
      }
      return 0;

   default:
      return 0;
   }
}

static int
openmic_ble_access (uint16_t conn_handle, uint16_t attr_handle,
                    struct ble_gatt_access_ctxt *ctxt, void *arg)
{
   const ble_uuid_t *uuid = ctxt->chr->uuid;
   int rc;

   if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR)
   {
      if (attr_handle == status_handle)
      {
         char snapshot[OPENMIC_BLE_STATUS_MAX];
         portENTER_CRITICAL(&status_lock);
         strcpy(snapshot, status_value);
         portEXIT_CRITICAL(&status_lock);
         rc = os_mbuf_append(ctxt->om, snapshot, strlen(snapshot));
         return rc ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
      }
      if (attr_handle == file_handle)
      {
         uint8_t busy = 2;
         rc = recorder_files_idle() ? os_mbuf_append(ctxt->om, file_reply, reply_length)
                                    : os_mbuf_append(ctxt->om, &busy, 1);
         return rc ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
      }
      if (attr_handle == command_handle)
      {
         rc = os_mbuf_append (ctxt->om, command_value, strlen (command_value));
         return rc ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
      }
   }

   if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && attr_handle == file_handle) {
      uint8_t request[5];
      uint16_t length;
      if (OS_MBUF_PKTLEN(ctxt->om) != sizeof(request) ||
          ble_hs_mbuf_to_flat(ctxt->om, request, sizeof(request), &length))
         return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
      uint32_t arg;
      memcpy(&arg, request + 1, sizeof(arg));
      size_t capacity = ble_att_mtu(conn_handle) - 2;
      if (capacity > sizeof(file_reply)) capacity = sizeof(file_reply);
      reply_length = recorder_file_request(request[0], arg, selected_file, file_reply, capacity);
      return 0;
   }

   if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && attr_handle == command_handle)
   {
      uint16_t length = OS_MBUF_PKTLEN (ctxt->om);
      if (length > sizeof (command_value) - 1)
         return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
      rc = ble_hs_mbuf_to_flat (ctxt->om, command_value,
                                sizeof (command_value) - 1, &length);
      if (rc)
         return BLE_ATT_ERR_UNLIKELY;
      command_value[length] = 0;

      if (!strcmp(command_value, "SD_TEST") || !strcmp(command_value, "SD_RESULT"))
      {
         int start = !strcmp(command_value, "SD_TEST");
         snprintf(command_value, sizeof(command_value), "SD:%s", recorder_sd_test(start));
      } else if (!strcmp(command_value, "MIC_LEVEL"))
      {
         unsigned levels = recorder_mic_levels();
         if (levels == UINT32_MAX) strcpy(command_value, "MIC:NO_SAMPLE");
         else snprintf(command_value, sizeof(command_value), "MIC:%u,%u", levels >> 16, levels & 65535);
      } else if (!strncmp(command_value, "ECHO:", 5))
      {
         /* The existing command characteristic transports text. */
         if (length == 5 || memchr(command_value + 5, 0, length - 5))
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
         /* FFF3 reads return the same printable test payload. */
      } else if (!strncmp(command_value, "USB:", 4))
      {
         if (length != 12 || strspn(command_value + 4, "0123456789abcdefABCDEF") != 8)
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
         bool connected = usb_serial_jtag_is_connected();
         printf("OPENMIC_USB %s\n", command_value + 4);
         fflush(stdout);
         strcpy(command_value, connected ? "USB:HOST" : "USB:NO_HOST");
      } else if (!strcmp(command_value, "AP_ON") || !strcmp(command_value, "AP_OFF"))
      {
         atomic_store(&ap_request, !strcmp(command_value, "AP_ON"));
      } else if (!strcasecmp (command_value, "REC_ON"))
      {
         atomic_store(&record_request, 1);
         strcpy (command_value, "REC_ON");
      } else if (!strcasecmp (command_value, "REC_OFF"))
      {
         atomic_store(&record_request, 0);
         strcpy (command_value, "REC_OFF");
      } else if (!strncasecmp (command_value, "TIME:", 5))
      {
         /* The clock also has a dedicated characteristic, but Android caches
          * the service table per device, so a phone that connected before that
          * characteristic existed never sees it and the clock is never set.
          * Accepting the same value here means the time can always be set
          * through a characteristic every phone already knows about. */
         const char *digits = command_value + 5;
         unsigned long long seconds = strtoull (digits, NULL, 10);
         if (strspn (digits, "0123456789") != (size_t) (length - 5) ||
             seconds < 1577836800u || seconds > UINT32_MAX)
         {
            ESP_LOGW (TAG, "time rejected as implausible");
            command_value[0] = 0;
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
         }
         atomic_store (&time_set_value, (uint32_t) seconds);
         strcpy (command_value, "TIME:OK");
      } else
      {
         /* Answer an unrecognised command with an ATT error instead of
          * reporting success. Otherwise the phone cannot tell "this firmware
          * does not know that command" apart from "the command arrived and was
          * carried out", which makes a mute button impossible to diagnose. */
         ESP_LOGW (TAG, "unknown command, rejected");
         command_value[0] = 0;
         return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
      }
      return 0;
   }

   if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && attr_handle == time_handle)
   {
      /* Four bytes, little endian Unix seconds. Reject anything else rather
       * than guessing: a wrong clock silently renames every later recording. */
      uint16_t length = OS_MBUF_PKTLEN (ctxt->om);
      uint8_t buf[4];
      if (length != sizeof (buf))
         return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
      rc = ble_hs_mbuf_to_flat (ctxt->om, buf, sizeof (buf), &length);
      if (rc)
         return BLE_ATT_ERR_UNLIKELY;
      uint32_t seconds = (uint32_t) buf[0] | ((uint32_t) buf[1] << 8) |
                         ((uint32_t) buf[2] << 16) | ((uint32_t) buf[3] << 24);
      /* Sanity check: anything before 2020 is a clock that was never set, and
       * accepting it would put nonsense in the file names. */
      if (seconds < 1577836800u)
      {
         ESP_LOGW (TAG, "time rejected as implausible");
         return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
      }
      atomic_store (&time_set_value, seconds);
      return 0;
   }

   (void) uuid;
   return BLE_ATT_ERR_UNLIKELY;
}

static void
openmic_ble_gatt_register_cb (struct ble_gatt_register_ctxt *ctxt, void *arg)
{
   if (ctxt->op == BLE_GATT_REGISTER_OP_CHR)
   {
      /* Logged at error level because every OpenMic log is: this line is the
       * only way to tell "the characteristic is missing from the table" apart
       * from "the phone is showing a cached table", which look identical from
       * the app side and need opposite fixes. */
      ESP_LOGE (TAG, "gatt chr 0x%04X handle=%d",
                ble_uuid_u16 (ctxt->chr.chr_def->uuid), ctxt->chr.val_handle);
      if (ble_uuid_cmp (ctxt->chr.chr_def->uuid,
                        BLE_UUID16_DECLARE (OPENMIC_BLE_CHR_STATUS)) == 0)
         status_handle = ctxt->chr.val_handle;
      else if (ble_uuid_cmp (ctxt->chr.chr_def->uuid,
                             BLE_UUID16_DECLARE (OPENMIC_BLE_CHR_FILE)) == 0)
         file_handle = ctxt->chr.val_handle;
      else if (ble_uuid_cmp (ctxt->chr.chr_def->uuid,
                             BLE_UUID16_DECLARE (OPENMIC_BLE_CHR_COMMAND)) == 0)
         command_handle = ctxt->chr.val_handle;
      else if (ble_uuid_cmp (ctxt->chr.chr_def->uuid,
                             BLE_UUID16_DECLARE (OPENMIC_BLE_CHR_TIME)) == 0)
         time_handle = ctxt->chr.val_handle;
   }
}

static void
openmic_ble_sync (void)
{
   int rc = ble_hs_util_ensure_addr (0);
   if (rc)
   {
      ESP_LOGE (TAG, "address ensure failed rc=%d", rc);
      return;
   }
   rc = ble_hs_id_infer_auto (0, &own_addr_type);
   if (rc)
   {
      ESP_LOGE (TAG, "address infer failed rc=%d", rc);
      return;
   }
   ESP_LOGI (TAG, "BLE host synchronized addr_type=%d", own_addr_type);
   openmic_ble_advertise (false);
}

static void
openmic_ble_reset (int reason)
{
   ESP_LOGW (TAG, "reset rc=%d", reason);
}

static void
openmic_ble_host_task (void *param)
{
   nimble_port_run ();
   nimble_port_freertos_deinit ();
}

static void
openmic_ble_refresh (const openmic_ble_status_t *status)
{
   int battery = status->battery_mv;
   /* The ADC reading swings by over a hundred millivolts between samples and
    * comes back as 0 whenever a sample is not finite. Smooth it, then only move
    * the reported value once it is 150 mV away from the last one: otherwise it
    * hovers on a rounding boundary and notifies every second forever. */
   if (battery > 0)
      battery_filtered = battery_filtered ? (battery_filtered * 7 + battery) / 8 : battery;
   if (battery_filtered
       && (abs (battery_filtered - battery_reported) >= 150 || !battery_reported))
      battery_reported = ((battery_filtered + 50) / 100) * 100;
   battery = battery_reported;
   const char *record = status->recording ? "ON" : "OFF";
   const char *sdcard = !status->sd_present ? "NONE" :
                        status->sd_mounted ? "MOUNTED" : "UNMOUNTED";
   /* "UNTESTED" until mic_task() has run its boot self test: a phone that
    * connects early would otherwise read mic_l_ok/mic_r_ok as false and report
    * a microphone fault that does not exist. */
   const char *micl = !status->mic_tested ? "UNTESTED" : status->mic_l_ok ? "OK" : "FAIL";
   const char *micr = !status->mic_tested ? "UNTESTED" : status->mic_r_ok ? "OK" : "FAIL";
   char next[OPENMIC_BLE_STATUS_MAX];

   snprintf (next, sizeof (next),
             "{\"ap\":%d,\"wifi\":\"%s\",\"record\":\"%s\",\"sdcard\":\"%s\",\"battery_mv\":%d,"
             "\"mic_l\":\"%s\",\"mic_r\":\"%s\",\"charging\":%d,\"usb\":%d,"
             "\"record_seg\":%lu,\"record_bytes\":%lu,\"record_sec\":%lu,\"record_file\":\"%s\"}",
             status->ap_running, status->ap_running ? "192.168.4.1" : "", record, sdcard, battery, micl, micr,
             status->charging ? 1 : 0, status->usb_power ? 1 : 0,
             (unsigned long) status->record_seg, (unsigned long) status->record_bytes,
             (unsigned long) status->record_seconds, status->record_file ? status->record_file : "");
   portENTER_CRITICAL(&status_lock);
   bool changed = strcmp(next, status_value) != 0;
   strcpy(status_value, next);
   portEXIT_CRITICAL(&status_lock);
   uint16_t conn = connection;
   if (!status_subscribed || conn == BLE_HS_CONN_HANDLE_NONE)
      return;

   bool sync = atomic_exchange(&status_sync_requested, false);
   if (sync) last_notify_us = 0;
   if (changed || sync) notify_pending = true;
   size_t length = strlen(next);
   uint16_t mtu = ble_att_mtu(conn);
   if (!notify_pending || mtu <= 3 || length > (size_t) (mtu - 3))
      return;

   int64_t now = esp_timer_get_time ();
   if (last_notify_us && notified_recording == status->recording && now - last_notify_us < 1000000)
      return;
   last_notify_us = now;

   struct os_mbuf *om = ble_hs_mbuf_from_flat (next, length);
   int rc = om ? ble_gatts_notify_custom (conn, status_handle, om) : BLE_HS_ENOMEM;
   if (rc)
   {
      ESP_LOGW (TAG, "status notify failed rc=%d len=%d", rc, (int) length);
      return;
   }
   notified_recording = status->recording;
   notify_pending = false;

}

void
openmic_ble_init (void)
{
   /* NimBLE logs every ATT transaction at INFO, which buries the serial console
    * while a phone is connected. */
   esp_log_level_set ("NimBLE", ESP_LOG_WARN);
   ESP_LOGI (TAG, "initializing NimBLE standby service");
   int rc = nimble_port_init ();
   if (rc)
   {
      ESP_LOGE (TAG, "nimble init failed rc=%d", rc);
      return;
   }

   ble_hs_cfg.reset_cb = openmic_ble_reset;
   ble_hs_cfg.sync_cb = openmic_ble_sync;
   ble_hs_cfg.gatts_register_cb = openmic_ble_gatt_register_cb;
   ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

   ble_store_config_init ();
   ble_svc_gap_init ();
   ble_svc_gatt_init ();

   rc = ble_gatts_count_cfg (openmic_ble_svcs);
   if (rc)
   {
      ESP_LOGE (TAG, "gatt count failed rc=%d", rc);
      return;
   }
   rc = ble_gatts_add_svcs (openmic_ble_svcs);
   if (rc)
   {
      ESP_LOGE (TAG, "gatt add failed rc=%d", rc);
      return;
   }

   char name[OPENMIC_BLE_NAME_MAX];
   openmic_ble_device_name (name, sizeof (name));
   ble_svc_gap_device_name_set (name);
   ESP_LOGI (TAG, "device name %s", name);

   strcpy (command_value, "");
   /* The retry timer is created before the host task starts, so a start that
    * fails during the first few milliseconds still has somewhere to go. */
   const esp_timer_create_args_t timer_args = {
      .callback = openmic_ble_adv_retry,
      .name = "ble-adv-retry",
   };
   rc = esp_timer_create (&timer_args, &adv_timer);
   if (rc)
      ESP_LOGE (TAG, "advertise retry timer failed rc=%d", rc);
   nimble_port_freertos_init (openmic_ble_host_task);
   ble_host_started = true;
}

void
openmic_ble_shutdown (void)
{
   atomic_store (&ble_stopping, true);
   if (!ble_host_started)
      return;
   while (atomic_load (&adv_retry_running))
      vTaskDelay (1);
   if (adv_timer)
      esp_timer_stop (adv_timer);

   /* The host stop cancels advertising and terminates active GAP connections
    * before returning, so the phone sees a disconnect while USB still powers
    * the recorder. The stop flag prevents GAP events from advertising again. */
   int rc = nimble_port_stop ();
   if (!rc)
      rc = nimble_port_deinit ();
   if (rc)
      ESP_LOGW (TAG, "BLE shutdown failed rc=%d", rc);
}

void
openmic_ble_status_update (const openmic_ble_status_t *status)
{
   if (!status)
      return;
   openmic_ble_refresh (status);
}

int
openmic_ble_take_record_request(void)
{
   return atomic_exchange(&record_request, -1);
}

bool
openmic_ble_time_pending (uint32_t *utc_seconds)
{
   uint32_t seconds = atomic_exchange (&time_set_value, 0);
   if (!seconds)
      return false;
   if (utc_seconds)
      *utc_seconds = seconds;
   return true;
}

