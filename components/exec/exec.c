/*
 * Processes: ELF programs (or programs built into the firmware) running
 * in tasks of their own on CPU1. Espressif's elf_loader does the ELF work
 * -- it copies the sections into PSRAM, applies the relocations, binds the
 * program's calls to the symbols the firmware registered, and syncs the
 * caches so that the code can be fetched through the instruction bus
 * alias of that PSRAM.
 *
 * The kernel is the firmware on CPU0 (app_main, the boot menu, the
 * "kernel" task here). It spawns processes, and so can a process: up to
 * EXEC_MAX_PROCS at a time. A process spawned by the kernel gets PID 1, 2,
 * 3...; one spawned by process P gets P * 10 + 1, P * 10 + 2... (11, 12,
 * 111, 213), the lowest number its parent has free. PID 0 is the kernel.
 *
 * Terminals: a process runs on a terminal -- the board's (its panel tty
 * and keyboard) or a remote one (exec_term_add(): an SSH session's tty and
 * key source). It draws on the tty it was given, which its children share,
 * and reads the keys of its terminal: open() of KBD_DEV_PATH in a process
 * of a remote terminal gives that terminal's key source. The monitor and
 * the system's chords are the board's only.
 *
 * FILO, per terminal: the newest process still running on a terminal is
 * its active one. It gets the terminal's keys (sys_getkey(), read() of
 * /dev/tty); the ones it covers are in the background (Lifecycle, below). A
 * process spawned in the background (SYS_SPAWN_BG) is never the active
 * one: the keys stay with its parent.
 *
 * Ending: a process ends when main() returns or it calls sys_exit()
 * (longjmp() back here). Its children are killed first, then the
 * descriptors it left open are closed and the ELF unloaded. It stays a
 * zombie (its exit code kept) until its parent reaps it with wait(), or
 * until the parent ends too. What the programs take from the whole system
 * (USB, the SD card, PWM and ADC, the monitor key) is given back when the
 * last process ends.
 *
 * Signals: the kernel raises a signal for a process by setting its bit
 * in the process's pending set (sig_raise()); the process's own task
 * delivers it at its next safe point (sig_check()), where it holds no
 * lock. EXEC_SIG_KILL ends it; EXEC_SIG_BG and EXEC_SIG_FG are its
 * lifecycle.
 *
 * Lifecycle: a process is active while it is the top of its terminal
 * (active(): the newest one in the foreground), or, if spawned in the
 * background, while its parent is (up the tree: a Pool worker runs while
 * its parent does). The others are in the background. The kernel looks
 * again whenever a process starts or ends, and every SIG_POLL_MS
 * (lifecycle_update()); for one whose state changed it raises EXEC_SIG_BG
 * or EXEC_SIG_FG, and at its next safe point the process's handler
 * (sys_onstate()) is told: SYS_STATE_BG, SYS_STATE_ACTIVE.
 *
 * With EXEC_SUSPEND_BG (off for now) a process going to the background
 * also suspends its own task at that safe point (vTaskSuspend(NULL)),
 * holding no lock -- the kernel can't suspend it from outside: it might be
 * holding the tty, a pipe's turn or the heap, and the process on top would
 * wait for them. The kernel resumes it once it is active again, or is
 * killed, and the blocking call goes on. A resume that comes before the
 * task has quite suspended itself is tried again at the next tick. The
 * tasks a process started itself keep running.
 *
 * Keys: only the top of a terminal gets them, however it reads them --
 * sys_getkey() and /dev/tty (take_key()), its own descriptors of
 * /dev/kbrd (kbd_wait(), exec_select()), keyboard_key_down(). A covered
 * one waits; what its /dev/kbrd descriptors got meanwhile was meant for
 * the one on top and is dropped once the keys are its again (kbd_gate()).
 *
 * Killing: exec_kill() raises EXEC_SIG_KILL for the process and all its
 * descendants, and returns once they are gone. Each ends at its next
 * blocking call --
 * read(), select(), the delays, sys_getkey(), wait() -- which wait in
 * slices of SIG_POLL_MS and check in between, and cleans up like any
 * other ending, or before its next call on a file. One that hasn't ended
 * KILL_GRACE_MS later and isn't blocked in a firmware call or inside one on
 * a file is computing in a loop: the kernel task
 * deletes its task where it stands and cleans up for it (children first)
 * -- unless it has already ended and is cleaning up (`ending`), which can
 * take longer than that. F and Cx pressed together kill the active
 * process. The kernel can't be killed. Exit code of a killed one:
 * EXEC_KILLED.
 *
 * Standard streams: descriptors 0, 1 and 2 of a process are its tty, one
 * descriptor of /dev/tty (ttydev.c) opened for it, so write(1, ...) and
 * read(0, ...) reach the screen and the keys, and printf(), vprintf(),
 * puts() and putchar() print there (the firmware's own stdout stays the
 * serial console). close() of 0..2 does nothing.
 *
 * Exit handlers: a program's atexit() handlers run when its process ends,
 * however it ends -- main() returns, sys_exit(), a kill at a blocking call,
 * or its task deleted (then in the kernel's task, which is why a handler
 * must only give back: free(), close()). That is how a program gets back
 * memory it took with malloc(), which the kernel doesn't track: upython
 * frees its Python heap so.
 *
 * Descriptors are the whole system's (the VFS has one table): a process's
 * table here only says which it must close when it ends. sys_spawn_ex()
 * moves some from the parent's table to the child's, and that is how a
 * child gets an end of a pipe (pipedev.c) without a race: the parent
 * opens it again for the child (sys_dup()) and hands that descriptor
 * over, and the child is told its number.
 */
#include "esp_attr.h"
#include "exec.h"
#include "exec_exports.h"
#include "exec_priv.h"
#include "hwdev.h"
#include "pipedev.h"
#include "ttydev.h"

#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/termios.h>
#include <unistd.h>

#include "esp_elf.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "private/elf_symbol.h"
#include "db.h"
#include "logdev.h"
#include "keyboard.h"
#include "macjr.h"
#include "mic.h"
#include "monitor.h"
#include "usbdev.h"

static const char *TAG = "exec";

#define KEY_MENU KEY_ESC /* Cx */

_Static_assert(SYS_KEY_ENTER == KEY_MK_ENTER && SYS_KEY_ESC == KEY_ESC,
               "macjr.h key codes out of sync with keyboard.h");

#define SIG_POLL_MS  EXEC_SIG_POLL_MS /* slice of a blocking call between safe points */
/* Suspend a process's task while it is in the background (Lifecycle,
 * above). Off: it keeps running, told only (sys_onstate()), without keys. */
#ifndef EXEC_SUSPEND_BG
#define EXEC_SUSPEND_BG 0
#endif
#define KILL_GRACE_MS 1000 /* before a process that doesn't wait is deleted */

/* Proactive stack guard: a task stack overflow is caught only by the canary
 * at the next context switch, whose hook panics and reboots the whole board.
 * So the kernel watches each process's stack high-water mark and kills one
 * that has come within STACK_GUARD_BYTES of the end first -- a clean,
 * per-process kill instead of a reboot. uxTaskGetStackHighWaterMark() scans
 * the unused stack, so it runs at ~1 Hz (every STACK_GUARD_TICKS kernel
 * ticks), not every tick. It catches gradual growth (recursion, big locals),
 * not a single frame that leaps past the margin between two checks. */
#define STACK_GUARD_BYTES 512
#define STACK_GUARD_TICKS 20 /* ~1 s at SIG_POLL_MS = 50 ms */

/* Heap-headroom guard: one shared heap, so a program that allocates without
 * bound would leave nothing for new programs or for any runtime allocation.
 * On the same ~1 Hz pass the kernel reads the free heap and, if it has sunk
 * below a reserve the system needs, kills the foreground process -- the
 * likely hog (with one shared heap there is no per-process accounting to be
 * sure, which is why it is the frontmost, interactive one). The reserves sit
 * far below normal free levels (a running upython holds ~1 MB of PSRAM and
 * leaves megabytes), so this fires only near real exhaustion. free_size() is
 * a counter read, not a scan, so the check is almost free. */
#define HEAP_RESERVE_SPIRAM   (256 * 1024)
#define HEAP_RESERVE_INTERNAL (48 * 1024)
#define MAX_FDS       32   /* descriptors a process may have open (EMFILE past it) */
#define MAX_CHILDREN  9    /* child numbers 1..9: the last digit of a PID */
#define KERNEL_PRIORITY 2  /* the kernel task, on CPU0 */
#define MAX_GIVE_FDS  16   /* descriptors sys_spawn_ex() hands over */
#define MAX_KBD_FDS   4    /* of /dev/kbrd, kept out of a covered process's reach */
#define MAX_ATEXIT    8    /* atexit() handlers of a process */
#define MAX_THREADS   8    /* tasks a process may start (xTaskCreate...) */
#define MAX_TERMS     (1 + EXEC_MAX_REMOTE) /* the board's and the remote ones */
#define TERM_BOARD    0

_Static_assert(SYS_PIPE_BUF == PIPE_SIZE, "macjr.h SYS_PIPE_BUF out of sync with pipedev.h");

typedef enum {
  P_FREE,    /* slot unused */
  P_LOADING, /* spawn() is loading it: counts, but has no task yet */
  P_RUN,     /* its task runs it */
  P_ENDED,   /* zombie: ended, cleaned up, waiting for wait() */
} pstate_t;

