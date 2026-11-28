/* OpenMic app */
/* Copyright ©2024 Adrian Kennard, Andrews & Arnold Ltd.See LICENCE file for details .GPL 3.0 */

static const char TAG[] = "OpenMic";

#include "revk.h"
#include "esp_app_desc.h"
#include "nvs.h"
#include <string.h>
#include "esp_sleep.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include <driver/gpio.h>
#include <sys/time.h>
#include <utime.h>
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
#include "tinyusb.h"
#include "tusb_msc_storage.h"
#include "fft.h"
#include "math.h"
#include "esp_vfs_fat.h"
#include <ctype.h>
#include <dirent.h>
#include <sys/dirent.h>
#include <sys/stat.h>
#include <sip.h>
#include <ir.h>
#include "ble.h"
#include "recorder_ap.h"
#include "board_test.h"
#include <stdatomic.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>

float voltage = NAN;
#define ADC_SCALE       (3)     // Resistor ratio
#define ADC_ATTEN       ADC_ATTEN_DB_6
#define	BAT_EMPTY	3100    // mV
#define	BAT_FULL	4100    // mV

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

// TODO international characters

char *morsemessage = NULL;      // Malloc'd
char *tones = NULL;             // Malloc'd

typedef enum
{
   MIC_IDLE,
   MIC_TEST,
   MIC_RECORD,
} mic_mode_t;
static _Atomic mic_mode_t mic_mode = MIC_TEST;

typedef enum
{
   SPK_IDLE,
   SPK_TONE,
   SPK_WAV,
} spk_mode_t;
spk_mode_t spk_mode = 0;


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
   uint8_t sharedi2s:1;         // I2S shared for Mic and Spk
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
static TaskHandle_t sd_writer;
static atomic_bool shutdown_requested;
static atomic_bool sd_shutdown_ready;
enum { CAPTURE_IDLE, CAPTURE_RUNNING, CAPTURE_DRAINING };
static atomic_int recording_capture;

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

static _Atomic uint8_t sdin = 0,
   sdout = 0;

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

// Recording file names are NNNN-YYYYMMDDTHHMMSS.WAV (or NNNN-.WAV), so allow only safe characters
static int
wav_name_ok (const char *name)
{
   if (!name || !isdigit ((unsigned char) *name))
      return 0;
   const char *p = name;
   while (isdigit ((unsigned char) *p))
      p++;
   if (*p != '-' && *p != '_')
      return 0;
   size_t l = strlen (name);
   if (l < 6 || l > 80 || strcasecmp (name + l - 4, ".wav"))
      return 0;
   for (p = name; *p; p++)
      if (!isalnum ((unsigned char) *p) && *p != '.' && *p != '-' && *p != '_')
         return 0;
   return 1;
}

/* FFF5 selects a closed recording by directory index, then reads it by offset.
 * Each request closes the file before returning to the BLE host. */
static SemaphoreHandle_t sd_mutex;
// Protected by sd_mutex. Only the selected, closed recording can be read.
static uint8_t file_window[4096];
static uint32_t window_offset;
static size_t window_length;

bool recorder_files_idle(void)
{
   return !b.die && b.sdpresent && b.sdmount && !b.usbmsc && !b.doformat
          && !b.micon && mic_mode != MIC_RECORD && !sdfile;
}

