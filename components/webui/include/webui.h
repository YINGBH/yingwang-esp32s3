#pragma once

#include "esp_err.h"

/* 板载网页服务：浏览器直接访问 http://<板子IP>/ 即可配置、截图、OTA，
   不再需要 USB 线和本地 serve.py。 */
esp_err_t webui_start(void);
void webui_stop(void);

/** 当前网页鉴权 token（16 字节随机 hex）。用于串口打印带 token 的访问地址。 */
const char *webui_token(void);