typedef struct {
  pstate_t state;
  int pid, ppid;
  uint32_t seq;        /* spawn order: the newest running one is active */
  bool bg;             /* in the background: never the active one (SYS_SPAWN_BG) */
  TaskHandle_t task;
  bool psram_stack;    /* its task was made with ...WithCaps(): delete it so */
  char name[configMAX_TASK_NAME_LEN];
  macjr_tty_t *tty;
  int term;            /* its terminal: s_terms[] index */
  macjr_main_t entry;
  esp_elf_t elf;       /* the program loaded, if `loaded` */
  bool loaded;
  int argc;
  char **argv;         /* a copy: one malloc() block */
  int std;             /* its descriptor of /dev/tty: what 0..2 stand for */
  int fds[MAX_FDS];    /* its open descriptors, -1 = free */
  void (*atexit_fns[MAX_ATEXIT])(void); /* atexit(): run at its end, however it ends */
  int n_atexit;
  /* The tasks it started (exec_xTaskCreatePinnedToCore()), NULL = free.
   * Their code is the program's: one still there when it ends is
   * deleted before the program is unloaded (finish()). */
  TaskHandle_t threads[MAX_THREADS];
  bool thread_caps[MAX_THREADS]; /* made with ...WithCaps(): deleted so */
  jmp_buf exit_jmp;
  int status;          /* exit code */
  /* Signals raised and not yet delivered (EXEC_SIG_*): sig_raise() sets
   * them, sig_check() delivers them in the process's own task, at its next
   * safe point. */
  volatile uint32_t sigpending;
  int64_t kill_us;     /* when EXEC_SIG_KILL was raised */
  /* Lifecycle: the state the kernel last gave it (true: active), whether
   * its task is suspended in park() for the background, its handler
   * (sys_onstate()) and whether that is running now. */
  volatile bool want_fg;
  volatile bool parked;
  bool told_fg;        /* the state its handler was told last: active */
  sys_state_fn onstate;
  bool in_handler;
  /* Its descriptors of /dev/kbrd (-1 = free), and whether it had the keys
   * when it last looked (kbd_gate()). */
  int kbd_fds[MAX_KBD_FDS];
  bool had_keys;
  /* It has ended (returned or sys_exit()) and its task is cleaning up
   * after it: no forced kill from now on. Stopping USB alone can take
   * longer than KILL_GRACE_MS, and a task deleted in the middle of that
   * leaves the card lock or the TinyUSB stop half done. */
  volatile bool ending;
  /* It is inside a file call (io_begin()): no forced kill either, a task
   * deleted in the middle of a transfer leaves the card stuck. */
  volatile bool in_io;
} proc_t;

/* A terminal: the board's (TERM_BOARD, any tty not added) or a remote one. */
typedef struct {
  bool used;
  macjr_tty_t *tty; /* a remote one's; NULL for the board's */
  int src;          /* its key source (keyboard.h) */
  int kbd;          /* its active process's keys (one queue for all of them) */
  int owner;        /* PID that read them last: a new one drops the rest */
} term_t;

static EXT_RAM_BSS_ATTR proc_t s_procs[EXEC_MAX_PROCS]; /* PSRAM: task code only */
static term_t s_terms[MAX_TERMS] = {[TERM_BOARD] = {.used = true, .kbd = -1, .owner = -1}};
static SemaphoreHandle_t s_lock; /* the table's states, PIDs, tasks; the terminals */
static uint32_t s_seq;
static bool s_card_taken;    /* a program took the SD card away from the filesystem */

/* ---- the process table ---------------------------------------------- */

static void lock(void) {
  xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void) {
  xSemaphoreGive(s_lock);
}

/* The process the calling task runs, NULL in the kernel. */
static proc_t *current(void) {
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    if (s_procs[i].state == P_RUN && s_procs[i].task == self) {
      return &s_procs[i];
    }
  }
  return NULL;
}

/* The process the calling task belongs to: its own task or one it
 * started. NULL in the kernel and in the firmware's tasks. */
static proc_t *owner(void) {
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    proc_t *p = &s_procs[i];
    if (p->state != P_RUN) {
      continue;
    }
    if (p->task == self) {
      return p;
    }
    for (int t = 0; t < MAX_THREADS; t++) {
      if (p->threads[t] == self) {
        return p;
      }
    }
  }
  return NULL;
}

static proc_t *find(int pid) {
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    if (s_procs[i].state != P_FREE && s_procs[i].pid == pid) {
      return &s_procs[i];
    }
  }
  return NULL;
}

/* The newest running process in the foreground of terminal `term`: it
 * gets its keys. NULL if none (only background ones run). */
static proc_t *active(int term) {
  proc_t *best = NULL;
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    proc_t *p = &s_procs[i];
    if (p->state == P_RUN && !p->bg && p->term == term && (!best || p->seq > best->seq)) {
      best = p;
    }
  }
  return best;
}

/* True if `p` is `anc` or descends from it. */
static bool descends(const proc_t *p, int anc) {
  for (int pid = p->pid; pid > 0; pid /= 10) {
    if (pid == anc) {
      return true;
    }
  }
  return false;
}

static int live_children(const proc_t *p) {
  int n = 0;
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    pstate_t st = s_procs[i].state;
    if ((st == P_RUN || st == P_LOADING) && s_procs[i].ppid == p->pid) {
      n++;
    }
  }
  return n;
}

/* ---- signals --------------------------------------------------------- */

/* sigpending is set by other tasks (the kernel's, a killer's) and taken
 * by the process's own one: changes go under this spinlock, so a bit set
 * while another is taken isn't lost. A read of the word alone needs none. */
static portMUX_TYPE s_sig_mux = portMUX_INITIALIZER_UNLOCKED;

/* Raise signals `sigs` for `p`: delivered at its next safe point. */
static void sig_raise(proc_t *p, uint32_t sigs) {
  portENTER_CRITICAL(&s_sig_mux);
  p->sigpending |= sigs;
  portEXIT_CRITICAL(&s_sig_mux);
}

static bool sig_is_pending(const proc_t *p, uint32_t sigs) {
  return (p->sigpending & sigs) != 0;
}

static bool killed(const proc_t *p) {
  return sig_is_pending(p, EXEC_SIG_KILL);
}

/* Take signal `sig` off `p`'s pending set: true if it was there. */
static bool sig_take(proc_t *p, uint32_t sig) {
  portENTER_CRITICAL(&s_sig_mux);
  bool was = (p->sigpending & sig) != 0;
  p->sigpending &= ~sig;
  portEXIT_CRITICAL(&s_sig_mux);
  return was;
}

/* ---- lifecycle -------------------------------------------------------- */

/* Should `p` be active: the top of its terminal, or, spawned in the
 * background, its parent active (the kernel always is). Under the lock. */
static bool should_be_active(const proc_t *p) {
  for (int hops = 0; p->bg && hops < EXEC_MAX_PROCS; hops++) {
    const proc_t *parent = p->ppid == EXEC_PID_KERNEL ? NULL : find(p->ppid);
    if (!parent || parent->state != P_RUN) {
      return true;
    }
    p = parent;
  }
  return !p->bg && active(p->term) == p;
}

/* Give every process the state it should have: raise EXEC_SIG_BG or
 * EXEC_SIG_FG where it changed, and resume a suspended one that is active
 * again, or killed. Under the lock. */
static void lifecycle_update(void) {
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    proc_t *p = &s_procs[i];
    if (p->state != P_RUN || !p->task) {
      continue;
    }
    bool fg = should_be_active(p);
    if (fg != p->want_fg) {
      p->want_fg = fg;
      portENTER_CRITICAL(&s_sig_mux);
      if (!fg) {
        p->sigpending = (p->sigpending & ~EXEC_SIG_FG) | EXEC_SIG_BG;
      } else if (p->sigpending & EXEC_SIG_BG) {
        p->sigpending &= ~EXEC_SIG_BG; /* back before it knew: nothing to tell */
      } else {
        p->sigpending |= EXEC_SIG_FG;
      }
      portEXIT_CRITICAL(&s_sig_mux);
    }
    if ((fg || killed(p)) && p->parked && eTaskGetState(p->task) == eSuspended) {
      vTaskResume(p->task);
    }
  }
}

/* Tell the process its new state, if it has a handler. */
static void state_notify(proc_t *p, int state) {
  if (p->onstate) {
    p->in_handler = true;
    p->onstate(state);
    p->in_handler = false;
  }
}

#if EXEC_SUSPEND_BG
/* Suspend the calling process's task until it is active again or killed. */
static void park(proc_t *p) {
  while (!p->want_fg && !killed(p)) {
    p->parked = true;
    vTaskSuspend(NULL); /* lifecycle_update() resumes it */
    p->parked = false;
  }
}
#endif

sys_state_fn sys_onstate(sys_state_fn fn) {
  proc_t *p = current();
  if (!p) {
    return NULL;
  }
  sys_state_fn before = p->onstate;
  p->onstate = fn;
  return before;
}

/* Ask `pid` and all its descendants to end. Under the lock. */
static void mark_kill(int pid) {
  int64_t now = esp_timer_get_time();
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    proc_t *p = &s_procs[i];
    if (p->state == P_RUN && !killed(p) && descends(p, pid)) {
      p->kill_us = now;
      sig_raise(p, EXEC_SIG_KILL);
      if (p->parked && p->task && eTaskGetState(p->task) == eSuspended) {
        vTaskResume(p->task); /* suspended in the background: wake it to end */
      }
    }
  }
}

/* ---- descriptors and safe points ------------------------------------ */

/* Note that the process opened (or closed) `fd`. False if its table is
 * full: it may not have more than MAX_FDS open. */
static bool fd_track(int fd, bool open) {
  proc_t *p = current();
  if (!p) {
    return true;
  }
  for (int i = 0; i < MAX_FDS; i++) {
    if (p->fds[i] == (open ? -1 : fd)) {
      p->fds[i] = open ? fd : -1;
      return true;
    }
  }
  if (open) {
    ESP_LOGW(TAG, "%s (pid %d): more than %d descriptors open", p->name, p->pid, MAX_FDS);
  }
  return !open;
}

/* Move descriptor `fd` from `from`'s table to `to`'s. False if `from`
 * doesn't have it, or `to` has no room. */
static bool fd_move(proc_t *from, proc_t *to, int fd) {
  int at = -1, room = -1;
  for (int i = 0; i < MAX_FDS; i++) {
    if (from->fds[i] == fd && at < 0) {
      at = i;
    }
    if (to->fds[i] == -1 && room < 0) {
      room = i;
    }
  }
  if (at < 0 || room < 0) {
    return false;
  }
  from->fds[at] = -1;
  to->fds[room] = fd;
  return true;
}

