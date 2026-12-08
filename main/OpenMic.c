/* OpenMic app */
/* Copyright ©2024 Adrian Kennard, Andrews & Arnold Ltd.See LICENCE file for details .GPL 3.0 */

static const char TAG[] = "OpenMic";

#include "revk.h"
#include "esp_sleep.h"
#include <stdatomic.h>
#include "nvs.h"
#include "vad/esp_vad.h"

// Set to 0 to restore wireless features and indicators.
#define OPENMIC_ENDURANCE_TEST 1
#include "esp_task_wdt.h"
#include <netdb.h>
#include <driver/gpio.h>
#include <sys/time.h>
#include <driver/uart.h>
#include <driver/i2c.h>
#include <driver/i2s_std.h>
#include <driver/i2s_pdm.h>
#include <driver/rtc_io.h>
#include <driver/sdmmc_host.h>
#include <sdmmc_cmd.h>
#include "hal/adc_types.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_http_client.h"
#include <esp_http_server.h>
#include "esp_crt_bundle.h"
#include "tinyusb.h"
#include "tusb_msc_storage.h"
#include "fft.h"
#include "math.h"
#include "esp_vfs_fat.h"
#include <dirent.h>
#include <sys/dirent.h>
#include <sys/stat.h>
#include <sip.h>
#include <halib.h>
#include <ir.h>
#include "ble.h"

float voltage = NAN;
#define ADC_SCALE       (3)     // Resistor ratio
#define ADC_ATTEN       ADC_ATTEN_DB_6
#define	BAT_EMPTY	3100    // mV
#define	BAT_FULL	4100    // mV

/* Whether the radio is up. Mirrors the calls this file makes to
 * revk_enable_wifi()/revk_disable_wifi(), and is reported to the phone so it
 * can tell "WiFi off" from "WiFi still connecting". Recording turns the radio
 * off temporarily without changing the saved preference in wifi.start. */
static bool wifi_running;
static bool transfer_ap_running;
static bool transfer_ap_selected;
static bool wifi_credentials_changed;

/* NULL means unchanged, an empty string means changed; only a non-empty
 * string is an error. Keep failed writes from looking like a successful save. */
static bool
openmic_store_settings (jo_t j)
{
   if (!j)
      return false;
   const char *error = revk_setting (j);
   jo_free (&j);
   if (error && *error)
   {
      ESP_LOGE (TAG, "Cannot save WiFi settings: %s", error);
      return false;
   }
   return true;
}

/* Recording progress, published to the phone.
 *
 * The file name, segment number and byte count all live in sd_task(), which
 * cannot be asked directly, so they are mirrored here and read when the status
 * document is built. Without them the phone can only say "recording" and has no
 * way to show how long or which segment, and a segment that rolls over on the
 * size limit would look like the recording had restarted. */
static volatile uint32_t rec_seg;       /* Segment number of the open file */
static volatile uint32_t rec_bytes;     /* Data bytes written to it so far */
static volatile uint32_t rec_since;     /* uptime() when it opened */
static char rec_name[64];               /* Base name, for display */

typedef int16_t audio_t;
#define	audio_max	32767

struct
{
   char c;
   const char *m;
} morse[] = {
   {'A', ".-"},
   {'B', "-..."},
   {'C', "-.-."},
   {'D', "-.."},
   {'E', "."},
   {'F', "..-."},
   {'G', "--."},
   {'H', "...."},
   {'I', ".."},
   {'J', ".---"},
   {'K', "-.-"},
   {'L', ".-.."},
   {'M', "--"},
   {'N', "-."},
   {'O', "---"},
   {'P', ".--."},
   {'Q', "--.-"},
   {'R', ".-."},
   {'S', "..."},
   {'T', "-"},
   {'U', "..-"},
   {'V', "...-"},
   {'W', ".--"},
   {'X', "-..-"},
   {'Y', "-.--"},
   {'Z', "--.-"},
   {'1', ".----"},
   {'2', "..---"},
   {'3', "...--"},
   {'4', "....-"},
   {'5', "....."},
   {'6', "-...."},
   {'7', "--..."},
   {'8', "---.."},
   {'9', "----."},
   {'0', "-----"},
   {'.', ".-.-.-"},
   {',', "--..--"},
   {'?', "..--.."},
   {'\'', ".---."},
   {'/', "-..-."},
   {'(', "-.--."},
   {')', "-.--.-"},
   {'&', ".-..."},
   {':', "---..."},
   {';', "-.-.-."},
   {'=', "-...-"},
   {'+', ".-.-."},
   {'-', "-....-"},
   {'+', "..--.-"},
   {'"', ".-..-."},
   {'$', "...-..-"},
   {'@', ".--.-."},
};

void sip_callback (sip_state_t state, uint8_t len, const uint8_t * data);
void sip_debug (uint8_t rx, struct sockaddr_storage *addr, const char *message);

// TODO international characters

char *morsemessage = NULL;      // Malloc'd
char *tones = NULL;             // Malloc'd

typedef enum
{
   MIC_IDLE,
   MIC_TEST,
   MIC_LISTEN,
   MIC_SIP,
   MIC_RECORD,
} mic_mode_t;
mic_mode_t mic_mode = MIC_TEST;

typedef enum
{
   SPK_IDLE,
   SPK_SIP,
   SPK_TONE,
   SPK_WAV,
} spk_mode_t;
spk_mode_t spk_mode = 0;

sip_state_t sip_mode = 0;

sdmmc_card_t *card = NULL;
sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT ();
sdmmc_host_t host = SDMMC_HOST_DEFAULT ();

led_strip_t led_status = NULL;
led_strip_t led_lr = NULL;
led_strip_t led_sd = NULL;

struct
{
   uint8_t die:1;               // Shutting down
   uint8_t status:1;            // Send status
   uint8_t doformat:1;          // SD format
   uint8_t micokl:1;            // Mic L is OK
   uint8_t micokr:1;            // Mic R is OK
   uint8_t mictested:1;         // Mic self test has run (results are valid)
   uint8_t micon:1;             // Sounds required
   uint8_t miconha:1;           // Sounds required (started by HA so keep WiFi on)
   uint8_t micstarted:1;        // record started on power
   uint8_t sharedi2s:1;         // I2S shared for Mic and Spk
   uint8_t ha:1;                // Send HA config
   uint8_t overrun:1;           // Record overrun
   uint8_t vbus:1;              // VBUS connected
   uint8_t usbmsc:1;            // USB MSC active
   uint8_t sdpresent:1;         // SD present
   uint8_t sdmount:1;           // SD mounted locally (USB unmounts it)
   uint8_t charging:1;          // Is charging
   uint8_t batfull:1;           // Battery full
   uint8_t press:4;             // Button press count
} b = { 0 };

#ifdef	CONFIG_TINYUSB_MSC_MOUNT_PATH
const char sd_dir[] = CONFIG_TINYUSB_MSC_MOUNT_PATH;
#else
const char sd_dir[] = "/sd";
#endif
char sdrgb = 0;                 // Colour for SD card
const char *cardstatus = NULL;  // Status of SD card
uint64_t sdsize = 0,            // SD card data
   sdfree = 0;
FILE *volatile sdfile = NULL;
static atomic_int sound_db = -1;
static atomic_int vad_db = 55;

bool
openmic_set_vad_db (int db)
{
   nvs_handle_t nvs;
   if (db < 30 || db > 100 || nvs_open ("sound", NVS_READWRITE, &nvs) != ESP_OK)
      return false;
   esp_err_t err = nvs_set_u8 (nvs, "vad_db", db);
   if (!err)
      err = nvs_commit (nvs);
   nvs_close (nvs);
   if (!err)
      atomic_store (&vad_db, db);
   return err == ESP_OK;
}

// ICS-43434: a 94 dB SPL, 1 kHz tone is -26 dBFS in both active modes.
static int
ics43434_db_spl (const uint8_t *pcm, unsigned samples, unsigned channels, unsigned bytes, unsigned rate)
{
   const int sensitivity = -26;
   bool supported_rate = (rate >= 6250 && rate <= 18750) || (rate >= 23000 && rate <= 51600);
   if (!supported_rate || !samples || (bytes != 3 && bytes != 4))
      return -1;
   double strongest = 0;
   for (unsigned c = 0; c < channels; c++)
   {
      int64_t sum = 0, squares = 0;
      for (unsigned i = 0; i < samples; i++)
      {
         const uint8_t *v = pcm + (i * channels + c) * bytes + bytes - 3;
         int32_t x = (int8_t) v[2] * 65536 + v[1] * 256 + v[0];
         sum += x;
         squares += (int64_t) x * x;
      }
      double mean = (double) sum / samples;
      double variance = (double) squares / samples - mean * mean;
      if (variance > strongest)
         strongest = variance;
   }
   if (strongest <= 0)
      return 0;
   return (int) fmax (0, round (94 - sensitivity + 10 * log10 (strongest / 35184372088832.0)));
}

static atomic_bool poweroff_pending;
static atomic_bool sd_ready_to_poweroff;

i2s_chan_handle_t mic_handle = { 0 };

#define	MICMS		100
#if defined(CONFIG_ESP32_SPIRAM_SUPPORT) || defined(CONFIG_ESP32S3_SPIRAM_SUPPORT)
#define	MICQUEUE	32
#else
#define	MICQUEUE	4
#endif
uint8_t micchannels = 0;        // Channels (1 or 2)
uint8_t micbytes = 0;           // Bytes per channel (2, 3, or 4)
uint32_t micsamples = 0;        // Samples per collection
uint32_t micfreq = 0;           // Actual sample rate
uint8_t *micaudio[MICQUEUE] = { 0 };

#define	SPKMS		100
i2s_chan_handle_t spk_handle = { 0 };

uint8_t spkchannels = 0;        // Channels (1 or 2)
uint8_t spkbytes = 0;           // Bytes per channel (2, 3, or 4)
uint32_t spksamples = 0;        // Samples per collection
uint32_t spkfreq = 0;           // Actual sample rate

volatile uint8_t sdin = 0,
   sdout = 0;
volatile uint32_t idle = 0;

static httpd_handle_t webserver = NULL;

const char *
app_callback (int client, const char *prefix, const char *target, const char *suffix, jo_t j)
{
   if (client || !prefix || target || strcmp (prefix, topiccommand) || !suffix)
      return NULL;              // Not for us or not a command from main MQTTS
   if (!strcasecmp (suffix, "morse"))
   {
      if (morsemessage)
         return "Wait";
      if (jo_here (j) != JO_STRING)
         return "JSON string";
      // TODO allow object with custom WPM, and so on
      morsemessage = jo_strdup (j);
      return NULL;
   }
   if (!strcasecmp (suffix, "dtmf") || !strcasecmp (suffix, "tone"))
   {
      if (tones)
         return "Wait";
      if (jo_here (j) != JO_STRING)
         return "JSON string";
      // TODO allow object with custom timings, and so on
      tones = jo_strdup (j);
      return NULL;
   }
   if (!strcasecmp (suffix, "format"))
   {
      b.doformat = 1;
      return NULL;
   }
   if (suffix && ((haenable && (!strcmp (suffix, "connect") || !strcmp (suffix, "status"))) || !strcmp (suffix, "setting")))
   {
      b.ha = 1;
      return NULL;
   }
   if (!strcasecmp (suffix, "record"))
   {
      if (jo_strcmp (j, "ON"))
      {
         if (!b.sdmount)
            return "Not mounted";
         b.miconha = 1;
         b.micstarted = 0;
         b.micon = 1;
         b.status = 1;
      } else
      {
         b.miconha = 0;
         b.micon = 0;
         b.status = 1;
      }
      return NULL;
   }
   if (!strcasecmp (suffix, "restart"))
   {
      sip_dereg ();
      return NULL;
   }
   return NULL;
}

#ifdef CONFIG_REVK_HALIB
void
send_ha_config (void)
{
   b.ha = 0;
   ha_config_switch ("record", .name = "Record", .cmd = "/record", .stat = "", .field = "record", .icon = "mdi:microphone", .delete = !haenable);
}
#endif

