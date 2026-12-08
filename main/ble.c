/* OpenMic BLE control and idle recording transfer service. */

#include "ble.h"
#include "revk.h"

#include "esp_log.h"
#include "esp_netif.h"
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
#define OPENMIC_BLE_CHR_WIFI_IP   0xFFF2
#define OPENMIC_BLE_CHR_COMMAND   0xFFF3
#define OPENMIC_BLE_CHR_TIME      0xFFF4

/* Status JSON buffer. The document is built with snprintf, which truncates
 * silently, and a truncated document is not parseable JSON at all - so this
 * must stay comfortably above the longest possible status string. Worst case
 * today is about 140 bytes ("UNMOUNTED" plus a full IPv4 address plus both
 * booleans); the MTU is negotiated at 256, so a payload of this size is safe
 * to notify. */
/* Grown from 192 to fit the recording progress fields: the file name alone can
 * be 24 characters, and the three numbers add roughly 70 more. */
#define OPENMIC_BLE_STATUS_MAX    320
#define OPENMIC_BLE_IP_MAX        24
/* Large enough for "WIFI_SET:" plus a 32 byte SSID, a comma and a 63 byte
 * password, which is the longest command this service accepts. The negotiated
 * MTU is 256, so there is room to spare. */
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
static uint16_t wifi_ip_handle;
static uint16_t command_handle;
static uint16_t time_handle;
static uint16_t file_handle;
static portMUX_TYPE file_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t file_request[OPENMIC_FILE_REQUEST_MAX];
static size_t file_request_len;
static uint8_t file_response[OPENMIC_FILE_RESPONSE_MAX] = {6};
static size_t file_response_len = 1;

bool openmic_ble_file_request (uint8_t *request, size_t *length)
{
   portENTER_CRITICAL (&file_lock);
   *length = file_request_len;
   memcpy (request, file_request, *length);
   file_request_len = 0;
   portEXIT_CRITICAL (&file_lock);
   return *length != 0;
}

void openmic_ble_file_response (const uint8_t *response, size_t length)
{
   portENTER_CRITICAL (&file_lock);
   /* Ignore a response to a superseded request or disconnected peer. */
   if (length >= 3 && response[1] == file_response[1] && response[2] == file_response[2]
       && file_response_len == 3 && file_response[0] == 6)
   {
      memcpy (file_response, response, length);
      file_response_len = length;
   }
   portEXIT_CRITICAL (&file_lock);
}
static uint16_t connection = BLE_HS_CONN_HANDLE_NONE;
static uint8_t own_addr_type;
static esp_timer_handle_t adv_timer;
static uint8_t adv_attempts;
/* Which interval the current advertising instance uses, so a retry resumes the
 * same phase instead of dropping a device that had already settled back to
 * fast advertising. */
static bool adv_slow;
static volatile bool wifi_on_requested;
static volatile bool wifi_off_requested;
static volatile bool record_start_requested;
static volatile bool record_stop_requested;
static volatile bool ap_on_requested;
static volatile bool ap_off_requested;
static volatile bool wifi_credentials_pending;
static char pending_ssid[33];
static char pending_pass[64];

/* Wall clock written by the phone, in Unix seconds UTC. Handed over with a flag
 * rather than applied from the GATT callback: settimeofday() belongs on the
 * application side, and the callback runs on the NimBLE host task. */
static volatile bool time_set_requested;
static volatile uint32_t time_set_value;

/* Notifications are only sent once the phone subscribed, and at most once a
 * second: every notify is an ATT transaction on a link that shares the radio
 * with WiFi, so a burst of them stalls the connection. */
static bool status_subscribed;
static bool wifi_ip_subscribed;
static bool notify_pending;
static int64_t last_notify_us;

