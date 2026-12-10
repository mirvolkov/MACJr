/*
 * Files for MicroPython on MACJr: open(), the os module and import of .py
 * files, on the firmware's POSIX calls (open/read/write/lseek/close, stat,
 * opendir, unlink, mkdir, rmdir -- components/exec/exports.c).
 *
 *   f = open('save.json', 'w')     'r' 'w' 'a' (+ 'b', '+'); text by default
 *   with open(path) as f: ...      read, readline, readlines, write, seek,
 *                                  tell, close, iteration by lines
 *   os.getcwd() os.chdir(path) os.listdir([path]) os.remove(path)
 *   os.mkdir(path) os.rmdir(path) os.stat(path)
 *
 * The board has no working directory of its own: the interpreter keeps one
 * (the script's directory when it runs a file, the card's root in the
 * REPL), and a relative path is taken from it -- in open(), os and import.
 * `import game` finds game.py there, `import engine.world` the package
 * engine/ (with its __init__.py).
 *
 * Programs have no errno (it's per task in picolibc), so the errors are
 * guessed: OSError(ENOENT) when the path isn't there, EEXIST when it is and
 * shouldn't be, EIO otherwise.
 */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "py/builtin.h"
#include "py/lexer.h"
#include "py/mperrno.h"
#include "py/objstr.h"
#include "py/runtime.h"
#include "py/stream.h"

#define PATH_MAX_LEN 256

/* ---------- the working directory ---------- */

static char s_cwd[PATH_MAX_LEN] = "/sdcard";

/* `path` made absolute against the working directory, with "." and ".."
 * worked out and no trailing slash, into out (PATH_MAX_LEN bytes). */
static void resolve(const char *path, char *out) {
    char tmp[PATH_MAX_LEN * 2];
    if (path[0] == '/') {
        snprintf(tmp, sizeof(tmp), "%s", path);
    } else {
        snprintf(tmp, sizeof(tmp), "%s/%s", s_cwd, path);
    }
    size_t len = 0;
    char *p = tmp;
    while (*p) {
        while (*p == '/') {
            p++;
        }
        char *seg = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t n = (size_t)(p - seg);
        if (n == 0 || (n == 1 && seg[0] == '.')) {
            continue;
        }
        if (n == 2 && seg[0] == '.' && seg[1] == '.') {
            while (len > 0 && out[len - 1] != '/') {
                len--;
            }
            if (len > 0) {
                len--; /* the slash */
            }
            continue;
        }
        if (len + 1 + n + 1 > PATH_MAX_LEN) {
            break;
        }
        out[len++] = '/';
        memcpy(out + len, seg, n);
        len += n;
    }
    if (len == 0) {
        out[len++] = '/';
    }
    out[len] = '\0';
}

static const char *resolve_obj(mp_obj_t path_in, char *out) {
    resolve(mp_obj_str_get_str(path_in), out);
    return out;
}

/* main.c: the script's directory when it runs one. */
void upy_set_cwd(const char *dir) {
    char out[PATH_MAX_LEN];
    resolve(dir, out);
    strcpy(s_cwd, out);
}

static MP_NORETURN void raise_errno(int code) {
    mp_raise_OSError(code);
}

/* ENOENT if the path isn't there, else `code`. */
static MP_NORETURN void raise_for(const char *path, int code) {
    struct stat st;
    raise_errno(stat(path, &st) != 0 ? MP_ENOENT : code);
}

/* ---------- import ---------- */

mp_import_stat_t mp_import_stat(const char *path) {
    char full[PATH_MAX_LEN];
    struct stat st;
    resolve(path, full);
    if (stat(full, &st) != 0) {
        return MP_IMPORT_STAT_NO_EXIST;
    }
    return S_ISDIR(st.st_mode) ? MP_IMPORT_STAT_DIR : MP_IMPORT_STAT_FILE;
}

