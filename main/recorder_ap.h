#pragma once
#include <stdbool.h>
#include "esp_http_server.h"

bool recorder_ap_running(void);
esp_err_t recorder_ap_start(void);
void recorder_ap_stop(void);
esp_err_t recorder_http_list(httpd_req_t *req);
esp_err_t recorder_http_download(httpd_req_t *req);
