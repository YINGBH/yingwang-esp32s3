/*
 * 从 storage 分区（0xC10000 起，见 partitions.csv）加载量化模型
 *
 * 模型不再编进 app，而是烧到独立的 storage 分区，运行时用
 * esp_partition_mmap() 读入，app 体积因此再省 374 KB。
 *
 * 注意（BUG-15）：映射只在加载期间短暂持有，读完就 memcpy 到 PSRAM 并 munmap。
 * 同一分区里还有背景图/样本，长期 mmap 期间写/擦会关 cache，有崩溃风险；
 * 拷进 PSRAM 后推理也不再每帧从 flash 读 368KB。
 *
 * 包格式（tools/captcha_train/quantize_model.py 生成）：
 *   0   魔数 "ESL1"
 *   4   张量个数 (u32) —— 固定 8
 *   8   每项: 元素个数 (u32) + 缩放系数 (f32)
 *   对齐后是原始 int16 数据
 */
#include "captcha_loader.h"

#include "esp_rom_crc.h"

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "captcha_mdl";

/* 权重指针（推理代码直接用这些名字） */
const int16_t *CM_W1 = NULL, *CM_B1 = NULL, *CM_W2 = NULL, *CM_B2 = NULL;
const int16_t *CM_W3 = NULL, *CM_B3 = NULL, *CM_W4 = NULL, *CM_B4 = NULL;

float CM_W1_S, CM_B1_S, CM_W2_S, CM_B2_S, CM_W3_S, CM_B3_S, CM_W4_S, CM_B4_S;

static bool s_loaded = false;
static esp_err_t s_err = ESP_ERR_INVALID_STATE;
static uint32_t s_params = 0;
static uint32_t s_bytes = 0;
static uint32_t s_crc = 0;

/* 模型副本常驻 PSRAM：推理不再读 flash，也与 storage 分区的写/擦解耦。
   热更重载时先分配新副本再释放旧的，保证推理侧缓存的来源指针一定变化。 */
static uint8_t *s_model_copy = NULL;
/* 上一代模型：重载时先保留一代再释放，避免正在跑的识别拿到已 free 的指针（UAF）。
   只保留一代，最多多占一个模型（~383KB PSRAM），重载两次后旧的自然回收。 */
static uint8_t *s_model_prev = NULL;

/* BUG-13: 加载（含失败重试）必须串行；s_loaded 只在真正成功后才置位，
   否则首次失败会被永久缓存，后面烧好模型也恢复不了。 */
static SemaphoreHandle_t s_load_lock = NULL;
static StaticSemaphore_t s_load_lock_buf;
static portMUX_TYPE s_load_init_mux = portMUX_INITIALIZER_UNLOCKED;

static SemaphoreHandle_t load_lock_get(void)
{
    portENTER_CRITICAL(&s_load_init_mux);
    if (s_load_lock == NULL) {
        s_load_lock = xSemaphoreCreateMutexStatic(&s_load_lock_buf);
    }
    portEXIT_CRITICAL(&s_load_init_mux);
    return s_load_lock;
}

#define MODEL_MAGIC 0x314C5345u          /* "ESL1" 小端 */

/* 每个张量的元素个数由网络结构唯一确定，必须与训练/量化输出一致。
   BUG-12: 原来只校验"张量数=8 + 总字节"，结构/版本不符时按常量硬读会错位。 */
static const uint32_t kExpectCounts[8] = {
    CM_C1 * 1 * 9,                    /* W1: 16x1x3x3 */
    CM_C1,                            /* B1 */
    CM_C2 * CM_C1 * 9,                /* W2: 32x16x3x3 */
    CM_C2,                            /* B2 */
    CM_FLAT * CM_FC,                  /* W3: 2880x64 */
    CM_FC,                            /* B3 */
    CM_NDIGIT * CM_FC * CM_NCLS,      /* W4: 4x64x9 */
    CM_NDIGIT * CM_NCLS,              /* B4 */
};