/* The source goes on the Python heap; the lexer frees it when done. */
mp_lexer_t *mp_lexer_new_from_file(qstr filename) {
    char full[PATH_MAX_LEN];
    struct stat st;
    resolve(qstr_str(filename), full);
    if (stat(full, &st) != 0) {
        raise_errno(MP_ENOENT);
    }
    int fd = open(full, O_RDONLY);
    if (fd < 0) {
        raise_errno(MP_EIO);
    }
    size_t size = (size_t)st.st_size, got = 0;
    char *buf = m_new_maybe(char, size + 1);
    while (buf && got < size) {
        ssize_t n = read(fd, buf + got, size - got);
        if (n <= 0) {
            break;
        }
        got += (size_t)n;
    }
    close(fd);
    if (!buf) {
        mp_raise_type(&mp_type_MemoryError);
    }
    if (got != size) {
        m_del(char, buf, size + 1);
        raise_errno(MP_EIO);
    }
    return mp_lexer_new_from_str_len(filename, buf, size, size + 1);
}

/* ---------- file objects ---------- */

typedef struct {
    mp_obj_base_t base;
    int fd; /* -1 once closed */
} file_obj_t;

static void check_open(file_obj_t *f) {
    if (f->fd < 0) {
        mp_raise_ValueError(MP_ERROR_TEXT("I/O operation on closed file"));
    }
}

static mp_uint_t file_read(mp_obj_t self_in, void *buf, mp_uint_t size, int *errcode) {
    file_obj_t *f = MP_OBJ_TO_PTR(self_in);
    check_open(f);
    ssize_t n = read(f->fd, buf, size);
    if (n < 0) {
        *errcode = MP_EIO;
        return MP_STREAM_ERROR;
    }
    return (mp_uint_t)n;
}

static mp_uint_t file_write(mp_obj_t self_in, const void *buf, mp_uint_t size, int *errcode) {
    file_obj_t *f = MP_OBJ_TO_PTR(self_in);
    check_open(f);
    ssize_t n = write(f->fd, buf, size);
    if (n < 0) {
        *errcode = MP_EIO;
        return MP_STREAM_ERROR;
    }
    return (mp_uint_t)n;
}

static mp_uint_t file_ioctl(mp_obj_t self_in, mp_uint_t request, uintptr_t arg, int *errcode) {
    file_obj_t *f = MP_OBJ_TO_PTR(self_in);
    switch (request) {
    case MP_STREAM_FLUSH:
        check_open(f);
        return 0;
    case MP_STREAM_SEEK: {
        check_open(f);
        struct mp_stream_seek_t *s = (struct mp_stream_seek_t *)arg;
        off_t off = lseek(f->fd, s->offset, s->whence);
        if (off == (off_t)-1) {
            *errcode = MP_EINVAL;
            return MP_STREAM_ERROR;
        }
        s->offset = off;
        return 0;
    }
    case MP_STREAM_CLOSE:
        if (f->fd >= 0) {
            close(f->fd);
        }
        f->fd = -1;
        return 0;
    default:
        *errcode = MP_EINVAL;
        return MP_STREAM_ERROR;
    }
}

static void file_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    file_obj_t *f = MP_OBJ_TO_PTR(self_in);
    mp_printf(print, "<%s %d>", mp_obj_get_type_str(self_in), f->fd);
}

static const mp_rom_map_elem_t file_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&mp_stream_read_obj) },
    { MP_ROM_QSTR(MP_QSTR_readinto), MP_ROM_PTR(&mp_stream_readinto_obj) },
    { MP_ROM_QSTR(MP_QSTR_readline), MP_ROM_PTR(&mp_stream_unbuffered_readline_obj) },
    { MP_ROM_QSTR(MP_QSTR_readlines), MP_ROM_PTR(&mp_stream_unbuffered_readlines_obj) },
    { MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&mp_stream_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_seek), MP_ROM_PTR(&mp_stream_seek_obj) },
    { MP_ROM_QSTR(MP_QSTR_tell), MP_ROM_PTR(&mp_stream_tell_obj) },
    { MP_ROM_QSTR(MP_QSTR_flush), MP_ROM_PTR(&mp_stream_flush_obj) },
    { MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&mp_stream_close_obj) },
    { MP_ROM_QSTR(MP_QSTR___enter__), MP_ROM_PTR(&mp_identity_obj) },
    { MP_ROM_QSTR(MP_QSTR___exit__), MP_ROM_PTR(&mp_stream___exit___obj) },
};
static MP_DEFINE_CONST_DICT(file_locals_dict, file_locals_table);