/* Close what the process left open. */
static void fds_close_all(proc_t *p) {
  for (int i = 0; i < MAX_FDS; i++) {
    if (p->fds[i] >= 0) {
      close(p->fds[i]);
      p->fds[i] = -1;
    }
  }
}

/* The signal dispatcher. A safe point -- a blocking call between its
 * waits, holding no lock -- delivers the signals pending for the process,
 * in its own task: EXEC_SIG_KILL ends it (sys_exit(), nothing after it
 * runs); EXEC_SIG_BG and EXEC_SIG_FG tell its handler the new state (with
 * EXEC_SUSPEND_BG it is suspended here in between). Nothing in the
 * kernel. Not once it is ending: its atexit() handlers may wait (for the
 * tasks it started to stop) without being cut short. Within its state
 * handler only a kill: the handler isn't called again from inside
 * itself. */
static void sig_check(void) {
  proc_t *p = current();
  if (!p || p->ending || p->sigpending == 0) {
    return;
  }
  if (killed(p)) {
    sys_exit(EXEC_KILLED); /* never taken: it stays pending to the end */
  }
  if (p->in_handler) {
    return;
  }
  sig_take(p, EXEC_SIG_FG); /* the state itself is want_fg: told if it differs */
  if (sig_take(p, EXEC_SIG_BG) && p->told_fg) {
    p->told_fg = false;
    state_notify(p, SYS_STATE_BG);
  }
#if EXEC_SUSPEND_BG
  if (!p->told_fg) {
    park(p);
    if (killed(p)) {
      sys_exit(EXEC_KILLED);
    }
    sig_take(p, EXEC_SIG_FG); /* the resume's: told right here */
  }
#endif
  if (!p->told_fg && p->want_fg) {
    p->told_fg = true;
    state_notify(p, SYS_STATE_ACTIVE);
  }
}

bool exec_kill_pending(void) {
  proc_t *p = current();
  return p && killed(p);
}

void exec_sig_point(void) {
  sig_check();
}

/* ---- keys for a process's own /dev/kbrd ------------------------------- */

static bool is_kbd_fd(const proc_t *p, int fd) {
  for (int i = 0; i < MAX_KBD_FDS; i++) {
    if (p->kbd_fds[i] == fd) {
      return fd >= 0;
    }
  }
  return false;
}

static bool has_kbd_fds(const proc_t *p) {
  for (int i = 0; i < MAX_KBD_FDS; i++) {
    if (p->kbd_fds[i] >= 0) {
      return true;
    }
  }
  return false;
}

/* Drop what `p`'s /dev/kbrd descriptors hold. */
static void kbd_flush(proc_t *p) {
  for (int i = 0; i < MAX_KBD_FDS; i++) {
    int fd = p->kbd_fds[i];
    int flags = fd >= 0 ? fcntl(fd, F_GETFL) : -1;
    if (flags < 0) {
      continue;
    }
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    uint8_t junk[16];
    while (read(fd, junk, sizeof(junk)) > 0) {
    }
    fcntl(fd, F_SETFL, flags);
  }
}

/* May `p` take keys now: is it the top of its terminal? Coming back to
 * the top, it drops what came in while it wasn't: the keys of the one
 * that was. */
static bool kbd_gate(proc_t *p) {
  lock();
  bool mine = active(p->term) == p;
  unlock();
  if (mine && !p->had_keys) {
    kbd_flush(p);
  }
  p->had_keys = mine;
  return mine;
}

/* A read() of `p`'s /dev/kbrd descriptor `fd`: wait (checking for
 * signals) while it isn't the top, and, if `fd` blocks, until a key is
 * there. False (EAGAIN) for a non-blocking one that may not take keys. */
static bool kbd_wait(proc_t *p, int fd) {
  int flags = fcntl(fd, F_GETFL);
  bool block = flags >= 0 && !(flags & O_NONBLOCK);
  for (;;) {
    sig_check();
    if (!kbd_gate(p)) {
      if (!block) {
        return false;
      }
      vTaskDelay(pdMS_TO_TICKS(SIG_POLL_MS));
      continue;
    }
    if (!block) {
      return true;
    }
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    struct timeval slice = {.tv_sec = 0, .tv_usec = SIG_POLL_MS * 1000};
    if (select(fd + 1, &set, NULL, NULL, &slice) != 0) {
      return true; /* a key, or select() failed: read() reports it */
    }
  }
}

bool exec_keyboard_key_down(uint8_t code) {
  proc_t *p = current();
  if (p && !kbd_gate(p)) {
    return false; /* the keys are the top one's */
  }
  return keyboard_key_down(code);
}

/* /dev/i2c or /dev/spi (hwdev.h) */
static bool is_bus(const struct stat *st) {
  return S_ISCHR(st->st_mode) && (st->st_rdev == (dev_t)I2C_RDEV || st->st_rdev == (dev_t)SPI_RDEV);
}

/* Block until `fd` has data, checking for a kill meanwhile. Only for a
 * blocking character device (/dev/kbrd, /dev/db/...): files don't block,
 * and select() of a driver without select support just times out.
 * /dev/tty and /dev/uart wait themselves, checking for a kill; /dev/i2c
 * and /dev/spi have nothing to wait for. */
static void wait_readable(int fd) {
  struct stat st;
  int flags = fcntl(fd, F_GETFL);
  if (flags < 0 || (flags & O_NONBLOCK) || fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode) ||
      st.st_rdev == TTY_RDEV || st.st_rdev == (dev_t)UART_RDEV || is_bus(&st)) {
    return;
  }
  for (;;) {
    sig_check();
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    struct timeval slice = {.tv_sec = 0, .tv_usec = SIG_POLL_MS * 1000};
    if (select(fd + 1, &set, NULL, NULL, &slice) != 0) {
      return; /* readable, or select() failed: read() reports it */
    }
  }
}

/* vTaskDelay() in slices, checking for a kill. */
static void delay_ticks(TickType_t ticks) {
  const TickType_t slice = pdMS_TO_TICKS(SIG_POLL_MS);
  for (;;) {
    sig_check();
    if (ticks <= slice) {
      vTaskDelay(ticks);
      return;
    }
    vTaskDelay(slice);
    ticks -= slice;
  }
}

/* File calls run one priority up. At EXEC_PRIORITY a program shares the CPU
 * with the idle task as an equal, so when a transfer it waits for is done
 * (each sector of the card is one) it got the CPU back only at the next
 * tick: 0.23 MB/s from a card that gives 1.5. The idle task still runs in
 * those waits, so the watchdog is fed. Not for tasks the program made with
 * a priority of their own.
 *
 * A killed process ends here, before the call: one that only reads files
 * has no other place to, and must not be deleted in the middle of one. */
static bool io_begin(void) {
  proc_t *p = current();
  if (p && !p->ending) {
    p->in_io = true; /* first: from here on the kernel leaves it alone */
    if (killed(p)) {
      p->in_io = false;
      sys_exit(EXEC_KILLED);
    }
  }
  if (uxTaskPriorityGet(NULL) != EXEC_PRIORITY) {
    return false;
  }
  vTaskPrioritySet(NULL, EXEC_PRIORITY + 1);
  return true;
}

static void io_end(bool raised) {
  if (raised) {
    vTaskPrioritySet(NULL, EXEC_PRIORITY);
  }
  proc_t *p = current();
  if (p) {
    p->in_io = false;
  }
}

/* A file or a bus, not another device: only its calls never wait for
 * anyone but the hardware, and hold its locks meanwhile */
static bool is_file(int fd) {
  struct stat st;
  return fstat(fd, &st) == 0 && (S_ISREG(st.st_mode) || is_bus(&st));
}

/* open() for a process: EMFILE once it has MAX_FDS open (a descriptor it
 * isn't known to have would outlive it, and couldn't be handed over). */
int exec_open(const char *path, int flags, int mode) {
  proc_t *p = current();
  char src[KBD_SOURCE_PATH_MAX];
  if (p && p->term != TERM_BOARD && path && strcmp(path, KBD_DEV_PATH) == 0) {
    path = keyboard_source_path(s_terms[p->term].src, src); /* its terminal's keys */
  }
  if (path && strcmp(path, UART_DEV) == 0) {
    path = UART_DEV_TTYS; /* ESP-IDF's consoles have that name (hwdev.h) */
  }
  bool kbd = p && path && strncmp(path, KBD_DEV_PATH, strlen(KBD_DEV_PATH)) == 0;
  bool file = path && strncmp(path, "/dev/", 5) != 0;
  bool raised = file && io_begin();
  int fd = open(path, flags, mode);
  if (file) {
    io_end(raised);
  }
  if (fd >= 0 && !fd_track(fd, true)) {
    close(fd);
    errno = EMFILE;
    return -1;
  }
  if (fd >= 0 && kbd) {
    for (int i = 0; i < MAX_KBD_FDS; i++) {
      if (p->kbd_fds[i] < 0) {
        p->kbd_fds[i] = fd;
        break;
      }
    }
  }
  return fd;
}

/* A standard stream (0..2) of the process: its /dev/tty descriptor, or -1. */
static int std_of(int fd) {
  proc_t *p;
  if (fd < STDIN_FILENO || fd > STDERR_FILENO || !(p = current()) || p->std < 0) {
    return -1;
  }
  return p->std;
}

int exec_close(int fd) {
  if (std_of(fd) >= 0) {
    return 0; /* the tty stays the process's */
  }
  fd_track(fd, false);
  proc_t *p = current();
  for (int i = 0; p && i < MAX_KBD_FDS; i++) {
    if (p->kbd_fds[i] == fd) {
      p->kbd_fds[i] = -1;
    }
  }
  return close(fd);
}

ssize_t exec_read(int fd, void *buf, size_t len) {
  int std = std_of(fd);
  if (std >= 0) {
    fd = std;
  }
  proc_t *p = current();
  if (p && is_kbd_fd(p, fd)) {
    if (!kbd_wait(p, fd)) {
      errno = EAGAIN;
      return -1;
    }
    return read(fd, buf, len);
  }
  wait_readable(fd);
  if (!is_file(fd)) {
    return read(fd, buf, len);
  }
  bool raised = io_begin();
  ssize_t n = read(fd, buf, len);
  io_end(raised);
  return n;
}