static esp_err_t load_locked(void)
{
    if (s_loaded) {
        return s_err;
    }

    const esp_partition_t *part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "storage");
    if (part == NULL) {
        ESP_LOGE(TAG, "找不到 storage 分区");
        s_err = ESP_ERR_NOT_FOUND;
        return s_err;
    }

    /* 先只映射头部所在的 4KB，读完立刻 munmap，不在整个分区上长期持有映射 */
    const void *base = NULL;
    esp_partition_mmap_handle_t h;
    esp_err_t err = esp_partition_mmap(part, 0, 4096, ESP_PARTITION_MMAP_DATA,
                                       &base, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mmap 失败 %s", esp_err_to_name(err));
        s_err = err;
        return s_err;
    }

    const uint8_t *p = (const uint8_t *) base;
    uint32_t magic;
    memcpy(&magic, p, 4);
    if (magic != MODEL_MAGIC) {
        ESP_LOGE(TAG, "分区里没有模型（魔数 %08x）——先烧 model_q.bin", magic);
        esp_partition_munmap(h);
        s_err = ESP_ERR_INVALID_VERSION;
        return s_err;
    }

    uint32_t n = 0;
    memcpy(&n, p + 4, 4);
    if (n != 8) {
        ESP_LOGE(TAG, "张量个数不对：%u", (unsigned) n);
        esp_partition_munmap(h);
        s_err = ESP_ERR_INVALID_SIZE;
        return s_err;
    }

    uint32_t counts[8];
    float scales[8];
    for (uint32_t i = 0; i < 8; i++) {
        memcpy(&counts[i], p + 8 + i * 8, 4);
        memcpy(&scales[i], p + 8 + i * 8 + 4, 4);
    }
    esp_partition_munmap(h);
    base = NULL;

    /* 逐个张量核对尺寸；不同训练版本/结构的文件不再按常量硬读。
       total_elems 用 64 位累加，避免 uint32 回绕绕过大小检查（BUG-39）。 */
    uint64_t total_elems = 0;
    for (uint32_t i = 0; i < 8; i++) {
        if (counts[i] != kExpectCounts[i]) {
            ESP_LOGE(TAG, "张量 %u 元素数 %u 与本固件结构 %u 不符，拒绝加载",
                     (unsigned) i, (unsigned) counts[i],
                     (unsigned) kExpectCounts[i]);
            s_err = ESP_ERR_INVALID_SIZE;
            return s_err;
        }
        if (!isfinite(scales[i]) || scales[i] == 0.0f) {
            ESP_LOGE(TAG, "张量 %u 缩放系数非法，拒绝加载", (unsigned) i);
            s_err = ESP_ERR_INVALID_ARG;
            return s_err;
        }
        total_elems += counts[i];
    }
    size_t need = 8 + 8 * 8 + (size_t) total_elems * 2;
    if (need > part->size) {
        ESP_LOGE(TAG, "模型头声明 %u 字节，分区只有 %u 字节，拒绝加载",
                 (unsigned) need, (unsigned) part->size);
        s_err = ESP_ERR_INVALID_SIZE;
        return s_err;
    }

    /* BUG-15: 只映射模型实际长度，拷到 PSRAM 后立刻 munmap */
    size_t map_len = (need + 4095) & ~(size_t) 4095;
    err = esp_partition_mmap(part, 0, map_len, ESP_PARTITION_MMAP_DATA, &base, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mmap 模型失败 %s", esp_err_to_name(err));
        s_err = err;
        return s_err;
    }
    /* BUG-42: 权重起始 = copy + 72，必须保证 copy 自身 8 字节对齐。
       之前用 heap_caps_malloc，PSRAM 只给 4 字节对齐，下面那句
       「向上对齐到 8」会把 data 往后推 4 字节 = 2 个 int16，
       8 个张量整体错位：模型照样输出置信度 1.00，但结果是垃圾
       （表现为验证码 100% 认错、置信度却满分）。 */
    uint8_t *copy = heap_caps_aligned_alloc(8, need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy == NULL) {
        copy = heap_caps_aligned_alloc(8, need, MALLOC_CAP_8BIT);
    }
    if (copy == NULL) {
        esp_partition_munmap(h);
        ESP_LOGE(TAG, "模型缓冲分配失败（%u 字节）", (unsigned) need);
        s_err = ESP_ERR_NO_MEM;
        return s_err;
    }
    memcpy(copy, base, need);
    esp_partition_munmap(h);           /* 映射只在这段时间内有效 */
    p = copy;

    /* 头部 72 字节，copy 已按 8 字节对齐，权重起点天然 8 字节对齐。
       不再做「向上取整」——copy 没对齐时会静默错位 4 字节。 */
    const int16_t *data = (const int16_t *) (p + 8 + 8 * 8);
    if (((uintptr_t) data & 7u) != 0) {
        ESP_LOGE(TAG, "权重起点未 8 字节对齐（%p），拒绝加载", (void *) data);
        free(copy);
        s_err = ESP_ERR_INVALID_STATE;
        return s_err;
    }

    /* counts 是"元素个数"（int16 个数），不是字节数！
       以前这里写成 counts[i] / 2，每个张量只读了一半、后面全部错位，
       推理结果等于垃圾 —— 这是 OCR 一直不准的根因 */
    CM_W1 = data;           data += counts[0];   CM_W1_S = scales[0];
    CM_B1 = data;           data += counts[1];   CM_B1_S = scales[1];
    CM_W2 = data;           data += counts[2];   CM_W2_S = scales[2];
    CM_B2 = data;           data += counts[3];   CM_B2_S = scales[3];
    CM_W3 = data;           data += counts[4];   CM_W3_S = scales[4];
    CM_B3 = data;           data += counts[5];   CM_B3_S = scales[5];
    CM_W4 = data;           data += counts[6];   CM_W4_S = scales[6];
    CM_B4 = data;                                CM_B4_S = scales[7];

    /* 先让 CM_* 指向新副本；旧副本保留一代再释放（见 s_model_prev 注释） */
    uint8_t *old = s_model_copy;
    s_model_copy = copy;
    if (s_model_prev != NULL) {
        free(s_model_prev);
    }
    s_model_prev = old;

    s_params = (uint32_t) total_elems;
    s_bytes = need;
    /* BUG-39: CRC 覆盖头 + 全部权重，而不只是 72 字节头 */
    s_crc = esp_rom_crc32_le(0, p, need);

    ESP_LOGI(TAG, "模型已载入 PSRAM：%u 个参数，%u 字节，w3 缩放 %.3e",
             (unsigned) s_params, (unsigned) s_bytes, CM_W3_S);
    s_loaded = true;                    /* BUG-13: 成功后才置位 */
    s_err = ESP_OK;
    return ESP_OK;
}

