/*
 * sh: a minimal command shell, the program SSH and USB sessions run
 * (/bin/sh.elf), and one of the navigator's on the board.
 *
 *   sh             interactive, until exit (or Cx / ^D on an empty line)
 *   sh -c "line"   runs one line and ends with its exit code
 *
 * Built-in commands: help, exit, cd, pwd, ls, cat, echo, ps, kill, clear.
 *
 * The line: words split at spaces, "double quotes" keep spaces in one
 * word, a trailing & runs the program in the background. The first word is
 * a built-in command or a program: a bare name is /bin/<name>.elf, a name
 * with a slash is a path (relative to the shell's directory, cd). The
 * program runs as a child process on the shell's tty and gets the keys
 * until it ends; then the shell resets the colors, shows the cursor and
 * prints the exit code if it isn't 0. Background children are reaped
 * before each prompt.
 *
 * Keys: what the tty's terminal sends (the board's keys, or an SSH
 * client's typing, keyboard_term_feed()): printable ASCII, the digit keys
 * as digits, ←ШГ (and Backspace) deletes, В↑ / Enter runs the line, П→x /
 * x→П (Up / Down) walk the history, Cx drops the line and on an empty one
 * leaves the shell, as does ^D.
 *
 * Layout comes from the tty's size: the line may take what is left of the
 * row after the prompt.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "keyboard.h"
#include "macjr.h"

#define LINE_MAX_  160 /* bytes of a line, at most (and the row's width) */
#define ARGS_MAX   16
#define HISTORY    8
#define BG_MAX     8
#define PATH_MAX_  128
#define PROMPT     "\x1b[92mmacjr\x1b[0m:\x1b[94m%s\x1b[0m$ "

typedef struct {
  macjr_tty_t *tty;
  char cwd[PATH_MAX_];
  char hist[HISTORY][LINE_MAX_];
  int n_hist;
  int bg[BG_MAX]; /* background children not reaped yet, 0 = free */
  bool quit;
  int status;     /* the last command's exit code */
} sh_t;

/* ---- output ------------------------------------------------------------ */

static void put(sh_t *sh, const char *s) {
  macjr_tty_write(sh->tty, s, strlen(s));
}

static void putf(sh_t *sh, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void putf(sh_t *sh, const char *fmt, ...) {
  char buf[200];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n > 0) {
    macjr_tty_write(sh->tty, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
  }
}

static void flush(sh_t *sh) {
  macjr_display_flush(sh->tty);
}

/* An error line, in red. */
static void err(sh_t *sh, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void err(sh_t *sh, const char *fmt, ...) {
  char buf[160];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  putf(sh, "\x1b[91msh: %s\x1b[0m\n", buf);
}

/* ---- paths --------------------------------------------------------------- */

/* `path` against the shell's directory into `out`, with "." and ".."
 * worked out. */
static void resolve(const sh_t *sh, const char *path, char *out, size_t len) {
  char tmp[PATH_MAX_ * 2];
  if (path[0] == '/') {
    snprintf(tmp, sizeof(tmp), "%s", path);
  } else {
    snprintf(tmp, sizeof(tmp), "%s/%s", strcmp(sh->cwd, "/") == 0 ? "" : sh->cwd, path);
  }
  size_t o = 0;
  out[0] = '\0';
  for (char *part = tmp, *next; part; part = next) {
    next = strchr(part, '/');
    if (next) {
      *next++ = '\0';
    }
    if (*part == '\0' || strcmp(part, ".") == 0) {
      continue;
    }
    if (strcmp(part, "..") == 0) {
      char *slash = strrchr(out, '/');
      o = slash ? (size_t)(slash - out) : 0;
      out[o] = '\0';
      continue;
    }
    int n = snprintf(out + o, len - o, "/%s", part);
    if (n < 0 || (size_t)n >= len - o) {
      break;
    }
    o += (size_t)n;
  }
  if (o == 0) {
    snprintf(out, len, "/");
  }
}

static bool ends_with(const char *s, const char *tail) {
  size_t a = strlen(s), b = strlen(tail);
  if (a < b) {
    return false;
  }
  for (s += a - b; *tail; s++, tail++) {
    char c = *s >= 'A' && *s <= 'Z' ? (char)(*s + 32) : *s;
    if (c != *tail) { /* `tail` in lower case */
      return false;
    }
  }
  return true;
}

/* ---- built-in commands --------------------------------------------------- */

static void cmd_help(sh_t *sh) {
  put(sh, "built-in: help exit cd pwd ls cat echo\n"
          "          ps kill clear\n"
          "a program: name args... runs /bin/<name>.elf\n"
          "           (a path: that file); & at the end:\n"
          "           in the background\n"
          "^C kills the program in front (SSH, USB)\n");
}

static void cmd_ls(sh_t *sh, int argc, char **argv) {
  char path[PATH_MAX_];
  resolve(sh, argc > 1 ? argv[1] : ".", path, sizeof(path));
  DIR *d = opendir(path);
  if (!d) {
    err(sh, "ls: %s: no such directory", path);
    sh->status = 1;
    return;
  }
  int cols = macjr_tty_cols(sh->tty), at = 0;
  for (struct dirent *e; (e = readdir(d));) {
    char name[64];
    bool dir = e->d_type == DT_DIR;
    int n = snprintf(name, sizeof(name), "%s%s", e->d_name, dir ? "/" : "");
    int w = n + 2;
    if (at > 0 && at + w > cols) {
      put(sh, "\n");
      at = 0;
    }
    putf(sh, "%s%s\x1b[0m  ", dir ? "\x1b[94m" : ends_with(e->d_name, ".elf") ? "\x1b[92m" : "", name);
    at += w;
  }
  closedir(d);
  if (at > 0) {
    put(sh, "\n");
  }
}

static void cmd_cd(sh_t *sh, int argc, char **argv) {
  char path[PATH_MAX_];
  resolve(sh, argc > 1 ? argv[1] : "/sdcard", path, sizeof(path));
  struct stat st;
  DIR *d = NULL;
  /* the VFS root and mount points don't stat as directories: opendir() */
  if ((stat(path, &st) == 0 && S_ISDIR(st.st_mode)) || (d = opendir(path))) {
    if (d) {
      closedir(d);
    }
    snprintf(sh->cwd, sizeof(sh->cwd), "%s", path);
  } else {
    err(sh, "cd: %s: no such directory", path);
    sh->status = 1;
  }
}

static void cmd_cat(sh_t *sh, int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    char path[PATH_MAX_];
    resolve(sh, argv[i], path, sizeof(path));
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
      err(sh, "cat: %s: cannot open", path);
      sh->status = 1;
      continue;
    }
    char buf[128];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
      macjr_tty_write(sh->tty, buf, (size_t)n);
      flush(sh);
    }
    close(fd);
  }
}

