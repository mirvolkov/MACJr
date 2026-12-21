/*
 * The SDK's tasks with their stacks in PSRAM (internal RAM is short with
 * Wi-Fi up): neither touches flash itself, all of that is keystore.c's
 * task. Two SDK files are built with names changed (apps/Makefile):
 *
 *  - hap_platform_httpd.c with -Dhttpd_start=hk_httpd_start: the HTTP
 *    server's stack (task_caps) is PSRAM;
 *  - esp_hap_main.c with -DxTaskCreatePinnedToCore=hk_task_create
 *    -DvTaskDelete=hk_task_delete: the HAP loop's task is made and ended
 *    here, with its stack in PSRAM.
 */
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define PSRAM (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

BaseType_t hk_task_create(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                          TaskHandle_t *out, BaseType_t core) {
  return xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, out, core, PSRAM);
}

void hk_task_delete(TaskHandle_t task) {
  vTaskDeleteWithCaps(task);
}

/* The HTTP server: hap_platform_httpd.c is built with
 * -Dhttpd_start=hk_httpd_start, its config as the SDK sets it. */
esp_err_t hk_httpd_start(httpd_handle_t *handle, httpd_config_t *config) {
  config->task_caps = PSRAM;
  return httpd_start(handle, config);
}