static char status_value[OPENMIC_BLE_STATUS_MAX];
static int battery_filtered;
static int battery_reported;
static char wifi_ip_value[OPENMIC_BLE_IP_MAX];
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
            .uuid = BLE_UUID16_DECLARE (OPENMIC_BLE_CHR_WIFI_IP),
            .access_cb = openmic_ble_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            .val_handle = &wifi_ip_handle,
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
            .uuid = BLE_UUID16_DECLARE (0xFFF5),
            .access_cb = openmic_ble_access,
            .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            .val_handle = &file_handle,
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
   if (connection != BLE_HS_CONN_HANDLE_NONE)
      return;                   /* Connected meanwhile, nothing to advertise */
   openmic_ble_advertise (adv_slow);
}

static void
openmic_ble_advertise (bool slow)
{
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
         ESP_LOGI (TAG, "connected");
      } else
         connection = BLE_HS_CONN_HANDLE_NONE;
      return 0;

   case BLE_GAP_EVENT_DISCONNECT:
      portENTER_CRITICAL (&file_lock);
      file_request_len = 0;
      file_response_len = 1;
      file_response[0] = 6;
      portEXIT_CRITICAL (&file_lock);
      connection = BLE_HS_CONN_HANDLE_NONE;
      status_subscribed = false;
      wifi_ip_subscribed = false;
      notify_pending = false;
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
         status_subscribed = event->subscribe.cur_notify;
      else if (event->subscribe.attr_handle == wifi_ip_handle)
         wifi_ip_subscribed = event->subscribe.cur_notify;
      ESP_LOGI (TAG, "subscribe handle=%d status=%d ip=%d", event->subscribe.attr_handle,
                status_subscribed, wifi_ip_subscribed);
      /* The phone may subscribe before the next status change, so send what we
       * have now instead of leaving it waiting for one. */
      notify_pending = true;
      last_notify_us = 0;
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

   if (attr_handle == file_handle)
   {
      if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR)
      {
         uint8_t request[OPENMIC_FILE_REQUEST_MAX];
         uint16_t length = OS_MBUF_PKTLEN (ctxt->om);
         if (length < 7 || length > sizeof (request))
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
         if (ble_hs_mbuf_to_flat (ctxt->om, request, sizeof (request), &length))
            return BLE_ATT_ERR_UNLIKELY;
         portENTER_CRITICAL (&file_lock);
         memcpy (file_request, request, length);
         file_request_len = length;
         file_response[0] = 6;  /* sd_task has not processed this request yet */
         file_response[1] = request[1];
         file_response[2] = request[2];
         file_response_len = 3;
         portEXIT_CRITICAL (&file_lock);
         return 0;
      }
      if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR)
      {
         uint8_t response[OPENMIC_FILE_RESPONSE_MAX];
         size_t length;
         portENTER_CRITICAL (&file_lock);
         length = file_response_len;
         memcpy (response, file_response, length);
         portEXIT_CRITICAL (&file_lock);
         return os_mbuf_append (ctxt->om, response, length) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
      }
   }

   if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR)
   {
      if (attr_handle == status_handle)
      {
         rc = os_mbuf_append (ctxt->om, status_value, strlen (status_value));
         return rc ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
      }
      if (attr_handle == wifi_ip_handle)
      {
         rc = os_mbuf_append (ctxt->om, wifi_ip_value, strlen (wifi_ip_value));
         return rc ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
      }
      if (attr_handle == command_handle)
      {
         rc = os_mbuf_append (ctxt->om, command_value, strlen (command_value));
         return rc ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
      }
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

      if (!strcasecmp (command_value, "WIFI_ON"))
      {
         wifi_on_requested = true;
         strcpy (command_value, "WIFI_ON");
      } else if (!strcasecmp (command_value, "WIFI_OFF"))
      {
         wifi_off_requested = true;
         strcpy (command_value, "WIFI_OFF");
      } else if (!strncmp (command_value, "VAD_DB:", 7))
      {
         char *end;
         long level = strtol (command_value + 7, &end, 10);
         if (*end || level < 30 || level > 100)
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
         if (!openmic_set_vad_db (level))
            return BLE_ATT_ERR_UNLIKELY;
      } else if (!strcasecmp (command_value, "REC_ON"))
      {
         record_start_requested = true;
         strcpy (command_value, "REC_ON");
      } else if (!strcasecmp (command_value, "REC_OFF"))
      {
         record_stop_requested = true;
         strcpy (command_value, "REC_OFF");
      } else if (!strncasecmp (command_value, "TIME:", 5))
      {
         /* The clock also has a dedicated characteristic, but Android caches
          * the service table per device, so a phone that connected before that
          * characteristic existed never sees it and the clock is never set.
          * Accepting the same value here means the time can always be set
          * through a characteristic every phone already knows about.
          * "TIME:" plus ten digits is 15 characters, which is exactly what the
          * 16 byte buffer holds. */
         uint32_t seconds = (uint32_t) strtoul (command_value + 5, NULL, 10);
         if (seconds < 1577836800u)
         {
            ESP_LOGW (TAG, "time rejected as implausible");
            command_value[0] = 0;
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
         }
         time_set_value = seconds;
         time_set_requested = true;
         strcpy (command_value, "TIME:OK");
      } else if (!strcasecmp (command_value, "AP_ON"))
      {
         ap_on_requested = true;
         strcpy (command_value, "AP_ON");
      } else if (!strcasecmp (command_value, "AP_OFF"))
      {
         ap_off_requested = true;
         strcpy (command_value, "AP_OFF");
      } else if (!strncasecmp (command_value, "WIFI_SET:", 9))
      {
         /* "WIFI_SET:<ssid>,<password>". Carrying the credentials over BLE is
          * what makes it possible to keep the radio off by default: without it
          * a device that never joins a network could never be told which one
          * to join.
          *
          * An empty password is allowed on purpose: open networks exist, and
          * the comma is the only separator, so it also covers "WIFI_SET:ssid,". */
         char *ssid = command_value + 9;
         char *comma = strchr (ssid, ',');
         /* Measure each field on its own before splitting the string: doing
          * strlen(ssid) first counts the SSID, the comma and the password
          * together, so a legal 12 character name with a 20 character password
          * was rejected as too long. */
         if (!comma || comma == ssid)
         {
            ESP_LOGW (TAG, "WIFI_SET rejected: missing name or separator");
            command_value[0] = 0;
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
         }
         size_t ssid_len = (size_t) (comma - ssid);
         size_t pass_len = strlen (comma + 1);
         if (ssid_len > 32 || pass_len > 63)
         {
            ESP_LOGW (TAG, "WIFI_SET rejected: name %u, password %u", (unsigned) ssid_len,
                      (unsigned) pass_len);
            command_value[0] = 0;
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
         }
         *comma = 0;
         strncpy (pending_ssid, ssid, sizeof (pending_ssid) - 1);
         pending_ssid[sizeof (pending_ssid) - 1] = 0;
         strncpy (pending_pass, comma + 1, sizeof (pending_pass) - 1);
         pending_pass[sizeof (pending_pass) - 1] = 0;
         wifi_credentials_pending = true;
         strcpy (command_value, "WIFI_SET:OK");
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
      time_set_value = seconds;
      time_set_requested = true;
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
                             BLE_UUID16_DECLARE (OPENMIC_BLE_CHR_WIFI_IP)) == 0)
         wifi_ip_handle = ctxt->chr.val_handle;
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
   char ip[OPENMIC_BLE_IP_MAX] = "";

   esp_netif_t *netif = status->ap_running ? ap_netif : sta_netif;
   if (netif && status->wifi_running)
   {
      esp_netif_ip_info_t info;
      if (!esp_netif_get_ip_info (netif, &info) && info.ip.addr)
         esp_ip4addr_ntoa (&info.ip, ip, sizeof (ip));
   }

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
   /* Three distinct states, because an empty IP alone cannot distinguish "the
    * radio is off" from "the radio is up but has no address yet", and only the
    * first one means the phone should send WIFI_ON. */
   const char *wifi_state = !status->wifi_running ? "OFF" : ip[0] ? "ON" : "CONNECTING";

   char old_status[OPENMIC_BLE_STATUS_MAX];
   char old_ip[OPENMIC_BLE_IP_MAX];
   strcpy (old_status, status_value);
   strcpy (old_ip, wifi_ip_value);

   snprintf (status_value, sizeof (status_value),
             "{\"record\":\"%s\",\"sdcard\":\"%s\",\"wifi\":\"%s\",\"battery_mv\":%d,"
             "\"mic_l\":\"%s\",\"mic_r\":\"%s\",\"charging\":%d,\"usb\":%d,\"wifi_state\":\"%s\","
             "\"sound_db\":%d,\"vad_db\":%d,\"ap\":%d,\"record_seg\":%lu,\"record_bytes\":%lu,\"record_sec\":%lu,\"record_file\":\"%s\"}",
             record, sdcard, ip, battery, micl, micr,
             status->charging ? 1 : 0, status->usb_power ? 1 : 0, wifi_state,
             status->sound_db, status->vad_db, status->ap_running, (unsigned long) status->record_seg, (unsigned long) status->record_bytes,
             (unsigned long) status->record_seconds, status->record_file ? status->record_file : "");
   strncpy (wifi_ip_value, ip, sizeof (wifi_ip_value) - 1);
   wifi_ip_value[sizeof (wifi_ip_value) - 1] = 0;

   if (strcmp (old_status, status_value) || strcmp (old_ip, wifi_ip_value))
      notify_pending = true;
   if (!notify_pending || connection == BLE_HS_CONN_HANDLE_NONE)
      return;

   int64_t now = esp_timer_get_time ();
   if (now - last_notify_us < 1000000)
      return;                   // Coalesce, retried on the next 100 ms poll
   last_notify_us = now;
   notify_pending = false;

   if (status_subscribed)
   {
      struct os_mbuf *om = ble_hs_mbuf_from_flat (status_value, strlen (status_value));
      int rc = om ? ble_gatts_notify_custom (connection, status_handle, om) : BLE_HS_ENOMEM;
      if (rc)
         ESP_LOGW (TAG, "status notify failed rc=%d len=%d", rc, (int) strlen (status_value));
   }
   if (wifi_ip_subscribed)
   {
      struct os_mbuf *om = ble_hs_mbuf_from_flat (wifi_ip_value, strlen (wifi_ip_value));
      int rc = om ? ble_gatts_notify_custom (connection, wifi_ip_handle, om) : BLE_HS_ENOMEM;
      if (rc)
         ESP_LOGW (TAG, "ip notify failed rc=%d len=%d", rc, (int) strlen (wifi_ip_value));
   }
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
}