ssize_t exec_write(int fd, const void *buf, size_t len) {
  int std = std_of(fd);
  if (std >= 0 || !is_file(fd)) {
    return write(std >= 0 ? std : fd, buf, len);
  }
  bool raised = io_begin();
  ssize_t n = write(fd, buf, len);
  io_end(raised);
  return n;
}

off_t exec_lseek(int fd, off_t off, int whence) {
  if (!is_file(fd)) {
    return lseek(fd, off, whence);
  }
  bool raised = io_begin(); /* a far one reads the FAT */
  off_t at = lseek(fd, off, whence);
  io_end(raised);
  return at;
}

/* ioctl() and termios: 0..2 are the process's tty here too, not the
 * firmware's console, which has those numbers in the VFS. */
static int dev_fd(int fd) {
  int std = std_of(fd);
  return std >= 0 ? std : fd;
}

int exec_ioctl(int fd, int request, ...) {
  va_list ap;
  va_start(ap, request);
  void *arg = va_arg(ap, void *);
  va_end(ap);
  fd = dev_fd(fd);
  if (!is_file(fd)) {
    return ioctl(fd, request, arg);
  }
  bool raised = io_begin();
  int ret = ioctl(fd, request, arg);
  io_end(raised);
  return ret;
}

int exec_tcgetattr(int fd, struct termios *t) {
  return tcgetattr(dev_fd(fd), t);
}

int exec_tcsetattr(int fd, int actions, const struct termios *t) {
  return tcsetattr(dev_fd(fd), actions, t);
}

int exec_tcdrain(int fd) {
  return tcdrain(dev_fd(fd));
}

int exec_tcflush(int fd, int which) {
  return tcflush(dev_fd(fd), which);
}

int exec_tcsendbreak(int fd, int duration) {
  return tcsendbreak(dev_fd(fd), duration);
}

/* ---- stdio on the program's tty -------------------------------------- */

static int out(const char *s, size_t len) {
  return len == 0 || exec_write(STDOUT_FILENO, s, len) == (ssize_t)len ? 0 : -1;
}

int exec_vprintf(const char *fmt, va_list ap) {
  char small[128];
  char *buf = small;
  va_list again;
  va_copy(again, ap);
  int n = vsnprintf(small, sizeof(small), fmt, ap);
  if (n >= (int)sizeof(small)) {
    buf = malloc((size_t)n + 1);
    if (buf) {
      vsnprintf(buf, (size_t)n + 1, fmt, again);
    }
  }
  va_end(again);
  if (n < 0 || !buf) {
    return -1;
  }
  if (out(buf, (size_t)n) != 0) {
    n = -1;
  }
  if (buf != small) {
    free(buf);
  }
  return n;
}

int exec_printf(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = exec_vprintf(fmt, ap);
  va_end(ap);
  return n;
}

int exec_puts(const char *s) {
  return out(s, strlen(s)) == 0 && out("\n", 1) == 0 ? 1 : EOF;
}

int exec_putchar(int c) {
  char ch = (char)c;
  return out(&ch, 1) == 0 ? (unsigned char)c : EOF;
}

int exec_select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout) {
  int64_t deadline = timeout ? esp_timer_get_time() + timeout->tv_sec * 1000000LL + timeout->tv_usec : 0;
  fd_set none;
  FD_ZERO(&none);
  proc_t *p = current();
  for (;;) {
    sig_check();
    int64_t left = timeout ? deadline - esp_timer_get_time() : SIG_POLL_MS * 1000;
    if (left < 0) {
      left = 0;
    }
    struct timeval slice = {.tv_sec = 0, .tv_usec = (suseconds_t)(left < SIG_POLL_MS * 1000 ? left : SIG_POLL_MS * 1000)};
    fd_set r = readfds ? *readfds : none, w = writefds ? *writefds : none, e = exceptfds ? *exceptfds : none;
    /* not the top: its /dev/kbrd descriptors aren't readable for it */
    if (readfds && p && has_kbd_fds(p) && !kbd_gate(p)) {
      for (int i = 0; i < MAX_KBD_FDS; i++) {
        if (p->kbd_fds[i] >= 0 && p->kbd_fds[i] < nfds) {
          FD_CLR(p->kbd_fds[i], &r);
        }
      }
      bool any = false;
      for (int fd = 0; fd < nfds && !any; fd++) {
        any = FD_ISSET(fd, &r) || FD_ISSET(fd, &w) || FD_ISSET(fd, &e);
      }
      if (!any) { /* nothing else to wait on: the slice is a delay */
        vTaskDelay(pdMS_TO_TICKS(slice.tv_usec / 1000) + 1);
        if (timeout && left == 0) {
          *readfds = none;
          if (writefds) {
            *writefds = none;
          }
          if (exceptfds) {
            *exceptfds = none;
          }
          return 0;
        }
        continue;
      }
    }
    int n = select(nfds, readfds ? &r : NULL, writefds ? &w : NULL, exceptfds ? &e : NULL, &slice);
    if (n != 0 || (timeout && left == 0)) {
      if (n >= 0) { /* the sets say what is ready (nothing on a timeout) */
        if (readfds) {
          *readfds = r;
        }
        if (writefds) {
          *writefds = w;
        }
        if (exceptfds) {
          *exceptfds = e;
        }
      }
      return n;
    }
  }
}

void exec_vTaskDelay(TickType_t ticks) {
  delay_ticks(ticks);
}

int exec_usleep(useconds_t us) {
  delay_ticks(pdMS_TO_TICKS((us + 999) / 1000));
  return 0;
}

unsigned exec_sleep(unsigned s) {
  delay_ticks(pdMS_TO_TICKS(s * 1000));
  return 0;
}

void exec_exit(int status) {
  sys_exit(status);
}

int exec_atexit(void (*fn)(void)) {
  proc_t *p = current();
  if (!p || !fn || p->n_atexit >= MAX_ATEXIT) {
    return -1;
  }
  p->atexit_fns[p->n_atexit++] = fn;
  return 0;
}

/* ---- tasks a program starts ------------------------------------------ */

/* xTaskCreatePinnedToCore() and ...WithCaps() for a program: the same,
 * noting the task as one of the calling process's (or of the process
 * whose task calls, for a task started by such a task). Under the table
 * lock, so a task that ends at once finds itself noted. pdFAIL when the
 * process has MAX_THREADS already. */
static BaseType_t thread_create(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                                TaskHandle_t *out, BaseType_t core, bool caps, UBaseType_t mem_caps) {
  lock();
  proc_t *p = owner();
  int slot = -1;
  for (int t = 0; p && t < MAX_THREADS; t++) {
    if (!p->threads[t]) {
      slot = t;
      break;
    }
  }
  if (p && slot < 0) {
    unlock();
    ESP_LOGW(TAG, "%s (pid %d): more than %d tasks", p->name, p->pid, MAX_THREADS);
    return pdFAIL;
  }
  TaskHandle_t h = NULL;
  BaseType_t ok = caps ? xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, &h, core, mem_caps)
                       : xTaskCreatePinnedToCore(fn, name, stack, arg, prio, &h, core);
  if (ok == pdPASS && p) {
    p->threads[slot] = h;
    p->thread_caps[slot] = caps;
  }
  unlock();
  if (out) {
    *out = h;
  }
  return ok;
}

BaseType_t exec_xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                        UBaseType_t prio, TaskHandle_t *out, BaseType_t core) {
  return thread_create(fn, name, stack, arg, prio, out, core, false, 0);
}

BaseType_t exec_xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                                UBaseType_t prio, TaskHandle_t *out, BaseType_t core,
                                                UBaseType_t mem_caps) {
  return thread_create(fn, name, stack, arg, prio, out, core, true, mem_caps);
}

/* Take `task` off its process's list. */
static void thread_forget(TaskHandle_t task) {
  lock();
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    for (int t = 0; t < MAX_THREADS; t++) {
      if (s_procs[i].threads[t] == task) {
        s_procs[i].threads[t] = NULL;
      }
    }
  }
  unlock();
}

void exec_vTaskDelete(TaskHandle_t task) {
  thread_forget(task ? task : xTaskGetCurrentTaskHandle());
  vTaskDelete(task);
}

void exec_vTaskDeleteWithCaps(TaskHandle_t task) {
  thread_forget(task ? task : xTaskGetCurrentTaskHandle());
  vTaskDeleteWithCaps(task);
}

static void (*s_kill_cleanup)(void *task); /* exec_set_kill_cleanup() */

/* The tasks `p` started that are still there: deleted, before its code
 * goes. A program stops its tasks itself (in an atexit() handler); this is
 * for one that didn't, or was killed: a task deleted in the middle of a
 * call may leave a lock of that call taken -- the display's is handed back
 * (s_kill_cleanup), as for the program's own task. */
static void threads_end(proc_t *p) {
  for (int t = 0; t < MAX_THREADS; t++) {
    lock();
    TaskHandle_t h = p->threads[t];
    bool caps = p->thread_caps[t];
    p->threads[t] = NULL;
    unlock();
    if (!h) {
      continue;
    }
    ESP_LOGW(TAG, "%s (pid %d): deleting its task %s", p->name, p->pid, pcTaskGetName(h));
    if (caps) {
      vTaskDeleteWithCaps(h);
    } else {
      vTaskDelete(h);
    }
    if (s_kill_cleanup) {
      s_kill_cleanup(h); /* a drawing task deleted mid-frame: the panel's lock back */
    }
  }
}

/* The process's atexit() handlers, the last registered first. Each is
 * taken off before it runs: one that ends the process again (a kill
 * check) isn't run twice. */
static void run_atexit(proc_t *p) {
  while (p->n_atexit > 0) {
    void (*fn)(void) = p->atexit_fns[--p->n_atexit];
    fn();
  }
}

esp_err_t exec_usb_cam_start(const usb_cam_mode_t *mode) {
  bool raised = io_begin();
  esp_err_t ret = usb_cam_start(mode);
  io_end(raised);
  return ret;
}

