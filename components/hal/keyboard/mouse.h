#ifndef MACJR_MOUSE_H
#define MACJR_MOUSE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The pointer: a mouse's moves and buttons, one queue of events for the
 * program that draws a pointer (a graphic shell, apps/explorer). A USB mouse
 * (usbdev, usb_mouse.c) feeds it, and a program (apps/remote) posts the
 * events a host sends over the USB shell. Relative moves (a mouse) and absolute
 * positions (a tablet, a remote control) both: the reader keeps the pointer
 * on its screen. Events are dropped once MOUSE_QUEUE_LEN wait unread.
 */
#define MOUSE_LEFT   1 /* buttons, as bits */
#define MOUSE_RIGHT  2
#define MOUSE_MIDDLE 4
#define MOUSE_QUEUE_LEN 64

typedef struct {
  int16_t x, y;    /* a move by (x, y) pixels, or to (x, y) if `absolute` */
  uint8_t buttons; /* MOUSE_* held down after this event */
  bool absolute;
  uint32_t ms;     /* when it happened, ms since boot (sys_millis()): set by
                      mouse_post(), for telling a double click however late
                      the reader gets to it */
} mouse_event_t;

/* Queue an event (its `ms` is filled in). Any task. False if the queue is
 * full. */
bool mouse_post(const mouse_event_t *ev);

/* The next event, false if none waits. Drops what came before the first
 * call: a reader starting up gets no stale clicks. */
bool mouse_get(mouse_event_t *ev);

/* Forget every event waiting (a reader ending). */
void mouse_flush(void);

#ifdef __cplusplus
}
#endif

#endif