static size_t read_recording(unsigned opcode, uint32_t arg, char *selected,
                            uint8_t *out, size_t capacity)
{
   out[0] = 2;
   if (!recorder_files_idle()) return 1;
   out[0] = 3;
   char path[sizeof(sd_dir) + 82];
   if (opcode == 1) {
      window_length = 0;
      selected[0] = 0;
      DIR *dir = opendir(sd_dir);
      if (!dir) return 1;
      struct dirent *entry;
      errno = 0;
      while ((entry = readdir(dir))) {
         if (wav_name_ok(entry->d_name) && arg-- == 0) {
            strcpy(selected, entry->d_name);
            break;
         }
      }
      int error = errno;
      closedir(dir);
      if (!selected[0]) {
         out[0] = error ? 3 : 1;
         return 1;
      }
      snprintf(path, sizeof(path), "%s/%s", sd_dir, selected);
      struct stat st;
      if (stat(path, &st)) return 1;
      if (!S_ISREG(st.st_mode) || st.st_size < 44 || (uint64_t)st.st_size > UINT32_MAX) {
         out[0] = 4;
         return 1;
      }
      uint32_t length = st.st_size;
      memcpy(out + 1, &length, 4); /* ESP32 little endian */
      memcpy(out + 5, selected, strlen(selected));
      out[0] = 0;
      return 5 + strlen(selected);
   }
   if (opcode != 2 || !selected[0]) return 1;
   if (arg < window_offset || arg - window_offset >= window_length) {
      window_length = 0;
      snprintf(path, sizeof(path), "%s/%s", sd_dir, selected);
      FILE *file = fopen(path, "rb");
      if (!file) return 1;
      window_offset = arg;
      if (!fseek(file, arg, SEEK_SET))
         window_length = fread(file_window, 1, sizeof(file_window), file);
      if (ferror(file)) window_length = 0;
      fclose(file);
   }
   size_t pos = arg - window_offset;
   size_t count = window_length - pos;
   if (count > capacity - 1) count = capacity - 1;
   memcpy(out + 1, file_window + pos, count);
   if (!recorder_files_idle()) { out[0] = 2; return 1; }
   if (count) {
      out[0] = 0;
   }
   return count + 1;
}

size_t recorder_file_request(unsigned opcode, uint32_t arg, char *selected,
                            uint8_t *out, size_t capacity)
{
   if (xSemaphoreTake(sd_mutex, 0) != pdTRUE) {
      out[0] = 2;
      return 1;
   }
   size_t length = read_recording(opcode, arg, selected, out, capacity);
   xSemaphoreGive(sd_mutex);
   return length;
}

static esp_err_t http_card_busy(httpd_req_t *req)
{
   httpd_resp_set_status(req, "503 Service Unavailable");
   return httpd_resp_sendstr(req, "SD card unavailable or recording");
}

esp_err_t recorder_http_list(httpd_req_t *req)
{
   struct row { struct row *next; char name[81]; unsigned long size; };
   struct row *rows = NULL;
   bool ok = true;
   xSemaphoreTake(sd_mutex, portMAX_DELAY);
   if (!recorder_files_idle()) {
      xSemaphoreGive(sd_mutex);
      return http_card_busy(req);
   }
   DIR *dir = opendir(sd_dir);
   if (dir) {
      for (;;) {
         errno = 0;
         struct dirent *entry = readdir(dir);
         if (!entry) { ok = errno == 0; break; }
         if (!wav_name_ok(entry->d_name)) continue;
         char path[sizeof(sd_dir) + 82];
         snprintf(path, sizeof(path), "%s/%.80s", sd_dir, entry->d_name);
         struct stat st;
         if (stat(path, &st)) { ok = false; break; }
         if (!S_ISREG(st.st_mode) || st.st_size < 44) continue;
         struct row *row = malloc(sizeof(*row));
         if (!row) { ok = false; break; }
         strcpy(row->name, entry->d_name);
         row->size = (unsigned long)st.st_size;
         row->next = rows;
         rows = row;
      }
      closedir(dir);
   } else ok = false;
   xSemaphoreGive(sd_mutex);
   esp_err_t err = ok ? httpd_resp_sendstr_chunk(req, "<h1>Recordings</h1><table>") :
                        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot list recordings");
   while (rows) {
      struct row *row = rows;
      rows = row->next;
      if (ok && err == ESP_OK) {
         char html[272];
         snprintf(html, sizeof(html), "<tr><td><a href=\"/files/download?name=%s\">%s</a></td><td>%lu B</td></tr>",
                  row->name, row->name, row->size);
         err = httpd_resp_sendstr_chunk(req, html);
      }
      free(row);
   }
   if (ok && err == ESP_OK) err = httpd_resp_sendstr_chunk(req, "</table>");
   if (ok && err == ESP_OK) err = httpd_resp_sendstr_chunk(req, NULL);
   return err;
}