static const mp_stream_p_t fileio_stream = {
    .read = file_read,
    .write = file_write,
    .ioctl = file_ioctl,
};

static const mp_stream_p_t textio_stream = {
    .read = file_read,
    .write = file_write,
    .ioctl = file_ioctl,
    .is_text = true,
};

static MP_DEFINE_CONST_OBJ_TYPE(
    file_type_fileio, MP_QSTR_FileIO, MP_TYPE_FLAG_ITER_IS_STREAM,
    print, file_print, protocol, &fileio_stream, locals_dict, &file_locals_dict);

static MP_DEFINE_CONST_OBJ_TYPE(
    file_type_textio, MP_QSTR_TextIOWrapper, MP_TYPE_FLAG_ITER_IS_STREAM,
    print, file_print, protocol, &textio_stream, locals_dict, &file_locals_dict);

/* open(file, mode='r', ...): other arguments (encoding, buffering, ...)
 * are taken and ignored -- text is UTF-8, files are unbuffered. */
mp_obj_t mp_builtin_open(size_t n_args, const mp_obj_t *args, mp_map_t *kwargs) {
    const char *mode = "r";
    if (n_args > 1) {
        mode = mp_obj_str_get_str(args[1]);
    } else {
        mp_map_elem_t *m = mp_map_lookup(kwargs, MP_OBJ_NEW_QSTR(MP_QSTR_mode), MP_MAP_LOOKUP);
        if (m) {
            mode = mp_obj_str_get_str(m->value);
        }
    }
    int flags = 0, rw = O_RDONLY;
    bool text = true, plus = false;
    for (const char *c = mode; *c; c++) {
        switch (*c) {
        case 'r': rw = O_RDONLY; break;
        case 'w': rw = O_WRONLY; flags |= O_CREAT | O_TRUNC; break;
        case 'a': rw = O_WRONLY; flags |= O_CREAT | O_APPEND; break;
        case 'x': rw = O_WRONLY; flags |= O_CREAT | O_EXCL; break;
        case '+': plus = true; break;
        case 'b': text = false; break;
        case 't': text = true; break;
        default: mp_raise_ValueError(MP_ERROR_TEXT("invalid mode"));
        }
    }
    if (plus) {
        rw = O_RDWR;
    }
    char path[PATH_MAX_LEN];
    resolve_obj(args[0], path);
    struct stat st;
    bool exists = stat(path, &st) == 0;
    if (!exists && !(flags & O_CREAT)) {
        raise_errno(MP_ENOENT);
    }
    if (exists && (flags & O_EXCL)) {
        raise_errno(MP_EEXIST);
    }
    if (exists && S_ISDIR(st.st_mode)) {
        raise_errno(MP_EISDIR);
    }
    int fd = open(path, rw | flags, 0666);
    if (fd < 0) {
        raise_errno(MP_EIO);
    }
    file_obj_t *f = mp_obj_malloc(file_obj_t, text ? &file_type_textio : &file_type_fileio);
    f->fd = fd;
    return MP_OBJ_FROM_PTR(f);
}
MP_DEFINE_CONST_FUN_OBJ_KW(mp_builtin_open_obj, 1, mp_builtin_open);

/* ---------- os ---------- */

static mp_obj_t os_getcwd(void) {
    return mp_obj_new_str(s_cwd, strlen(s_cwd));
}
static MP_DEFINE_CONST_FUN_OBJ_0(os_getcwd_obj, os_getcwd);