void
revk_state_extra (jo_t j)
{
   if (vbus.set)
      jo_bool (j, "power", b.vbus);
   if (chg.set)
   {
      jo_bool (j, "charging", b.charging);
      jo_bool (j, "charged", b.batfull);
   }
   if (sdcmd.set)
   {
      if (sdcd.set)
         jo_bool (j, "sdcard", b.sdpresent);
      if (b.sdpresent)
         jo_bool (j, "sdmount", b.sdmount);
   }
   jo_bool (j, "usbmsc", b.usbmsc);
   if (micws.set)
      jo_string (j, "record", b.micon ? "ON" : "OFF");
   if (isfinite (voltage))
      jo_litf (j, "V", "%.3f", voltage / 1000);
   if (cardstatus)
      jo_string (j, "card", cardstatus);
}

void
revk_web_extra (httpd_req_t *req, int page)
{
   if (micws.set)
   {
      revk_web_setting (req, NULL, "micgain");
      revk_web_setting (req, NULL, "micstereo");
      if (!micstereo)
         revk_web_setting (req, NULL, "micright");
   }
   if (sdcmd.set)
   {
      if (micws.set && led_lr)
         revk_web_setting (req, NULL, "micbeep");
      revk_web_setting (req, NULL, "micstart");
      revk_web_setting (req, NULL, "sdsynctime");
      revk_web_setting (req, NULL, "sdrectime");
      revk_web_setting (req, NULL, "sddelete");
      revk_web_setting (req, NULL, "sdupload");
      revk_web_setting (req, NULL, "sdusb");
      revk_web_setting (req, NULL, "haenable");
      revk_web_setting (req, NULL, "wifilock");
      revk_web_setting (req, NULL, "wifirecord");
   }
   if (vbus.set)
   {
      revk_web_setting (req, NULL, "wifiusb");
      if (autooff)
         revk_web_setting (req, NULL, "autousb");
   }
   revk_web_setting (req, NULL, "autooff");
   if (micws.set || spklrc.set)
   {
      revk_web_setting (req, NULL, "siphost");
      revk_web_setting (req, NULL, "sipuser");
      revk_web_setting (req, NULL, "sippass");
      revk_web_setting (req, NULL, "sipoutgoing");
   }
   if (spklrc.set)
   {
      revk_web_setting (req, NULL, "morsestart");
   }
}

static void
register_uri (const httpd_uri_t *uri_struct)
{
   esp_err_t res = httpd_register_uri_handler (webserver, uri_struct);
   if (res != ESP_OK)
   {
      ESP_LOGE (TAG, "Failed to register %s, error code %d", uri_struct->uri, res);
   }
}

static void
register_post_uri (const char *uri, esp_err_t (*handler) (httpd_req_t *r))
{
   httpd_uri_t uri_struct = {
      .uri = uri,
      .method = HTTP_POST,
      .handler = handler,
   };
   register_uri (&uri_struct);
}

static void
register_get_uri (const char *uri, esp_err_t (*handler) (httpd_req_t *r))
{
   httpd_uri_t uri_struct = {
      .uri = uri,
      .method = HTTP_GET,
      .handler = handler,
   };
   register_uri (&uri_struct);
}

/* Send phones to the front page when they probe for connectivity.
 *
 * A phone that joins the setup hotspot asks for a known address and decides
 * from the reply whether the network needs a sign-in page. Answering 404 tells
 * it "nothing to do here", so the hotspot looks broken: the user joins it and
 * no page is ever offered. A redirect is what makes the notification appear.
 *
 * Only the probe URLs are redirected; a genuinely missing file still gets a
 * 404, so download errors stay honest. Android appends a UUID to the probe, so
 * the match is on the prefix. */
static esp_err_t
web_not_found (httpd_req_t *req, httpd_err_code_t error)
{
   (void) error;
   static const char *const probes[] = {
      "/generate_204", "/gen_204", "/hotspot-detect", "/connecttest",
      "/ncsi.txt", "/success.txt", "/library/test/success", "/redirect",
   };
   for (int i = 0; i < sizeof (probes) / sizeof (*probes); i++)
      if (!strncmp (req->uri, probes[i], strlen (probes[i])))
      {
         httpd_resp_set_status (req, "302 Found");
         httpd_resp_set_hdr (req, "Location", "/");
         httpd_resp_set_hdr (req, "Cache-Control", "no-store");
         return httpd_resp_send (req, NULL, 0);
      }
   httpd_resp_send_404 (req);
   return ESP_OK;
}


// Recording file names are NNNN-YYYYMMDDTHHMMSS.WAV (or NNNN-.WAV), so allow only safe characters
static int
wav_name_ok (const char *name)
{
   if (!name || !isdigit ((unsigned char) *name))
      return 0;
   const char *p = name;
   while (isdigit ((unsigned char) *p))
      p++;
   if (*p != '-')
      return 0;
   size_t l = strlen (name);
   if (l < 6 || l > 80 || strcasecmp (name + l - 4, ".wav"))
      return 0;
   for (p = name; *p; p++)
      if (!isalnum ((unsigned char) *p) && *p != '.' && *p != '-' && *p != '_')
         return 0;
   return 1;
}

static void
web_size (char *buf, size_t len, long long size)
{
   if (size >= 1024 * 1024)
      snprintf (buf, len, "%.1f MB", size / 1048576.0);
   else if (size >= 1024)
      snprintf (buf, len, "%.1f kB", size / 1024.0);
   else
      snprintf (buf, len, "%lld B", size);
}

/* One bounded read per sd_task iteration. No file is kept open between packets,
 * so recording always takes priority and partial files are never exported. */
static void
ble_file_poll (void)
{
   uint8_t req[OPENMIC_FILE_REQUEST_MAX], out[OPENMIC_FILE_RESPONSE_MAX] = {0};
   size_t length;
   if (!openmic_ble_file_request (req, &length))
      return;
   out[1] = req[1];
   out[2] = req[2];
   size_t count = 0;
   uint32_t offset = (uint32_t) req[3] | ((uint32_t) req[4] << 8) |
      ((uint32_t) req[5] << 16) | ((uint32_t) req[6] << 24);
   uint32_t total = 0;
   char name[81] = {0}, path[sizeof (sd_dir) + 82];
   memcpy (name, req + 7, length - 7);
   if (b.micon || mic_mode == MIC_RECORD || sdfile || rec_seg)
      out[0] = 2;
   else if (!b.sdmount || !b.sdpresent)
      out[0] = 3;
   else if (memchr (req + 7, 0, length - 7) || (name[0] && !wav_name_ok (name)))
      out[0] = 5;
   else if (req[0] == 1)
   {
      /* Lexical cursor instead of directory index: stable after reconnects and
       * bounded memory even with a large SD card. A new scan starts at "". */
      DIR *dir = opendir (sd_dir);
      char next[81] = {0};
      struct dirent *entry;
      if (!dir)
         out[0] = 4;
      else
      {
         while ((entry = readdir (dir)))
            if (wav_name_ok (entry->d_name) && strcmp (entry->d_name, name) > 0
                && (!next[0] || strcmp (entry->d_name, next) < 0))
               strcpy (next, entry->d_name);
         closedir (dir);
         if (!next[0])
            out[0] = 1;
         else
         {
            snprintf (path, sizeof (path), "%s/%s", sd_dir, next);
            struct stat st;
            if (stat (path, &st) || !S_ISREG (st.st_mode) || st.st_size < 44 || st.st_size > UINT32_MAX)
               out[0] = 4;
            else
            {
               total = st.st_size;
               count = strlen (next);
               memcpy (out + 15, next, count);
            }
         }
      }
   }
   else if (req[0] == 2 && wav_name_ok (name))
   {
      snprintf (path, sizeof (path), "%s/%s", sd_dir, name);
      FILE *file = fopen (path, "rb");
      struct stat st;
      if (!file)
         out[0] = 4;
      else
      {
         if (fstat (fileno (file), &st) || st.st_size < 44 || st.st_size > UINT32_MAX || offset > st.st_size)
            out[0] = 5;
         else
         {
            total = st.st_size;
            size_t wanted = total - offset;
            if (wanted > sizeof (out) - 15) wanted = sizeof (out) - 15;
            if (fseek (file, offset, SEEK_SET)) out[0] = 4;
            else
            {
               count = fread (out + 15, 1, wanted, file);
               if (count != wanted || ferror (file)) out[0] = 4;
            }
         }
         fclose (file);
      }
   }
   else out[0] = 5;
   uint32_t crc = UINT32_MAX;
   for (size_t i = 0; i < count; i++)
   {
      crc ^= out[15 + i];
      for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0);
   }
   crc = ~crc;
   for (int i = 0; i < 4; i++)
   {
      out[3 + i] = offset >> (i * 8);
      out[7 + i] = total >> (i * 8);
      out[11 + i] = crc >> (i * 8);
   }
   if (!out[0]) idle = 0;
   openmic_ble_file_response (out, 15 + count);
}

typedef struct
{
   char *name;
   long num;
   long long size;
} wav_t;

static int
wav_sort (const void *a, const void *b)
{                               // Newest (highest number) first
   const wav_t *x = a,
      *y = b;
   return (x->num < y->num) - (x->num > y->num);
}

static esp_err_t
web_files (httpd_req_t *req)
{                               // List WAV files on SD card
   idle = 0;
   revk_web_head (req, "Recordings");
   revk_web_send (req, "<h1>Recordings</h1>");
   if (!b.sdmount)
   {
      revk_web_send (req, "<p>No SD card mounted.</p>");
      return revk_web_foot (req, 1, 0, NULL);
   }
   wav_t *files = NULL;
   int count = 0,
      max = 0;
   DIR *dir = opendir (sd_dir);
   if (dir)
   {
      struct dirent *entry;
      while ((entry = readdir (dir)))
         if (entry->d_type == DT_REG && wav_name_ok (entry->d_name))
         {
            if (count == max)
            {
               max = max ? max * 2 : 16;
               wav_t *new = realloc (files, max * sizeof (*files));
               if (!new)
                  break;
               files = new;
            }
            char *filename = NULL;
            asprintf (&filename, "%s/%s", sd_dir, entry->d_name);
            struct stat s = { 0 };
            int ok = filename && !stat (filename, &s);
            free (filename);
            if (!ok)
               continue;
            files[count].name = strdup (entry->d_name);
            if (!files[count].name)
               continue;
            files[count].num = atoi (entry->d_name);
            files[count].size = s.st_size;
            count++;
         }
      closedir (dir);
   }
   if (count)
      qsort (files, count, sizeof (*files), wav_sort);
   long long total = 0;
   for (int i = 0; i < count; i++)
      total += files[i].size;
   char totalbuf[32];
   web_size (totalbuf, sizeof (totalbuf), total);
   revk_web_send (req, "<p>%d file%s, %s</p>", count, count == 1 ? "" : "s", totalbuf);
   if (count)
   {
      revk_web_send (req, "<table><tr><th align=left>File</th><th align=right>Size</th></tr>");
      for (int i = 0; i < count; i++)
      {
         char sizebuf[32];
         web_size (sizebuf, sizeof (sizebuf), files[i].size);
         revk_web_send (req, "<tr><td><a href=\"/files/download?name=%s\">%s</a></td><td align=right>%s</td></tr>",
                        files[i].name, files[i].name, sizebuf);
      }
      revk_web_send (req, "</table>");
   } else
      revk_web_send (req, "<p>No recordings yet.</p>");
   for (int i = 0; i < count; i++)
      free (files[i].name);
   free (files);
   return revk_web_foot (req, 1, 0, NULL);
}