static void cmd_ps(sh_t *sh) {
  sys_proc_t info[16];
  int n = sys_procs(info, 16);
  put(sh, "  PID  PPID S TTY  CPU s NAME\n");
  for (int i = 0; i < n; i++) {
    char tty[8];
    snprintf(tty, sizeof(tty), info[i].term ? "pts%d" : "con", info[i].term);
    putf(sh, "%5d %5d %c %-4s %5u %s%s\n", info[i].pid, info[i].ppid, info[i].state, tty,
         (unsigned)(info[i].runtime / 1000000u), info[i].name, info[i].pid == sys_getpid() ? " *" : "");
  }
}

static void cmd_kill(sh_t *sh, int argc, char **argv) {
  if (argc < 2) {
    err(sh, "kill: kill <pid>...");
    sh->status = 1;
    return;
  }
  for (int i = 1; i < argc; i++) {
    int pid = atoi(argv[i]);
    int r = sys_kill(pid);
    if (r < 0) {
      err(sh, "kill: %s: %s", argv[i], r == -EPERM ? "not allowed" : "no such process");
      sh->status = 1;
    }
  }
}

/* ---- running programs ---------------------------------------------------- */

/* The background children that have ended: reaped, and said so. */
static void reap_bg(sh_t *sh) {
  for (int i = 0; i < BG_MAX; i++) {
    int st;
    if (sh->bg[i] && sys_waitpid(sh->bg[i], &st, SYS_WNOHANG) != 0) {
      putf(sh, "\x1b[90m[%d] done, exit code %d\x1b[0m\n", sh->bg[i], st);
      sh->bg[i] = 0;
    }
  }
}

/* After a program: colors reset, the cursor shown, and at the start of a
 * row. */
static void after_program(sh_t *sh) {
  put(sh, "\x1b[0m\x1b[?25h");
  if (macjr_tty_vc(sh->tty)->cursor_c > 0) {
    put(sh, "\n");
  }
}

