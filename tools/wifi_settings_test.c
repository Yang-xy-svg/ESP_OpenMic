/* Fixture for test_wifi_settings.py. The production parser and handler are
 * inserted at the markers; this is not a second implementation of either. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "jo.h"
int asprintf(char **, const char *, ...);
#define mallocspi malloc
#define ESP_LOGE(...) ((void) 0)
#define REVK_SETTINGS_HAS_BIT
#define REVK_SETTINGS_HAS_STRING
enum { REVK_SETTINGS_STRING, REVK_SETTINGS_BIT };
typedef struct {
   const char *name, *def;
   void *ptr;
   unsigned type, len, dot, group, array, size, bit, malloc, live, secret, fix, dq;
} revk_settings_t;
typedef uint8_t revk_setting_bits_t[1];
static uint8_t revk_settings_bits, nvs_found[1];
static const char *revk_settings_secret = "";
static char *ssid, *pass, *ip;
static revk_settings_t revk_settings[] = {
   {.name="wifissid", .len=8, .dot=4, .group=1, .malloc=1, .live=1, .ptr=&ssid, .def=""},
   {.name="wifipass", .len=8, .dot=4, .group=1, .malloc=1, .live=1, .secret=1, .ptr=&pass, .def=""},
   {.name="wifistart", .len=9, .dot=4, .group=1, .type=REVK_SETTINGS_BIT, .live=1, .def="0"},
   {.name="wifiip", .len=6, .dot=4, .group=1, .malloc=1, .ptr=&ip, .def=""},
   {0}
};
static int restarts, writes, enables, disables;
static bool fail_write, pending_set, pending_on, pending_off;
static bool wifi_running, wifi_credentials_changed;
static bool transfer_ap_selected, transfer_ap_running;
static int ap_stops;
static int revk_transfer_ap(bool enabled) { assert(!enabled); ap_stops++; return 0; }
static const char *next_ssid = "new network", *next_pass = "new,password";
static const char *load_value(revk_settings_t *s, const char *v, int index, void *out)
{
   (void) index;
   if (s->malloc) *(char **)out = strdup(v ? v : "");
   else *(uint8_t *)out = v && (!strcmp(v, "true") || !strcmp(v, "1"));
   return NULL;
}
static int value_cmp(revk_settings_t *s, void *a, void *b)
{
   return s->malloc ? strcmp(*(char **)a, *(char **)b) : *(uint8_t *)a != *(uint8_t *)b;
}
static const char *nvs_put(revk_settings_t *s, int index, void *v)
{
   (void) index; (void) v;
   if (fail_write) return "NVS write failed";
   nvs_found[0] |= 1 << (s - revk_settings);
   writes++;
   return NULL;
}
static const char *nvs_erase(revk_settings_t *s, const char *tag)
{
   (void) tag;
   nvs_found[0] &= ~(1 << (s - revk_settings));
   return NULL;
}
static void revk_restart(int delay, const char *format, ...)
{
   (void) delay; (void) format;
   restarts++;
}
/* PRODUCTION_STORE */
#define revk_setting(j) revk_settings_store(j, NULL, 0)
/* PRODUCTION_HELPER */
static bool take(bool *flag) { bool value = *flag; *flag = false; return value; }
static bool openmic_ble_wifi_on_requested(void) { return take(&pending_on); }
static bool openmic_ble_wifi_off_requested(void) { return take(&pending_off); }
static bool openmic_ble_wifi_credentials(char *s, size_t sl, char *p, size_t pl)
{
   if (!take(&pending_set)) return false;
   snprintf(s, sl, "%s", next_ssid);
   snprintf(p, pl, "%s", next_pass);
   return true;
}
static void revk_disable_wifi(void) { disables++; }
static void revk_enable_wifi(void)
{
   assert(!strcmp(ssid, next_ssid));
   assert(!strcmp(pass, next_pass));
   enables++;
}
static void loop(void)
{
/* PRODUCTION_HANDLER */
}
static void reset(void)
{
   free(ssid); free(pass); free(ip);
   ssid = strdup("old network"); pass = strdup("old password"); ip = strdup("192.168.1.40/24");
   revk_settings_bits = 1;
   nvs_found[0] = 15;
   restarts = writes = enables = disables = 0;
   pending_set = pending_on = pending_off = fail_write = false;
   wifi_running = true; wifi_credentials_changed = false;
   transfer_ap_selected = transfer_ap_running = false; ap_stops = 0;
}
int main(void)
{
   reset();
   /* Reproduce the previous payload: the omitted static IP schedules reboot,
    * and the omitted start flag silently turns off. */
   jo_t j = jo_parse_str("{\"wifi\":{\"ssid\":\"new network\",\"pass\":\"new,password\"}}");
   assert(openmic_store_settings(j));
   assert(restarts == 1 && revk_settings_bits == 0);

   for (int initially_on = 0; initially_on <= 1; initially_on++)
   {
      reset(); revk_settings_bits = initially_on; wifi_running = initially_on;
      pending_set = true; loop();
      assert(!strcmp(ssid, next_ssid) && !strcmp(pass, next_pass));
      assert(!strcmp(ip, "192.168.1.40/24"));
      assert(revk_settings_bits == initially_on && wifi_running == initially_on);
      assert(restarts == 0 && enables == 0 && disables == 0 && writes == 2);
      pending_on = true; loop();
      assert(enables == 1 && wifi_running && revk_settings_bits == 1);
      pending_off = true; loop();
      assert(!wifi_running && revk_settings_bits == 0);
      assert(!strcmp(ssid, next_ssid) && !strcmp(pass, next_pass) && restarts == 0);
   }
   reset(); pending_set = pending_on = true; loop();
   assert(enables == 1 && restarts == 0 && wifi_running);
   reset(); transfer_ap_selected = transfer_ap_running = true;
   pending_set = pending_on = true; loop();
   assert(ap_stops == 1 && !transfer_ap_selected && !transfer_ap_running && enables == 1);
   reset(); next_pass = ""; pending_set = true; loop();
   assert(!*pass && restarts == 0);
   int saved_writes = writes;
   pending_set = true; loop();
   assert(writes == saved_writes && restarts == 0);
   reset(); fail_write = pending_set = true; loop();
   assert(!wifi_credentials_changed && enables == 0 && restarts == 0);
   reset(); revk_settings_bits = 0; wifi_running = false;
   fail_write = pending_on = true; loop();
   assert(enables == 0 && !wifi_running);
   reset(); next_ssid = ""; pending_set = true; loop();
   assert(writes == 0 && !wifi_credentials_changed);
   puts("PASS: legacy reboot reproduced; save/on/off isolated; existing settings preserved; ordering, open network, repeat, and failure cases checked.");
   free(ssid); free(pass); free(ip);
   return 0;
}
