#define _POSIX_C_SOURCE 200809L
#include "usbmon.h"
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>

static int count, failures;
#define CHECK(expr) do { count++; if (!(expr)) { \
    fprintf(stderr, "failed at line %d: %s\n", __LINE__, #expr); failures++; \
} } while (0)

int main(void)
{
    static const char plug[] = "add@/devices/example\0ACTION=add\0SUBSYSTEM=block";
    static const char remove[] = "remove@/devices/example\0SUBSYSTEM=block\0ACTION=remove";
    static const char change[] = "change@/devices/example\0ACTION=change\0SUBSYSTEM=block";
    static const char usb[] = "add@/devices/example\0ACTION=add\0SUBSYSTEM=usb";
    static const char bind[] = "bind@/devices/example\0ACTION=bind\0SUBSYSTEM=block";
    char escaped[40];
    jval *j;

    CHECK(um_hot_block_event(plug, sizeof plug));
    CHECK(um_hot_block_event(remove, sizeof remove));
    CHECK(um_hot_block_event(change, sizeof change));
    CHECK(!um_hot_block_event(plug, sizeof plug - 1));
    CHECK(!um_hot_block_event(usb, sizeof usb));
    CHECK(!um_hot_block_event(bind, sizeof bind));
    CHECK(!um_hot_block_event("", 0));

    j = json_parse("\"中\\ud801\\udc37\"");
    CHECK(j && !strcmp(j->str, "中𐐷"));
    json_free(j);
    j = json_parse("-2.75e3");
    CHECK(j && j->num == -2750);
    json_free(j);
    CHECK(json_parse("01") == NULL);
    CHECK(json_parse("-0x1") == NULL);
    CHECK(json_parse("1.") == NULL);
    CHECK(json_parse("1e+") == NULL);
    CHECK(json_parse("1e999") == NULL);
    CHECK(json_parse("\"\\u0000\"") == NULL);
    CHECK(json_parse("\"\xff\"") == NULL);
    um_json_escape("汉\xff\x01", escaped, sizeof escaped);
    CHECK(!strcmp(escaped, "汉\\ufffd\\u0001"));
    um_json_escape("汉", escaped, 3);
    CHECK(!escaped[0]);

    printf("== logging: disabled open + prune by age (--no-log / --log-days) ==\n");
    {
        um_logger lg;
        const char *dir = "/tmp/um_core_logtest";
        char p[300], f1[320], f2[320];
        FILE *fp;
        long long now = (long long)time(NULL);
        struct timeval old[2];
        mkdir(dir, 0755);
        snprintf(p, sizeof p, "%s/events.jsonl", dir);
        snprintf(f1, sizeof f1, "%s.1", p);
        snprintf(f2, sizeof f2, "%s.2", p);
        unlink(f1); unlink(f2); unlink(p);

        /* --no-log：open 成功但禁用（fp == NULL），写行不落盘不崩溃。 */
        CHECK(um_log_open(&lg, NULL, 0, 0) == 0 && lg.fp == NULL);
        um_log_line(&lg, "{\"ev\":\"noop\"}");
        um_log_close(&lg);

        fp = fopen(p, "w");  if (fp) { fputs("{}\n", fp); fclose(fp); }
        fp = fopen(f1, "w"); if (fp) { fputs("{}\n", fp); fclose(fp); }
        fp = fopen(f2, "w"); if (fp) { fputs("{}\n", fp); fclose(fp); }
        old[0].tv_sec = now - 2 * 86400; old[0].tv_usec = 0;
        old[1] = old[0];
        CHECK(utimes(f1, old) == 0);               /* .1 设为 2 天前 */

        CHECK(um_log_prune(p, 1, now) == 1);       /* 只删超龄的 .1 */
        CHECK(access(f1, F_OK) != 0);
        CHECK(access(f2, F_OK) == 0);
        CHECK(access(p, F_OK) == 0);               /* 活动文件不动 */
        CHECK(um_log_prune(p, 1, now) == 0);       /* 幂等：没有可删的 */
        CHECK(um_log_prune(NULL, 1, now) == 0);    /* --no-log 安全 */
        CHECK(um_log_prune(p, 0, now) == 0);       /* days<=0 不清理 */
        unlink(f1); unlink(f2); unlink(p);
    }
    printf("%d checks, %d failures\n", count, failures);
    return failures != 0;
}