static esp_err_t
web_file_download (httpd_req_t *req)
{                               // Download one WAV file
   idle = 0;
   char name[128] = "";
   jo_t j = revk_web_query (req);
   if (j)
   {
      if (jo_find (j, "name") == JO_STRING)
      {
         char *n = jo_strdup (j);
         if (n)
         {
            snprintf (name, sizeof (name), "%s", n);
            free (n);
         }
      }
      jo_free (&j);
   }
   if (!wav_name_ok (name))
      return httpd_resp_send_err (req, HTTPD_400_BAD_REQUEST, "Bad filename");
   if (!b.sdmount)
   {
      httpd_resp_set_status (req, "503 Service Unavailable");
      return httpd_resp_sendstr (req, "SD card not mounted");
   }
   if (mic_mode == MIC_RECORD || sdfile)
   {                            // Avoid reading a file being written
      httpd_resp_set_status (req, "503 Service Unavailable");
      return httpd_resp_sendstr (req, "Recording - try again when stopped");
   }
   char *filename = NULL;
   asprintf (&filename, "%s/%s", sd_dir, name);
   FILE *i = filename ? fopen (filename, "rb") : NULL;
   if (!i)
   {
      free (filename);
      return httpd_resp_send_err (req, HTTPD_404_NOT_FOUND, "No such file");
   }
   struct stat s = { 0 };
   if (fstat (fileno (i), &s))
      s.st_size = 0;
#define	WEB_BLOCK	4096
   char *buf = mallocspi (WEB_BLOCK);
   if (!buf)
   {
      fclose (i);
      free (filename);
      return httpd_resp_send_err (req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
   }
   httpd_resp_set_type (req, "audio/wav");
   char cd[sizeof (name) + 32];
   snprintf (cd, sizeof (cd), "attachment; filename=\"%s\"", name);
   httpd_resp_set_hdr (req, "Content-Disposition", cd);
   httpd_resp_set_hdr (req, "Cache-Control", "no-store");
   ESP_LOGE (TAG, "Download %s %lld bytes", name, (long long) s.st_size);
   esp_err_t e = ESP_OK;
   size_t len;
   while ((len = fread (buf, 1, WEB_BLOCK, i)) > 0)
   {
      if ((e = httpd_resp_send_chunk (req, buf, len)) != ESP_OK)
         break;
      idle = 0;
   }
   if (e == ESP_OK)
      httpd_resp_send_chunk (req, NULL, 0);     // End of chunked response
   free (buf);
   fclose (i);
   free (filename);
   return e;
}


static esp_err_t
web_root (httpd_req_t *req)
{
   idle = 0;
   if (revk_link_down ())
      return revk_web_settings (req);   // Direct to web set up
   revk_web_head (req, "OpenMic");
   revk_web_send (req, "<h1>%s</h1>", *hostname ? hostname : revk_app);

   if (sdcmd.set)
      revk_web_send (req, "<form action=/files method=get><input type=submit value=\"Recordings (WAV)\"></form>");

   const char *er = NULL;
   jo_t j = revk_web_query (req);
   if (j)
   {
      if (jo_find (j, "tone") || jo_find (j, "dtmf") || jo_find (j, "oa"))
      {
         if (tones)
            er = "Wait until finished";
         else
            tones = jo_strdup (j);
      }
      if (jo_find (j, "morse") || jo_find (j, "ud"))
      {
         if (morsemessage)
            er = "Wait until finished";
         else
            morsemessage = jo_strdup (j);
      }
      jo_free (&j);
   }
   if (spklrc.set)
      revk_web_send (req,
                     "<form method=post><table><tr><td>Morse</td><td><input autofocus name=morse size=80></td></tr><tr><td>DTMF</td><td><input name=tone></td></tr></table><input type=submit value=Send></form>");
   if (er)
      revk_web_send (req, "<p>%s</p>", er);
   if (wifilock && b.sdpresent)
      revk_web_send (req, "<hr><p>For security reasons, settings are disabled whilst the SD card is inserted</p>");
   if (b.overrun)
      revk_web_send (req, "<p>Recording overrun - use faster SD card</p>");
   return revk_web_foot (req, 0, 1, NULL);
}

SemaphoreHandle_t sd_mutex = NULL;

void usb_off (void);
void usb_on (void);

void
sd_mount (void)
{
   if (b.sdmount || card)
      return;
   esp_vfs_fat_sdmmc_mount_config_t mount_config = {
      .format_if_mount_failed = 1,
      .max_files = 2,
      .allocation_unit_size = 16 * 1024,
      .disk_status_check_enable = 1,
   };
   esp_err_t e = esp_vfs_fat_sdmmc_mount (sd_dir, &host, &slot, &mount_config, &card);
   if (e != ESP_OK)
   {
      ESP_LOGE (TAG, "SD Mount failed");
      jo_t j = jo_object_alloc ();
      if (e == ESP_FAIL)
         jo_string (j, "error", cardstatus = "Failed to mount");
      else
         jo_string (j, "error", cardstatus = "Failed to initialise");
      jo_int (j, "code", e);
      revk_error ("SD", &j);
      return;
   }
   sdrgb = 'G';                 // Writing to card (typically gets overridden)
   if (b.doformat)
   {
      if ((e = esp_vfs_fat_sdcard_format (sd_dir, card)))
      {
         ESP_LOGE (TAG, "SD format failed");
         jo_t j = jo_object_alloc ();
         jo_string (j, "error", cardstatus = "Failed to format");
         jo_int (j, "code", e);
         revk_error ("SD", &j);
         return;
      }
      ESP_LOGE (TAG, "SD formatted");
   }
   sdrgb = 'R';                 // Oddly this call can hang forever!
   esp_vfs_fat_info (sd_dir, &sdsize, &sdfree);
   jo_t j = jo_object_alloc ();
   jo_string (j, "action", cardstatus = (b.doformat ? "Formatted" : "Mounted"));
   jo_int (j, "size", sdsize);
   jo_int (j, "free", sdfree);
   revk_info ("SD", &j);
   sdrgb = 'Y';                 // ready
   b.doformat = 0;
   b.sdmount = 1;
   b.status = 1;
}

void
sd_unmount (void)
{
   if (!b.sdmount)
      return;
   jo_t j = jo_object_alloc ();
   jo_string (j, "action", cardstatus = "Unmounted");
   revk_info ("SD", &j);
   esp_vfs_fat_sdcard_unmount (sd_dir, card);
   card = NULL;
   sdmmc_host_deinit ();
   b.sdmount = 0;
   b.status = 1;
}

void
usb_mount (tinyusb_msc_event_t *event)
{
   b.sdmount = (event->mount_changed_data.is_mounted ? 1 : 0);
   cardstatus = (b.sdmount ? "USB release" : "USB active");
   if (!b.sdmount && b.micstarted)
   {
      b.micon = 0;
      b.status = 1;
      sdrgb = 'B';
   }
   b.status = 1;
}

void
usb_on (void)
{                               // Enable USB Mass Storage
   if (!sdusb || b.usbmsc)
      return;
   // The Recorder board uses its Type-C connection for power and the
   // USB Serial/JTAG log while recording.  Never replace that connection
   // with a mass-storage device while VBUS is present.
   if (vbus.set && revk_gpio_get (vbus))
   {
      ESP_LOGI (TAG, "USB storage disabled while Type-C power is connected");
      return;
   }
   if (card)
   {                            // Switch to USB based mount
      sd_unmount ();
      card = malloc (sizeof (*card));
      sdmmc_host_init ();
      sdmmc_host_init_slot (SDMMC_HOST_SLOT_1, &slot);
      sdmmc_card_init (&host, card);
   }
   tinyusb_config_t init = { 0 };
   if (vbus.set)
   {
      init.self_powered = true;
      init.vbus_monitor_io = vbus.num;
   }
   tinyusb_driver_install (&init);
   const tinyusb_msc_sdmmc_config_t config_sdmmc = {
      .card = card,
      .callback_mount_changed = usb_mount,
      .mount_config = {
                       .format_if_mount_failed = 1,
                       .max_files = 2,
                       .allocation_unit_size = 16 * 1024,
                       .disk_status_check_enable = 1,
                       },
   };
   tinyusb_msc_storage_init_sdmmc (&config_sdmmc);
   tinyusb_msc_storage_mount (NULL);
   b.usbmsc = 1;
   jo_t j = jo_object_alloc ();
   jo_string (j, "action", cardstatus = "Enable");
   revk_info ("USB", &j);
   b.status = 1;
}

void
usb_off (void)
{                               // Disable USB Mass Storage
   if (!sdusb || !b.usbmsc)
      return;
   b.usbmsc = 0;
   tinyusb_msc_storage_deinit ();
   tinyusb_driver_uninstall ();
   jo_t j = jo_object_alloc ();
   jo_string (j, "action", cardstatus = "Disable");
   revk_info ("USB", &j);
   b.status = 1;
}

void
sd_task (void *arg)
{
   uint32_t writebytes = 0;     // Bytes of actual data written
   uint32_t filesize = 0;       // End of file writebytes
   uint32_t filesync = 0;       // Sync next writebytes
   uint64_t writetime = 0;      // Total us writing
   char *filename = NULL;
   while (!b.die)
   {
      sdrgb = (sdfile ? 'G' : !b.sdpresent ? 'K' : b.sdmount ? 'Y' : 'B');
      if (mic_mode == MIC_RECORD && !sdfile)
      {                         // Start file
         filesize = sdrectime * micfreq * micchannels * micbytes;
         filesync = sdsynctime * micfreq * micchannels * micbytes;
         int fileno = 0;
         char *oldest = NULL;
         DIR *dir = opendir (sd_dir);
         if (dir)
         {
            struct dirent *entry;
            while ((entry = readdir (dir)))
               if (entry->d_type == DT_REG)
               {
                  if (!isdigit ((int) *(unsigned char *) (entry->d_name)))
                     continue;
                  const char *e = strrchr (entry->d_name, '.');
                  if (!e || (strcasecmp (e, ".wav") && !strcasecmp (e, ".bad")))
                     continue;
                  int n = atoi (entry->d_name);
                  if (n > fileno)
                     fileno = n;
                  if (!oldest || atoi (entry->d_name) < atoi (oldest))
                  {
                     free (oldest);
                     oldest = strdup (entry->d_name);
                  }
               }
            if (sddelete && oldest)
            {                   // Do we need to delete oldest
               esp_vfs_fat_info (sd_dir, &sdsize, &sdfree);
               if (sdfree < filesize + 44 + 4096)
               {
                  asprintf (&filename, "%s/%s", sd_dir, oldest);
                  ESP_LOGE (TAG, "Purge %s", filename);
                  unlink (filename);
                  free (oldest);
                  free (filename);
                  filename = NULL;
               }
            }
            closedir (dir);
         }
         fileno++;
         time_t now = time (0);
         struct tm t;
         localtime_r (&now, &t);
         if (t.tm_year >= 100)
            asprintf (&filename, "%s/%04d-%04d%02d%02dT%02d%02d%02d.WAV", sd_dir, fileno, t.tm_year + 1900, t.tm_mon + 1,
                      t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
         else
            asprintf (&filename, "%s/%04d-.WAV", sd_dir, fileno);
         /* asprintf leaves the pointer untouched when it runs out of memory, so
          * the name is checked before use: passing NULL to fopen is undefined
          * and would take the whole device down over a failed allocation. */
         if (!filename)
         {
            ESP_LOGE (TAG, "no memory for the recording name, retrying");
            usleep (1000000);
            continue;
         }
         FILE *o = fopen (filename, "w+");
         if (!o)
            ESP_LOGE (TAG, "Failed to open file %s", filename);
         else
         {
            ESP_LOGE (TAG, "Recording opened %s sync %lu max %lu", filename, filesync, filesize);
            struct
            {
               char filetypeblocid[4];
               uint32_t filesize;
               char fileformatid[4];
               char formatblocid[4];
               uint32_t blocsize;
               uint16_t audioformat;
               uint16_t nbrchannels;
               uint32_t frequency;
               uint32_t bytepersec;
               uint16_t byteperbloc;
               uint16_t bitspersample;
               char datablocid[4];
               uint32_t datasize;
            } riff = {
               "RIFF",          // Master
               36,              // Length zero
               "WAVE",
               "fmt ",          // Chunk
               16,
               1,               // PCM
               micchannels,
               micfreq,
               micfreq * micchannels * micbytes,
               micchannels * micbytes,
               micbytes * 8,    // bits
               "data",          // Data block
               0,               // Length zero
            };
            fwrite (&riff, sizeof (riff), 1, o);
            sdfile = o;
            writetime = 0;
            writebytes = 0;
            /* Publish the new segment: its number, start time and an empty byte count, so
             * the phone's timer restarts with the file rather than continuing
             * across a size-limit rollover. rec_seg goes last, because it is what
             * the reader treats as "there is a file": seeing it set while
             * rec_since still held the previous segment's start would report a
             * duration measured from the wrong moment. */
            rec_since = uptime ();
            rec_bytes = 0;
            const char *base = strrchr (filename, '/');
            snprintf (rec_name, sizeof (rec_name), "%s", base ? base + 1 : filename);
            rec_seg = fileno;
         }
      }
      if (sdfile && (mic_mode != MIC_RECORD || writebytes >= filesize || writebytes >= filesync))
      {                         // End file
         // Rewind and set size
         fclose (sdfile);
         sdfile = fopen (filename, "r+");
         if (!sdfile)
            ESP_LOGE (TAG, "Error %s", filename);
         else
         {
            uint32_t len = writebytes;  // Data len
            fseek (sdfile, 40, SEEK_SET);
            fwrite (&len, 4, 1, sdfile);
            len += 36;
            fseek (sdfile, 4, SEEK_SET);
            fwrite (&len, 4, 1, sdfile);
            if (mic_mode == MIC_RECORD && writebytes < filesize)
            {                   // Just a sync
               fseek (sdfile, 0, SEEK_END);
               ESP_LOGE (TAG, "Sync %s at %lu", filename, writebytes);
               filesync += sdsynctime * micfreq * micchannels * micbytes;
            } else
            {                   // File close
               ESP_LOGE (TAG, "Recording closed %s at %lu", filename, writebytes);
               fclose (sdfile);
               sdfile = NULL;
               /* Nothing is open any more: report zero so the phone stops
                * showing a timer between segments. */
               rec_seg = 0;
               rec_bytes = 0;
               *rec_name = 0;
               if (writetime)
               {
                  ESP_LOGE (TAG, "SD access %dbit: %lu bytes %llums (%llukB/sec) %s", slot.width, writebytes,
                            writetime / 1000ULL, writebytes * 1000ULL / writetime, filename);
                  jo_t j = jo_object_alloc ();
                  jo_string (j, "action", "Written");
                  jo_string (j, "filename", filename);
                  jo_int (j, "bytes", writebytes);
                  jo_int (j, "ms", writetime / 1000ULL);
                  if (b.overrun)
                     jo_bool (j, "overrun", 1);
                  revk_info ("SD", &j);
               }
               if (b.overrun)
               {                // Name
                  char *new = strdup (filename);
                  char *dot = strstr (new, ".WAV");
                  if (dot)
                  {
                     strcpy (dot, ".BAD");
                     rename (filename, new);
                  }
                  free (new);
               }
               free (filename);
               filename = NULL;
            }
         }
      }
      if (sdfile && sdin != sdout)
      {                         // Write data
         while (sdin != sdout)
         {
            uint64_t a = esp_timer_get_time ();
            fwrite (micaudio[sdout], micsamples * micchannels * micbytes, 1, sdfile);
            writetime += esp_timer_get_time () - a;
            writebytes += micsamples * micchannels * micbytes;
            rec_bytes = writebytes;
            sdout = (sdout + 1) % MICQUEUE;
         }
      }
      if (atomic_load (&poweroff_pending))
      {
         if (mic_mode != MIC_RECORD && !sdfile)
            atomic_store (&sd_ready_to_poweroff, true);
      } else
         ble_file_poll ();
      usleep (10000);
   }
   vTaskDelete (NULL);
}

static void
ir_callback (uint8_t coding, uint16_t lead0, uint16_t lead1, uint8_t len, uint8_t *data)
{                               // Handle generic IR https://www.amazon.co.uk/dp/B07DJ58XGC
   //ESP_LOGE (TAG, "IR CB %d %d %d %d", coding, lead0, lead1, len);
   static uint8_t key = 0;
   static uint8_t count = 0;
   if (coding == IR_PDC && len == 32 && lead0 > 8500 && lead0 < 9500 && lead1 > 4000 && lead1 < 5000 && (data[0] ^ data[1]) == 0xFF
       && (data[2] ^ data[3]) == 0xFF && !data[0])
   {                            // Key
      key = data[2];
      //ESP_LOGE (TAG, "Key %02X", key);
      count = 0;
   }
   if (coding == IR_ZERO && len == 1 && lead0 > 8500 && lead0 < 9500 && lead1 > 1500 && lead1 < 2500 && key)
   {                            // Continue - ignore for now
      if (count < 255)
         count++;
      if (count == 5)
      {                         // hold
         jo_t j = jo_create_alloc ();
         jo_stringf (j, NULL, "%02X", key);
         revk_info ("irhold", &j);
      }
   }
   if (coding == IR_IDLE)
   {
      jo_t j = jo_create_alloc ();
      jo_stringf (j, NULL, "%02X", key);
      if (count < 5)
         revk_info ("irpress", &j);
      else
         revk_info ("irrelease", &j);
      key = 0;
   }
}

long long uploaded = 0,
   uploadtotal = 0;

void
do_upload (void)
{
   DIR *dir = opendir (sd_dir);
   struct dirent *entry;
   char *filename = NULL;
   struct stat s = { 0 };
   int files = 0;
   if (!dir)
      return;
   uploadtotal = 0;
   while ((entry = readdir (dir)))
      if (entry->d_type == DT_REG)
      {
         if (!isdigit ((int) *(unsigned char *) (entry->d_name)))
            continue;
         const char *e = strrchr (entry->d_name, '.');
         if (!e || strcasecmp (e, ".wav"))
            continue;
         for (e = entry->d_name; *e && isdigit ((int) *(unsigned char *) e); e++);
         if (*e != '-')
            continue;
         asprintf (&filename, "%s/%s", sd_dir, entry->d_name);
         if (!stat (filename, &s) && s.st_size)
         {
            uploadtotal += s.st_size;
            files++;
         }
         free (filename);
      }
   closedir (dir);
   ESP_LOGE (TAG, "Upload %d file%s, %lld bytes", files, files == 1 ? "" : "s", uploadtotal);

   while (1)
   {
      dir = opendir (sd_dir);
      if (!dir)
         break;
      char *oldest = NULL;
      while ((entry = readdir (dir)))
         if (entry->d_type == DT_REG)
         {
            if (!isdigit ((int) *(unsigned char *) (entry->d_name)))
               continue;
            const char *e = strrchr (entry->d_name, '.');
            if (!e || strcasecmp (e, ".wav"))
               continue;
            for (e = entry->d_name; *e && isdigit ((int) *(unsigned char *) e); e++);
            if (*e != '-')
               continue;
            if (!oldest || atoi (entry->d_name) < atoi (oldest))
            {
               free (oldest);
               oldest = strdup (entry->d_name);
            }
         }
      if (oldest)
      {
         asprintf (&filename, "%s/%s", sd_dir, oldest);
         free (oldest);
      }
      closedir (dir);
      if (!oldest)
         break;
      if (stat (filename, &s))
      {
         free (filename);
         break;
      }
      if (!s.st_size)
      {
         ESP_LOGE (TAG, "Empty file %s", filename);
         unlink (filename);
         free (filename);
         continue;
      }
      int response = 0;
      FILE *i = fopen (filename, "r");
      if (!i)
      {
         ESP_LOGE (TAG, "Cannot open %s", filename);
         free (filename);
         break;
      }
      ESP_LOGE (TAG, "Upload %s, %lu bytes", filename, s.st_size);
      char *u;
      asprintf (&u, "%s?%s-%s", sdupload, hostname, filename + sizeof (sd_dir));
      for (char *p = u + strlen (sdupload) + 1; *p; p++)
         if (!is_alnum (*p) && *p != '.')
            *p = '-';
      esp_http_client_config_t config = {
         .url = u,
         .crt_bundle_attach = esp_crt_bundle_attach,
         .method = HTTP_METHOD_POST,
      };
#define	BLOCK	2048
      uint8_t lastpercent = 255;
      char *buf = mallocspi (BLOCK);
      if (buf)
      {
         esp_http_client_handle_t client = esp_http_client_init (&config);
         if (client)
         {
            esp_http_client_set_header (client, "Content-Type", "audio/wav");
            if (!esp_http_client_open (client, s.st_size))
            {
               int len;
               uint32_t total = 0;
               uint64_t t = 0;
               while (1)
               {
                  uint64_t a = esp_timer_get_time ();
                  len = fread (buf, 1, BLOCK, i);
                  t += esp_timer_get_time () - a;
                  if (len <= 0)
                     break;
                  total += len;
                  uploaded += len;
                  esp_http_client_write (client, buf, len);
                  uint8_t percent = uploaded * 100 / uploadtotal;
                  if (percent != lastpercent)
                  {
                     lastpercent = percent;
                     ESP_LOGE (TAG, "Upload %d%%", percent);
                     int l = (int) (100 - percent) * rgbleds * 256 / 100;
                     if (l < 64)
                        l = 64;
                     for (int i = 0; i < rgbleds; i++)
                     {
                        revk_led (led_status, i, l < 256 ? l : 255, revk_rgb (i & 1 ? 'O' : 'B'));
                        if (l < 256)
                           l = 0;
                        else
                           l -= 256;
                     }
                     led_send ();
                  }
               }
               esp_http_client_fetch_headers (client);
               esp_http_client_flush_response (client, &len);
               response = esp_http_client_get_status_code (client);
               esp_http_client_close (client);
               if (t)
                  ESP_LOGE (TAG, "Sent %lu bytes, SD access: %llums (%llukB/sec) %s", total, t / 1000ULL,
                            total * 1000ULL / t, filename);
            }
            esp_http_client_cleanup (client);
         }
      }
      free (u);
      free (buf);
#undef	BLOCK
      if (response / 100 == 2)
      {
         char *new = strdup (filename);
         for (char *e = new; *e; e++)
            if (*e == '-')
            {
               *e = '_';
               break;
            }
         if (rename (filename, new))
         {
            free (filename);
            free (new);
            break;
         }
         ESP_LOGI (TAG, "Rename %s %s", filename, new);
         free (new);
      }
      fclose (i);
      free (filename);
      if (response / 100 != 2)
         break;
   }
}

/* Each capture block covers MICMS. Downmix and average into 10 ms, 8 kHz
 * frames for ESP-SR's WebRTC VAD without changing the WAV format. */
static unsigned
speech_frames_in_block (vad_handle_t vad, const uint8_t *pcm)
{
   int16_t frame[80];
   unsigned speech_frames = 0;
   const unsigned count = 8 * MICMS;
   for (unsigned n = 0; n < count; n++)
   {
      unsigned first = n * micsamples / count;
      unsigned end = (n + 1) * micsamples / count;
      if (end == first)
         end++;
      int32_t sum = 0;
      for (unsigned i = first; i < end; i++)
         for (unsigned c = 0; c < micchannels; c++)
         {
            const uint8_t *sample = pcm + (i * micchannels + c) * micbytes + micbytes - 2;
            sum += (int16_t) (sample[0] | ((uint16_t) sample[1] << 8));
         }
      frame[n % 80] = sum / (int32_t) ((end - first) * micchannels);
      if (n % 80 == 79 && vad_process_with_trigger (vad, frame) == VAD_SPEECH)
         speech_frames++;
   }
   return speech_frames;
}

void
mic_task (void *arg)
{
   void led (char c, uint8_t beep)
   {
      if (beep)
         c = 'R';
      static uint8_t tick = 0;
      if (++tick == 10)
         tick = 0;
      if (led_sd)
         revk_led (led_sd, 0, 255, revk_rgb (sdrgb));
      if (led_lr)
      {
         revk_led (led_lr, 0, 255, !b.micokl ? revk_rgb ('R') : micchannels == 0 || micchannels == 2
                   || !micright ? revk_rgb (c) : 0);
         revk_led (led_lr, 1, 255, !b.micokr ? revk_rgb ('R') : micchannels == 0 || micchannels == 2
                   || micright ? revk_rgb (c) : 0);
         led_send ();
      }
      if (led_status)
      {
         if (b.press >= 5)
         {
            for (int i = 0; i < rgbleds; i++)
               revk_led (led_status, i, 255, revk_rgb ((i + 1) * 10 > (b.press - 4) * rgbleds ? 'Y' : 'K'));
         } else if (beep)
         {
            for (int i = 0; i < rgbleds; i++)
               revk_led (led_status, i, 255, revk_rgb ((i <= (uint32_t) rgbleds * beep * MICMS / 1000) ? 'R' : 'K'));
         } else if (rgbleds < 3)
         {                      // Simple status - old boards
            char c = 'K';
            if (mic_mode == MIC_RECORD)
               c = (dark ? 'K' : rgbdim ? 'b' : 'B');
            else if (mic_mode == MIC_SIP)
               c = (sip_mode == SIP_IC || sip_mode == SIP_OG) ? 'G' : 'R';
            if (b.charging && tick < 5)
               c = tolower (c); // Charging so blink
            revk_led (led_status, 0, 255, revk_blinker ());
            for (int i = 1; i < rgbleds; i++)
               revk_led (led_status, i, 255, revk_rgb (c));
         } else
         {                      // Battery level or status, new boards
            if (mic_mode || b.micon)
               for (int i = 0; i < rgbleds; i++)
                  revk_led (led_status, i, 255, 0);     // Off while recording
            else
            {
               uint32_t l = 0;
               if (isfinite (voltage))
                  l = (voltage - BAT_EMPTY) * rgbleds * 256 / (BAT_FULL - BAT_EMPTY);
               else if (b.vbus || b.charging)
                  l = 256;
               if (b.charging && tick <= 5)
                  l = l * tick / 5;
               if (b.batfull)
                  l = 256 * rgbleds;
               else if (!b.charging && b.vbus)
                  l = 0;
               for (int i = 0; i < rgbleds; i++)
               {
                  revk_led (led_status, i, l < 256 ? l : 255, revk_rgb (b.vbus ? rgbdim ? 'g' : 'G' : rgbdim ? 'b' : 'B'));
                  if (l < 256)
                     l = 0;
                  else
                     l -= 256;
               }
            }
         }
         led_send ();
      }
   }
   jo_t e (esp_err_t err, const char *msg)
   {                            // Error
      jo_t j = jo_object_alloc ();
      if (msg)
         jo_string (j, "message", msg);
      if (err)
         jo_string (j, "error", esp_err_to_name (err));
      if (micdata.set)
         jo_int (j, "data", micdata.num);
      if (micclock.set)
         jo_int (j, "clock", micclock.num);
      return j;
   }
   vad_handle_t vad = vad_create_with_param (VAD_MODE_3, 8000, 10, 30, 10);
   if (!vad)
      ESP_LOGE (TAG, "VAD unavailable; manual recording remains available");
   bool wait_for_quiet = false;
   while (!b.die)
   {                            // Loop here as we restart for SIP on/off
      if (atomic_load (&poweroff_pending))
      {
         usleep (10000);
         continue;
      }
      mic_mode_t mode = mic_mode;
      if (!mode)
      {
         if (sip_mode > SIP_REGISTERED)
            mode = MIC_SIP;
         else if (b.micon && b.sdpresent)
            mode = MIC_RECORD;
         else if (vad && !sdfile && !rec_seg)
            mode = MIC_LISTEN;
      }
      if (!mode)
      {
         led (sdrgb, 0);
         usleep (100000);
         continue;
      }
      mic_mode = mode;
      ESP_LOGE (TAG, "Mic mode %d", mode);
      revk_disable_upgrade ();
      esp_err_t err;
      i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG (I2S_NUM_AUTO, I2S_ROLE_MASTER);
      if (b.sharedi2s)
         err = i2s_new_channel (&chan_cfg, &spk_handle, &mic_handle);   // Shared
      else
         err = i2s_new_channel (&chan_cfg, NULL, &mic_handle);
      uint8_t beep = 1;
      if (micbeep)
         beep = 1000 / MICMS + 1;
      uint8_t gain = micgain;
      uint8_t rawbytes = (micws.set ? gain ? 4 : 3 : 2);        // No WS means PDM (16 bit) - override if changing gain
      if (mode == MIC_SIP)
      {
         micfreq = SIP_RATE;
         micchannels = 1;
         micbytes = 2;
         micsamples = SIP_BYTES;
         beep = 0;
      } else if (mode == MIC_RECORD || mode == MIC_LISTEN)
      {
         micfreq = micrate;
         micchannels = (micstereo ? 2 : 1);
         micbytes = (micws.set && !gain ? 3 : 2);
         micsamples = micfreq * MICMS / 1000;
         if (!OPENMIC_ENDURANCE_TEST && wifirecord && !b.miconha && !transfer_ap_running)
         {
            /* Suspend the radio for the duration of the recording without
             * touching wifi.start, so it can be restored afterwards only if
             * the user actually wanted it on. */
            revk_disable_wifi ();
            wifi_running = 0;
         }
      } else if (mode == MIC_TEST)
      {                         // Test if mics work
         micfreq = micws.set ? 44100 : 8000;
         micchannels = 2;
         micbytes = 2;
         rawbytes = 4;
         gain = 10;             // Fixed levels for testing
         micsamples = 512;
      }
      bool automatic = false;
      unsigned quiet_ms = 0;
      unsigned speech_blocks = 0;
      unsigned history_blocks = 0;
      if (mode == MIC_LISTEN)
      {
         beep = 0;
         vad_reset_trigger (vad);
      }
      if (!gain)
         gain = 1;
      if (micbeep && mode != MIC_LISTEN)
      {
         led ('G', 0);          // Allow clean LED start
         usleep (500000);
      }
      b.overrun = 0;
      sdin = sdout = 0;
      for (int i = 0; i < MICQUEUE; i++)
         micaudio[i] = mallocspi (micchannels * micbytes * micsamples);
      uint8_t *raw = NULL;
      if (micbytes != rawbytes)
         raw = mallocspi (micchannels * rawbytes * micsamples);
      if (micws.set)
      {                         // 24 bit Philips format
         ESP_LOGE (TAG, "Mic init CLK %d DAT %d WS %d", micclock.num, micdata.num, micws.num);
         i2s_std_config_t cfg = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG (micfreq),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG ((rawbytes == 4 ? I2S_DATA_BIT_WIDTH_32BIT :        //
                                                              rawbytes == 3 ? I2S_DATA_BIT_WIDTH_24BIT :        //
                                                              I2S_DATA_BIT_WIDTH_16BIT),
                                                             (micchannels == 2 ? I2S_SLOT_MODE_STEREO : I2S_SLOT_MODE_MONO)),
            .gpio_cfg = {
                         .mclk = I2S_GPIO_UNUSED,
                         .bclk = micclock.num,
                         .ws = micws.num,
                         .dout = I2S_GPIO_UNUSED,
                         .din = micdata.num,
                         .invert_flags = {
                                          .mclk_inv = false,
                                          .bclk_inv = micclock.invert,
                                          .ws_inv = micws.invert,
                                          },
                         },
         };
         if (b.sharedi2s)
            cfg.gpio_cfg.dout = spkdata.num;    // Shared
         cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;
         cfg.slot_cfg.ws_width = 32;
         cfg.slot_cfg.slot_mask = (micchannels == 2 ? I2S_STD_SLOT_BOTH : micright ? I2S_STD_SLOT_RIGHT : I2S_STD_SLOT_LEFT);
         if (rawbytes == 3)
            cfg.clk_cfg.mclk_multiple = 384;
         if (!err)
            err = i2s_channel_init_std_mode (mic_handle, &cfg);
      } else
      {                         // PDM 16 bit
         ESP_LOGE (TAG, "Mic init PDM CLK %d DAT %d", micclock.num, micdata.num);
         i2s_pdm_rx_config_t cfg = {
            .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG (micfreq),
            .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG (I2S_DATA_BIT_WIDTH_16BIT,
                                                        (micchannels == 2 ? I2S_SLOT_MODE_STEREO : I2S_SLOT_MODE_MONO)),
            .gpio_cfg = {
                         .clk = micclock.num,
                         .din = micdata.num,
                         .invert_flags = {
                                          .clk_inv = micclock.invert}
                         }
         };
         cfg.slot_cfg.slot_mask = (micchannels == 2 ? I2S_PDM_SLOT_BOTH : micright ? I2S_PDM_SLOT_RIGHT : I2S_PDM_SLOT_LEFT);
         if (!err)
            err = i2s_channel_init_pdm_rx_mode (mic_handle, &cfg);
      }
      gpio_pulldown_en (micdata.num);
      if (!err)
         err = i2s_channel_enable (mic_handle);
      if (err)
      {
         ESP_LOGE (TAG, "Mic I2S failed");
         jo_t j = e (err, "Failed init I2S");
         revk_error ("i2s", &j);
         vTaskDelete (NULL);
         return;
      }
      uint8_t phase = 0;
      ESP_LOGE (TAG, "Mic started mode %d, %ld*%d*%d bits at %ldHz - mapped to %d*%d bits", mode, micsamples,
                micchannels, rawbytes * 8, micfreq, micchannels, micbytes * 8);
      if (!beep)
         led ('C', 0);
      while (!b.die && mic_mode)
      {
         if (beep)
            led (dark ? 'K' : rgbdim ? 'l' : 'G', --beep);
         size_t n = 0;
         i2s_channel_read (mic_handle, raw ? : micaudio[sdin], micchannels * rawbytes * micsamples, &n, MICMS * 2);
         if (atomic_load (&poweroff_pending))
         {
            b.micon = 0;
            while (mode == MIC_RECORD && sdfile && b.sdmount && sdin != sdout)
               usleep (1000);
            mic_mode = MIC_IDLE;
            break;
         }
         if (n < micchannels * rawbytes * micsamples)
            continue;
         if (mode == MIC_RECORD || mode == MIC_LISTEN)
            atomic_store (&sound_db, micws.set ? ics43434_db_spl (raw ? raw : micaudio[sdin], micsamples,
                                                              micchannels, rawbytes, micfreq) : -1);
         if (raw)
         {                      // Process to 16 bits
            if (rawbytes != 4 || micbytes != 2)
            {
               ESP_LOGE (TAG, "Not coded %d->%d", rawbytes, micbytes);
               continue;
            }
            int32_t *i = (void *) raw;
            int16_t *o = (void *) micaudio[sdin];
            int s = micchannels * micsamples;
            while (s--)
            {
               int32_t v = ((*i++) / 256 * gain) / 256;
               if (v > 32767)
                  v = 32767;
               else if (v < -32768)
                  v = -32768;
               *o++ = v;
            }
         }
         if (mode == MIC_LISTEN || automatic)
         {
            if (!b.sdpresent || !b.sdmount)
            {
               speech_blocks = history_blocks = 0;
               if (automatic)
               {
                  b.micon = 0;
                  mic_mode = MIC_IDLE;
               }
               continue;
            }
            int level = atomic_load (&sound_db);
            bool check_voice = automatic || !micws.set || level >= atomic_load (&vad_db);
            unsigned frames = check_voice ? speech_frames_in_block (vad, micaudio[sdin]) : 0;
            if (!check_voice)
               vad_reset_trigger (vad);
            bool speech = frames != 0;
            if (!speech)
               wait_for_quiet = false;
            if (mode == MIC_LISTEN)
            {
               // Require a majority of voiced frames in three successive 100 ms blocks.
               speech_blocks = frames >= 7 && !wait_for_quiet && !b.press ? speech_blocks + 1 : 0;
               if (!b.micon && speech_blocks < 3)
               {
                  // Keep two preceding blocks to include the beginning of the utterance.
                  sdin = (sdin + 1) % MICQUEUE;
                  sdout = sdin;
                  if (history_blocks < 2)
                     history_blocks++;
                  continue;
               }
            }
            if (mode == MIC_LISTEN)
            {
               automatic = !b.micon;
               if (automatic)
               {
                  sdout = (sdin + MICQUEUE - history_blocks) % MICQUEUE;
                  b.miconha = b.micstarted = 0;
                  b.micon = 1;
               }
               mode = mic_mode = MIC_RECORD;
               b.status = 1;
            }
            if (automatic)
            {
               quiet_ms = speech ? 0 : quiet_ms + MICMS;
               if (!b.micon)
                  wait_for_quiet = true;
               else if (quiet_ms >= 10000)
               {
                  b.micon = 0;
                  b.status = 1;
               }
            }
         }
         switch (mode)
         {
         case MIC_TEST:
            {
               int16_t *i = (void *) micaudio[sdin];
               float l = 0,
                  r = 0;
               //ESP_LOG_BUFFER_HEX_LEVEL ("Test", i, micchannels * micbytes * micsamples, ESP_LOG_ERROR);
               i += micsamples; // half way - mics take time to start up
               for (int s = 0; s < micsamples / 2; s++)
               {                // Look for any data from Mic - missing mic is 0, faulty mic can be just low number
                  l += (*i) * (*i);
                  i++;
                  r += (*i) * (*i);
                  i++;
               }
               l = sqrt (l / (micsamples / 2));
               r = sqrt (r / (micsamples / 2));
               /* The threshold has to separate "no microphone" from "quiet
                * room", and those are far apart: an unpopulated channel reads
                * about 0, while a working pair measured 458..804 here across
                * several boots depending on how noisy the room was. The old
                * value of 500 sat inside that range, so a quiet room reported
                * a fault on a microphone that records perfectly well. 300 is
                * still far above the zero an absent microphone produces. */
               if (l > 300)
                  b.micokl = 1; // Level based on using 4->2 with gain set for test mode
               if (r > 300)
                  b.micokr = 1;
               /* Results are only meaningful from here on; before this point
                * both flags read as 0, which a client would mistake for faults. */
               b.mictested = 1; // Level based on using 4->2 with gain set for test mode
               if (!b.micokl)
               {
                  ESP_LOGE (TAG, "Left MIC fail, level %d", (int) l);
                  revk_ate_fail (l ? "Left MIC low" : "Left MIC missing");
               }
               if (!b.micokr)
               {
                  ESP_LOGE (TAG, "Right MIC fail, level %d", (int) r);
                  revk_ate_fail (r ? "Right MIC low" : "Right MIC missing");
               }
               if (b.micokl && b.micokr)
               {
                  ESP_LOGE (TAG, "MICs OK %d %d", (int) l, (int) r);
                  revk_ate_pass ();
               }
               mic_mode = MIC_IDLE;     // End test
            }
            break;
         case MIC_SIP:
            if (sip_mode <= SIP_REGISTERED)
               mic_mode = MIC_IDLE;     // End SIP
            else if (sip_mode == SIP_IC || sip_mode == SIP_OG)
            {
               int16_t *i = (void *) micaudio[sdin];
               uint8_t *o = (void *) micaudio[sdin];
               for (int s = 0; s < micsamples; s++)
                  *o++ = sip_pcm13_to_rtp[(*i++) / 8 + 4096];
               sip_audio (micsamples, (void *) micaudio[sdin]);
            }
            break;
         case MIC_RECORD:      // These are not as fast as SIP, so do LED
            if (!b.micon)
            {
               wait_for_quiet = !automatic || quiet_ms < 10000;
               while (!b.die && sdfile && b.sdmount && sdin != sdout)
                  usleep (1000);
               mic_mode = MIC_IDLE;
            }
            else
            {
               if (beep)
               {
                  uint8_t *p = (void *) micaudio[sdin];
                  uint8_t f = ((micrate / 2000) / 2 ? : 1);
                  for (int s = 0; s < micsamples; s++)
                  {
                     for (int c = 0; c < micchannels; c++)
                     {
                        for (int z = 0; z < micbytes - 1; z++)
                           *p++ = 0;
                        *p++ = ((phase >= f) ? 0xF8 : 0x08);
                     }
                     phase++;
                     if (phase == f * 2)
                        phase = 0;
                  }
               }
               if ((sdin + 1) % MICQUEUE == sdout)
               {
                  if (!b.overrun)
                  {
                     b.overrun = 1;
                     led ('R', 0);
                  }
                  ESP_LOGE (TAG, "Mic overflow");
               } else
                  sdin = (sdin + 1) % MICQUEUE;
            }
            break;
         default:
         }
      }
      atomic_store (&sound_db, -1);
      i2s_channel_disable (mic_handle);
      free (raw);
      for (int i = 0; i < MICQUEUE; i++)
         free (micaudio[i]);
      i2s_del_channel (mic_handle);
      revk_enable_upgrade ();
      if (!OPENMIC_ENDURANCE_TEST && !transfer_ap_selected && wifirecord && wifistart && (!wifiusb || b.vbus))
      {
         /* Restore the radio only if the user wanted WiFi on to begin with;
          * starting it here for someone who deliberately turned it off would
          * undo their choice every time they finished a recording. */
         revk_enable_wifi ();
         wifi_running = 1;
      }
      ESP_LOGE (TAG, "Mic stopped");
   }
   if (vad)
      vad_destroy (vad);
   led ('K', 0);
   vTaskDelete (NULL);
}

void
spk_task (void *arg)
{
   ESP_LOGE (TAG, "Spk init BCLK %d DAT %d LR %d", spkbclk.num, spkdata.num, spklrc.num);
   if (!morsemessage && *morsestart)
      morsemessage = strdup (morsestart);
   while (!b.die)
   {
      uint8_t morseprosign = 0;
      const char *morsep = NULL;
      const char *tonep = NULL;
      spk_mode_t mode = SPK_IDLE;
      if (sip_mode > SIP_REGISTERED)
         mode = SPK_SIP;
      else if (morsemessage || tones)
         mode = SPK_TONE;
      // TODO WAV mode
      if (!mode)
      {                         // Speaker not needed
         usleep (100000);
         continue;
      }
      revk_gpio_output (spkpwr, 1);     // Power on
      esp_err_t e = 0;
      if (mode == SPK_WAV)
      {
         // TODO rate depends on WAV format
         if (b.sharedi2s)
            spkfreq = micrate;  // Shared with mic - so not going to work with playing WAV file
         else
            spkfreq = 8000;     // TODO
         spkchannels = 1;       // This gets complicated later if not 1
         spkbytes = 2;          // This gets complicated later if not 2, so needs some though
         spksamples = spkfreq * SPKMS / 1000;
      } else
      {
         spkfreq = SIP_RATE;
         spkchannels = 1;
         spkbytes = 2;
         spksamples = SIP_BYTES;
      }
      if (b.sharedi2s)
         spk_handle = mic_handle;
      else
      {
         i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG (I2S_NUM_AUTO, I2S_ROLE_MASTER);
         e = i2s_new_channel (&chan_cfg, &spk_handle, NULL);
         i2s_std_config_t cfg = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG (spkfreq),
            .slot_cfg =
               I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG (sizeof (audio_t) == 1 ? I2S_DATA_BIT_WIDTH_8BIT : sizeof (audio_t) ==
                                                    2 ? I2S_DATA_BIT_WIDTH_16BIT : I2S_DATA_BIT_WIDTH_32BIT,
                                                    I2S_SLOT_MODE_MONO),
            .gpio_cfg = {
                         .mclk = I2S_GPIO_UNUSED,
                         .bclk = spkbclk.num,
                         .ws = spklrc.num,
                         .dout = spkdata.num,
                         .din = I2S_GPIO_UNUSED,
                         .invert_flags = {
                                          .mclk_inv = false,
                                          .bclk_inv = spkbclk.invert,
                                          .ws_inv = spklrc.invert,
                                          },
                         },
         };
         if (!e)
            e = i2s_channel_init_std_mode (spk_handle, &cfg);
      }
      if (!e)
         e = i2s_channel_enable (spk_handle);
      if (e)
      {
         ESP_LOGE (TAG, "Spk I2S failed");
         jo_t j = jo_object_alloc ();
         jo_string (j, "error", esp_err_to_name (e));
         revk_error ("spk", &j);
         vTaskDelete (NULL);
         return;
      }
      spk_mode = mode;
      ESP_LOGE (TAG, "Spk started mode %d, %ld*%d*%d bits at %ldHz", mode, spksamples, spkchannels, spkbytes * 8, spkfreq);
      audio_t *samples = mallocspi (spkchannels * spkbytes * spksamples);
      uint16_t on = 1,
         off = 0,
         morseu = 0,            // Timings for morse
         morsef = 0,
         dtmfu = 0,             // Timings for DTMF
         dtmfg = 0;
      uint32_t phase1 = 0,
         phase2 = 0,
         freq1 = 0,
         freq2 = 0;
      uint32_t level1 = 0,
         level2 = 0;
      int32_t tablesin (uint32_t p)
      {                         // 8kHz SIN
         if (p > SIP_RATE / 2)
            return -tablesin (p - SIP_RATE / 2);
         if (p > SIP_RATE / 4)
            return tablesin (SIP_RATE / 2 - p);
         return sip_sin4_8k[p];
      }
      if (mode == SPK_SIP)
      {
         level1 = 50;           // Ring beeps
         freq1 = 1000;
         on = SIP_RATE / 3;
         off = SIP_RATE / 10;
      }
      if (mode == SPK_TONE)
      {
         if (tones)
         {
            tonep = tones;      // New tones
            dtmfu = dtmftone * spkfreq / 1000;
            dtmfg = dtmfgap * spkfreq / 1000;
         }
         if (morsemessage)
         {
            morsep = morsemessage;      // New message
            morsef = (60 * spkfreq / morsefwpm - 31 * morseu) / 19;
            if (morsef < morseu)
               morsef = morseu;
            morseu = 60 * spkfreq / morsewpm / 50;
         }
      }
      while (!b.die && mode)
      {
         switch (mode)
         {
         case SPK_TONE:
            {
               for (int i = 0; i < spksamples; i++)
               {
                  samples[i] = 0;
                  if (on)
                  {
                     on--;
                     if (freq2)
                     {
                        samples[i] = (tablesin (phase1) * (int) level1 + tablesin (phase2) * (int) level2) / 100 / 4;
                        phase2 += freq2;
                        if (phase2 >= SIP_RATE)
                           phase2 -= SIP_RATE;
                     } else
                        samples[i] = tablesin (phase1) * (int) level1 / 100 / 2;
                     phase1 += freq1;
                     if (phase1 >= SIP_RATE)
                        phase1 -= SIP_RATE;
                     continue;
                  }
                  if (off)
                  {
                     off--;
                     continue;
                  }
                  if (!tonep || !*tonep)
                  {
                     tonep = NULL;
                     free (tones);
                     tones = NULL;
                     if (morsep)
                     {          // More morse
                        if (!morseprosign)
                           off = morsef * 3 - morseu;   // Character gap (we did morseu already)
                        while (*morsep == '[')
                        {
                           morseprosign = 1;
                           morsep++;
                        }
                        if (!*morsep)
                        {       // End of morse
                           morseprosign = 0;
                           morsep = NULL;
                           free (morsemessage);
                           morsemessage = NULL;
                           off = morsef * 7;    // Word gap
                           continue;
                        }
                        char c = toupper ((int) *morsep++);
                        while (*morsep == ']')
                        {
                           morseprosign = 0;
                           morsep++;
                        }
                        for (int i = 0; i < sizeof (morse) / sizeof (*morse); i++)
                           if (morse[i].c == c)
                           {
                              tonep = tones = strdup (morse[i].m);
                              break;
                           }
                        if (!tones)
                        {
                           off = morsef * 7 - morseu;   // Word gap
                           continue;
                        }
                        if (off)
                           continue;
                     }
                  }
                  if (!tones)
                  {             // End
                     if (morsep)
                        off = morsef * 7 - morseu;      // Word gap (we did morseu already)
                     else
                     {
                        mode = SPK_IDLE;
                        off = dtmfg;
                     }
                     continue;
                  }
                  if (*tonep == '.')
                  {             // Morse dot
                     level1 = morselevel;
                     on = morseu;
                     off = morseu;
                     freq1 = morsefreq;
                     freq2 = 0;
                  } else if (*tonep == '-')
                  {             // Morse dash
                     level1 = morselevel;
                     on = morseu * 3;
                     off = morseu;
                     freq1 = morsefreq;
                     freq2 = 0;
                  } else
                  {             // DTMF
                     level2 = level1 = dtmflevel;
                     off = dtmfg;
                     static const char dtmf[] = "123A456B789C*0#D";
                     static const uint32_t col[] = { 1209, 1336, 1477, 1633 };
                     static const uint32_t row[] = { 697, 770, 852, 941 };
                     const char *p = strchr (dtmf, *tonep);
                     if (p)
                     {
                        freq1 = col[(p - dtmf) % 4];
                        freq2 = row[(p - dtmf) / 4];
                        on = dtmfu;
                     }
                  }
                  tonep++;
               }
               size_t l = 0;
               i2s_channel_write (spk_handle, samples, spkbytes * spkchannels * spksamples, &l, SPKMS * 2);
            }
            break;
         case SPK_SIP:
            if (sip_mode <= SIP_REGISTERED)
               mode = SIP_IDLE;
            else if (sip_mode == SIP_IC_ALERT)
            {
               // TODO this is continuous, needs cycling as normal ringing tone
               for (int i = 0; i < spksamples; i++)
               {
                  if (on)
                  {
                     on--;
                     samples[i] = tablesin (phase1) * (int) level1 / 100 / 2;
                     phase1 += freq1;
                     if (phase1 >= SIP_RATE)
                        phase1 -= SIP_RATE;
                     continue;
                  }
                  if (off)
                  {
                     off--;
                     samples[i] = 0;
                     if (!off)
                     {
                        freq1 = 3000 - freq1;
                        on = off = SIP_RATE / 10;
                     }
                  }
               }
               size_t l = 0;
               i2s_channel_write (spk_handle, samples, spkbytes * spkchannels * spksamples, &l, 100);
            }
            break;
         default:
         }
      }
      spk_mode = SPK_IDLE;
      ESP_LOGE (TAG, "Spk stopped");
      revk_gpio_output (spkpwr, 0);
      if (!b.sharedi2s)
      {
         i2s_channel_disable (spk_handle);
         i2s_del_channel (spk_handle);
      }
   }
   if (spkpwr.set && rtc_gpio_is_valid_gpio (spkpwr.num))
   {
      rtc_gpio_set_direction_in_sleep (spkpwr.num, RTC_GPIO_MODE_OUTPUT_ONLY);
      rtc_gpio_set_level (spkpwr.num, sddat3.invert);
   }
   vTaskDelete (NULL);
}

