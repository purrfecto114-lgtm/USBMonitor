#define _GNU_SOURCE
/* logjson.c — JSONL event log with size-based rotation. */
#include "usbmon.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#define UM_LOG_MODE "abN"
#else
#define UM_LOG_MODE "abe"
#endif

/* Escape a C string into a JSON string body (quotes not included). */
void um_json_escape(const char *in, char *out, size_t out_n)
{
    size_t used = 0, left = strlen(in);
    const unsigned char *p = (const unsigned char *)in;
    const char *hex = "0123456789abcdef";
    if (!out_n) return;
    while (left) {
        unsigned char c = *p;
        const char *bytes = (const char *)p;
        char escape[6];
        size_t n = um_utf8_sequence(p, left), consumed = n;
        if (!n) {
            bytes = "\\ufffd";
            n = 6;
            consumed = 1;
        } else if (c < 0x20) {
            memcpy(escape, "\\u0000", sizeof escape);
            escape[4] = hex[c >> 4];
            escape[5] = hex[c & 15];
            bytes = escape;
            n = sizeof escape;
        } else if (c == '"' || c == '\\') {
            escape[0] = '\\';
            escape[1] = (char)c;
            bytes = escape;
            n = 2;
        }
        if (n >= out_n - used) break;
        memcpy(out + used, bytes, n);
        used += n;
        p += consumed;
        left -= consumed;
    }
    out[used] = '\0';
}

/* ---------------------------------------------------- platform file bits -- */

static long long file_size(const char *path)
{
#ifdef _WIN32
    wchar_t wpath[512];
    WIN32_FILE_ATTRIBUTE_DATA fa;
    LARGE_INTEGER li;
    if (!path) return -1;
    memset(wpath, 0, sizeof wpath);
    um_utf8_to_wide(path, wpath, 512);
    if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fa)) return -1;
    li.LowPart = fa.nFileSizeLow;
    li.HighPart = fa.nFileSizeHigh;
    return (long long)li.QuadPart;
#else
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (long long)st.st_size;
#endif
}

static int remove_file(const char *path)
{
#ifdef _WIN32
    wchar_t wpath[512];
    memset(wpath, 0, sizeof wpath);
    um_utf8_to_wide(path, wpath, 512);
    return DeleteFileW(wpath) ? 0 : -1;
#else
    return remove(path);
#endif
}

