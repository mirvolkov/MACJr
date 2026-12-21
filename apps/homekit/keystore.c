/*
 * The SDK's keystore (hap_platform_keystore.h, in place of its
 * hap_platform_keystore.c): pairings, keys and the config number in NVS.
 *
 * Every NVS call runs on one small task of ours, "hk-flash", whose stack is
 * in internal RAM: a flash access turns the cache off, and IDF stops the
 * board if the task doing it has its stack in PSRAM. With the flash work
 * here, the SDK's big tasks (the HTTP server, the HAP loop: port.c) keep
 * their stacks in PSRAM, and HomeKit fits in the internal RAM the board
 * has with Wi-Fi up. The caller waits for its job; one job at a time.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "homekit.h"
#include "nvs.h"
#include "nvs_flash.h"

#define FLASH_STACK 4096 /* NVS's own needs, with room */

typedef enum { J_INIT, J_GET, J_SET, J_DELETE, J_DELETE_NS, J_ERASE } job_kind_t;

typedef struct {
  job_kind_t kind;
  const char *part, *ns, *key;
  uint8_t *out;        /* J_GET */
  size_t *out_size;    /* J_GET: room in, length out */
  const uint8_t *in;   /* J_SET */
  size_t in_len;
  int ret;
} job_t;

static QueueHandle_t s_jobs;     /* job_t *; NULL tells the task to end */
static SemaphoreHandle_t s_done; /* the task finished a job (or itself) */
static SemaphoreHandle_t s_lock; /* one caller at a time */
static TaskHandle_t s_task;

/* An NVS handle's job: open, the work, commit if it wrote, close. */
static esp_err_t with_handle(job_t *j) {
  nvs_handle_t h;
  bool ro = j->kind == J_GET;
  esp_err_t err = nvs_open_from_partition(j->part, j->ns, ro ? NVS_READONLY : NVS_READWRITE, &h);
  if (err != ESP_OK) {
    return err;
  }
  switch (j->kind) {
  case J_GET:
    err = nvs_get_blob(h, j->key, j->out, j->out_size);
    break;
  case J_SET:
    err = nvs_set_blob(h, j->key, j->in, j->in_len);
    break;
  case J_DELETE:
    err = nvs_erase_key(h, j->key);
    break;
  default:
    err = nvs_erase_all(h);
    break;
  }
  if (err == ESP_OK && !ro) {
    err = nvs_commit(h);
  }
  nvs_close(h);
  return err;
}

static int do_job(job_t *j) {
  esp_err_t err;
  switch (j->kind) {
  case J_INIT:
    err = nvs_flash_init_partition(j->part);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
      err = nvs_flash_erase_partition(j->part);
      if (err == ESP_OK) {
        err = nvs_flash_init_partition(j->part);
      }
    }
    break;
  case J_ERASE:
    err = nvs_flash_erase_partition(j->part);
    break;
  default:
    err = with_handle(j);
    break;
  }
  return err == ESP_OK ? 0 : -1;
}

static void flash_task(void *arg) {
  job_t *j;
  for (;;) {
    if (xQueueReceive(s_jobs, &j, portMAX_DELAY) != pdTRUE) {
      continue;
    }
    if (!j) {
      break;
    }
    j->ret = do_job(j);
    xSemaphoreGive(s_done);
  }
  s_task = NULL;
  xSemaphoreGive(s_done);
  vTaskDelete(NULL);
}

/* The first job starts the task: in hap_init(), before the SDK has tasks. */
static bool start(void) {
  if (s_task) {
    return true;
  }
  if (!s_jobs) {
    s_jobs = xQueueCreate(1, sizeof(job_t *));
    s_done = xSemaphoreCreateBinary();
    s_lock = xSemaphoreCreateMutex();
    if (!s_jobs || !s_done || !s_lock) {
      return false;
    }
  }
  return xTaskCreatePinnedToCore(flash_task, "hk-flash", FLASH_STACK, NULL, 5, &s_task, tskNO_AFFINITY) == pdPASS;
}

static int run(job_t *j) {
  if (!start()) {
    return -1;
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  job_t *p = j;
  xQueueSend(s_jobs, &p, portMAX_DELAY);
  xSemaphoreTake(s_done, portMAX_DELAY);
  xSemaphoreGive(s_lock);
  return j->ret;
}

void homekit_flash_stop(void) {
  if (!s_task) {
    return;
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  job_t *none = NULL;
  xQueueSend(s_jobs, &none, portMAX_DELAY);
  xSemaphoreTake(s_done, portMAX_DELAY);
  xSemaphoreGive(s_lock);
}

/* ---- hap_platform_keystore.h --------------------------------------------- */

char *hap_platform_keystore_get_nvs_partition_name(void) {
  return CONFIG_HAP_PLATFORM_DEF_NVS_RUNTIME_PARTITION;
}

char *hap_platform_keystore_get_factory_nvs_partition_name(void) {
  return CONFIG_HAP_PLATFORM_DEF_NVS_FACTORY_PARTITION;
}

int hap_platform_keystore_init_partition(const char *part_name, bool read_only) {
  job_t j = {.kind = J_INIT, .part = part_name};
  return run(&j);
}

int hap_platform_keystore_get(const char *part_name, const char *name_space, const char *key, uint8_t *val,
                              size_t *val_size) {
  job_t j = {.kind = J_GET, .part = part_name, .ns = name_space, .key = key, .out = val, .out_size = val_size};
  return run(&j);
}

int hap_platform_keystore_set(const char *part_name, const char *name_space, const char *key, const uint8_t *val,
                              const size_t val_len) {
  job_t j = {.kind = J_SET, .part = part_name, .ns = name_space, .key = key, .in = val, .in_len = val_len};
  return run(&j);
}

int hap_platform_keystore_delete(const char *part_name, const char *name_space, const char *key) {
  job_t j = {.kind = J_DELETE, .part = part_name, .ns = name_space, .key = key};
  return run(&j);
}

int hap_platform_keystore_delete_namespace(const char *part_name, const char *name_space) {
  job_t j = {.kind = J_DELETE_NS, .part = part_name, .ns = name_space};
  return run(&j);
}

int hap_platfrom_keystore_erase_partition(const char *part_name) { /* sic, the SDK's name */
  job_t j = {.kind = J_ERASE, .part = part_name};
  return run(&j);
}
