/*
 * The pointer's event queue (keyboard.h): whoever moves the pointer posts,
 * the program that draws it takes them in order. No device behind it yet;
 * a USB mouse (usbdev) is to post here as a USB keyboard injects keys.
 */
#include "keyboard.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_timer.h"

static QueueHandle_t s_q;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_read; /* a reader has taken events: posts before that are stale */

static QueueHandle_t queue(void) {
  if (s_q) {
    return s_q;
  }
  QueueHandle_t q = xQueueCreate(MOUSE_QUEUE_LEN, sizeof(mouse_event_t));
  taskENTER_CRITICAL(&s_init_mux);
  if (!s_q) {
    s_q = q;
    q = NULL;
  }
  taskEXIT_CRITICAL(&s_init_mux);
  if (q) {
    vQueueDelete(q); /* another task made it first */
  }
  return s_q;
}

bool mouse_post(const mouse_event_t *ev) {
  QueueHandle_t q = queue();
  if (!q || !ev) {
    return false;
  }
  mouse_event_t e = *ev;
  e.ms = (uint32_t)(esp_timer_get_time() / 1000);
  return xQueueSend(q, &e, 0) == pdTRUE;
}

bool mouse_get(mouse_event_t *ev) {
  QueueHandle_t q = queue();
  if (!q || !ev) {
    return false;
  }
  if (!s_read) {
    s_read = true;
    xQueueReset(q);
    return false;
  }
  return xQueueReceive(q, ev, 0) == pdTRUE;
}

void mouse_flush(void) {
  if (s_q) {
    xQueueReset(s_q);
  }
  s_read = false;
}