static mp_obj_t os_chdir(mp_obj_t path_in) {
    char path[PATH_MAX_LEN];
    struct stat st;
    resolve_obj(path_in, path);
    if (stat(path, &st) != 0) {
        raise_errno(MP_ENOENT);
    }
    if (!S_ISDIR(st.st_mode)) {
        raise_errno(MP_ENOTDIR);
    }
    strcpy(s_cwd, path);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(os_chdir_obj, os_chdir);

static mp_obj_t os_listdir(size_t n_args, const mp_obj_t *args) {
    char path[PATH_MAX_LEN];
    resolve(n_args ? mp_obj_str_get_str(args[0]) : ".", path);
    DIR *dir = opendir(path);
    if (!dir) {
        raise_for(path, MP_ENOTDIR);
    }
    mp_obj_t list = mp_obj_new_list(0, NULL);
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
            mp_obj_list_append(list, mp_obj_new_str(e->d_name, strlen(e->d_name)));
        }
    }
    closedir(dir);
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(os_listdir_obj, 0, 1, os_listdir);

static mp_obj_t os_remove(mp_obj_t path_in) {
    char path[PATH_MAX_LEN];
    if (unlink(resolve_obj(path_in, path)) != 0) {
        raise_for(path, MP_EIO);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(os_remove_obj, os_remove);

static mp_obj_t os_mkdir(mp_obj_t path_in) {
    char path[PATH_MAX_LEN];
    struct stat st;
    resolve_obj(path_in, path);
    if (stat(path, &st) == 0) {
        raise_errno(MP_EEXIST);
    }
    if (mkdir(path, 0777) != 0) {
        raise_errno(MP_EIO);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(os_mkdir_obj, os_mkdir);

static mp_obj_t os_rmdir(mp_obj_t path_in) {
    char path[PATH_MAX_LEN];
    if (rmdir(resolve_obj(path_in, path)) != 0) {
        raise_for(path, MP_EIO);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(os_rmdir_obj, os_rmdir);

/* os.stat(path): the 10-tuple of CPython's stat_result (mode, ino, dev,
 * nlink, uid, gid, size, atime, mtime, ctime); st[0] and st[6] are the
 * ones that mean something here. */
static mp_obj_t os_stat(mp_obj_t path_in) {
    char path[PATH_MAX_LEN];
    struct stat st;
    if (stat(resolve_obj(path_in, path), &st) != 0) {
        raise_errno(MP_ENOENT);
    }
    mp_obj_t t[10] = {
        mp_obj_new_int_from_uint(st.st_mode), MP_OBJ_NEW_SMALL_INT(0), MP_OBJ_NEW_SMALL_INT(0),
        MP_OBJ_NEW_SMALL_INT(1), MP_OBJ_NEW_SMALL_INT(0), MP_OBJ_NEW_SMALL_INT(0),
        mp_obj_new_int_from_uint(st.st_size), mp_obj_new_int(st.st_mtime),
        mp_obj_new_int(st.st_mtime), mp_obj_new_int(st.st_mtime),
    };
    return mp_obj_new_tuple(10, t);
}
static MP_DEFINE_CONST_FUN_OBJ_1(os_stat_obj, os_stat);

static const mp_rom_map_elem_t os_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_os) },
    { MP_ROM_QSTR(MP_QSTR_getcwd), MP_ROM_PTR(&os_getcwd_obj) },
    { MP_ROM_QSTR(MP_QSTR_chdir), MP_ROM_PTR(&os_chdir_obj) },
    { MP_ROM_QSTR(MP_QSTR_listdir), MP_ROM_PTR(&os_listdir_obj) },
    { MP_ROM_QSTR(MP_QSTR_remove), MP_ROM_PTR(&os_remove_obj) },
    { MP_ROM_QSTR(MP_QSTR_unlink), MP_ROM_PTR(&os_remove_obj) },
    { MP_ROM_QSTR(MP_QSTR_mkdir), MP_ROM_PTR(&os_mkdir_obj) },
    { MP_ROM_QSTR(MP_QSTR_rmdir), MP_ROM_PTR(&os_rmdir_obj) },
    { MP_ROM_QSTR(MP_QSTR_stat), MP_ROM_PTR(&os_stat_obj) },
    { MP_ROM_QSTR(MP_QSTR_sep), MP_ROM_QSTR(MP_QSTR__slash_) },
};
static MP_DEFINE_CONST_DICT(os_globals, os_globals_table);

const mp_obj_module_t upy_os_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&os_globals,
};
MP_REGISTER_MODULE(MP_QSTR_os, upy_os_module);
