#include "bsp_buttons.h"
#include "board_pins.h"

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bsp_buttons";

static const gpio_num_t kPins[BSP_BTN_COUNT] = {
    BOARD_BTN_BOOT,
    BOARD_BTN_UP,
    BOARD_BTN_DOWN,
};

static const char *kNames[BSP_BTN_COUNT] = {"BOOT", "UP", "DOWN"};

/* 按下后要稳定的时间，抖动的按键不加消抖会连触发好几次 */
#define DEBOUNCE_MS 30
#define SCAN_MS 10

/* BUG-69: 按键任务写、UI/命令任务读，跨任务可见性必须 volatile */
static volatile bool s_state[BSP_BTN_COUNT];
static bsp_button_cb_t s_cb = NULL;
static void *s_user = NULL;
static TaskHandle_t s_notify = NULL;

void bsp_buttons_set_notify(TaskHandle_t task)
{
    s_notify = task;
}

void bsp_buttons_init(void)
{
    uint64_t mask = 0;
    for (int i = 0; i < BSP_BTN_COUNT; i++) {
        mask |= 1ULL << kPins[i];
    }

    gpio_config_t cfg = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,   /* 按键另一端接地，按下为低 */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    /* BUG-69: 返回值必须检查，配置失败就别报"就绪" */
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO 配置失败: %s", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "按键就绪: BOOT=%d UP=%d DOWN=%d",
             BOARD_BTN_BOOT, BOARD_BTN_UP, BOARD_BTN_DOWN);
}

void bsp_buttons_on_click(bsp_button_cb_t cb, void *user)
{
    s_cb = cb;
    s_user = user;
}

bool bsp_buttons_pressed(bsp_button_t btn)
{
    /* BUG-68: 枚举也可能被传入负值，先挡住，否则 s_state[-1] 越界读 */
    if ((int) btn < 0 || btn >= BSP_BTN_COUNT) return false;
    return s_state[btn];
}

static void bsp_buttons_task(void *arg)
{
    (void) arg;

    /* 每个按键记录"低电平持续了多少次扫描" */
    int low_count[BSP_BTN_COUNT] = {0};
    bool stable[BSP_BTN_COUNT] = {false};

    for (;;) {
        for (int i = 0; i < BSP_BTN_COUNT; i++) {
            bool raw_low = gpio_get_level(kPins[i]) == 0;

            if (raw_low) {
                if (low_count[i] < 1000) low_count[i]++;
            } else {
                low_count[i] = 0;
            }

            bool now = low_count[i] * SCAN_MS >= DEBOUNCE_MS;

            if (now != stable[i]) {
                stable[i] = now;
                s_state[i] = now;

                if (now) {
                    ESP_LOGI(TAG, "按下 %s", kNames[i]);
                    /* 按下就通知 UI：长按判定在 UI 任务里轮询，
                       它在夜间极简模式会睡 30 秒，不叫醒就永远采不到 900ms 那一刻 */
                    if (s_notify != NULL) {
                        xTaskNotifyGive(s_notify);
                    }
                } else {
                    ESP_LOGI(TAG, "松开 %s", kNames[i]);
                    if (s_cb) {
                        s_cb((bsp_button_t) i, s_user);
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(SCAN_MS));
    }
}

void bsp_buttons_start(void)
{
    /* BUG-69: 任务创建失败不能静默，否则按键永远没反应 */
    if (xTaskCreate(bsp_buttons_task, "buttons", 3072, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "按键扫描任务创建失败");
    }
}