esp_err_t recorder_http_download(httpd_req_t *req)
{
   char query[96], name[81], path[sizeof(sd_dir) + 82];
   if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
       httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK || !wav_name_ok(name))
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid recording name");
   snprintf(path, sizeof(path), "%s/%s", sd_dir, name);
   xSemaphoreTake(sd_mutex, portMAX_DELAY);
   bool idle_now = recorder_files_idle();
   struct stat st;
   bool found = idle_now && !stat(path, &st) && S_ISREG(st.st_mode) && st.st_size >= 44;
   xSemaphoreGive(sd_mutex);
   if (!idle_now) return http_card_busy(req);
   if (!found) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No such recording");
   unsigned long offset = 0, size = (unsigned long)st.st_size;
   char range[48], content_range[80];
   if (httpd_req_get_hdr_value_len(req, "Range")) {
      if (httpd_req_get_hdr_value_str(req, "Range", range, sizeof(range)) != ESP_OK ||
          strncmp(range, "bytes=", 6) || !isdigit((unsigned char)range[6]))
         return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid range");
      char *end;
      offset = strtoul(range + 6, &end, 10);
      if (strcmp(end, "-") || offset >= size) {
         httpd_resp_set_status(req, "416 Range Not Satisfiable");
         return httpd_resp_sendstr(req, "Invalid offset");
      }
      snprintf(content_range, sizeof(content_range), "bytes %lu-%lu/%lu", offset, size-1, size);
      httpd_resp_set_status(req, "206 Partial Content");
      httpd_resp_set_hdr(req, "Content-Range", content_range);
   }
   httpd_resp_set_type(req, "audio/wav");
   httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
   const size_t block = 16384;
   char *buf = mallocspi(block);
   if (!buf) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
   esp_err_t err = ESP_OK;
   while (offset < size && err == ESP_OK) {
      // Release the card before writing to the socket so a slow phone cannot block recording.
      xSemaphoreTake(sd_mutex, portMAX_DELAY);
      FILE *file = recorder_ap_running() && recorder_files_idle() && !atomic_load(&shutdown_requested) ? fopen(path, "rb") : NULL;
      size_t want = size - offset < block ? size - offset : block;
      size_t got = file && !fseek(file, offset, SEEK_SET) ? fread(buf, 1, want, file) : 0;
      if (file) fclose(file);
      xSemaphoreGive(sd_mutex);
      if (got != want) { err = ESP_FAIL; break; }
      err = httpd_resp_send_chunk(req, buf, got);
      offset += got;
   }
   free(buf);
   return err == ESP_OK ? httpd_resp_sendstr_chunk(req, NULL) : err;
}

/* One owner executes a queued test; BLE may poll without blocking its host. */
enum { SD_IDLE, SD_PENDING, SD_BUSY, SD_NO_CARD, SD_UNMOUNTED, SD_FILE_EXISTS,
       SD_IO_ERROR, SD_MISMATCH, SD_CLEANUP_ERROR, SD_PASS };
static atomic_int sd_test_state;
static atomic_uint mic_levels = ATOMIC_VAR_INIT(UINT32_MAX);

unsigned
recorder_mic_levels(void)
{
   return atomic_load(&mic_levels);
}

const char *
recorder_sd_test(int start)
{
   static const char *const names[] = {"IDLE","PENDING","BUSY","NO_CARD","UNMOUNTED",
      "FILE_EXISTS","IO_ERROR","MISMATCH","CLEANUP_ERROR","PASS"};
   int state = atomic_load(&sd_test_state);
   if (start && state != SD_PENDING)
      atomic_store(&sd_test_state, SD_PENDING);
   return names[start ? SD_PENDING : state];
}

static int
verify_test_file(void)
{
   if (!b.sdpresent) return SD_NO_CARD;
   if (sdusb || b.usbmsc || b.micon || sdfile || b.doformat) return SD_BUSY;
   if (!b.sdmount || !card) return SD_UNMOUNTED;
   char path[sizeof(sd_dir) + 16];
   snprintf(path, sizeof(path), "%s/OMTEST.TMP", sd_dir);
   int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
   if (fd < 0) return errno == EEXIST ? SD_FILE_EXISTS : SD_IO_ERROR;
   unsigned char block[256];
   int result = SD_PASS;
   for (int n = 0; n < 16 && result == SD_PASS; n++) {
      for (unsigned i = 0; i < sizeof(block); i++) block[i] = i ^ n;
      if (write(fd, block, sizeof(block)) != sizeof(block)) result = SD_IO_ERROR;
   }
   if (fsync(fd) != 0) result = SD_IO_ERROR;
   if (close(fd) != 0) result = SD_IO_ERROR;
   if (result == SD_PASS) {
      fd = open(path, O_RDONLY);
      if (fd < 0) result = SD_IO_ERROR;
      else {
         for (int n = 0; n < 16 && result == SD_PASS; n++) {
            if (read(fd, block, sizeof(block)) != sizeof(block)) result = SD_IO_ERROR;
            else for (unsigned i = 0; i < sizeof(block); i++)
               if (block[i] != (i ^ n)) { result = SD_MISMATCH; break; }
         }
         if (close(fd) != 0) result = SD_IO_ERROR;
      }
   }
   if (unlink(path) != 0) return SD_CLEANUP_ERROR;
   return result;
}



