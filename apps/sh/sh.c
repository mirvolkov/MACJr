/*
 * sh: a minimal command shell, the program SSH and USB sessions run
 * (/bin/sh.elf), and one of the navigator's on the board.
 *
 *   sh             interactive, until exit (or Cx / ^D on an empty line)
 *   sh -c "line"   runs one line and ends with its exit code
 *
 * Built-in commands: help, exit, cd, pwd, ls, cat, echo, cp, mv, rm,
 * mkdir, rmdir, ps, kill, clear.
 *
 * The line: words split at spaces, "double quotes" keep spaces in one
 * word. The first word is
 * a built-in command or a program: a bare name is /bin/<name>.elf, a name
 * with a slash is a path (relative to the shell's directory, cd). The
 * program runs as a child process on the shell's tty and gets the keys
 * until it ends; then the shell resets the colors, shows the cursor and
 * prints the exit code if it isn't 0. Programs run in the foreground
 * only: one at a time, the shell waits for it.
 *
 * Keys: what the tty's terminal sends (the board's keys, or an SSH
 * client's typing, keyboard_term_feed()): printable ASCII, the digit keys
 * as digits, ←ШГ (and Backspace) deletes, В↑ / Enter runs the line, П→x /
 * x→П (Up / Down) walk the history, Cx drops the line and on an empty one
 * leaves the shell, as does ^D. ^C drops the line, and stops a built-in
 * that waits or copies (cat, cp, mv), as does Cx; exit code 130. (A
 * program in front it kills: the terminal's side does that.)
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
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>

#include "keyboard.h"
#include "macjr.h"

#define LINE_MAX_  160 /* bytes of a line, at most (and the row's width) */
#define ARGS_MAX   16
#define HISTORY    8
#define KEY_INTR   0x03 /* ^C from a remote terminal */
#define STOPPED    130  /* the exit code after it, as in Unix shells */
#define PATH_MAX_  128
#define PROMPT     "\x1b[92mmacjr\x1b[0m:\x1b[94m%s\x1b[0m$ "

typedef struct {
  macjr_tty_t *tty;
  char cwd[PATH_MAX_];
  char hist[HISTORY][LINE_MAX_];
  int n_hist;
  bool quit;
  int status;     /* the last command's exit code */
  unsigned char ahead[128]; /* keys typed while a built-in ran, for the next line */
  int n_ahead;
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

/* "/" itself can't be listed (the VFS has no root directory): these are
 * what is mounted there, those that open. */
static const char *const ROOTS[] = {"bin", "dev", "sdcard", "usbflash"};

static bool root_has(const char *name) {
  char path[16];
  snprintf(path, sizeof(path), "/%s", name);
  DIR *d = opendir(path);
  if (d) {
    closedir(d);
  }
  return d != NULL;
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
  put(sh, "built-in: help exit cd pwd ls [-a] cat echo\n"
          "          cp mv rm mkdir rmdir ps kill clear\n"
          "a program: name args... runs /bin/<name>.elf\n"
          "           (a path: that file)\n"
          "           name --help: its parameters\n");
}

/* ls [-a] [dir]: one entry a line, directories with a slash; names
 * starting with a dot only with -a. */
static void cmd_ls(sh_t *sh, int argc, char **argv) {
  bool all = false;
  const char *dir_arg = ".";
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-a") == 0) {
      all = true;
    } else if (argv[i][0] == '-') {
      err(sh, "ls: %s: no such option (ls [-a] [dir])", argv[i]);
      sh->status = 1;
      return;
    } else {
      dir_arg = argv[i];
    }
  }
  char path[PATH_MAX_];
  resolve(sh, dir_arg, path, sizeof(path));
  if (strcmp(path, "/") == 0) {
    for (size_t i = 0; i < sizeof(ROOTS) / sizeof(ROOTS[0]); i++) {
      if (root_has(ROOTS[i])) {
        putf(sh, "\x1b[94m%s/\x1b[0m\n", ROOTS[i]);
      }
    }
    return;
  }
  DIR *d = opendir(path);
  if (!d) {
    err(sh, "ls: %s: no such directory", path);
    sh->status = 1;
    return;
  }
  for (struct dirent *e; (e = readdir(d));) {
    if (e->d_name[0] == '.' && !all) {
      continue;
    }
    bool dir = e->d_type == DT_DIR;
    putf(sh, "%s%s%s\x1b[0m\n", dir ? "\x1b[94m" : ends_with(e->d_name, ".elf") ? "\x1b[92m" : "", e->d_name,
         dir ? "/" : "");
  }
  closedir(d);
}