void exec_usb_cam_stop(void) {
  proc_t *p = current();
  if (p) {
    p->in_io = true; /* not io_begin(): a killed program's exit calls this too */
  }
  usb_cam_stop();
  if (p) {
    p->in_io = false;
  }
}

esp_err_t exec_sdcard_open_raw(sdmmc_card_t **out) {
  log_suspend(); /* its records go to the card first, then wait */
  db_close(); /* its files must not outlive the mount */
  s_card_taken = true;
  return sdcard_open_raw(out);
}

/* Give the card back to the filesystem and the db. */
static void card_restore(void) {
  if (!s_card_taken) {
    return;
  }
  s_card_taken = false;
  esp_err_t err = sdcard_close_raw();
  if (err == ESP_OK) {
    err = db_init();
    log_resume();
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "SD card not restored: %s", esp_err_to_name(err));
  }
}

/* ---- sys_* API -------------------------------------------------------- */

/* The keys are the monitor's while it is open. */
static void wait_monitor_closed(void) {
  while (monitor_is_open()) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

/* The monitor has the keys of process `p`'s terminal: it is open and `p`
 * is on the board's. */
static bool monitor_has_keys(const proc_t *p) {
  return p->term == TERM_BOARD && monitor_is_open();
}

bool exec_monitor_is_open(void) {
  proc_t *p = current();
  return p ? monitor_has_keys(p) : monitor_is_open();
}

/* The next key for process `p` if it is the active one of its terminal:
 * waiting at most `wait_us` (0: only what is there). -EAGAIN if none, or
 * if `p` isn't active (then it doesn't take any). The queue is shared, so
 * when another process starts reading, what the last one left is
 * dropped. */
static int take_key(proc_t *p, int64_t wait_us) {
  term_t *t = &s_terms[p->term];
  int kbd = t->kbd;
  if (kbd < 0 || monitor_has_keys(p) || active(p->term) != p) {
    return -EAGAIN;
  }
  uint8_t code;
  if (t->owner != p->pid) {
    while (read(kbd, &code, 1) == 1) {
    }
    t->owner = p->pid;
  }
  for (;;) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(kbd, &set);
    struct timeval tv = {.tv_sec = 0, .tv_usec = (suseconds_t)wait_us};
    if (select(kbd + 1, &set, NULL, NULL, &tv) <= 0 || read(kbd, &code, 1) != 1) {
      return -EAGAIN;
    }
    if (!monitor_has_keys(p) && !KBD_IS_CHORD(code)) {
      return code; /* the chords belong to the system */
    }
    wait_us = 0; /* a chord or a monitor key: see if more is there */
  }
}

int sys_getkey(void) {
  proc_t *p = current();
  for (;;) {
    sig_check();
    int key = p ? take_key(p, SIG_POLL_MS * 1000) : -EAGAIN;
    if (key >= 0) {
      return key;
    }
    if (!p || active(p->term) != p || monitor_has_keys(p)) {
      delay_ticks(pdMS_TO_TICKS(SIG_POLL_MS));
    }
  }
}

int exec_tty_key(bool block) {
  proc_t *p = current();
  if (!p) {
    return -EPERM;
  }
  if (block) {
    return sys_getkey();
  }
  sig_check();
  return take_key(p, 0);
}

macjr_tty_t *exec_tty(void) {
  proc_t *p = current();
  return p ? p->tty : NULL;
}

unsigned sys_millis(void) {
  return (unsigned)(esp_timer_get_time() / 1000);
}

void sys_delay(unsigned ms) {
  delay_ticks(pdMS_TO_TICKS(ms));
}

int sys_cpu(void) {
  return xPortGetCoreID();
}

void sys_exit(int status) {
  proc_t *p = current();
  if (!p) {
    ESP_LOGE(TAG, "sys_exit() outside a process");
    abort();
  }
  p->status = status;
  longjmp(p->exit_jmp, 1);
}

int sys_procs(sys_proc_t *out, int max) {
  exec_proc_info_t info[EXEC_MAX_PROCS];
  int n = exec_procs(info, max < EXEC_MAX_PROCS ? max : EXEC_MAX_PROCS);
  for (int i = 0; i < n; i++) {
    out[i] = (sys_proc_t){.pid = info[i].pid, .ppid = info[i].ppid, .state = info[i].state,
                          .term = info[i].term, .runtime = info[i].runtime};
    memcpy(out[i].name, info[i].name, sizeof(out[i].name));
  }
  return n;
}

int sys_getpid(void) {
  proc_t *p = current();
  return p ? p->pid : EXEC_PID_KERNEL;
}

int sys_getppid(void) {
  proc_t *p = current();
  return p ? p->ppid : EXEC_PID_KERNEL;
}

/* esp_err_t -> -errno, for the sys_* calls */
static int err_to_errno(esp_err_t err) {
  switch (err) {
  case ESP_OK: return 0;
  case ESP_ERR_NOT_FOUND: return -ENOENT;
  case ESP_ERR_NO_MEM: return -ENOMEM;
  case ESP_ERR_INVALID_ARG: return -ENOEXEC;
  case ESP_ERR_INVALID_STATE: return -EAGAIN;
  default: return -EIO;
  }
}

static esp_err_t spawn(macjr_tty_t *tty, const char *path, macjr_main_t entry, int argc, char **argv,
                       const sys_spawn_opts_t *opts, int *pid);

int sys_spawn(const char *path, int argc, char *argv[]) {
  return sys_spawn_ex(path, argc, argv, NULL);
}

int sys_spawn_ex(const char *path, int argc, char *argv[], const sys_spawn_opts_t *opts) {
  proc_t *p = current();
  if (opts && (opts->nfds < 0 || opts->nfds > MAX_GIVE_FDS || (opts->nfds > 0 && (!opts->fds || !p)))) {
    return -EINVAL;
  }
  int pid;
  esp_err_t err = spawn(p ? p->tty : NULL, path, NULL, argc, argv, opts, &pid);
  if (err == ESP_ERR_INVALID_SIZE) {
    return -EBADF; /* a descriptor to hand over isn't the caller's */
  }
  return err == ESP_OK ? pid : err_to_errno(err);
}

int sys_wait(int pid, int *status) {
  int st = 0;
  esp_err_t err = exec_wait(pid, &st);
  if (err != ESP_OK) {
    return -ECHILD;
  }
  if (status) {
    *status = st;
  }
  return 0;
}

int sys_waitpid(int pid, int *status, int options) {
  if (options & SYS_WNOHANG) {
    proc_t *me = current();
    int mine = me ? me->pid : EXEC_PID_KERNEL;
    if (!s_lock) {
      return -ECHILD;
    }
    lock();
    proc_t *p = find(pid);
    bool child = p && p->ppid == mine && p->state != P_LOADING;
    bool running = child && p->state == P_RUN;
    unlock();
    if (!child) {
      return -ECHILD;
    }
    if (running) {
      sig_check(); /* a loop of these is a safe point too */
      return 0;
    }
  }
  int ret = sys_wait(pid, status);
  return ret < 0 ? ret : pid;
}

int sys_kill(int pid) {
  esp_err_t err = exec_kill(pid);
  return err == ESP_OK ? 0 : err == ESP_ERR_INVALID_ARG ? -EPERM : -ESRCH;
}

int sys_pipe(int fds[2]) {
  int n = pipedev_create();
  if (n < 0) {
    return n;
  }
  char path[24];
  snprintf(path, sizeof(path), PIPE_DEV "/%d", n);
  fds[0] = exec_open(path, O_RDONLY, 0);
  fds[1] = fds[0] >= 0 ? exec_open(path, O_WRONLY, 0) : -1;
  if (fds[1] < 0) {
    int err = errno; /* EMFILE (this process), ENFILE (all of them) */
    if (fds[0] >= 0) {
      exec_close(fds[0]); /* the pipe goes with it */
    } else {
      pipedev_drop(n);
    }
    return err == EMFILE ? -EMFILE : -ENFILE;
  }
  return 0;
}

int sys_dup(int fd) {
  struct stat st;
  int flags = fcntl(fd, F_GETFL);
  if (flags < 0 || fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode)) {
    return -EBADF;
  }
  char path[24];
  snprintf(path, sizeof(path), PIPE_DEV "/%d", (int)st.st_ino);
  int copy = exec_open(path, flags & (O_ACCMODE | O_NONBLOCK), 0);
  return copy >= 0 ? copy : errno == EMFILE ? -EMFILE : -ENFILE;
}

/* ---- loader ----------------------------------------------------------- */

/* Read the whole file into a 4-byte aligned PSRAM buffer, as
 * esp_elf_relocate() wants it. */
static esp_err_t read_file(const char *path, uint8_t **out, size_t *out_size) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    return ESP_ERR_NOT_FOUND;
  }
  esp_err_t ret = ESP_FAIL;
  uint8_t *buf = NULL;
  long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
  if (size > 0 && fseek(f, 0, SEEK_SET) == 0) {
    buf = heap_caps_aligned_alloc(4, size, MALLOC_CAP_SPIRAM);
    if (!buf) {
      ret = ESP_ERR_NO_MEM;
    } else if (fread(buf, 1, size, f) == (size_t)size) {
      ret = ESP_OK;
    }
  }
  fclose(f);
  if (ret != ESP_OK) {
    free(buf);
    return ret;
  }
  *out = buf;
  *out_size = (size_t)size;
  return ESP_OK;
}

/* ---- what the program declares (macjr.h) ----------------------------- */

#define SHT_DYNSYM_   11 /* section type of .dynsym */
#define STACK_SYMBOL  "macjr_stack_size"
#define PARAMS_SYMBOL "macjr_params"
#define SYMBOL_MAX    32 /* longest name looked for, NUL included */

static bool read_at(FILE *f, long offset, void *buf, size_t len) {
  return fseek(f, offset, SEEK_SET) == 0 && fread(buf, 1, len, f) == len;
}

/* The bytes of the exported constant `name` of the program at `path`,
 * found through the file's section headers and .dynsym without loading
 * the program: at most `max` of them go to `buf`. How many it holds (all
 * copied if that is <= `max`, else none), 0 if the program has no such
 * constant. */