static int rename_file(const char *from, const char *to)
{
#ifdef _WIN32
    wchar_t wfrom[512], wto[512];
    memset(wfrom, 0, sizeof wfrom);
    memset(wto, 0, sizeof wto);
    um_utf8_to_wide(from, wfrom, 512);
    um_utf8_to_wide(to, wto, 512);
    return MoveFileExW(wfrom, wto, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(from, to);
#endif
}

/* Rotate: events.jsonl -> .1 -> .2 -> .3 (oldest dropped). */
static void rotate(um_logger *lg)
{
    char from[560], to[560];
    int i;
    for (i = UM_LOG_KEEP - 1; i >= 1; i--) {
        snprintf(from, sizeof from, "%s.%d", lg->path, i);
        snprintf(to,   sizeof to,   "%s.%d", lg->path, i + 1);
        (void)remove_file(to);
        (void)rename_file(from, to);
    }
    snprintf(to, sizeof to, "%s.1", lg->path);
    (void)rename_file(lg->path, to);
}

/* ---- 运行期日志偏好（2.6.9 托盘设置项） ------------------------------ */
/* 托盘“记录日志”开关与“日志保留时长”。GUI 线程写（托盘菜单）、扫描线程
 * 读（写入口/清理）；对齐 int 单次读写各自原子，volatile 阻止寄存器缓存。 */
static volatile int log_write_enabled = 1;
static volatile int log_days_pref = UM_LOG_DAYS_DEFAULT;
static volatile int log_cli_disabled_flag;   /* --no-log：托盘偏好不得覆盖 */
static char log_path_store[560];             /* 托盘切换保留期时立即清理用 */

void um_log_set_enabled(int on) { log_write_enabled = on ? 1 : 0; }
int  um_log_enabled(void) { return log_write_enabled; }
void um_log_cli_disabled_set(void) { log_cli_disabled_flag = 1; }
int  um_log_cli_disabled(void) { return log_cli_disabled_flag; }
int  um_log_days(void) { return log_days_pref; }

void um_log_set_path(const char *path)
{
    if (path && *path) um_copy_str(log_path_store, sizeof log_path_store, path);
    else log_path_store[0] = 0;
}

void um_log_set_days(int days)
{
    if (days < 1) days = 1;
    if (days > UM_LOG_DAYS_MAX) days = UM_LOG_DAYS_MAX;
    log_days_pref = days;
}

/* 托盘“日志保留时长”切换后立即清理超龄轮转文件（不必等到下次启动）。 */
int um_log_prune_now(void)
{
    return um_log_prune(log_path_store, log_days_pref, (long long)time(NULL));
}

int um_log_open(um_logger *lg, const char *path, int raw, int verbose)
{
    memset(lg, 0, sizeof *lg);
    /* path 为空 = --no-log（2.6.7）：禁用文件日志；verbose 时事件行仍镜像
     * 到 stderr，um_log_line 对 fp==NULL 已有现成处理。 */
    if (!path || !*path) return 0;
    if (strlen(path) >= sizeof lg->path) { errno = ENAMETOOLONG; return -1; }
    um_copy_str(lg->path, sizeof lg->path, path);
    lg->raw = raw;
    lg->verbose = verbose;
    lg->fp = um_fopen(lg->path, UM_LOG_MODE);
    if (!lg->fp) return -1;
    return 0;
}

static long long file_mtime(const char *path)
{
#ifdef _WIN32
    wchar_t wpath[512];
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!path) return -1;
    memset(wpath, 0, sizeof wpath);
    um_utf8_to_wide(path, wpath, 512);
    if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fa)) return -1;
    return (((long long)fa.ftLastWriteTime.dwHighDateTime << 32) |
            fa.ftLastWriteTime.dwLowDateTime) / 10000000LL - 11644473600LL;
#else
    struct stat st;
    if (!path || stat(path, &st) != 0) return -1;
    return (long long)st.st_mtime;
#endif
}

int um_log_prune(const char *path, int days, long long now)
{
    char target[560];
    int i, removed = 0;
    long long cutoff;
    if (!path || !*path || days <= 0) return 0;
    cutoff = now - (long long)days * UM_LOG_DAY_SECONDS;
    for (i = 1; i <= UM_LOG_KEEP; i++) {
        long long mt;
        snprintf(target, sizeof target, "%s.%d", path, i);
        mt = file_mtime(target);
        if (mt < 0 || mt >= cutoff) continue;
        if (remove_file(target) == 0) removed++;
    }
    return removed;
}

void um_log_close(um_logger *lg)
{
    if (lg->fp) fclose(lg->fp);
    lg->fp = NULL;
}

void um_log_line(um_logger *lg, const char *line)
{
    /* 托盘“记录日志”关闭时静默跳过（文件句柄保留，重新开启即恢复）。 */
    if (!log_write_enabled) return;
    if (!lg->fp) {
        if (lg->verbose) fprintf(stderr, "%s\n", line);
        return;
    }

    /* rotate if needed */
    long long sz = file_size(lg->path);
    if (sz >= 0 && (unsigned long long)sz >= UM_LOG_ROTATE_BYTES) {
        fclose(lg->fp);
        rotate(lg);
        lg->fp = um_fopen(lg->path, UM_LOG_MODE);
        if (!lg->fp) {
            if (lg->verbose) fprintf(stderr, "usbmon: log rotate failed: %s\n",
                                     strerror(errno));
            return;
        }
    }

    fprintf(lg->fp, "%s\n", line);
    fflush(lg->fp);
    if (lg->verbose) fprintf(stderr, "%s\n", line);
}