static void cmd_cd(sh_t *sh, int argc, char **argv) {
  char path[PATH_MAX_];
  resolve(sh, argc > 1 ? argv[1] : "/sdcard", path, sizeof(path));
  struct stat st;
  DIR *d = NULL;
  /* the VFS root and mount points don't stat as directories: opendir() */
  if (strcmp(path, "/") == 0 || (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) || (d = opendir(path))) {
    if (d) {
      closedir(d);
    }
    snprintf(sh->cwd, sizeof(sh->cwd), "%s", path);
  } else {
    err(sh, "cd: %s: no such directory", path);
    sh->status = 1;
  }
}

/* ---- reading, until ^C --------------------------------------------------- */

/* ^C or Cx pressed? `keys`: /dev/tty, non-blocking. Other keys are kept
 * for the next line. */
static bool stopped(sh_t *sh, int keys) {
  unsigned char key;
  while (keys >= 0 && read(keys, &key, 1) == 1) {
    if (key == KEY_INTR || key == KEY_ESC) {
      put(sh, "^C\n");
      sh->status = STOPPED;
      sh->n_ahead = 0;
      return true;
    }
    if (sh->n_ahead < (int)sizeof(sh->ahead)) {
      sh->ahead[sh->n_ahead++] = key;
    }
  }
  return false;
}

static int open_keys(void) {
  return open("/dev/tty", O_RDONLY | O_NONBLOCK);
}

/* open() for read_some(): a device that may keep us waiting (/dev/uart,
 * /dev/log) doesn't block, so that the keys can be watched. */
static int open_in(const char *path) {
  int fd = open(path, O_RDONLY);
  struct stat st;
  if (fd >= 0 && fstat(fd, &st) == 0 && !S_ISREG(st.st_mode)) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
      fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
  }
  return fd;
}

/* read(), waiting for data; -1 with sh->status STOPPED when interrupted. */
static ssize_t read_some(sh_t *sh, int fd, int keys, void *buf, size_t len) {
  for (;;) {
    if (stopped(sh, keys)) {
      return -1;
    }
    ssize_t n = read(fd, buf, len);
    if (n >= 0 || errno != EAGAIN) {
      return n;
    }
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 50000};
    if (select(fd + 1, &set, NULL, NULL, &tv) < 0) {
      usleep(50000); /* no select() there */
    }
  }
}

static void cmd_cat(sh_t *sh, int argc, char **argv) {
  int keys = open_keys();
  for (int i = 1; i < argc && sh->status != STOPPED; i++) {
    char path[PATH_MAX_];
    resolve(sh, argv[i], path, sizeof(path));
    int fd = open_in(path);
    if (fd < 0) {
      err(sh, "cat: %s: cannot open", path);
      sh->status = 1;
      continue;
    }
    char buf[128];
    ssize_t n;
    while ((n = read_some(sh, fd, keys, buf, sizeof(buf))) > 0) {
      macjr_tty_write(sh->tty, buf, (size_t)n);
      flush(sh);
    }
    close(fd);
  }
  close(keys);
}

/* The file `src` to `dst`, made or replaced. 0, or -1 (said why). */
static int copy_file(sh_t *sh, const char *src, const char *dst) {
  int in = open_in(src);
  if (in < 0) {
    err(sh, "cp: %s: cannot open", src);
    return -1;
  }
  int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out < 0) {
    err(sh, "cp: %s: cannot create", dst);
    close(in);
    return -1;
  }
  char buf[512];
  ssize_t n;
  int r = 0;
  int keys = open_keys();
  while ((n = read_some(sh, in, keys, buf, sizeof(buf))) > 0) {
    if (write(out, buf, (size_t)n) != n) {
      err(sh, "cp: %s: write failed (card full?)", dst);
      r = -1;
      break;
    }
  }
  if (n < 0) {
    if (sh->status != STOPPED) {
      err(sh, "cp: %s: read failed", src);
    }
    r = -1; /* what was copied stays, as with Unix's cp */
  }
  close(keys);
  close(in);
  close(out);
  return r;
}