static size_t read_symbol(const char *path, const char *name, void *buf, size_t max) {
  size_t name_len = strlen(name) + 1;
  if (name_len > SYMBOL_MAX) {
    return 0;
  }
  FILE *f = fopen(path, "rb");
  if (!f) {
    return 0;
  }
  size_t got = 0;
  elf32_hdr_t eh;
  elf32_shdr_t dynsym = {0}, dynstr, sh;
  if (!read_at(f, 0, &eh, sizeof(eh)) || memcmp(eh.ident, "\x7f" "ELF", 4) != 0 ||
      eh.shentsize != sizeof(elf32_shdr_t)) {
    goto done;
  }
  for (unsigned i = 0; i < eh.shnum && dynsym.type != SHT_DYNSYM_; i++) {
    if (!read_at(f, eh.shoff + i * sizeof(sh), &dynsym, sizeof(dynsym))) {
      goto done;
    }
  }
  if (dynsym.type != SHT_DYNSYM_ || dynsym.link >= eh.shnum ||
      !read_at(f, eh.shoff + dynsym.link * sizeof(sh), &dynstr, sizeof(dynstr))) {
    goto done;
  }
  for (Elf32_Word at = 0; at + sizeof(elf32_sym_t) <= dynsym.size; at += sizeof(elf32_sym_t)) {
    elf32_sym_t sym;
    char found[SYMBOL_MAX];
    if (!read_at(f, dynsym.offset + at, &sym, sizeof(sym))) {
      break;
    }
    if (sym.size == 0 || sym.shndx == 0 || sym.shndx >= eh.shnum || sym.name >= dynstr.size ||
        !read_at(f, dynstr.offset + sym.name, found, name_len) || memcmp(found, name, name_len) != 0) {
      continue;
    }
    /* the constant's bytes: its section's file offset + its place in it */
    if (sym.size <= max && read_at(f, eh.shoff + sym.shndx * sizeof(sh), &sh, sizeof(sh)) &&
        sym.value >= sh.addr && sym.value - sh.addr + sym.size <= sh.size &&
        read_at(f, sh.offset + (sym.value - sh.addr), buf, sym.size)) {
      got = sym.size;
    }
    break;
  }
done:
  fclose(f);
  return got;
}

/* The stack size the program at `path` declares with MACJR_STACK(): read
 * before the program is loaded, since its task (and stack) comes first.
 * 0 if it declares none. */
static unsigned declared_stack(const char *path) {
  unsigned stack;
  return read_symbol(path, STACK_SYMBOL, &stack, sizeof(stack)) == sizeof(stack) ? stack : 0;
}

size_t exec_params(const char *path, char *buf, size_t len) {
  if (len == 0) {
    return 0;
  }
  size_t got = read_symbol(path, PARAMS_SYMBOL, buf, len - 1);
  buf[got] = '\0'; /* the constant's own NUL, or the end of a truncated one */
  return strlen(buf);
}

/* Symbols for programs: ours first, then the loader's tables. */
static uintptr_t resolve(const char *name) {
  for (const struct esp_elfsym *sym = g_exec_exports; sym->name; sym++) {
    if (strcmp(sym->name, name) == 0) {
      return (uintptr_t)sym->sym;
    }
  }
  return elf_find_sym_default(name);
}

/* ---- processes -------------------------------------------------------- */

/* Give back what the programs took from the whole system: once the last
 * process has ended. USB goes before the SD card: the card comes back
 * only once the host can't reach it. */
static void system_release(void) {
  exec_hw_release(); /* ADC units, PWM channels, UARTs */
  monitor_set_enabled(true);
  usbdev_stop();
  mic_uac_stop();
  card_restore();
}

/* Called with a deleted task's handle so a firmware resource it may have
 * held at the instant of deletion can be handed back (the display draw lock:
 * display_hal's macjr_display_abandon, wired in by main). NULL until set. */
void exec_set_kill_cleanup(void (*cb)(void *task)) {
  s_kill_cleanup = cb;
}

static void delete_task(proc_t *p) {
  if (!p->task) {
    return;
  }
  TaskHandle_t gone = p->task;
  if (p->psram_stack) {
    vTaskDeleteWithCaps(p->task);
  } else {
    vTaskDelete(p->task);
  }
  p->task = NULL;
  /* The task is gone; hand back anything it held mid-call. `gone` is used
   * only as an identity, never dereferenced. */
  usb_cam_release(gone);
  if (s_kill_cleanup) {
    s_kill_cleanup(gone);
  }
}

/* Free the slot of an ended process: its task (suspended at its end, or
 * already deleted by a forced kill) and its argv. */
static void reap(proc_t *p) {
  while (p->task && eTaskGetState(p->task) != eSuspended) {
    vTaskDelay(1); /* about to suspend itself */
  }
  lock();
  delete_task(p);
  free(p->argv);
  p->argv = NULL;
  p->state = P_FREE;
  unlock();
}

/* `p` is ending: kill its children, wait until they have ended, reap
 * them. No kill checks here: an ending process isn't killed again. */
static void end_children(proc_t *p) {
  lock();
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    if (s_procs[i].state == P_RUN && s_procs[i].ppid == p->pid) {
      mark_kill(s_procs[i].pid);
    }
  }
  unlock();
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    proc_t *c = &s_procs[i];
    if (c->state == P_FREE || c->ppid != p->pid) {
      continue;
    }
    while (c->state == P_RUN || c->state == P_LOADING) {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (c->state == P_ENDED) {
      reap(c);
    }
  }
}

/* The last of a process: its descriptors, its ELF; then it is a zombie.
 * The last process to end gives back the system's things too. */
static void finish(proc_t *p) {
  run_atexit(p); /* while its code is still loaded */
  threads_end(p); /* the tasks it left: they run its code too */
  fds_close_all(p);
  exec_pty_release(p->pid); /* its children have ended: nothing runs on them */
  if (p->std >= 0) {
    close(p->std);
    p->std = -1;
  }
  if (p->loaded) {
    esp_elf_deinit(&p->elf); /* frees its PSRAM */
    p->loaded = false;
  }
  lock();
  p->state = P_ENDED;
  lifecycle_update(); /* the one under it is active again */
  /* the last one, not counting a remote terminal's first process (its
   * shell, the system monitor): those take nothing from the system, so
   * their own end gives nothing back either */
  bool last = p->term == TERM_BOARD || p->ppid != EXEC_PID_KERNEL;
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    const proc_t *q = &s_procs[i];
    if ((q->state == P_RUN || q->state == P_LOADING) && !(q->term != TERM_BOARD && q->ppid == EXEC_PID_KERNEL)) {
      last = false;
    }
  }
  unlock();
  ESP_LOGI(TAG, "%s (pid %d): exit code %d", p->name, p->pid, p->status);
  if (last) {
    system_release();
  }
}

static void proc_task(void *arg) {
  proc_t *const p = arg;
  if (ttydev_init() == ESP_OK) {
    p->std = open(TTY_DEV, O_RDWR); /* stdin, stdout, stderr */
  }
  if (setjmp(p->exit_jmp) == 0) {
    p->status = p->entry(p->argc, p->argv, p->tty);
  }
  p->ending = true;
  end_children(p);
  finish(p);
  vTaskSuspend(NULL); /* reap() deletes the task: its handle stays valid */
}

/* `p` didn't end when asked: delete its task and clean up for it. Its
 * task is suspended first, so it can't end meanwhile. A lock it held at
 * that moment (inside a firmware call) stays taken: the price of a program
 * that never waits. Kernel task only. */
static void force_kill(proc_t *p) {
  vTaskSuspend(p->task);
  if (xSemaphoreGetMutexHolder(s_lock) == p->task) { /* caught in a spawn(): next time */
    vTaskResume(p->task);
    return;
  }
  lock();
  bool busy = p->ending || p->state != P_RUN || live_children(p) > 0;
  unlock();
  if (busy) { /* it ended after all, or has a child to go first */
    vTaskResume(p->task);
    return;
  }
  ESP_LOGW(TAG, "%s (pid %d) doesn't stop: deleting its task", p->name, p->pid);
  lock();
  delete_task(p);
  unlock();
  for (int i = 0; i < EXEC_MAX_PROCS; i++) { /* its children have ended */
    if (s_procs[i].state == P_ENDED && s_procs[i].ppid == p->pid) {
      reap(&s_procs[i]);
    }
  }
  p->status = EXEC_KILLED;
  finish(p);
}

/* The kernel task: F and Cx kill the active process; processes that don't
 * end when killed are deleted, the youngest first. */