void
chg_task (void *p)
{
   revk_gpio_input (chg);
   revk_gpio_input (vbus);
   revk_gpio_input (sdcd);
   revk_gpio_output (adce, 1);  // Waste of time FFS
   adc_oneshot_unit_handle_t adc_handle;
   adc_channel_t adc_channel = 0;
   adc_cali_handle_t adc_cali_handle = NULL;
   if (!OPENMIC_ENDURANCE_TEST && adc.set)
   {
      adc_unit_t adc_unit = 0;
      adc_oneshot_io_to_channel (adc.num, &adc_unit, &adc_channel);
      ESP_LOGE (TAG, "ADC %d unit %d channel %d", adc.num, adc_unit, adc_channel);
      adc_oneshot_unit_init_cfg_t init_config1 = {
         .unit_id = adc_unit,
         .ulp_mode = ADC_ULP_MODE_DISABLE,
      };
      adc_oneshot_new_unit (&init_config1, &adc_handle);
      adc_oneshot_chan_cfg_t config = {
         .bitwidth = ADC_BITWIDTH_DEFAULT,
         .atten = ADC_ATTEN,
      };
      adc_oneshot_config_channel (adc_handle, adc_channel, &config);
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
      adc_cali_curve_fitting_config_t cali_config = {
         .unit_id = adc_unit,
         .chan = adc_channel,
         .atten = ADC_ATTEN,
         .bitwidth = ADC_BITWIDTH_DEFAULT,
      };
      adc_cali_create_scheme_curve_fitting (&cali_config, &adc_cali_handle);
#else
#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
      adc_cali_line_fitting_config_t cali_config = {
         .unit_id = adc_unit,
         .atten = ADC_ATTEN,
         .bitwidth = ADC_BITWIDTH_DEFAULT,
      };
      adc_cali_create_scheme_line_fitting (&cali_config, &adc_cali_handle);
#endif
#endif
   }
   uint8_t charge = 0;
   uint8_t tick = 0;
   while (!b.die)
   {
      charge = (charge << 1) | revk_gpio_get (chg);
      uint8_t v = (sdcd.set ? revk_gpio_get (sdcd) : 1);
      if (v != b.sdpresent)
      {
         b.sdpresent = v;
         if (v && !card)
         {
            sd_mount ();        // Initial mount (and format if needed, etc).
            usb_on ();          /// Switch to USB is usbmsc
         }
         if (wifilock)
         {
            if (v)
            {
               revk_disable_ap ();
               revk_disable_settings ();
            } else
            {
               revk_enable_ap ();
               revk_enable_settings ();
            }
         }
         b.status = 1;
      }
      v = revk_gpio_get (vbus);
      if (v != b.vbus)
      {
         b.vbus = v;
         if (v && b.sdpresent)
         {
            if (micstart && !b.micon && (b.micokl || b.micokr))
            {                   // Start record on power
               b.micstarted = 1;
               b.micon = 1;
               b.miconha = 0;
               b.status = 1;
            }
            if (sdusb)
               usb_on ();
         }
         if (!v && b.sdpresent)
         {
            if (b.micstarted && b.micon)
            {                   // Started on power, so stop on no power
               b.micon = 0;
               b.status = 1;
            }
            sd_mount ();
         }
         if (!OPENMIC_ENDURANCE_TEST && wifiusb)
         {
            if (v)
               revk_enable_wifi ();
            else
               revk_disable_wifi ();
         }
         b.status = 1;
      }
      v = ((b.vbus && charge == 255) ? 1 : 0);
      if (v != b.charging)
      {
         b.charging = v;
         b.status = 1;
      }

      v = ((b.vbus && !charge) ? 1 : 0);
      if (v != b.batfull)
      {
         b.batfull = v;
         b.status = 1;
      }
      if (b.vbus && charge && charge != 255)
         voltage = NAN;         // No bat
      else if (!OPENMIC_ENDURANCE_TEST && adc.set && isnan (voltage))
         tick = 0;
      if (!OPENMIC_ENDURANCE_TEST && adc.set && !tick)
      {
         tick = 10;
         /* The battery is measured through a 3:1 divider, so ADC noise is
          * multiplied by three and reaches the reading as well over a hundred
          * millivolts. A single sample at 1 Hz is not stable enough for that:
          * the reporting code rounds to 100 mV and only moves once the value is
          * 150 mV away, so one noisy sample made the reported voltage hop
          * between two steps every few seconds and notify the phone each time.
          * Average a short burst, then smooth across bursts. */
         int32_t sum = 0;
         int count = 0;
         for (int i = 0; i < 8; i++)
         {
            int volt = 0;
            if (!adc_oneshot_get_calibrated_result (adc_handle, adc_cali_handle, adc_channel, &volt))
            {
               sum += volt;
               count++;
            }
            usleep (1000);
         }
         if (count)
         {
            int32_t mv = (sum / count) * ADC_SCALE;
            /* Quarter weight at 1 Hz is a four second time constant: quick
             * enough to follow a real discharge, slow enough to hide the
             * remaining jitter. */
            voltage = isfinite (voltage) ? (voltage * 3 + mv) / 4 : mv;
         }
      }
      usleep (100000);
      tick--;
   }
   voltage = NAN;
   if (!OPENMIC_ENDURANCE_TEST && adc.set)
      adc_oneshot_del_unit (adc_handle);
   vTaskDelete (NULL);
}