static bool is_dir(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* cp / mv: src... dst, dst a directory when there are several. */
static void cmd_cp_mv(sh_t *sh, int argc, char **argv, bool move) {
  const char *name = move ? "mv" : "cp";
  if (argc < 3) {
    err(sh, "%s: %s <from>... <to>", name, name);
    sh->status = 1;
    return;
  }
  char to[PATH_MAX_];
  resolve(sh, argv[argc - 1], to, sizeof(to));
  bool into = is_dir(to);
  if (argc > 3 && !into) {
    err(sh, "%s: %s: not a directory", name, to);
    sh->status = 1;
    return;
  }
  for (int i = 1; i < argc - 1; i++) {
    char from[PATH_MAX_], dst[PATH_MAX_ * 2];
    resolve(sh, argv[i], from, sizeof(from));
    if (is_dir(from) && !move) {
      err(sh, "cp: %s: a directory (not copied)", from);
      sh->status = 1;
      continue;
    }
    if (into) {
      const char *base = strrchr(from, '/');
      snprintf(dst, sizeof(dst), "%s%s%s", to, strcmp(to, "/") == 0 ? "" : "/", base ? base + 1 : from);
    } else {
      snprintf(dst, sizeof(dst), "%s", to);
    }
    if (strcmp(from, dst) == 0) {
      err(sh, "%s: %s: the same file", name, from);
      sh->status = 1;
      continue;
    }
    if (move) {
      if (rename(from, dst) == 0) {
        continue;
      }
      if (is_dir(from)) { /* across file systems: not for a directory */
        err(sh, "mv: %s: cannot move", from);
        sh->status = 1;
        continue;
      }
      unlink(dst); /* FAT won't rename onto a file; or another file system */
      if (rename(from, dst) == 0) {
        continue;
      }
    }
    if (copy_file(sh, from, dst) != 0) {
      sh->status = 1;
    } else if (move && unlink(from) != 0) {
      err(sh, "mv: %s: copied, but not removed", from);
      sh->status = 1;
    }
  }
}

/* rm / mkdir / rmdir: the same call on every argument. */
static void cmd_each(sh_t *sh, int argc, char **argv) {
  if (argc < 2) {
    err(sh, "%s: %s <path>...", argv[0], argv[0]);
    sh->status = 1;
    return;
  }
  for (int i = 1; i < argc; i++) {
    char path[PATH_MAX_];
    resolve(sh, argv[i], path, sizeof(path));
    int r;
    if (strcmp(argv[0], "mkdir") == 0) {
      r = mkdir(path, 0755);
    } else if (strcmp(argv[0], "rmdir") == 0) {
      r = rmdir(path);
    } else if (is_dir(path)) {
      err(sh, "rm: %s: a directory (rmdir)", path);
      sh->status = 1;
      continue;
    } else {
      r = unlink(path);
    }
    if (r != 0) { /* no errno in programs: what can be told from here */
      struct stat st;
      bool there = stat(path, &st) == 0;
      const char *why = strcmp(argv[0], "mkdir") == 0 ? (there ? "already there" : "cannot create")
                        : !there                       ? "no such file"
                        : strcmp(argv[0], "rmdir") == 0 ? "not empty?"
                                                        : "cannot remove";
      err(sh, "%s: %s: %s", argv[0], path, why);
      sh->status = 1;
    }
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

/* After a program: colors reset, the cursor shown, and at the start of a
 * row. */
static void after_program(sh_t *sh) {
  put(sh, "\x1b[0m\x1b[?25h");
  if (macjr_tty_vc(sh->tty)->cursor_c > 0) {
    put(sh, "\n");
  }
}

/* The first `c` in the `n` bytes at `s`, NULL if none. */
static const char *find_char(const char *s, size_t n, char c) {
  for (size_t i = 0; i < n; i++) {
    if (s[i] == c) {
      return s + i;
    }
  }
  return NULL;
}

/* One MACJR_PARAMS choice as a command line: `name` and its arguments,
 * a value word <what=default> as <what> (its default to `defaults`). */
static void usage_line(const char *name, const char *args, int alen, char *out, size_t len, char *defaults,
                       size_t dlen) {
  int o = snprintf(out, len, "%s%s", name, alen > 0 ? " " : "");
  for (int i = 0; i < alen && o < (int)len - 1;) {
    if (args[i] != '<') {
      out[o++] = args[i++];
      out[o] = '\0';
      continue;
    }
    int end = i;
    while (end < alen && args[end] != '>') {
      end++;
    }
    const char *eq = find_char(args + i, (size_t)(end - i), '=');
    int what = (int)((eq ? eq : args + end) - (args + i + 1));
    int w = snprintf(out + o, len - o, "<%.*s>", what, args + i + 1);
    o = w > 0 && o + w < (int)len ? o + w : (int)len - 1;
    size_t d = strlen(defaults);
    if (eq && d + 1 < dlen) {
      snprintf(defaults + d, dlen - d, "%s<%.*s> default: %.*s", d ? "\n" : "", what, args + i + 1,
               (int)(args + end - eq - 1), eq + 1);
    }
    i = end < alen ? end + 1 : end;
  }
}

/* `name --help`: the ways to start the program it declares (MACJR_PARAMS),
 * one a line as a command line, then what it does; the defaults of the
 * values to type. False if it declares none (then the program gets --help
 * itself). */
static bool show_params(sh_t *sh, const char *path, const char *name) {
  char text[MACJR_PARAMS_MAX + 1];
  if (sys_params(path, text, sizeof(text)) == 0) {
    return false;
  }
  char lines[16][LINE_MAX_];
  const char *labels[16];
  int label_len[16], n = 0, width = 0;
  char defaults[256] = "";
  bool values = false;
  for (const char *l = text; *l && n < 16;) {
    const char *end = strchr(l, '\n'), *tab = strchr(l, '\t');
    end = end ? end : l + strlen(l);
    if (!(tab && tab < end)) {
      tab = NULL;
    }
    int alen = (int)((tab ? tab : end) - l);
    values = values || find_char(l, (size_t)alen, '<') != NULL;
    usage_line(name, l, alen, lines[n], sizeof(lines[n]), defaults, sizeof(defaults));
    labels[n] = tab ? tab + 1 : "";
    label_len[n] = tab ? (int)(end - tab - 1) : 0;
    int w = (int)strlen(lines[n]);
    width = w > width ? w : width;
    n++;
    l = *end ? end + 1 : end;
  }
  int cols = macjr_tty_cols(sh->tty);
  width = width > cols / 2 ? cols / 2 : width;
  for (int i = 0; i < n; i++) {
    putf(sh, "  \x1b[92m%-*s\x1b[0m  %.*s\n", width, lines[i], label_len[i], labels[i]);
  }
  for (const char *d = defaults; *d;) {
    const char *end = strchr(d, '\n');
    end = end ? end : d + strlen(d);
    putf(sh, "  \x1b[90m%.*s\x1b[0m\n", (int)(end - d), d);
    d = *end ? end + 1 : end;
  }
  if (values) {
    put(sh, "  \x1b[90mtype a value in place of its <...>; \"quote\" it\n"
            "  if it has spaces\x1b[0m\n");
  }
  return true;
}

static void run_program(sh_t *sh, int argc, char **argv) {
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
  if (argc == 2 && strcmp(argv[1], "--help") == 0 && show_params(sh, path, argv[0])) {
    return;
  }
  flush(sh);
  int pid = sys_spawn_ex(path, argc, argv, NULL); /* in front: it gets the keys */
  if (pid < 0) {
    err(sh, "%s: %s", argv[0],
        pid == -ENOEXEC ? "not a program, or needs what the firmware lacks"
        : pid == -ENOMEM ? "out of memory"
        : pid == -EAGAIN ? "too many processes"
                         : "cannot run");
    sh->status = 126;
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

/* Split `line` (changed in place) into words. How many. */
static int split(char *line, char **argv) {
  int argc = 0;
  char *p = line;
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
  argv[argc] = NULL;
  return argc;
}

static void run_line(sh_t *sh, char *line) {
  char *argv[ARGS_MAX + 1];
  int argc = split(line, argv);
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
  } else if (strcmp(c, "cp") == 0 || strcmp(c, "mv") == 0) {
    cmd_cp_mv(sh, argc, argv, c[0] == 'm');
  } else if (strcmp(c, "rm") == 0 || strcmp(c, "mkdir") == 0 || strcmp(c, "rmdir") == 0) {
    cmd_each(sh, argc, argv);
  } else if (strcmp(c, "ps") == 0) {
    cmd_ps(sh);
  } else if (strcmp(c, "kill") == 0) {
    cmd_kill(sh, argc, argv);
  } else if (strcmp(c, "clear") == 0) {
    put(sh, "\x1b[0m\x1b[2J\x1b[H");
  } else {
    run_program(sh, argc, argv);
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

/* ---- completion ---------------------------------------------------------- */

#define CANDS_MAX 32
#define CAND_LEN  64

static const char *const BUILTINS[] = {"cat",  "cd", "clear", "cp", "echo", "exit",  "help", "kill",
                                       "ls",   "mkdir", "mv",  "ps", "pwd",  "rm", "rmdir"};

/* What the word being typed may become: built-ins and /bin programs for
 * the first word, files for the others (and for a path). */
typedef struct {
  size_t start;              /* where the word starts in the line */
  char word[LINE_MAX_];      /* the word as typed, before cycling */
  char cand[CANDS_MAX][CAND_LEN];
  int n;
  int at;                    /* the one shown, -1: the word as typed */
  bool active;               /* cycling with Up / Down */
} comp_t;

/* Sorted in, no duplicates; dropped once CANDS_MAX are there. */
static void add_cand(comp_t *c, const char *s) {
  if (c->n >= CANDS_MAX || strlen(s) >= CAND_LEN) {
    return;
  }
  int i = 0;
  for (; i < c->n; i++) {
    int r = strcmp(s, c->cand[i]);
    if (r == 0) {
      return;
    }
    if (r < 0) {
      break;
    }
  }
  memmove(c->cand[i + 1], c->cand[i], (size_t)(c->n - i) * CAND_LEN);
  snprintf(c->cand[i], CAND_LEN, "%s", s);
  c->n++;
}

static bool starts_with(const char *s, const char *head) {
  return strncmp(s, head, strlen(head)) == 0;
}

/* The candidates for the last word of `line`. */
static void gather(const sh_t *sh, comp_t *c, const char *line) {
  const char *sp = strrchr(line, ' ');
  c->start = sp ? (size_t)(sp - line) + 1 : 0;
  snprintf(c->word, sizeof(c->word), "%s", line + c->start);
  c->n = 0;
  c->at = -1;
  bool first = strspn(line, " ") >= c->start; /* nothing but spaces before it */
  const char *slash = strrchr(c->word, '/');
  if (first && !slash) { /* a command */
    for (size_t i = 0; i < sizeof(BUILTINS) / sizeof(BUILTINS[0]); i++) {
      if (starts_with(BUILTINS[i], c->word)) {
        add_cand(c, BUILTINS[i]);
      }
    }
    DIR *d = opendir("/bin");
    for (struct dirent *e; d && (e = readdir(d));) {
      size_t n = strlen(e->d_name);
      if (ends_with(e->d_name, ".elf") && n - 4 < CAND_LEN && starts_with(e->d_name, c->word)) {
        char name[CAND_LEN];
        snprintf(name, sizeof(name), "%.*s", (int)(n - 4), e->d_name);
        add_cand(c, name);
      }
    }
    if (d) {
      closedir(d);
    }
    return;
  }
  /* a file: the directory part as typed, the name's beginning after it */
  char dir_typed[LINE_MAX_] = "", path[PATH_MAX_];
  const char *base = c->word;
  if (slash) {
    snprintf(dir_typed, sizeof(dir_typed), "%.*s", (int)(slash - c->word) + 1, c->word);
    base = slash + 1;
  }
  resolve(sh, dir_typed[0] ? dir_typed : ".", path, sizeof(path));
  if (strcmp(path, "/") == 0) {
    for (size_t i = 0; i < sizeof(ROOTS) / sizeof(ROOTS[0]); i++) {
      if (starts_with(ROOTS[i], base) && root_has(ROOTS[i])) {
        char name[CAND_LEN];
        snprintf(name, sizeof(name), "%s%s/", dir_typed, ROOTS[i]);
        add_cand(c, name);
      }
    }
    return;
  }
  DIR *d = opendir(path);
  for (struct dirent *e; d && (e = readdir(d));) {
    if (starts_with(e->d_name, base) && (base[0] == '.' || e->d_name[0] != '.')) {
      char name[CAND_LEN];
      int n = snprintf(name, sizeof(name), "%s%s%s", dir_typed, e->d_name, e->d_type == DT_DIR ? "/" : "");
      if (n > 0 && n < CAND_LEN) {
        add_cand(c, name);
      }
    }
  }
  if (d) {
    closedir(d);
  }
}

/* Put `word` in place of the last word of `line`, if it fits in `room`. */
static bool put_word(char *line, size_t *len, const comp_t *c, const char *word, int room) {
  size_t n = c->start + strlen(word);
  if ((int)n > room) {
    return false;
  }
  snprintf(line + c->start, LINE_MAX_ - c->start, "%s", word);
  *len = n;
  return true;
}

/* Tab: as far as all the candidates agree; a single one whole, with a
 * space after it (a directory: its slash); several that agree no further:
 * listed. */
static void complete(sh_t *sh, char *line, size_t *len, int room) {
  comp_t c;
  gather(sh, &c, line);
  if (c.n == 0) {
    return;
  }
  char common[CAND_LEN];
  snprintf(common, sizeof(common), "%s", c.cand[0]);
  for (int i = 1; i < c.n; i++) {
    size_t k = 0;
    while (common[k] && common[k] == c.cand[i][k]) {
      k++;
    }
    common[k] = '\0';
  }
  if (c.n == 1) {
    size_t n = strlen(common);
    if (n > 0 && common[n - 1] != '/' && n + 1 < sizeof(common)) {
      common[n] = ' ';
      common[n + 1] = '\0';
    }
  }
  if (strlen(common) > strlen(c.word)) {
    put_word(line, len, &c, common, room);
  } else if (c.n > 1) { /* nothing to add: show them */
    put(sh, "\n");
    int cols = macjr_tty_cols(sh->tty), at = 0;
    for (int i = 0; i < c.n; i++) {
      int w = (int)strlen(c.cand[i]) + 2;
      if (at > 0 && at + w > cols) {
        put(sh, "\n");
        at = 0;
      }
      putf(sh, "%s  ", c.cand[i]);
      at += w;
    }
    put(sh, "\n");
  }
  redraw(sh, line);
}

static int next_key(sh_t *sh) {
  if (sh->n_ahead == 0) {
    return sys_getkey();
  }
  int key = sh->ahead[0];
  memmove(sh->ahead, sh->ahead + 1, (size_t)--sh->n_ahead);
  return key;
}

/* Read a line into `line` (LINE_MAX_ bytes). False to leave the shell. */
static bool read_line(sh_t *sh, char *line) {
  size_t len = 0;
  int at_hist = sh->n_hist; /* n_hist: the line being typed */
  bool in_hist = false;     /* Up / Down walk the history (else: completions) */
  comp_t comp;
  comp.active = false;
  line[0] = '\0';
  redraw(sh, line);
  for (;;) {
    int key = next_key(sh);
    bool up_down = key == KEY_MK_P_TO_X || key == KEY_MK_X_TO_P;
    if (!up_down) {
      comp.active = false; /* the candidate shown stays */
      if (key != KEY_ESC && key != 0x04) {
        in_hist = false; /* edited: Up / Down complete it now */
      }
    }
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
    } else if (key == KEY_INTR) { /* a new prompt, the line isn't run */
      put(sh, "^C\n");
      len = 0;
      line[0] = '\0';
      at_hist = sh->n_hist;
      redraw(sh, line);
    } else if (key == 0x04) { /* ^D */
      if (len == 0) {
        put(sh, "\n");
        return false;
      }
    } else if (key == '\t') {
      complete(sh, line, &len, room);
    } else if (up_down && len > 0 && !in_hist) { /* the candidates for the word, in turn */
      if (!comp.active) {
        gather(sh, &comp, line);
        comp.active = true;
      }
      if (comp.n > 0) {
        int span = comp.n + 1; /* the candidates and the word as typed */
        int to = comp.at + 1 + (key == KEY_MK_X_TO_P ? 1 : -1); /* Down: the next */
        to = (to % span + span) % span - 1;
        comp.at = to;
        if (put_word(line, &len, &comp, to < 0 ? comp.word : comp.cand[to], room)) {
          redraw(sh, line);
        }
      }
    } else if (up_down) { /* Up, Down: the history */
      in_hist = true;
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
      if (!read_line(sh, line)) {
        break;
      }
      remember(sh, line);
      run_line(sh, line);
    }
    status = sh->status;
  }
  flush(sh);
  return status;
}