void usb_off (void);
void usb_on (void);

void
sd_mount (void)
{
   if (b.sdmount || card)
      return;
   esp_vfs_fat_sdmmc_mount_config_t mount_config = {
      .format_if_mount_failed = b.doformat,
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
   xSemaphoreTake(sd_mutex, portMAX_DELAY);
   window_length = 0;
   if (!b.sdmount) { xSemaphoreGive(sd_mutex); return; }
   jo_t j = jo_object_alloc ();
   jo_string (j, "action", cardstatus = "Unmounted");
   revk_info ("SD", &j);
   esp_vfs_fat_sdcard_unmount (sd_dir, card);
   card = NULL;
   sdmmc_host_deinit ();
   b.sdmount = 0;
   xSemaphoreGive(sd_mutex);
   b.status = 1;
}

void
usb_mount (tinyusb_msc_event_t *event)
{
   b.sdmount = (event->mount_changed_data.is_mounted ? 1 : 0);
   cardstatus = (b.sdmount ? "USB release" : "USB active");
   if (!b.sdmount && b.micon)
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
                       .format_if_mount_failed = false,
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
   int64_t unsynced_start_us = -1;
   char *filename = NULL;
   while (!b.die)
   {
      if (atomic_load (&shutdown_requested) && mic_mode != MIC_RECORD && !sdfile)
      {
         atomic_store (&sd_shutdown_ready, true);
         break;
      }
      int capture = atomic_load (&recording_capture);
      sdrgb = (sdfile ? 'G' : !b.sdpresent ? 'K' : b.sdmount ? 'Y' : 'B');
      if (!sdfile && (capture == CAPTURE_RUNNING || (capture == CAPTURE_DRAINING && sdin != sdout)))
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
         int64_t start_us = esp_timer_get_time ();
         time_t now = time (NULL);
         struct tm t;
         bool clock_valid = now >= 1577836800 && localtime_r (&now, &t);
         if (clock_valid)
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
            if (capture == CAPTURE_DRAINING)
               sdout = sdin;
            usleep (1000000);
            continue;
         }
         FILE *o = fopen (filename, "w+");
         if (!o)
         {
            ESP_LOGE (TAG, "Failed to open file %s", filename);
            free (filename);
            filename = NULL;
            if (capture == CAPTURE_DRAINING)
               sdout = sdin;
         }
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
            unsynced_start_us = clock_valid ? -1 : start_us;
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
      if (sdfile)
      {
         while (sdin != sdout && (!filesize || writebytes < filesize))
         {
            uint64_t a = esp_timer_get_time ();
            fwrite (micaudio[sdout], micsamples * micchannels * micbytes, 1, sdfile);
            writetime += esp_timer_get_time () - a;
            writebytes += micsamples * micchannels * micbytes;
            rec_bytes = writebytes;
            sdout = (sdout + 1) % MICQUEUE;
         }
      }
      if (sdfile && (capture == CAPTURE_DRAINING || writebytes >= filesize || writebytes >= filesync))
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
            if (capture == CAPTURE_RUNNING && writebytes < filesize)
            {                   // Just a sync
               fseek (sdfile, 0, SEEK_END);
               ESP_LOGE (TAG, "Sync %s at %lu", filename, writebytes);
               filesync += sdsynctime * micfreq * micchannels * micbytes;
            } else
            {                   // File close
               ESP_LOGE (TAG, "Recording closed %s at %lu", filename, writebytes);
               int close_result = fclose (sdfile);
               if (!close_result && unsynced_start_us >= 0)
               {
                  struct timeval wall;
                  if (!gettimeofday (&wall, NULL) && wall.tv_sec >= 1577836800)
                  {
                     int64_t elapsed_us = esp_timer_get_time () - unsynced_start_us;
                     time_t start = wall.tv_sec - (elapsed_us + 999999 - wall.tv_usec) / 1000000;
                     struct utimbuf times = {.actime = start, .modtime = start};
                     // FatFs exposes modification time through utime().
                     if (utime (filename, &times))
                        ESP_LOGW (TAG, "Unable to correct recording timestamp for %s: %s", filename, strerror (errno));
                  }
               }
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
      if (capture == CAPTURE_DRAINING && !sdfile && sdin == sdout)
         atomic_store (&recording_capture, CAPTURE_IDLE);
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
   while (!b.die)
   {                            // Loop here as we restart for SIP on/off
      mic_mode_t mode = mic_mode;
      if (!mode)
      {
         xSemaphoreTake (sd_mutex, portMAX_DELAY);
         if (b.micon && b.sdpresent && !atomic_load (&shutdown_requested))
            mic_mode = mode = MIC_RECORD;
         xSemaphoreGive (sd_mutex);
      }
      if (!mode)
      {
         led (sdrgb, 0);
         usleep (100000);
         continue;
      }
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
      if (mode == MIC_RECORD)
      {
         micfreq = micrate;
         micchannels = (micstereo ? 2 : 1);
         micbytes = (micws.set && !gain ? 3 : 2);
         micsamples = micfreq * MICMS / 1000;

      } else if (mode == MIC_TEST)
      {                         // Test if mics work
         micfreq = 8000;
         micchannels = 2;
         micbytes = 2;
         rawbytes = 4;
         gain = 10;             // Fixed levels for testing
         micsamples = 512;
      }
      if (!gain)
         gain = 1;
      if (micbeep)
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
         mic_mode = MIC_IDLE;
         vTaskDelete (NULL);
         return;
      }
      uint8_t phase = 0;
      ESP_LOGE (TAG, "Mic started mode %d, %ld*%d*%d bits at %ldHz - mapped to %d*%d bits", mode, micsamples,
                micchannels, rawbytes * 8, micfreq, micchannels, micbytes * 8);
      if (!beep)
         led ('C', 0);
      if (mode == MIC_RECORD)
         atomic_store (&recording_capture, CAPTURE_RUNNING);
      while (!b.die && mic_mode && (mode != MIC_RECORD || b.micon))
      {
         if (beep)
            led (dark ? 'K' : rgbdim ? 'l' : 'G', --beep);
         size_t n = 0;
         i2s_channel_read (mic_handle, raw ? : micaudio[sdin], micchannels * rawbytes * micsamples, &n, MICMS * 2);
         if (n < micchannels * rawbytes * micsamples)
            continue;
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
               atomic_store(&mic_levels, ((unsigned)l << 16) | (unsigned)r);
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
         case MIC_RECORD:      // These are not as fast as SIP, so do LED
            if (b.micon)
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
      i2s_channel_disable (mic_handle);
      if (mode == MIC_RECORD)
      {
         /* Keep the buffers alive until the SD task has drained the final
          * audio blocks and closed the WAV. */
         atomic_store (&recording_capture, CAPTURE_DRAINING);
         while (atomic_load (&recording_capture) != CAPTURE_IDLE && !b.die)
            usleep (10000);
         mic_mode = MIC_IDLE;
      }
      free (raw);
      for (int i = 0; i < MICQUEUE; i++)
         free (micaudio[i]);
      i2s_del_channel (mic_handle);
      revk_enable_upgrade ();

      ESP_LOGE (TAG, "Mic stopped");
   }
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
      if (morsemessage || tones)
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
   if (adc.set)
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
      if (atomic_load(&sd_test_state) == SD_PENDING)
         atomic_store(&sd_test_state, verify_test_file());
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

         b.status = 1;
      }
      v = revk_gpio_get (vbus);
      if (v != b.vbus)
      {
         b.vbus = v;
         if (v && b.sdpresent)
         {

            if (sdusb)
               usb_on ();
         }
         if (!v && b.sdpresent)
         {

            sd_mount ();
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
      else if (adc.set && isnan (voltage))
         tick = 0;
      if (adc.set && !tick)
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
   adc_oneshot_del_unit (adc_handle);
   vTaskDelete (NULL);
}

static void set_recording(bool enabled)
{
   /* Let any in-flight card read finish before granting the recorder ownership. */
   xSemaphoreTake(sd_mutex, portMAX_DELAY);
   if (enabled && (b.die || atomic_load (&shutdown_requested) || !sd_writer ||
                   !b.sdpresent || !b.sdmount || b.usbmsc))
      ESP_LOGW(TAG, "Recording unavailable: card is missing or busy");
   else if (b.micon != enabled) {
      if (enabled) window_length = 0;
      b.micon = enabled;
      b.status = 1;
   }
   xSemaphoreGive(sd_mutex);
}

static void request_shutdown (void)
{
   set_recording (false);
   atomic_store (&shutdown_requested, true);
#ifdef CONFIG_BT_NIMBLE_ENABLED
   openmic_ble_shutdown ();
#endif
}

static void
tf_boot_pins (void)
{
   ESP_LOGI (TAG, "TF pins after NVS load (-1 = unused): CMD=%d CLK=%d DAT0=%d DAT1=%d DAT2=%d DAT3=%d CD=%d",
             sdcmd.set ? sdcmd.num : -1, sdclk.set ? sdclk.num : -1,
             sddat0.set ? sddat0.num : -1, sddat1.set ? sddat1.num : -1,
             sddat2.set ? sddat2.num : -1, sddat3.set ? sddat3.num : -1, sdcd.set ? sdcd.num : -1);
   if (!sdcmd.set || sdcmd.num != 14)
      return;

   // RevK stores GPIO settings as a uint16_t containing the pin and its flags.
   sdcmd.num = 40;
   uint16_t encoded;
   _Static_assert (sizeof encoded == sizeof sdcmd, "Unexpected RevK GPIO layout");
   memcpy (&encoded, &sdcmd, sizeof encoded);
   const char *ns = *CONFIG_REVK_SETTINGS_NVS ? CONFIG_REVK_SETTINGS_NVS : esp_app_get_description ()->project_name;
   nvs_handle_t handle;
   esp_err_t err = nvs_open (ns, NVS_READWRITE, &handle);
   if (err == ESP_OK)
   {
      err = nvs_set_u16 (handle, "sdcmd", encoded);
      if (err == ESP_OK)
         err = nvs_commit (handle);
      nvs_close (handle);
   }
   if (err == ESP_OK)
      ESP_LOGI (TAG, "TF CMD migrated in NVS: GPIO14 -> GPIO40");
   else
      ESP_LOGE (TAG, "TF CMD using GPIO40 this boot; NVS update failed: %s", esp_err_to_name (err));
}

void
app_main ()
{
   //ESP_LOGE (TAG, "Started");
   revk_boot (NULL);
   tf_boot_pins ();
   /* Recorder uses RevK board settings and GPIO helpers. Its network startup
    * also launches STA, SNTP and OTA maintenance, so only start local services. */
#ifdef CONFIG_REVK_BLINK_LIB
   revk_blink_init ();
#endif
   sd_mutex = xSemaphoreCreateMutex();
   configASSERT(sd_mutex);

#ifdef CONFIG_BT_NIMBLE_ENABLED
   openmic_ble_init ();
#endif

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
   revk_gpio_output (rgbpwr, 1);        // Power on LED
   if (rgbstatus[0].set)
   {
      const char *e = led_strip (&led_status, rgbstatus[0], rgbstatus[1], rgbleds ? : 1, 3, LED_GRB);
      if (e)
         ESP_LOGE (TAG, "Status LED fail %s", e);
   }
   if (rgbsd.set)
   {
      const char *e = led_strip (&led_sd, rgbsd, rgbsd, 1, 3, LED_GRB);
      if (e)
         ESP_LOGE (TAG, "SD LED fail %s", e);
   }
   if (rgblr.set)
   {
      const char *e = led_strip (&led_lr, rgblr, rgblr, 2, 3, LED_GRB);
      if (e)
         ESP_LOGE (TAG, "LR LED fail %s", e);
   }
   if (led_status || led_sd || led_lr)
   {
      const char *e = led_send ();
      if (e)
         revk_ate_fail (e);
   }

   // Tasks
   if (spklrc.set && spkbclk.set && spkdata.set)
      revk_task ("spk", spk_task, NULL, 8);
   if (micdata.set && micclock.set)
      revk_task ("mic", mic_task, NULL, 8);
   if (sdcmd.set && sddat0.set && sdclk.set)
      sd_writer = revk_task ("sd", sd_task, NULL, 16);
   if (chg.set)
      revk_task ("chg", &chg_task, NULL, 4);
   if (irgpio.set)
      ir_start (irgpio, ir_callback);
   // Buttons and LEDs
   revk_gpio_input (button);
   b.press = 15;
   bool press_stopped_recording = false;
   while (!b.die)
   {
      if (atomic_load (&shutdown_requested))
      {
         if (mic_mode != MIC_RECORD && (!sd_writer || atomic_load (&sd_shutdown_ready)))
            b.die = 1;
         else
            usleep (10000);
         continue;
      }
      usleep (100000);

#ifdef CONFIG_BT_NIMBLE_ENABLED
      int ap = openmic_ble_take_ap_request();
      if (ap == 1) {
         esp_err_t err = recorder_ap_start();
         if (err != ESP_OK) ESP_LOGE(TAG, "AP start failed: %s", esp_err_to_name(err));
      } else if (ap == 0) recorder_ap_stop();
      openmic_ble_status_t ble_status = {
         .ap_running = recorder_ap_running(),
         .recording = b.micon,
         .sd_present = b.sdpresent,
         .sd_mounted = b.sdmount,
         .battery_mv = isfinite (voltage) ? (int) voltage : 0,
         .mic_tested = b.mictested,
         .mic_l_ok = b.micokl,
         .mic_r_ok = b.micokr,
         .charging = b.charging,
         .usb_power = b.vbus,
         /* Elapsed time is derived from uptime rather than tracked with a
          * counter, so it stays right across clock changes and does not need a
          * timer of its own. A segment number of zero means no file is open. */
         .record_seg = rec_seg,
         .record_bytes = rec_bytes,
         .record_seconds = (rec_seg && rec_since) ? (uptime () - rec_since) : 0,
         .record_file = rec_name,
      };
      openmic_ble_status_update (&ble_status);
      int request = openmic_ble_take_record_request();
      /* The phone is the best clock available: it is normally network synced,
       * and unlike NTP it works with no WiFi at all. Apply any clock update
       * sent before REC_ON before handing the request to the recorder. */
      uint32_t ble_time;
      if (openmic_ble_time_pending (&ble_time))
      {
         struct timeval tv = {.tv_sec = ble_time };
         if (!settimeofday (&tv, NULL))
            ESP_LOGI (TAG, "Time set from phone");
         else
            ESP_LOGW (TAG, "Unable to set time from phone: %s", strerror (errno));
      }
      if (request >= 0) {
         set_recording(request != 0);
         ESP_LOGI(TAG, "BLE REC_%s: recording=%u mounted=%u", request ? "ON" : "OFF",
                  (unsigned)b.micon, (unsigned)b.sdmount);
      }
#endif

      if (b.status)
      {
         b.status = 0;
         revk_command ("status", NULL);
      }
      if (button.set && revk_gpio_get (button))
      {                         // Pressed
         if (b.press < 15)
            b.press++;
         if (b.press == 14)
         {
            request_shutdown ();
            continue;
         }
         if (b.press == 1 && b.micon)
         {                      // Only a fresh press stops a recording started remotely
            set_recording(false);
            press_stopped_recording = true;
         }
      } else if (b.press)
      {                         // Released
         if (b.press < 15 && !press_stopped_recording)
         {
            if (!b.micon) set_recording(true);
         }
         b.press = 0;
         press_stopped_recording = false;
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
   }
   sd_unmount ();

   recorder_ap_stop();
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
   if (vbus.set && revk_gpio_get (vbus))
   {
      ESP_LOGE (TAG, "Wait USB");
      while (revk_gpio_get (vbus))
      {
         if (button.set && revk_gpio_get (button))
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
