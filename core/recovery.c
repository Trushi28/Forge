#include "recovery.h"
#include "compat.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ── File stamps ─────────────────────────────────────────────── */

bool file_stamp(const char *path, FileStamp *st) {
    memset(st, 0, sizeof(*st));
    struct stat sb;
    if (!path || !path[0] || stat(path, &sb) != 0) return false;
    st->valid = true;
    st->mtime_sec = (int64_t)FORGE_ST_MTIM(sb).tv_sec;
    st->mtime_nsec = FORGE_ST_MTIM(sb).tv_nsec;
    st->size = sb.st_size;
    st->ino = sb.st_ino;
    return true;
}

bool file_stamp_changed(const FileStamp *before, const FileStamp *now) {
    if (!before->valid) return now->valid;
    if (!now->valid) return true; /* deleted */
    return before->mtime_sec != now->mtime_sec ||
           before->mtime_nsec != now->mtime_nsec ||
           before->size != now->size || before->ino != now->ino;
}

/* ── Swap directory ──────────────────────────────────────────── */

static char g_dir_override[1024];

void recovery_set_dir(const char *dir) {
    snprintf(g_dir_override, sizeof(g_dir_override), "%s", dir ? dir : "");
}

static bool mkdir_p(const char *dir) {
    char tmp[1024];
    if (snprintf(tmp, sizeof(tmp), "%s", dir) >= (int)sizeof(tmp)) return false;
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return false;
        *p = '/';
    }
    return mkdir(tmp, 0700) == 0 || errno == EEXIST;
}

static bool swap_dir(char *out, size_t cap) {
    if (g_dir_override[0])
        return snprintf(out, cap, "%s", g_dir_override) < (int)cap;
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && forge_path_is_abs(xdg))
        return snprintf(out, cap, "%s/forge/swap", xdg) < (int)cap;
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    return snprintf(out, cap, "%s/.cache/forge/swap", home) < (int)cap;
}

static uint64_t fnv1a(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 1099511628211ULL;
    }
    return h;
}

bool swap_path_for(const char *filepath, char *out, size_t cap) {
    if (!filepath || !filepath[0]) return false;
    char dir[1024];
    if (!swap_dir(dir, sizeof(dir))) return false;
    /* Escape the path into one file name: '%' -> "%%", '/' -> "%". Long
       names fall back to a hash plus the base name to stay under NAME_MAX. */
    char name[256];
    size_t n = 0;
    bool fits = true;
    for (const char *p = filepath; *p; p++) {
        size_t need = (*p == '%') ? 2 : 1;
        if (n + need >= 200) { fits = false; break; }
        if (*p == '%') { name[n++] = '%'; name[n++] = '%'; }
        else if (*p == '/') name[n++] = '%';
        else name[n++] = *p;
    }
    name[n] = '\0';
    if (!fits) {
        const char *base = strrchr(filepath, '/');
        base = base ? base + 1 : filepath;
        snprintf(name, sizeof(name), "%016llx-%.100s",
                 (unsigned long long)fnv1a(filepath), base);
    }
    return snprintf(out, cap, "%s/%s.swp", dir, name) < (int)cap;
}

int swap_write(const char *filepath, const char *text, size_t len) {
    char path[1400], dir[1024], tmp[1500];
    if (!swap_path_for(filepath, path, sizeof(path))) return -1;
    if (!swap_dir(dir, sizeof(dir)) || !mkdir_p(dir)) return -1;
    if (snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path) >= (int)sizeof(tmp)) return -1;
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    (void)fchmod(fd, 0600);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, text + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return -1;
        }
        off += (size_t)w;
    }
    if (close(fd) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

char *swap_read(const char *filepath, size_t *len) {
    char path[1400];
    if (len) *len = 0;
    if (!swap_path_for(filepath, path, sizeof(path))) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *data = malloc((size_t)sz + 1);
    if (!data) { fclose(f); return NULL; }
    size_t got = fread(data, 1, (size_t)sz, f);
    fclose(f);
    data[got] = '\0';
    if (len) *len = got;
    return data;
}

bool swap_exists(const char *filepath) {
    char path[1400];
    struct stat sb;
    return swap_path_for(filepath, path, sizeof(path)) && stat(path, &sb) == 0;
}

void swap_remove(const char *filepath) {
    char path[1400];
    if (swap_path_for(filepath, path, sizeof(path))) unlink(path);
}

/* ── Diff summary ────────────────────────────────────────────── */

static size_t count_lines(const char *s, size_t len) {
    size_t n = len ? 1 : 0;
    for (size_t i = 0; i < len; i++)
        if (s[i] == '\n' && i + 1 < len) n++;
    return n;
}

void recovery_diff_summary(const char *disk, size_t disk_len,
                           const char *swap, size_t swap_len,
                           char *out, size_t cap) {
    /* Trim the common prefix and suffix (by lines) and report the size of
       the middle region on each side. Cheap, and good enough to tell the
       user how much work the swap file holds. */
    size_t a0 = 0, b0 = 0;
    size_t prefix_lines = 0;
    while (a0 < disk_len && b0 < swap_len) {
        const char *ae = memchr(disk + a0, '\n', disk_len - a0);
        const char *be = memchr(swap + b0, '\n', swap_len - b0);
        size_t al = ae ? (size_t)(ae - (disk + a0)) + 1 : disk_len - a0;
        size_t bl = be ? (size_t)(be - (swap + b0)) + 1 : swap_len - b0;
        if (al != bl || memcmp(disk + a0, swap + b0, al) != 0) break;
        a0 += al; b0 += bl; prefix_lines++;
    }
    size_t a1 = disk_len, b1 = swap_len;
    while (a1 > a0 && b1 > b0) {
        size_t as = a1, bs = b1;
        /* step back over one line (the one ending at a1/b1) */
        if (as > a0 && disk[as - 1] == '\n') as--;
        while (as > a0 && disk[as - 1] != '\n') as--;
        if (bs > b0 && swap[bs - 1] == '\n') bs--;
        while (bs > b0 && swap[bs - 1] != '\n') bs--;
        if (a1 - as != b1 - bs || memcmp(disk + as, swap + bs, a1 - as) != 0) break;
        a1 = as; b1 = bs;
    }
    size_t removed = count_lines(disk + a0, a1 - a0);
    size_t added = count_lines(swap + b0, b1 - b0);
    if (removed == 0 && added == 0)
        snprintf(out, cap, "identical to the file on disk");
    else
        snprintf(out, cap, "differs from line %zu: +%zu/-%zu lines",
                 prefix_lines + 1, added, removed);
}