void
openmic_ble_status_update (const openmic_ble_status_t *status)
{
   if (!status)
      return;
   openmic_ble_refresh (status);
}

bool
openmic_ble_wifi_on_requested (void)
{
   bool requested = wifi_on_requested;
   wifi_on_requested = false;
   return requested;
}

bool
openmic_ble_wifi_off_requested (void)
{
   bool requested = wifi_off_requested;
   wifi_off_requested = false;
   return requested;
}

bool
openmic_ble_record_start_requested (void)
{
   bool requested = record_start_requested;
   record_start_requested = false;
   return requested;
}

bool
openmic_ble_record_stop_requested (void)
{
   bool requested = record_stop_requested;
   record_stop_requested = false;
   return requested;
}

bool
openmic_ble_time_pending (uint32_t *utc_seconds)
{
   if (!time_set_requested)
      return false;
   if (utc_seconds)
      *utc_seconds = time_set_value;
   time_set_requested = false;
   return true;
}

bool
openmic_ble_ap_on_requested (void)
{
   bool requested = ap_on_requested;
   ap_on_requested = false;
   return requested;
}

bool
openmic_ble_ap_off_requested (void)
{
   bool requested = ap_off_requested;
   ap_off_requested = false;
   return requested;
}

bool
openmic_ble_wifi_credentials (char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
   if (!wifi_credentials_pending)
      return false;
   if (ssid && ssid_len)
   {
      strncpy (ssid, pending_ssid, ssid_len - 1);
      ssid[ssid_len - 1] = 0;
   }
   if (pass && pass_len)
   {
      strncpy (pass, pending_pass, pass_len - 1);
      pass[pass_len - 1] = 0;
   }
   wifi_credentials_pending = false;
   return true;
}