void
sip_debug (uint8_t rx, struct sockaddr_storage *addr, const char *message)
{
   ESP_LOG_BUFFER_HEX_LEVEL (rx ? "Rx" : "Tx", addr, sizeof (*addr), ESP_LOG_ERROR);
   ESP_LOGE (rx ? "Rx" : "Tx", "%s", message);
   // TODO log to MQTT
}

void
sip_callback (sip_state_t state, uint8_t len, const uint8_t *data)
{
   if (sip_mode != state)
   {
      sip_mode = state;
      ESP_LOGE (TAG, "SIP state %d", state);
      if (state == SIP_IC_ALERT)
      {
         if ((spk_mode && spk_mode != SPK_SIP) || (mic_mode && mic_mode != MIC_SIP))
         {
            ESP_LOGE (TAG, "Busy %d/%d", spk_mode, mic_mode);
            sip_hangup ();
         } else if (!button.set || !spklrc.set)
         {
            ESP_LOGE (TAG, "Answer");
            sip_answer ();
         }
      }
   }
   if (data && len == SIP_BYTES && spk_mode == SPK_SIP && (state == SIP_IC || state == SIP_OG || state == SIP_OG_ALERT))
   {
      int16_t samples[SIP_BYTES];
      for (int i = 0; i < SIP_BYTES; i++)
         samples[i] = sip_rtp_to_pcm13[data[i]] * 8;
      size_t l = 0;
      i2s_channel_write (spk_handle, samples, SIP_BYTES * 2, &l, 100);
   }
}

