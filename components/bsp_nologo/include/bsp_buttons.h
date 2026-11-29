#ifndef _BSP_BUTTONS_H_
#define _BSP_BUTTONS_H_

#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

typedef enum {
    BSP_BTN_BOOT = 0,
    BSP_BTN_UP,
    BSP_BTN_DOWN,
    BSP_BTN_COUNT,
} bsp_button_t;

typedef void (*bsp_button_cb_t)(bsp_button_t btn, void *user);

/** 初始化三个按键（低电平有效，内部上拉） */
void bsp_buttons_init(void);

/** 启动扫描任务 */
void bsp_buttons_start(void);

/** 注册单击回调（在按键任务里、松开时调用） */
void bsp_buttons_on_click(bsp_button_cb_t cb, void *user);

/** 设置"按下瞬间"要通知的任务：UI 任务在极简模式会睡 30 秒，
 *  不通知的话 poll_longpress 采样不到，长按会失效。传 NULL 取消。 */
void bsp_buttons_set_notify(TaskHandle_t task);

/** 当前是否按下 */
bool bsp_buttons_pressed(bsp_button_t btn);

#endif  // _BSP_BUTTONS_H_