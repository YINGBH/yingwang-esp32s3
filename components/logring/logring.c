#include "logring.h"
#include "flog.h"

#include <stdio.h>
#include <string.h>
#include <stdarg.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define RING_CAP   (64 * 1024)     /* PSRAM 里 64KB，约 1500 行 */

static char *s_buf = NULL;         /* 环形缓冲 */
static size_t s_head = 0;          /* 写位置 */
static size_t s_used = 0;          /* 已存字节数（<= RING_CAP） */
static unsigned s_dropped = 0;     /* 覆盖掉的旧字节数（粗略） */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_orig = NULL;

static void ring_put(const char *p, size_t n)
{
    if (!s_buf || n == 0) {
        return;
    }
    if (n > RING_CAP) {              /* 单条比整个环还大：只留尾巴 */
        p += n - RING_CAP;
        n = RING_CAP;
    }
    /* 临界区里只做“预占空间”：原子地推进写指针并更新计数。
       真正的 memcpy 放到锁外，避免关中断做最长 64KB 的拷贝（BUG-48）。
       各生产者在锁内拿到的 head 互不相同，写入区间天然不重叠。 */
    portENTER_CRITICAL(&s_lock);
    size_t head = s_head;
    s_head = (s_head + n) % RING_CAP;
    if (s_used + n > RING_CAP) {
        s_dropped += (s_used + n - RING_CAP);
        s_used = RING_CAP;
    } else {
        s_used += n;
    }
    portEXIT_CRITICAL(&s_lock);

    size_t first = RING_CAP - head;
    if (n <= first) {
        memcpy(s_buf + head, p, n);
    } else {
        memcpy(s_buf + head, p, first);
        memcpy(s_buf, p + first, n - first);
    }
}

static int log_hook(const char *fmt, va_list ap)
{
    char tmp[256];
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap2);
    va_end(ap2);
    if (n > 0) {
        size_t len = (size_t) n;
        if (len >= sizeof(tmp)) {
            len = sizeof(tmp) - 1;   /* 被截断，按实际写入的算 */
        }
        ring_put(tmp, len);
        flog_append(tmp, len);   /* 同时写 flash，重启后还能看 */
    }
    if (s_orig) {
        return s_orig(fmt, ap);
    }
    return vprintf(fmt, ap);
}

void logring_start(void)
{
    if (s_buf != NULL) {
        return;
    }
    /* 优先放 PSRAM，省内部 RAM；没有 PSRAM 就退到内部 */
    s_buf = heap_caps_malloc(RING_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_buf == NULL) {
        s_buf = heap_caps_malloc(RING_CAP, MALLOC_CAP_8BIT);
    }
    if (s_buf == NULL) {
        ESP_LOGE("logring", "环形缓冲分配失败，板上日志不可用");
        return;
    }
    s_head = 0;
    s_used = 0;
    s_dropped = 0;

    flog_start();          /* 先起 flash 日志，再挂钩子 */
    s_orig = esp_log_set_vprintf(log_hook);
    ESP_LOGI("logring", "板上日志已开启：%d KB 环形缓冲（最多约 %d 行）",
             RING_CAP / 1024, RING_CAP / 40);
}

size_t logring_used(void)
{
    return s_used;
}

unsigned logring_dropped(void)
{
    return s_dropped;
}

size_t logring_tail(char *dst, size_t dst_size, int n)
{
    if (!s_buf || !dst || dst_size < 2) {
        if (dst && dst_size) {
            dst[0] = '\0';
        }
        return 0;
    }
    if (n <= 0) {
        n = 100;
    }

    /* 先把整个环按时间顺序拷到临时区（用调用方的 dst 反过来做不划算，
       这里分配一次临时缓冲；64KB 的拷贝在串口命令里不算什么） */
    /* 固定按环容量分配：s_used 恒 <= RING_CAP，这样即使 malloc 与拷贝之间
       有新日志写入使 s_used 增长，也不会因分配过小而堆溢出（BUG-01）。
       优先用 PSRAM，避免瞬间吃掉一大块内部 RAM 加剧碎片。 */
    char *tmp = heap_caps_malloc(RING_CAP + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (tmp == NULL) {
        tmp = heap_caps_malloc(RING_CAP + 1, MALLOC_CAP_8BIT);
    }
    if (tmp == NULL) {
        dst[0] = '\0';
        return 0;
    }

    /* 临界区里只取快照，最长 64KB 的 memcpy 放到锁外，避免长时间关中断。
       快照后写指针只会前进，最坏结果是少几行/看到半行日志，不会越界。 */
    portENTER_CRITICAL(&s_lock);
    size_t used = s_used;
    size_t head = s_head;
    portEXIT_CRITICAL(&s_lock);

    size_t start = (head + RING_CAP - used) % RING_CAP;
    size_t first = RING_CAP - start;
    if (used <= first) {
        memcpy(tmp, s_buf + start, used);
    } else {
        memcpy(tmp, s_buf + start, first);
        memcpy(tmp + first, s_buf, used - first);
    }
    tmp[used] = '\0';

    /* 从尾部往前数 n 个 '\n'，找到起点 */
    size_t i = used;
    int lines = 0;
    while (i > 0) {
        i--;
        if (tmp[i] == '\n') {
            lines++;
            if (lines > n) {
                i++;
                break;
            }
        }
    }
    size_t len = used - i;
    if (len >= dst_size) {
        /* dst 放不下：别从中间硬截，否则会切断 UTF-8、或者从半行开始（BUG-49）。
           从至少要丢掉的字节数往后找下一个换行，对齐到完整的一行再输出。 */
        size_t max = dst_size - 1;
        size_t j = i + (len - max);       /* 至少要丢掉这么些字节 */
        size_t nl = j;
        while (nl < used && tmp[nl] != '\n') {
            nl++;
        }
        if (nl < used) {
            j = nl + 1;                   /* 跳过这个换行，从下一整行开始 */
        }
        /* 再丢掉开头可能残留的 UTF-8 续字节（0x80~0xBF），避免半个汉字开头 */
        while (j < used && ((unsigned char) tmp[j] & 0xC0) == 0x80) {
            j++;
        }
        len = used - j;
        if (len > max) {
            /* 单行比 dst 还长：只能硬截，但也回退到完整的 UTF-8 字符边界 */
            len = max;
            while (len > 0 && j + len < used &&
                   ((unsigned char) tmp[j + len] & 0xC0) == 0x80) {
                len--;
            }
        }
        i = j;
    }
    memcpy(dst, tmp + i, len);
    dst[len] = '\0';
    heap_caps_free(tmp);
    return len;
}

void logring_clear(void)
{
    portENTER_CRITICAL(&s_lock);
    s_head = 0;
    s_used = 0;
    s_dropped = 0;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI("logring", "板上日志已清空");
}