esp_err_t captcha_model_load(void)
{
    SemaphoreHandle_t lock = load_lock_get();
    if (lock) {
        xSemaphoreTake(lock, portMAX_DELAY);
    }
    esp_err_t rc = load_locked();
    if (lock) {
        xSemaphoreGive(lock);
    }
    return rc;
}

bool captcha_model_ready(void)
{
    return s_err == ESP_OK;
}

/* 重新从 storage 分区加载模型（热更换模型后不用重启）。
   调用时机建议设备空闲（没有正在进行的登录/识别），虽然旧副本会保留一代
   以防 UAF，但并发重载仍可能让一次识别拿到一半新一半旧的权重。 */
esp_err_t captcha_model_reload(void)
{
    SemaphoreHandle_t lock = load_lock_get();
    if (lock) {
        xSemaphoreTake(lock, portMAX_DELAY);
    }
    s_loaded = false;
    s_err = ESP_ERR_INVALID_STATE;
    esp_err_t rc = load_locked();
    if (lock) {
        xSemaphoreGive(lock);
    }
    return rc;
}

void captcha_model_get_info(captcha_model_info_t *out)
{
    if (out == NULL) {
        return;
    }
    out->ready = (s_err == ESP_OK);
    out->params = s_params;
    out->bytes = s_bytes;
    out->crc = s_crc;
    out->tensors = 8;
}

size_t captcha_model_size(void)
{
    /* 没加载过就先加载一次（内部有 s_loaded 缓存和加载锁） */
    if (!s_loaded) {
        captcha_model_load();
    }
    return (s_err == ESP_OK) ? s_bytes : 0;
}