static void run_program(sh_t *sh, int argc, char **argv, bool bg) {
  char path[PATH_MAX_];
  if (strchr(argv[0], '/')) {
    resolve(sh, argv[0], path, sizeof(path));
  } else {
    snprintf(path, sizeof(path), "%s/%s%s", "/bin", argv[0], ends_with(argv[0], ".elf") ? "" : ".elf");
  }
  struct stat st;
  if (stat(path, &st) != 0) {
    err(sh, "%s: not found", argv[0]);
    sh->status = 127;
    return;
  }
  sys_spawn_opts_t opts = {.flags = bg ? SYS_SPAWN_BG : 0};
  flush(sh);
  int pid = sys_spawn_ex(path, argc, argv, &opts);
  if (pid < 0) {
    err(sh, "%s: %s", argv[0],
        pid == -ENOEXEC ? "not a program, or needs what the firmware lacks"
        : pid == -ENOMEM ? "out of memory"
        : pid == -EAGAIN ? "too many processes"
                         : "cannot run");
    sh->status = 126;
    return;
  }
  if (bg) {
    for (int i = 0; i < BG_MAX; i++) {
      if (!sh->bg[i]) {
        sh->bg[i] = pid;
        break;
      }
    }
    putf(sh, "[%d]\n", pid);
    return;
  }
  int status = 0;
  sys_wait(pid, &status);
  sh->status = status;
  after_program(sh);
  if (status != 0) {
    putf(sh, "\x1b[90m[exit code %d%s]\x1b[0m\n", status, status == SYS_KILLED ? ", killed" : "");
  }
}

/* ---- the line ------------------------------------------------------------ */

/* Split `line` (changed in place) into words; a trailing "&" goes to
 * `*bg`. How many words. */
static int split(char *line, char **argv, bool *bg) {
  int argc = 0;
  char *p = line;
  *bg = false;
  while (*p && argc < ARGS_MAX) {
    while (*p == ' ' || *p == '\t') {
      p++;
    }
    if (!*p) {
      break;
    }
    char *w = p, *o = p;
    bool quoted = false;
    for (; *p && (quoted || (*p != ' ' && *p != '\t')); p++) {
      if (*p == '"') {
        quoted = !quoted;
      } else {
        *o++ = *p;
      }
    }
    if (*p) {
      p++;
    }
    *o = '\0';
    argv[argc++] = w;
  }
  if (argc > 0 && strcmp(argv[argc - 1], "&") == 0) {
    *bg = true;
    argc--;
  } else if (argc > 0) {
    size_t n = strlen(argv[argc - 1]);
    if (n > 1 && argv[argc - 1][n - 1] == '&') {
      argv[argc - 1][n - 1] = '\0';
      *bg = true;
    }
  }
  argv[argc] = NULL;
  return argc;
}

static void run_line(sh_t *sh, char *line) {
  char *argv[ARGS_MAX + 1];
  bool bg;
  int argc = split(line, argv, &bg);
  if (argc == 0) {
    return;
  }
  sh->status = 0;
  const char *c = argv[0];
  if (strcmp(c, "help") == 0) {
    cmd_help(sh);
  } else if (strcmp(c, "exit") == 0) {
    sh->quit = true;
    sh->status = argc > 1 ? atoi(argv[1]) : 0;
  } else if (strcmp(c, "cd") == 0) {
    cmd_cd(sh, argc, argv);
  } else if (strcmp(c, "pwd") == 0) {
    putf(sh, "%s\n", sh->cwd);
  } else if (strcmp(c, "ls") == 0) {
    cmd_ls(sh, argc, argv);
  } else if (strcmp(c, "cat") == 0) {
    cmd_cat(sh, argc, argv);
  } else if (strcmp(c, "echo") == 0) {
    for (int i = 1; i < argc; i++) {
      putf(sh, "%s%s", argv[i], i + 1 < argc ? " " : "");
    }
    put(sh, "\n");
  } else if (strcmp(c, "ps") == 0) {
    cmd_ps(sh);
  } else if (strcmp(c, "kill") == 0) {
    cmd_kill(sh, argc, argv);
  } else if (strcmp(c, "clear") == 0) {
    put(sh, "\x1b[0m\x1b[2J\x1b[H");
  } else {
    run_program(sh, argc, argv, bg);
  }
  flush(sh);
}

/* A key as the character it types, 0 for none: printable ASCII, and the
 * board's digit and arithmetic keys. */
static char key_char(int key) {
  switch (key) {
  case KEY_MK_0: return '0';
  case KEY_MK_1: return '1';
  case KEY_MK_2: return '2';
  case KEY_MK_3: return '3';
  case KEY_MK_4: return '4';
  case KEY_MK_5: return '5';
  case KEY_MK_6: return '6';
  case KEY_MK_7: return '7';
  case KEY_MK_8: return '8';
  case KEY_MK_9: return '9';
  case KEY_MK_DOT: return '.';
  case KEY_MK_MINUS: return '-';
  case KEY_MK_PLUS: return '+';
  case KEY_MK_MUL: return '*';
  case KEY_MK_DIV: return '/';
  default: return key >= 0x20 && key < 0x7f ? (char)key : 0;
  }
}