static void kernel_task(void *arg) {
  int kbd = open(KBD_DEV_PATH, O_RDONLY | O_NONBLOCK);
  int guard_tick = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(SIG_POLL_MS));
    uint8_t key;
    while (kbd >= 0 && read(kbd, &key, 1) == 1) {
      if (key != KEY_MK_F_ESC) {
        continue;
      }
      lock();
      proc_t *a = active(TERM_BOARD);
      if (a) {
        ESP_LOGW(TAG, "F+Cx: killing %s (pid %d)", a->name, a->pid);
        mark_kill(a->pid);
      }
      unlock();
    }
    lock();
    lifecycle_update(); /* and a resume that came too early, again */
    unlock();
    int64_t now = esp_timer_get_time();
    for (int i = 0; i < EXEC_MAX_PROCS; i++) {
      proc_t *p = &s_procs[i];
      lock();
      bool stuck = p->state == P_RUN && killed(p) && !p->ending && p->task &&
                   now - p->kill_us > KILL_GRACE_MS * 1000LL && live_children(p) == 0 &&
                   !p->in_io && eTaskGetState(p->task) != eBlocked;
      unlock();
      if (stuck) {
        force_kill(p);
      }
    }
    /* ~1 Hz: kill any process whose stack is nearly full before it overflows
     * and panics the board. The high-water-mark scan is done outside the
     * table lock (it can be long); the handle is stable here because only
     * this task deletes process tasks. */
    if (++guard_tick >= STACK_GUARD_TICKS) {
      guard_tick = 0;
      for (int i = 0; i < EXEC_MAX_PROCS; i++) {
        proc_t *p = &s_procs[i];
        lock();
        TaskHandle_t t = (p->state == P_RUN && !killed(p) && !p->ending) ? p->task : NULL;
        int pid = p->pid;
        char name[16] = {0};
        if (t) {
          memcpy(name, p->name, sizeof(name));
        }
        unlock();
        if (!t) {
          continue;
        }
        size_t left = (size_t)uxTaskGetStackHighWaterMark(t) * sizeof(StackType_t);
        if (left < STACK_GUARD_BYTES) {
          ESP_LOGW(TAG, "%s (pid %d): stack almost full (%u B left), killing", name, pid, (unsigned)left);
          lock();
          if (p->state == P_RUN && p->pid == pid && p->task == t) {
            mark_kill(pid);
          }
          unlock();
        }
      }
      /* Heap almost gone: kill the foreground process to win it back, so the
       * board keeps running and other programs can still allocate. */
      size_t ps = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
      size_t in = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
      if (ps < HEAP_RESERVE_SPIRAM || in < HEAP_RESERVE_INTERNAL) {
        lock();
        proc_t *a = active(TERM_BOARD);
        if (a && !killed(a)) {
          ESP_LOGW(TAG, "heap low (PSRAM %u, internal %u B free): killing %s (pid %d)", (unsigned)ps,
                   (unsigned)in, a->name, a->pid);
          mark_kill(a->pid);
        }
        unlock();
      }
    }
  }
}

/* Once, at the first spawn: the table's lock, the loader's resolver, the
 * shared key queue and the kernel task. */
static esp_err_t kernel_start(void) {
  static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  static volatile bool started;
  if (started) {
    return ESP_OK;
  }
  SemaphoreHandle_t l = xSemaphoreCreateMutex();
  if (!l) {
    return ESP_ERR_NO_MEM;
  }
  taskENTER_CRITICAL(&mux);
  bool first = !s_lock;
  if (first) {
    s_lock = l;
  }
  taskEXIT_CRITICAL(&mux);
  if (!first) {
    vSemaphoreDelete(l);
    while (!started) {
      vTaskDelay(1);
    }
    return ESP_OK;
  }
  elf_set_symbol_resolver(resolve);
  s_terms[TERM_BOARD].kbd = open(KBD_DEV_PATH, O_RDONLY | O_NONBLOCK);
  if (xTaskCreatePinnedToCore(kernel_task, "kernel", 3072, NULL, KERNEL_PRIORITY, NULL, 0) != pdPASS) {
    ESP_LOGE(TAG, "no kernel task: F+Cx won't kill");
  }
  started = true;
  return ESP_OK;
}

/* The terminal of tty `tty`: a remote one added for it, else the board's.
 * Under the lock. */
static int term_of(const macjr_tty_t *tty) {
  for (int i = 1; i < MAX_TERMS; i++) {
    if (s_terms[i].used && s_terms[i].tty == tty) {
      return i;
    }
  }
  return TERM_BOARD;
}

esp_err_t exec_term_add(macjr_tty_t *tty, int kbd_src) {
  if (!tty || kbd_src <= 0) {
    return ESP_ERR_INVALID_ARG;
  }
  esp_err_t ret = kernel_start();
  if (ret != ESP_OK) {
    return ret;
  }
  char path[KBD_SOURCE_PATH_MAX];
  int kbd = open(keyboard_source_path(kbd_src, path), O_RDONLY | O_NONBLOCK);
  if (kbd < 0) {
    return ESP_ERR_NOT_FOUND;
  }
  lock();
  int at = -1;
  for (int i = 1; i < MAX_TERMS && at < 0; i++) {
    if (!s_terms[i].used) {
      at = i;
    }
  }
  if (at > 0) {
    s_terms[at] = (term_t){.used = true, .tty = tty, .src = kbd_src, .kbd = kbd, .owner = -1};
  }
  unlock();
  if (at < 0) {
    close(kbd);
    return ESP_ERR_INVALID_STATE;
  }
  return ESP_OK;
}

void exec_term_remove(macjr_tty_t *tty) {
  if (!s_lock) {
    return;
  }
  lock();
  int t = term_of(tty);
  int kbd = -1;
  if (t != TERM_BOARD) {
    kbd = s_terms[t].kbd;
    s_terms[t] = (term_t){0};
  }
  unlock();
  if (kbd >= 0) {
    close(kbd);
  }
}

void exec_term_kill(macjr_tty_t *tty) {
  if (!s_lock || !tty) {
    return;
  }
  lock();
  int t = term_of(tty);
  unlock();
  if (t == TERM_BOARD) {
    return;
  }
  for (int tries = 0; tries < EXEC_MAX_PROCS; tries++) {
    lock();
    int pid = 0;
    for (int i = 0; i < EXEC_MAX_PROCS && !pid; i++) {
      if (s_procs[i].state == P_RUN && s_procs[i].term == t) {
        pid = s_procs[i].pid;
      }
    }
    unlock();
    if (!pid || exec_kill(pid) != ESP_OK) { /* returns once they are gone */
      break;
    }
  }
  proc_t *me = current();
  int mine = me ? me->pid : EXEC_PID_KERNEL;
  for (int tries = 0; tries < EXEC_MAX_PROCS; tries++) {
    lock();
    int pid = 0;
    for (int i = 0; i < EXEC_MAX_PROCS && !pid; i++) {
      if (s_procs[i].state == P_ENDED && s_procs[i].term == t && s_procs[i].ppid == mine) {
        pid = s_procs[i].pid;
      }
    }
    unlock();
    int st;
    if (!pid || exec_wait(pid, &st) != ESP_OK) {
      break;
    }
  }
}

int exec_term_interrupt(macjr_tty_t *tty, int keep) {
  if (!s_lock) {
    return 0;
  }
  lock();
  proc_t *a = active(term_of(tty));
  int pid = 0;
  if (a && a->pid != keep && !killed(a)) {
    pid = a->pid;
    ESP_LOGW(TAG, "interrupt: killing %s (pid %d)", a->name, pid);
    mark_kill(pid); /* it ends on its own; the kernel task sees to one that doesn't */
  }
  unlock();
  return pid;
}

/* The lowest free PID under `ppid`, -1 if all nine are taken. */
static int new_pid(int ppid) {
  for (int n = 1; n <= MAX_CHILDREN; n++) {
    if (!find(ppid * 10 + n)) {
      return ppid * 10 + n;
    }
  }
  return -1;
}

/* A copy of argv in one block (the caller's may go before the child). */
static char **argv_copy(int argc, char **argv) {
  size_t size = (argc + 1) * sizeof(char *);
  for (int i = 0; i < argc; i++) {
    size += strlen(argv[i]) + 1;
  }
  char **copy = malloc(size);
  if (!copy) {
    return NULL;
  }
  char *at = (char *)(copy + argc + 1);
  for (int i = 0; i < argc; i++) {
    copy[i] = strcpy(at, argv[i]);
    at += strlen(at) + 1;
  }
  copy[argc] = NULL;
  return copy;
}

static char *base_name(const char *path) {
  const char *slash = strrchr(path, '/');
  return (char *)(slash ? slash + 1 : path);
}

/* Load the ELF at `path` into `p`. */
static esp_err_t load(proc_t *p, const char *path) {
  uint8_t *image;
  size_t size;
  esp_err_t ret = read_file(path, &image, &size);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "%s: %s", path, esp_err_to_name(ret));
    return ret;
  }
  int err = esp_elf_init(&p->elf);
  if (err == 0) {
    err = esp_elf_relocate(&p->elf, image, size);
  }
  free(image); /* the sections were copied out of it */
  if (err != 0) {
    ESP_LOGE(TAG, "%s: cannot load, error %d", path, err);
    esp_elf_deinit(&p->elf);
    return err == -ENOMEM ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_ARG;
  }
  p->loaded = true;
  /* elf.entry directly, not esp_elf_request(): that one drops the return
   * value of main() and has no room for the tty. */
  p->entry = (macjr_main_t)(uintptr_t)p->elf.entry;
  ESP_LOGI(TAG, "%s: %u bytes, main at %p", path, (unsigned)size, (void *)p->elf.entry);
  return ESP_OK;
}

esp_err_t exec_spawn(macjr_tty_t *tty, const char *path, macjr_main_t entry, int argc, char **argv, int *pid) {
  return spawn(tty, path, entry, argc, argv, NULL, pid);
}

/* exec_spawn() with sys_spawn_ex()'s options. ESP_ERR_INVALID_SIZE if a
 * descriptor to hand over isn't the caller's. */