void
app_main ()
{
   //ESP_LOGE (TAG, "Started");
   revk_boot (&app_callback);
   if (OPENMIC_ENDURANCE_TEST)
   {
      revk_disable_ap ();
      revk_disable_wifi ();
   }
   revk_start ();

   /* In normal mode revk_start() brings the WiFi stack up. The saved preference decides
    * whether it stays up: the factory default is off, and the BLE WIFI_ON and
    * WIFI_OFF commands keep this setting in step with what the user last asked
    * for, which is what makes it survive a power cycle. */
   wifi_running = !OPENMIC_ENDURANCE_TEST && wifistart;
   if (!wifistart)
      revk_disable_wifi ();

#ifdef CONFIG_BT_NIMBLE_ENABLED
   nvs_handle_t settings;
   if (nvs_open ("sound", NVS_READONLY, &settings) == ESP_OK)
   {
      uint8_t saved;
      if (nvs_get_u8 (settings, "vad_db", &saved) == ESP_OK && saved >= 30 && saved <= 100)
         atomic_store (&vad_db, saved);
      nvs_close (settings);
   }
   openmic_ble_init ();
#endif

   sd_mutex = xSemaphoreCreateBinary ();
   xSemaphoreGive (sd_mutex);
   slot.clk = sdclk.num;
   slot.cmd = sdcmd.num;
   slot.d0 = sddat0.num;
   slot.d1 = sddat1.set ? sddat1.num : -1;
   slot.d2 = sddat2.set ? sddat2.num : -1;
   slot.d3 = sddat3.set ? sddat3.num : -1;
   //slot.cd = sdcd.set ? sdcd.num : -1; // We do CD, and not sure how we would tell it polarity
   slot.width = (sddat2.set && sddat3.set ? 4 : sddat1.set ? 2 : 1);
   if (slot.width == 1)
      slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;    // Old boards?
   host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
   host.slot = SDMMC_HOST_SLOT_1;
   //if (slot.width == 4) slot.flags |= SDMMC_SLOT_FLAG_UHS1;
   if (micws.num == spklrc.num && micclock.num == spkbclk.num)
      b.sharedi2s = 1;
   if (!OPENMIC_ENDURANCE_TEST)
   {
      httpd_config_t config = HTTPD_DEFAULT_CONFIG ();     // When updating the code below, make sure this is enough
      config.max_uri_handlers = 4 + revk_num_web_handlers ();
      /* Without LRU purge a stale connection blocks every new request, and the page
       * then times out while ping still answers - the symptom of a hotspot that
       * looks dead. The socket count is left at its default on purpose: lwIP has
       * ten sockets in total and the server needs one more for listening, so asking
       * for more than the default makes httpd_start fail and leaves no server at
       * all, which looks exactly like the problem this was meant to fix. */
      config.lru_purge_enable = true;
      esp_err_t web_err = httpd_start (&webserver, &config);
      if (web_err)
         ESP_LOGE (TAG, "web server failed: %s", esp_err_to_name (web_err));
      else
      {
         ESP_LOGI (TAG, "web server listening on port %d, %d uri slots", config.server_port,
                   config.max_uri_handlers);
         revk_web_settings_add (webserver);
         register_get_uri ("/", web_root);
         register_post_uri ("/", web_root);

         register_get_uri ("/files", web_files);
         register_get_uri ("/files/download", web_file_download);
         /* Anything else lands here, which is where the connectivity probes are
          * turned into a redirect so the phone offers the page. */
         httpd_register_err_handler (webserver, HTTPD_404_NOT_FOUND, web_not_found);

      }
   }
   revk_gpio_output (rgbpwr, !OPENMIC_ENDURANCE_TEST);
   if (!OPENMIC_ENDURANCE_TEST && rgbstatus[0].set)
   {
      const char *e = led_strip (&led_status, rgbstatus[0], rgbstatus[1], rgbleds ? : 1, 3, LED_GRB);
      if (e)
         ESP_LOGE (TAG, "Status LED fail %s", e);
   }
   if (!OPENMIC_ENDURANCE_TEST && rgbsd.set)
   {
      const char *e = led_strip (&led_sd, rgbsd, rgbsd, 1, 3, LED_GRB);
      if (e)
         ESP_LOGE (TAG, "SD LED fail %s", e);
   }
   if (!OPENMIC_ENDURANCE_TEST && rgblr.set)
   {
      const char *e = led_strip (&led_lr, rgblr, rgblr, 2, 3, LED_GRB);
      if (e)
         ESP_LOGE (TAG, "LR LED fail %s", e);
   }
   if (!OPENMIC_ENDURANCE_TEST)
   {
      const char *e = led_send ();
      if (e)
         revk_ate_fail (e);
   }

   // Tasks
   if (!OPENMIC_ENDURANCE_TEST && spklrc.set && spkbclk.set && spkdata.set)
      revk_task ("spk", spk_task, NULL, 8);
   if (micdata.set && micclock.set)
      revk_task ("mic", mic_task, NULL, 8);
   bool sd_task_running = sdcmd.set && sddat0.set && sdclk.set && revk_task ("sd", sd_task, NULL, 16);
   if (chg.set)
      revk_task ("chg", &chg_task, NULL, 4);
   if (!OPENMIC_ENDURANCE_TEST && irgpio.set)
      ir_start (irgpio, ir_callback);
   if (!OPENMIC_ENDURANCE_TEST && *siphost)
      sip_register (siphost, sipuser, sippass, sip_callback, sipdebug ? sip_debug : NULL);
   // Buttons and LEDs
   revk_gpio_input (button);
   b.press = 15;
   bool stopped_on_press = false;
   uint8_t usb = 1;
   uint8_t tick = 0;
   while (!b.die)
   {
      if (tick++ >= 10)
      {
         tick = 0;
         if (revk_shutting_down (NULL))
         {
            if (b.micon)
            {
               b.micon = 0;
               b.status = 1;
            } else
               b.die = 1;
         }
      }
      usleep (100000);
      uint32_t up = uptime ();

#ifdef CONFIG_BT_NIMBLE_ENABLED
      openmic_ble_status_t ble_status = {
         .recording = b.micon,
         .sd_present = b.sdpresent,
         .sd_mounted = b.sdmount,
         .battery_mv = isfinite (voltage) ? (int) voltage : 0,
         .sound_db = atomic_load (&sound_db),
         .vad_db = atomic_load (&vad_db),
         .mic_tested = b.mictested,
         .mic_l_ok = b.micokl,
         .mic_r_ok = b.micokr,
         .charging = b.charging,
         .usb_power = b.vbus,
         .wifi_running = wifi_running,
         .ap_running = transfer_ap_running,
         /* Elapsed time is derived from uptime rather than tracked with a
          * counter, so it stays right across clock changes and does not need a
          * timer of its own. A segment number of zero means no file is open. */
         .record_seg = rec_seg,
         .record_bytes = rec_bytes,
         .record_seconds = (rec_seg && rec_since) ? (uptime () - rec_since) : 0,
         .record_file = rec_name,
      };
      openmic_ble_status_update (&ble_status);
      /* The phone is the best clock available: it is normally network synced,
       * and unlike NTP it works with no WiFi at all. */
      uint32_t ble_time;
      if (openmic_ble_time_pending (&ble_time))
      {
         struct timeval tv = {.tv_sec = ble_time };
         if (!settimeofday (&tv, NULL))
            ESP_LOGE (TAG, "Time set from phone");
      }
#if !OPENMIC_ENDURANCE_TEST
      /* Save before processing WIFI_ON, including when both arrived during
       * the same loop. Flat internal names update individual settings;
       * a nested wifi object resets every omitted member to its default. */
      {
         char ssid[33];
         char pass[64];
         if (openmic_ble_wifi_credentials (ssid, sizeof (ssid), pass, sizeof (pass)))
         {
            if (!*ssid)
               ESP_LOGE (TAG, "WiFi credentials refused: empty SSID");
            else
            {
               jo_t j = jo_object_alloc ();
               jo_string (j, "wifissid", ssid);
               jo_string (j, "wifipass", pass);
               if (openmic_store_settings (j))
               {
                  wifi_credentials_changed = true;
                  ESP_LOGE (TAG, "WiFi credentials saved over BLE; waiting for WIFI_ON");
               }
            }
         }
      }
      if (openmic_ble_wifi_on_requested ())
      {
         if (transfer_ap_selected)
         {
            revk_transfer_ap (false);
            transfer_ap_running = false;
            transfer_ap_selected = false;
         }
         jo_t j = jo_object_alloc ();
         jo_bool (j, "wifistart", 1);
         if (openmic_store_settings (j))
         {
            /* A running driver still has the previous credentials. Reload it
             * only on an explicit connect request, never while saving. */
            if (wifi_credentials_changed)
               revk_disable_wifi ();
            revk_enable_wifi ();
            wifi_credentials_changed = false;
            wifi_running = 1;
         }
      }
      if (openmic_ble_wifi_off_requested ())
      {
         if (transfer_ap_running)
         {
            revk_transfer_ap (false);
            transfer_ap_running = false;
         }
         jo_t j = jo_object_alloc ();
         jo_bool (j, "wifistart", 0);
         if (openmic_store_settings (j))
         {
            wifi_running = 0;
            revk_disable_wifi ();
         }
      }
      if (openmic_ble_ap_on_requested ())
      {
         /* The automatic AP only starts when joining a network fails, which
          * never happens while the radio is deliberately off. revk_enable_ap()
          * would only clear a flag that is already clear, so start it here. */
         ESP_LOGE (TAG, "AP requested over BLE");
         transfer_ap_selected = true;
         esp_err_t err = revk_transfer_ap (true);
         transfer_ap_running = err == ESP_OK;
         wifi_running = transfer_ap_running;
         if (err) ESP_LOGE (TAG, "Transfer AP failed: %s", esp_err_to_name (err));
      }
      if (openmic_ble_ap_off_requested ())
      {
         ESP_LOGE (TAG, "AP off requested over BLE");
         esp_err_t err = revk_transfer_ap (false);
         if (!err) transfer_ap_running = wifi_running = false;
         else ESP_LOGE (TAG, "Transfer AP stop failed: %s", esp_err_to_name (err));
      }
#endif
      if (openmic_ble_record_start_requested ())
      {
         /* Check card presence and mount separately: a card can be inserted
          * yet fail to mount, and starting on presence alone would open a file
          * that cannot be written. */
         if (!b.sdpresent)
            ESP_LOGE (TAG, "BLE record: no card");
         else if (!b.sdmount)
            ESP_LOGE (TAG, "BLE record: not mounted");
         else if (!b.micon)
         {
            /* micstarted is deliberately cleared so the USB VBUS and mount
             * paths, which only stop recordings they started themselves, leave
             * this one alone. */
            b.micstarted = 0;
            b.miconha = 0;      // WiFi is disabled while recording, as for button start
            b.micon = 1;
            b.status = 1;
            ESP_LOGE (TAG, "BLE record start");
         }
      }
      if (openmic_ble_record_stop_requested ())
      {
         if (b.micon)
         {
            b.micon = 0;
            b.miconha = 0;
            b.status = 1;
            ESP_LOGE (TAG, "BLE record stop");
         }
      }
#endif

      if (b.status)
      {
         b.status = 0;
         revk_command ("status", NULL);
      }
      if (!OPENMIC_ENDURANCE_TEST && button.set && autooff && !spk_mode && !mic_mode && (!usb || !autousb))
      {                         // Idle
         if (!idle)
            idle = up + autooff;
         else if (idle < up)
            b.die = 1;
      } else
         idle = 0;
#ifdef CONFIG_REVK_HALIB
      if (b.ha)
         send_ha_config ();
#endif
      if (revk_gpio_get (button))
      {                         // Pressed
         if (b.press < 15)
            b.press++;
         if (b.press == 5 && sip_mode == SIP_IC_ALERT)
            sip_hangup ();
         if (b.press == 14)
         {
            atomic_store (&poweroff_pending, true);
            b.micon = 0;
            while (sd_task_running && !atomic_load (&sd_ready_to_poweroff))
               usleep (10000);
            b.die = 1;
            break;
         }
         if (b.press == 1 && b.micon)
         {                      // Stop recording
            b.micon = 0;
            b.miconha = 0;
            b.status = 1;
            stopped_on_press = true;
         }
      } else if (b.press)
      {                         // Released
         if (b.press < 15 && !stopped_on_press)
         {
            if (sip_mode == SIP_IC_ALERT)
               sip_answer ();
            else if (sip_mode == SIP_IC || sip_mode == SIP_OG || sip_mode == SIP_OG_ALERT)
               sip_hangup ();
            else if ((!card || b.press >= 10) && *sipoutgoing)
               sip_call (NULL, sipoutgoing, strchr (sipoutgoing, '@') ? NULL : siphost, sipuser, sippass);
            else if (!b.micon && !b.sdpresent)
               ESP_LOGE (TAG, "No card");
            else if (!b.micon && !b.sdmount)
               ESP_LOGE (TAG, "Not mounted");
            else if (!b.micon)
            {
               b.micstarted = 0;
               b.micon = 1;
               b.miconha = 0;
               b.status = 1;
            }
         }
         stopped_on_press = false;
         b.press = 0;
      }
   }
   usb_off ();
   if (revk_shutting_down (NULL))
   {
      while (revk_shutting_down (NULL))
      {
         int32_t l = revk_ota_progress () * rgbleds * 256 / 100;
         if (l < 64)
            l = 64;
         for (int i = 0; i < rgbleds; i++)
         {
            revk_led (led_status, i, l < 256 ? l : 255, revk_rgb ('M'));
            if (l < 256)
               l = 0;
            else
               l -= 256;
         }
         led_send ();
         sleep (1);
      }
   } else if (!OPENMIC_ENDURANCE_TEST && *sdupload && b.sdpresent && !revk_shutting_down (NULL))
   {                            // Upload
      revk_enable_wifi ();
      revk_wait_wifi (10);
      do_upload ();
   }
   sd_unmount ();

   revk_pre_shutdown ();
   sleep (1);                   // Allow tasks to end
   // Go dark
   led_clear (led_lr);
   led_clear (led_sd);
   led_clear (led_status);
   led_send ();
   if (button.set)
   {
      ESP_LOGE (TAG, "Wait release");
      while (revk_gpio_get (button))
         usleep (100000);       // release
   }
   if (!atomic_load (&poweroff_pending) && vbus.set && revk_gpio_get (vbus))
   {
      ESP_LOGE (TAG, "Wait USB");
      while (revk_gpio_get (vbus))
      {
         if (revk_gpio_get (button))
            esp_restart ();
         usleep (10000);
      }
   }
   ESP_LOGE (TAG, "Shutdown");
   // Shutdown
#if     CONFIG_REVK_GPIO_POWER >= 0
   if (button.set && button.pulldown && !button.invert)
   {
      ESP_LOGE (TAG, "Power off GPIO %d", button.num);
      gpio_set_level (button.num, 0);
      gpio_set_direction (button.num, GPIO_MODE_OUTPUT_OD);
      gpio_hold_en (button.num);
   }
   ESP_LOGE (TAG, "Power off GPIO %d", CONFIG_REVK_GPIO_POWER);
   gpio_set_direction (CONFIG_REVK_GPIO_POWER, GPIO_MODE_OUTPUT_OD);
   gpio_set_level (CONFIG_REVK_GPIO_POWER, 0);
   gpio_hold_en (CONFIG_REVK_GPIO_POWER);
   sleep (1);
   // Should be off now - if not, undo so we can deep sleep
   gpio_hold_dis (CONFIG_REVK_GPIO_POWER);
   if (button.set && button.pulldown && !button.invert)
   {
      gpio_hold_dis (button.num);
      revk_gpio_input (button);
   }
#endif
   ESP_LOGE (TAG, "Sleep");
   // Alarm
   if (rtc_gpio_is_valid_gpio (button.num))
   {                            // Deep sleep
      ESP_LOGE (TAG, "Deep sleep on button %d %s", button.num, button.invert ? "low" : "high");
      rtc_gpio_set_direction_in_sleep (button.num, RTC_GPIO_MODE_INPUT_ONLY);
      REVK_ERR_CHECK (esp_sleep_enable_ext0_wakeup (button.num, 1 - button.invert));
   } else
   {                            // Light sleep
      ESP_LOGE (TAG, "Light sleep on button %d %s", button.num, button.invert ? "low" : "high");
      gpio_wakeup_enable (button.num, button.invert ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
      esp_sleep_enable_gpio_wakeup ();
   }
   revk_gpio_set (rgbpwr, 0);   // LED off
   // Shutdown
   sleep (1);                   // Allow tasks to end
   // Night night
   if (rtc_gpio_is_valid_gpio (button.num))
      esp_deep_sleep_start ();
   else
      esp_light_sleep_start ();
   esp_restart ();
}