/* The prompt and `line` again on the current row. */
static void redraw(sh_t *sh, const char *line) {
  put(sh, "\r\x1b[K");
  putf(sh, PROMPT, sh->cwd);
  put(sh, line);
  flush(sh);
}

/* The prompt's width on screen: the directory and "macjr:$ ". */
static int prompt_width(const sh_t *sh) {
  return (int)strlen(sh->cwd) + 8;
}

/* Read a line into `line` (LINE_MAX_ bytes). False to leave the shell. */
static bool read_line(sh_t *sh, char *line) {
  size_t len = 0;
  int at_hist = sh->n_hist; /* n_hist: the line being typed */
  line[0] = '\0';
  redraw(sh, line);
  for (;;) {
    int key = sys_getkey();
    int room = macjr_tty_cols(sh->tty) - prompt_width(sh) - 1;
    if (room > LINE_MAX_ - 1) {
      room = LINE_MAX_ - 1;
    }
    char ch = key_char(key);
    if (key == KEY_MK_ENTER || key == '\r' || key == '\n') {
      put(sh, "\n");
      flush(sh);
      return true;
    } else if (key == KEY_MK_STEP_BCK || key == 0x7f || key == '\b') {
      if (len > 0) {
        line[--len] = '\0';
        put(sh, "\b \b");
        flush(sh);
      }
    } else if (key == KEY_ESC) {
      if (len == 0) {
        put(sh, "\n");
        return false;
      }
      len = 0;
      line[0] = '\0';
      redraw(sh, line);
    } else if (key == 0x04) { /* ^D */
      if (len == 0) {
        put(sh, "\n");
        return false;
      }
    } else if (key == KEY_MK_P_TO_X || key == KEY_MK_X_TO_P) { /* Up, Down */
      int to = at_hist + (key == KEY_MK_P_TO_X ? -1 : 1);
      int oldest = sh->n_hist > HISTORY ? sh->n_hist - HISTORY : 0;
      if (to >= oldest && to <= sh->n_hist) {
        at_hist = to;
        snprintf(line, LINE_MAX_, "%s", to < sh->n_hist ? sh->hist[to % HISTORY] : "");
        if ((int)strlen(line) > room) {
          line[room > 0 ? room : 0] = '\0';
        }
        len = strlen(line);
        redraw(sh, line);
      }
    } else if (ch && (int)len < room) {
      line[len++] = ch;
      line[len] = '\0';
      char s[2] = {ch, '\0'};
      put(sh, s);
      flush(sh);
    }
  }
}

static void remember(sh_t *sh, const char *line) {
  if (!line[0] || (sh->n_hist > 0 && strcmp(sh->hist[(sh->n_hist - 1) % HISTORY], line) == 0)) {
    return;
  }
  snprintf(sh->hist[sh->n_hist % HISTORY], LINE_MAX_, "%s", line);
  sh->n_hist++;
}

/* Kill and reap the background children still running. */
static void end_bg(sh_t *sh) {
  for (int i = 0; i < BG_MAX; i++) {
    if (sh->bg[i]) {
      sys_kill(sh->bg[i]);
      sys_wait(sh->bg[i], NULL);
      sh->bg[i] = 0;
    }
  }
}

int main(int argc, char **argv, macjr_tty_t *tty) {
  /* on the stack (~1.5 KB of 16): nothing to give back if it is killed */
  sh_t state = {.tty = tty};
  sh_t *sh = &state;
  snprintf(sh->cwd, sizeof(sh->cwd), "/sdcard");
  int status = 0;
  if (argc >= 3 && strcmp(argv[1], "-c") == 0) {
    char line[LINE_MAX_ * 2];
    snprintf(line, sizeof(line), "%s", argv[2]);
    run_line(sh, line);
    status = sh->status;
  } else {
    put(sh, "\x1b[0m\x1b[?25h");
    putf(sh, "MacJr sh: %dx%d, help for commands\n", macjr_tty_cols(tty), macjr_tty_rows(tty));
    char line[LINE_MAX_];
    while (!sh->quit) {
      reap_bg(sh);
      if (!read_line(sh, line)) {
        break;
      }
      remember(sh, line);
      run_line(sh, line);
    }
    status = sh->status;
  }
  end_bg(sh);
  flush(sh);
  return status;
}