static esp_err_t spawn(macjr_tty_t *tty, const char *path, macjr_main_t entry, int argc, char **argv,
                       const sys_spawn_opts_t *opts, int *pid) {
  esp_err_t ret = kernel_start();
  if (ret != ESP_OK) {
    return ret;
  }
  char *argv0[] = {(char *)(path ? base_name(path) : "?"), NULL};
  if (argc <= 0 || !argv) {
    argc = 1;
    argv = argv0;
  }
  proc_t *parent = current();
  if (!tty) {
    tty = parent ? parent->tty : NULL;
  }
  if (!tty || (!path && !entry)) {
    return ESP_ERR_INVALID_ARG;
  }

  /* a slot and a PID */
  lock();
  proc_t *p = NULL;
  for (int i = 0; i < EXEC_MAX_PROCS && !p; i++) {
    if (s_procs[i].state == P_FREE) {
      p = &s_procs[i];
    }
  }
  int ppid = parent ? parent->pid : EXEC_PID_KERNEL;
  int new = p ? new_pid(ppid) : -1;
  if (new < 0) {
    unlock();
    ESP_LOGW(TAG, "no room for another process (%d at most)", EXEC_MAX_PROCS);
    return ESP_ERR_INVALID_STATE;
  }
  memset(p, 0, sizeof(*p));
  p->state = P_LOADING;
  p->pid = new;
  p->ppid = ppid;
  p->std = -1;
  p->bg = opts && (opts->flags & SYS_SPAWN_BG);
  p->told_fg = true;
  p->had_keys = !p->bg; /* a fresh reader holds nothing: no drop at its first look */
  for (int i = 0; i < MAX_KBD_FDS; i++) {
    p->kbd_fds[i] = -1;
  }
  /* its terminal: the one of the tty it is given (a pty's, sys_pty_spawn()),
   * else its parent's, else the board's */
  int tty_term = term_of(tty);
  p->term = tty_term != TERM_BOARD ? tty_term : parent ? parent->term : TERM_BOARD;
  for (int i = 0; i < MAX_FDS; i++) {
    p->fds[i] = -1;
  }
  /* the descriptors handed over: the child's from now on (back to the
   * parent if the spawn fails) */
  int given = 0;
  for (; opts && given < opts->nfds; given++) {
    if (!fd_move(parent, p, opts->fds[given])) {
      break;
    }
  }
  if (opts && given < opts->nfds) {
    for (int i = 0; i < given; i++) {
      fd_move(p, parent, opts->fds[i]);
    }
    p->state = P_FREE;
    unlock();
    return ESP_ERR_INVALID_SIZE;
  }
  unlock();

  /* the task is named after the program ("SI5351_CONTROL"): the log
   * stamps records with it */
  snprintf(p->name, sizeof(p->name), "%s", path ? base_name(path) : argv[0]);
  char *dot = strrchr(p->name, '.');
  if (dot && dot != p->name) {
    *dot = '\0';
  }
  p->tty = tty;
  p->entry = entry;
  p->argc = argc;
  p->argv = argv_copy(argc, argv);
  ret = p->argv ? ESP_OK : ESP_ERR_NO_MEM;
  if (ret == ESP_OK && !entry) {
    ret = load(p, path);
  }

  /* its stack: EXEC_STACK_SIZE in internal SRAM, or a bigger one it
   * declares (MACJR_STACK) in PSRAM */
  unsigned stack = path && !entry ? declared_stack(path) : 0;
  if (stack > MACJR_STACK_MAX) {
    stack = MACJR_STACK_MAX;
  }
  p->psram_stack = stack > EXEC_STACK_SIZE;
  if (ret == ESP_OK) {
    if (p->psram_stack) {
      ESP_LOGI(TAG, "%s: %u-byte stack in PSRAM", p->name, stack);
    }
    lock(); /* running from the moment its task exists */
    p->state = P_RUN;
    p->seq = ++s_seq;
    p->want_fg = true;
    if (!p->bg) {
      s_terms[p->term].owner = -1; /* fresh keys: none from before it (its PID may be reused) */
    }
    BaseType_t made =
      p->psram_stack ? xTaskCreatePinnedToCoreWithCaps(proc_task, p->name, stack, p, EXEC_PRIORITY, &p->task,
                                                       EXEC_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                     : xTaskCreatePinnedToCore(proc_task, p->name, EXEC_STACK_SIZE, p, EXEC_PRIORITY, &p->task,
                                               EXEC_CORE);
    if (made != pdPASS) {
      p->state = P_LOADING;
      p->task = NULL;
      ret = ESP_ERR_NO_MEM;
    } else {
      lifecycle_update(); /* the ones it covers go to the background */
    }
    unlock();
  }
  if (ret != ESP_OK) {
    if (p->loaded) {
      esp_elf_deinit(&p->elf);
    }
    free(p->argv);
    lock();
    for (int i = 0; i < given; i++) {
      fd_move(p, parent, opts->fds[i]);
    }
    p->state = P_FREE;
    unlock();
    return ret;
  }
  ESP_LOGI(TAG, "%s: pid %d (parent %d), CPU%d%s", p->name, p->pid, p->ppid, EXEC_CORE, p->bg ? ", background" : "");
  *pid = p->pid;
  return ESP_OK;
}

esp_err_t exec_wait(int pid, int *status) {
  proc_t *me = current();
  int mine = me ? me->pid : EXEC_PID_KERNEL;
  if (!s_lock) {
    return ESP_ERR_NOT_FOUND;
  }
  lock();
  proc_t *p = find(pid);
  bool ok = p && p->ppid == mine && p->state != P_LOADING;
  unlock();
  if (!ok) {
    return ESP_ERR_NOT_FOUND;
  }
  while (p->state == P_RUN) {
    if (me) {
      delay_ticks(pdMS_TO_TICKS(10)); /* killed meanwhile: we end, and reap it */
    } else {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
  if (status) {
    *status = p->status;
  }
  reap(p);
  return ESP_OK;
}

esp_err_t exec_kill(int pid) {
  if (pid <= EXEC_PID_KERNEL) {
    return ESP_ERR_INVALID_ARG; /* the kernel can't be killed */
  }
  if (!s_lock) {
    return ESP_ERR_NOT_FOUND;
  }
  lock();
  proc_t *p = find(pid);
  if (!p || p->state == P_LOADING) {
    unlock();
    return ESP_ERR_NOT_FOUND;
  }
  if (p->state == P_ENDED) {
    unlock();
    return ESP_OK; /* gone already */
  }
  ESP_LOGW(TAG, "killing %s (pid %d) and its children", p->name, pid);
  mark_kill(pid);
  unlock();
  proc_t *me = current();
  if (me && descends(me, pid)) {
    sys_exit(EXEC_KILLED); /* among them: end now, the rest end on their own */
  }
  while (p->state == P_RUN && p->pid == pid) { /* children end before it */
    if (me) {
      delay_ticks(pdMS_TO_TICKS(10));
    } else {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
  return ESP_OK;
}

int exec_procs(exec_proc_info_t *out, int max) {
  int n = 0;
  if (!s_lock) {
    return 0;
  }
  lock(); /* tasks are deleted under it: the handles stay valid here */
  proc_t *list[EXEC_MAX_PROCS];
  int k = 0;
  for (int i = 0; i < EXEC_MAX_PROCS; i++) {
    if (s_procs[i].state == P_RUN || s_procs[i].state == P_ENDED) {
      int j = k++;
      for (; j > 0 && list[j - 1]->seq > s_procs[i].seq; j--) { /* spawn order */
        list[j] = list[j - 1];
      }
      list[j] = &s_procs[i];
    }
  }
  for (; n < k && n < max; n++) {
    proc_t *p = list[n];
    out[n].pid = p->pid;
    out[n].ppid = p->ppid;
    out[n].state = p->state == P_ENDED ? 'Z' : p->parked ? 'T' : p == active(p->term) ? 'R' : 'S';
    out[n].term = p->term;
    out[n].runtime = 0;
    if (p->task) {
      TaskStatus_t st;
      vTaskGetInfo(p->task, &st, pdFALSE, eInvalid);
      out[n].runtime = (uint32_t)st.ulRunTimeCounter;
    }
    snprintf(out[n].name, sizeof(out[n].name), "%s", p->name);
  }
  unlock();
  return n;
}

/* exec_launch() of the program at `path`, or of `entry` if set, with
 * `argv` (argv[0] is the name shown): a process of the kernel's, waited
 * for. */
static void launch(macjr_tty_t *tty, const char *path, macjr_main_t entry, int argc, char **argv) {
  const char *name = argv[0];
  const char *clear = "\x1b[0m\x1b[2J\x1b[H\x1b[?25l";
  macjr_tty_write(tty, clear, strlen(clear));
  macjr_display_flush(tty);

  size_t heap_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  int status = 0, pid;
  esp_err_t ret = exec_spawn(tty, path, entry, argc, argv, &pid);
  if (ret == ESP_OK) {
    ret = exec_wait(pid, &status);
  }
  size_t heap_after = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  if (heap_before != heap_after) {
    ESP_LOGW(TAG, "PSRAM free %u -> %u bytes", (unsigned)heap_before, (unsigned)heap_after);
  }

  if (ret == ESP_OK) {
    /* ended or killed: straight back to the menu (the exit code is in the log) */
    if (status == EXEC_KILLED) {
      ESP_LOGI(TAG, "%s killed", name);
    }
    wait_monitor_closed();
    return;
  }

  /* not loaded: the reason stays on screen until Cx */
  char msg[160];
  snprintf(msg, sizeof(msg), "\x1b[2J\x1b[H\x1b[31mCannot run %s:\r\n%s\x1b[0m\r\n", name,
           ret == ESP_ERR_INVALID_ARG ? "not a program, or needs a function\r\nthe firmware doesn't export"
                                      : esp_err_to_name(ret));
  wait_monitor_closed();
  macjr_tty_write(tty, msg, strlen(msg));
  const char *hint = "\x1b[90mPress Cx for the menu\x1b[0m";
  macjr_tty_write(tty, hint, strlen(hint));
  macjr_display_flush(tty);

  /* opened only now: keys the program read must not count here */
  int kbd = open(KBD_DEV_PATH, O_RDONLY);
  for (;;) {
    uint8_t code;
    if (kbd < 0 || read(kbd, &code, 1) != 1) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    if (!monitor_is_open() && code == KEY_MENU) {
      break;
    }
  }
  if (kbd >= 0) {
    close(kbd);
  }
}

void exec_launch(macjr_tty_t *tty, const char *path) {
  char *argv[] = {base_name(path), NULL};
  launch(tty, path, NULL, 1, argv);
}

void exec_launch_with(macjr_tty_t *tty, const char *path, const char *arg) {
  char *argv[] = {base_name(path), (char *)arg, NULL};
  launch(tty, path, NULL, 2, argv);
}

void exec_launch_args(macjr_tty_t *tty, const char *path, int argc, char *const args[]) {
  char *argv[EXEC_ARGS_MAX + 2] = {base_name(path)};
  if (argc > EXEC_ARGS_MAX) {
    argc = EXEC_ARGS_MAX;
  }
  for (int i = 0; i < argc; i++) {
    argv[i + 1] = args[i];
  }
  launch(tty, path, NULL, argc + 1, argv);
}

void exec_launch_main(macjr_tty_t *tty, const char *name, macjr_main_t entry) {
  char *argv[] = {(char *)name, NULL};
  launch(tty, NULL, entry, 1, argv);
}
