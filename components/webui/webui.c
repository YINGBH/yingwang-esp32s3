/* 板载网页：浏览 http://<板子IP>/ 就能看状态、改配置、抓屏、OTA。
   全部走 HTTP，不再需要 Web Serial / serve.py。 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"

#include "webui.h"
#include "app_state.h"
#include "config_store.h"
#include "portal_profiles.h"
#include "portal_client.h"
#include "wifi_sta.h"
#include "bsp_display.h"
#include "usb_console.h"
#include "esl_ble.h"
#include "flog.h"
#include "time_weather.h"

static const char *TAG = "webui";
static httpd_handle_t s_srv;

extern void app_ui_wake(void);

/* 闹钟 / 电量 / 墨水屏局部刷新（定义在 main.c / esl_ble.c） */
extern bool app_alarm_get(int idx, int *hour, int *min, int *mask, bool *en);
extern void alarm_set(int idx, int hour, int min, int mask, bool en);
extern int  ext_battery_last(void);
extern bool bsp_power_is_charging(void);
extern void app_set_esl_partial(bool on);

/* 嵌入的网页（EMBED_TXTFILES webui_page.html） */
extern const uint8_t webui_page_html_start[] asm("_binary_webui_page_html_start");
extern const uint8_t webui_page_html_end[]   asm("_binary_webui_page_html_end");

static const char PAGE[] __attribute__((unused)) =
"<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>YING 板子</title>"
"<style>body{font:14px system-ui;background:#0f1420;color:#dfe7f2;margin:0;padding:14px}"
"input,button{font:inherit;padding:6px 8px;margin:3px 0;border-radius:6px;border:1px solid #345;background:#1a2333;color:#dfe7f2}"
"button{background:#2a6;border:0;color:#fff}fieldset{margin:10px 0;border:1px solid #345;border-radius:10px;padding:8px}"
"label{display:inline-block;width:88px;opacity:.8}canvas{background:#000;image-rendering:pixelated}</style>"
"<h2>YING 板子 · 在线控制</h2><div id=st>连接中…</div>"
"<fieldset><legend>网络 / 账号</legend>"
"<label>WiFi</label><input id=ssid><br><label>WiFi 密码</label><input id=wifi_pass type=password><br>"
"<label>宽带账号</label><input id=user><br><label>宽带密码</label><input id=portal_pass type=password><br>"
"<label>城市</label><input id=city><br><button onclick=save()>保存</button></fieldset>"
"<fieldset><legend>界面</legend><label>亮度</label><input id=brightness type=number min=0 max=100>"
"<button onclick=save()>保存</button></fieldset>"
"<fieldset><legend>DDL / 课表</legend>"
"<label>DDL1</label><input id=ddl1><br><label>DDL2</label><input id=ddl2><br><label>DDL3</label><input id=ddl3><br>"
"<label>今天课表</label><input id=tt1 style='width:88%' placeholder='08:00-09:40 高数 A101|10:00-11:40 英语 B202'><br>"
"<button onclick=save()>保存</button></fieldset>"
"<fieldset><legend>截屏</legend><button onclick=shot()>抓当前画面</button><br>"
"<canvas id=cv width=240 height=240 style='width:240px;height:240px'></canvas></fieldset>"
"<fieldset><legend>OTA</legend><input type=file id=f accept=.bin><button onclick=ota()>上传升级</button><div id=om></div></fieldset>"
"<fieldset><legend>高级（JSON，任意配置键）</legend>"
"<textarea id=adv rows=3 style='width:96%;background:#1a2333;color:#dfe7f2;border-radius:6px;border:1px solid #345;font:12px monospace'>{\"theme\":3,\"deco_border\":2,\"esl_text\":\"今天也要加油\"}</textarea>"
"<button onclick=saveAdv()>提交 JSON</button><div id=am style='font-size:12px'></div></fieldset>"
"<fieldset><legend>遥控</legend><button onclick=key0()>BOOT</button><button onclick=key1()>UP</button><button onclick=key2()>DOWN</button>"
"<button onclick=esl()>推价签</button><button onclick=wx()>刷天气</button><button onclick=rb() style='background:#a33'>重启</button></fieldset>"
"<fieldset><legend>日志</legend><button onclick=lg()>拉日志</button><pre id=logbox style='max-height:280px;overflow:auto;background:#0b0f14;color:#c8d3e0;font:12px Consolas,monospace;padding:8px;border-radius:8px;white-space:pre-wrap'></pre></fieldset>"
"<script>"
"const $=id=>document.getElementById(id);let cfg={};"
"async function st(){try{const j=await (await fetch('/api/state')).json();cfg=j.cfg||{};"
"$('st').textContent='v'+j.version+' · '+j.state+' · '+(j.ip||'未联网')+' · RSSI '+j.rssi+' · 内存 '+((j.heap/1024)|0)+'K · 运行 '+((j.uptime/60)|0)+' 分';"
"const ddl=j.ddl||['','',''];const tt=j.tt||[''];"
"for(const k of ['ssid','user','city','brightness'])if($(k)&&document.activeElement!==$(k))$(k).value=cfg[k]||'';"
"for(let i=1;i<=3;i++)if($('ddl'+i)&&document.activeElement!==$('ddl'+i))$('ddl'+i).value=ddl[i-1]||'';"
"if($('tt1')&&document.activeElement!==$('tt1'))$('tt1').value=tt[0]||'';"
"}catch(e){$('st').textContent='连不上板子：'+e}}"
"async function save(){const b={};for(const k of ['ssid','wifi_pass','user','portal_pass','city','brightness','ddl1','ddl2','ddl3','tt1'])if($(k))b[k]=$(k).value;"
"const r=await fetch('/api/set',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(b)});"
"$('st').textContent=JSON.stringify(await r.json());st()}"
"async function shot(){const buf=new Uint8Array(await (await fetch('/api/shot')).arrayBuffer());"
"const ctx=$('cv').getContext('2d');const img=ctx.createImageData(240,240);"
"for(let i=0;i<57600;i++){const v=buf[i*2]|(buf[i*2+1]<<8);img.data[i*4]=((v>>11)&31)*255/31;img.data[i*4+1]=((v>>5)&63)*255/63;img.data[i*4+2]=(v&31)*255/31;img.data[i*4+3]=255}"
"ctx.putImageData(img,0,0)}"
"async function ota(){const f=$('f').files[0];if(!f)return;if(!confirm('升级会重启板子，继续？'))return;$('om').textContent='上传中…';"
"const r=await fetch('/api/ota',{method:'POST',body:f});$('om').textContent=await r.text()}"
"async function cmd(c){const r=await fetch('/api/cmd',{method:'POST',body:c});$('st').textContent=await r.text()}"
"function key0(){cmd('KEY 0')}function key1(){cmd('KEY 1')}function key2(){cmd('KEY 2')}"
"function esl(){cmd('ESL')}function wx(){cmd('WXREFRESH')}function rb(){if(confirm('重启板子？'))cmd('REBOOT')}"
"async function lg(){const t=await (await fetch('/api/log')).text();$('logbox').textContent=t||'(空)'}"
"async function saveAdv(){const t=$('adv').value.trim();if(!t)return;const r=await fetch('/api/set',{method:'POST',body:t});$('am').textContent=await r.text();st()}"
"setInterval(st,3000);st();"
"</script>";

/* ---------------------------------------------------------------------------
 * 网页鉴权
 *
 * 之前 9 个路由全部裸奔：同网段任何人都能改配置、重启、刷固件、读日志。
 * 现在所有 /api/ 接口都要求携带 token（X-Auth-Token 头 或 ?token= 查询参数）。
 * token 每次上电随机生成，串口 `WEB` 命令会打印带 token 的完整访问地址；
 * 页面（/、/auth）本身是静态 HTML，可无 token 打开，但里面拉数据会被 401 拒绝。
 * --------------------------------------------------------------------------- */
static char s_web_token[33];
static portMUX_TYPE s_tok_lock = portMUX_INITIALIZER_UNLOCKED;

static void web_token_ensure(void)
{
    if (s_web_token[0] != '\0') {
        return;
    }
    /* 先生成到局部缓冲，再在临界区里"双检后写入"，避免 httpd 任务与串口
       任务同时首次生成时交错写出半截 token。 */
    char tmp[33];
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        uint8_t b = (uint8_t) (esp_random() & 0xFF);
        tmp[i * 2]     = hex[b >> 4];
        tmp[i * 2 + 1] = hex[b & 0x0F];
    }
    tmp[32] = '\0';

    portENTER_CRITICAL(&s_tok_lock);
    if (s_web_token[0] == '\0') {
        memcpy(s_web_token, tmp, sizeof(tmp));
    }
    portEXIT_CRITICAL(&s_tok_lock);

    /* 日志只打码：日志会进 flog 环形缓冲和屏幕诊断页，截图/分享会泄露 token。
       完整 token 只在串口 WEB 命令里给（物理接触才算可信通道）。 */
    ESP_LOGI("webui", "网页鉴权 token 已生成：%c%c%c%c****%c%c%c%c（串口 WEB 查看完整）",
             s_web_token[0], s_web_token[1], s_web_token[2], s_web_token[3],
             s_web_token[28], s_web_token[29], s_web_token[30], s_web_token[31]);
}

const char *webui_token(void)
{
    web_token_ensure();
    return s_web_token;
}

static bool web_auth_ok(httpd_req_t *req)
{
    web_token_ensure();
    char buf[64];
    if (httpd_req_get_hdr_value_str(req, "X-Auth-Token", buf, sizeof(buf)) == ESP_OK
        && strcmp(buf, s_web_token) == 0) {
        return true;
    }
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen > 0 && qlen < 128) {
        char q[128];
        if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
            char v[64];
            if (httpd_query_key_value(q, "token", v, sizeof(v)) == ESP_OK
                && strcmp(v, s_web_token) == 0) {
                return true;
            }
        }
    }
    return false;
}

static bool require_auth(httpd_req_t *req)
{
    if (web_auth_ok(req)) {
        return true;
    }
    /* 未授权时直接返回 401，此时 POST 的 body 还没读。keep-alive 下残留体
       会把下一个请求的帧边界搞乱（客户端常见表现是 "连接被重置"）。
       要求关连接，由 httpd 丢弃剩余数据。 */
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_send(req, "需要 token：串口输入 WEB 查看带 token 的访问地址", HTTPD_RESP_USE_STRLEN);
    return false;
}

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const char *p = (const char *) webui_page_html_start;
    size_t n = (size_t) (webui_page_html_end - webui_page_html_start);
    return httpd_resp_send(req, p, n);
}

static esp_err_t state_get(httpd_req_t *req)
{
    if (!require_auth(req)) return ESP_FAIL;
    app_settings_t cfg;
    config_store_snapshot(&cfg);
    bool conn = wifi_sta_connected();

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_500(req);
    }
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON_AddStringToObject(root, "version", app ? app->version : "?");
    cJSON_AddStringToObject(root, "state", app_state_name(app_state_get(NULL, 0)));
    cJSON_AddStringToObject(root, "ip", conn ? wifi_sta_ip() : "");
    cJSON_AddStringToObject(root, "ssid", conn ? wifi_sta_ssid() : "");
    cJSON_AddNumberToObject(root, "rssi", conn ? wifi_sta_rssi() : 0);
    cJSON_AddNumberToObject(root, "heap", (double) heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(root, "uptime", (double) app_state_uptime_s());
    {
        /* 跨重启累计：第几次启动 / 异常重启几次 / 上次异常原因 */
        uint32_t boots = 0, abn = 0;
        int last = -1;
        app_bootlog_get(&boots, &abn, &last);
        cJSON_AddNumberToObject(root, "boots", (double) boots);
        cJSON_AddNumberToObject(root, "abn", (double) abn);
        cJSON_AddStringToObject(root, "abn_reason",
                                (abn > 0 && last >= 0) ? app_reset_text(last) : "");
    }
    time_weather_t tw;
    time_weather_get(&tw);
    char tbuf[40];
    if (tw.year >= 2024) {
        snprintf(tbuf, sizeof(tbuf), "%04d-%02d-%02d %02d:%02d:%02d",
                 tw.year, tw.month, tw.day, tw.hour, tw.minute, tw.second);
    } else {
        snprintf(tbuf, sizeof(tbuf), "--");
    }
    cJSON_AddStringToObject(root, "time", tbuf);
    cJSON *wx = cJSON_AddObjectToObject(root, "weather");
    cJSON_AddBoolToObject(wx, "valid", tw.weather_valid);
    cJSON_AddNumberToObject(wx, "temp", tw.temp_c);
    cJSON_AddNumberToObject(wx, "hum", tw.humidity);
    cJSON_AddStringToObject(wx, "desc", tw.desc ? tw.desc : "");
    cJSON_AddNumberToObject(root, "batt", ext_battery_last());
    cJSON_AddBoolToObject(root, "charging", bsp_power_is_charging());
    cJSON *al = cJSON_AddArrayToObject(root, "alarms");
    for (int i = 0; i < 4; i++) {
        int h = 0, m = 0, mk = 0;
        bool en = false;
        app_alarm_get(i, &h, &m, &mk, &en);
        cJSON *a = cJSON_CreateObject();
        cJSON_AddNumberToObject(a, "h", h);
        cJSON_AddNumberToObject(a, "m", m);
        cJSON_AddNumberToObject(a, "mask", mk);
        cJSON_AddBoolToObject(a, "en", en);
        cJSON_AddItemToArray(al, a);
    }
    cJSON *c = cJSON_AddObjectToObject(root, "cfg");
    cJSON_AddStringToObject(c, "ssid", cfg.wifi_ssid);
    cJSON_AddStringToObject(c, "user", cfg.user);
    cJSON_AddStringToObject(c, "city", cfg.city);
    cJSON_AddNumberToObject(c, "brightness", cfg.brightness);
    cJSON_AddStringToObject(c, "portal_base", cfg.portal_base);
    cJSON_AddStringToObject(c, "portal_ac", cfg.portal_ac_ip);
    cJSON_AddStringToObject(c, "portal_ssid", cfg.portal_ssid);
    cJSON_AddStringToObject(c, "portal_profile", cfg.portal_profile);
    cJSON_AddStringToObject(c, "custom_url", cfg.portal_custom_url);
    cJSON_AddStringToObject(c, "custom_method", cfg.portal_custom_method);
    cJSON_AddStringToObject(c, "custom_body", cfg.portal_custom_body);
    cJSON_AddStringToObject(c, "custom_ok", cfg.portal_custom_ok);
    cJSON_AddStringToObject(c, "custom_fail", cfg.portal_custom_fail);
    cJSON_AddStringToObject(c, "static_ip", cfg.static_ip);
    cJSON_AddStringToObject(c, "wifi2", cfg.wifi_ssid2);
    cJSON_AddStringToObject(c, "wifi3", cfg.wifi_ssid3);
    cJSON_AddNumberToObject(c, "screen_off", cfg.screen_off_min);
    cJSON_AddNumberToObject(c, "charge_off", cfg.charge_off);
    cJSON_AddNumberToObject(c, "off_bright", cfg.off_bright);
    cJSON_AddNumberToObject(c, "night_lite", config_night_lite(&cfg));
    cJSON_AddNumberToObject(c, "daily_hito", cfg.daily_hito);
    cJSON_AddNumberToObject(c, "theme", cfg.theme_id);
    cJSON_AddNumberToObject(c, "theme_bg", cfg.theme_bg);
    cJSON_AddNumberToObject(c, "theme_accent", cfg.theme_accent);
    cJSON_AddNumberToObject(c, "theme_auto", cfg.theme_auto);
    cJSON_AddNumberToObject(c, "theme_day", cfg.theme_day);
    cJSON_AddNumberToObject(c, "theme_night", cfg.theme_night);
    cJSON_AddNumberToObject(c, "bg_rotate", cfg.bg_rotate);
    cJSON_AddNumberToObject(c, "deco_border", cfg.deco_border);
    cJSON_AddNumberToObject(c, "deco_icon", cfg.deco_icon);
    cJSON_AddStringToObject(c, "deco_tag", cfg.deco_tag);
    cJSON_AddNumberToObject(c, "esl_layout", cfg.esl_layout);
    cJSON_AddNumberToObject(c, "esl_opts", config_esl_opts(&cfg));
    cJSON_AddStringToObject(c, "esl_text", config_esl_text(&cfg));
    cJSON_AddNumberToObject(c, "esl_partial", esl_ble_get_refresh_partial() ? 1 : 0);
    cJSON_AddNumberToObject(c, "rot", cfg.rot);
    cJSON_AddNumberToObject(c, "batt_est", cfg.batt_est_hours);
    cJSON *ddl = cJSON_AddArrayToObject(root, "ddl");
    for (int i = 0; i < 3; i++) {
        char t[24] = "";
        if (cfg.ddl_md[i] != 0) {
            snprintf(t, sizeof(t), "%s %02d-%02d", cfg.ddl_name[i], cfg.ddl_md[i] / 100, cfg.ddl_md[i] % 100);
        }
        cJSON_AddItemToArray(ddl, cJSON_CreateString(t));
    }
    cJSON *tt = cJSON_AddArrayToObject(root, "tt");
    for (int i = 0; i < 7; i++) {
        cJSON_AddItemToArray(tt, cJSON_CreateString(cfg.tt_line[i]));
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (out == NULL) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    cJSON_free(out);
    return e;
}

/* 读满整个请求体。httpd_req_recv() 一次不一定返回全部数据（慢速客户端、
   分块发送、TCP 窗口小的时候都会只给一部分），原来只调一次，于是大一点的
   表单会被悄悄截断：JSON 解析失败只回 "bad json"，看不出是被截断的。
   返回：>0 长度；-1 连接错误；-2 超缓冲；-3 超时。 */
static int recv_body_full(httpd_req_t *req, char *buf, size_t cap)
{
    size_t want = (size_t) req->content_len;
    if (want >= cap) {
        return -2;
    }
    if (want == 0) {                 /* 没声明长度（少见）：按一次读处理 */
        int n = httpd_req_recv(req, buf, cap - 1);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) return -3;
        if (n <= 0) return -1;
        buf[n] = '\0';
        return n;
    }
    size_t got = 0;
    while (got < want) {
        int n = httpd_req_recv(req, buf + got, want - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) return -3;
        if (n <= 0) return -1;
        got += (size_t) n;
    }
    buf[got] = '\0';
    return (int) got;
}

/* /api/set：JSON {"ssid":"..","wifi_pass":"..","ddl1":"期末 01-15","tt1":"..."} */
static esp_err_t set_post(httpd_req_t *req)
{
    if (!require_auth(req)) return ESP_FAIL;
    /* 7 天课表一次提交会超过 1KB，留够余量（httpd 的 body 缓冲是 static，不占栈）。
       放 PSRAM：这几个缓冲只在 httpd 任务里读写，不涉及 DMA，
       留在内部 RAM 白占 11K —— 内部最大连续块才是推送/TLS 的瓶颈。 */
    EXT_RAM_BSS_ATTR static char body[3072];
    int ret = recv_body_full(req, body, sizeof(body));
    if (ret == -3) {
        httpd_resp_send_408(req);
        return ESP_FAIL;
    }
    if (ret == -2) {
        httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "body too large");
        return ESP_FAIL;
    }
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body");
        return ESP_FAIL;
    }

    cJSON *j = cJSON_Parse(body);
    if (j == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
        return ESP_FAIL;
    }

    app_settings_t cfg;
    config_store_snapshot(&cfg);
    bool net_changed = false;
    bool esl_changed = false;
    bool profile_changed = false;
    bool custom_changed = false;

    cJSON *it = NULL;
    cJSON_ArrayForEach(it, j) {
        if (!cJSON_IsString(it) || it->string == NULL) {
            continue;
        }
        const char *k = it->string;
        const char *v = it->valuestring;
#define EQ(x) (strcmp(k, x) == 0)
        if (EQ("ssid") || EQ("wifi_pass") || EQ("user") || EQ("portal_pass")) {
            if (EQ("ssid"))          snprintf(cfg.wifi_ssid, sizeof(cfg.wifi_ssid), "%s", v);
            if (EQ("wifi_pass"))     snprintf(cfg.wifi_pass, sizeof(cfg.wifi_pass), "%s", v);
            if (EQ("user"))          snprintf(cfg.user, sizeof(cfg.user), "%s", v);
            if (EQ("portal_pass"))   snprintf(cfg.password, sizeof(cfg.password), "%s", v);
            net_changed = true;
        } else if (EQ("city")) {
            snprintf(cfg.city, sizeof(cfg.city), "%s", v);
        } else if (EQ("brightness")) {
            if (v[0] != '\0') {          /* 空串别把亮度刷成 0 */
                int b = atoi(v);
                cfg.brightness = (uint8_t) (b < 0 ? 0 : (b > 100 ? 100 : b));
            }
        } else if (EQ("portal_base") || EQ("portal_url")) {
            snprintf(cfg.portal_base, sizeof(cfg.portal_base), "%s", v);
        } else if (EQ("portal_ac") || EQ("portal_ac_ip")) {
            snprintf(cfg.portal_ac_ip, sizeof(cfg.portal_ac_ip), "%s", v);
        } else if (EQ("portal_ssid") || EQ("campus_ssid")) {
            snprintf(cfg.portal_ssid, sizeof(cfg.portal_ssid), "%s", v);
        } else if (EQ("portal_profile") || EQ("profile")) {
            if (portal_profile_find(v) == NULL) {
                cJSON_Delete(j);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad profile");
                return ESP_FAIL;
            }
            snprintf(cfg.portal_profile, sizeof(cfg.portal_profile), "%s", v);
            profile_changed = true;
        } else if (EQ("custom_url")) {
            snprintf(cfg.portal_custom_url, sizeof(cfg.portal_custom_url), "%s", v);
            custom_changed = true;
        } else if (EQ("custom_method")) {
            char m[8];
            snprintf(m, sizeof(m), "%s", v);
            for (char *q = m; *q != '\0'; q++) {
                if (*q >= 'a' && *q <= 'z') { *q = (char) (*q - 32); }
            }
            if (strcmp(m, "POST") != 0 && strcmp(m, "GET") != 0) {
                cJSON_Delete(j);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad method");
                return ESP_FAIL;
            }
            snprintf(cfg.portal_custom_method, sizeof(cfg.portal_custom_method), "%s", m);
            custom_changed = true;
        } else if (EQ("custom_body")) {
            snprintf(cfg.portal_custom_body, sizeof(cfg.portal_custom_body), "%s", v);
            custom_changed = true;
        } else if (EQ("custom_ok")) {
            snprintf(cfg.portal_custom_ok, sizeof(cfg.portal_custom_ok), "%s", v);
            custom_changed = true;
        } else if (EQ("custom_fail")) {
            snprintf(cfg.portal_custom_fail, sizeof(cfg.portal_custom_fail), "%s", v);
            custom_changed = true;
        } else if (EQ("static_ip")) {
            snprintf(cfg.static_ip, sizeof(cfg.static_ip), "%s", v);
            net_changed = true;
        } else if (EQ("lat")) {
            snprintf(cfg.lat, sizeof(cfg.lat), "%s", v);
        } else if (EQ("lon")) {
            snprintf(cfg.lon, sizeof(cfg.lon), "%s", v);
        } else if (EQ("birthday")) {
            cfg.birthday = (uint16_t) atoi(v);
        } else if (EQ("rot")) {
            cfg.rot = (uint16_t) atoi(v);
        } else if (EQ("screen_off")) {
            cfg.screen_off_min = (uint8_t) atoi(v);
        } else if (EQ("charge_off")) {
            cfg.charge_off = (uint8_t) atoi(v);
        } else if (EQ("off_bright") || EQ("aod")) {
            int b = atoi(v);
            cfg.off_bright = (uint8_t) (b < 0 ? 0 : (b > 100 ? 100 : b));
        } else if (EQ("night_lite")) {
            cfg.night_lite = (uint8_t) (atoi(v) != 0);
            cfg.night_lite_valid = 1;
        } else if (EQ("daily_hito")) {
            cfg.daily_hito = (uint8_t) (atoi(v) != 0);
            cfg.daily_hito_valid = 1;
        } else if (EQ("theme")) {
            cfg.theme_id = (uint8_t) atoi(v);
        } else if (EQ("theme_bg")) {
            cfg.theme_bg = (uint16_t) strtoul(v, NULL, 0);
        } else if (EQ("theme_accent")) {
            cfg.theme_accent = (uint16_t) strtoul(v, NULL, 0);
        } else if (EQ("theme_auto")) {
            cfg.theme_auto = (uint8_t) atoi(v);
        } else if (EQ("theme_day")) {
            cfg.theme_day = (uint8_t) atoi(v);
        } else if (EQ("theme_night")) {
            cfg.theme_night = (uint8_t) atoi(v);
        } else if (EQ("bg_rotate")) {
            cfg.bg_rotate = (uint8_t) atoi(v);
        } else if (EQ("deco_border")) {
            cfg.deco_border = (uint8_t) atoi(v);
        } else if (EQ("deco_icon")) {
            cfg.deco_icon = (uint8_t) atoi(v);
        } else if (EQ("deco_tag")) {
            snprintf(cfg.deco_tag, sizeof(cfg.deco_tag), "%s", v);
        } else if (EQ("esl_layout")) {
            cfg.esl_layout = (uint8_t) atoi(v);
            esl_changed = true;
        } else if (EQ("esl_opts")) {
            cfg.esl_opts = (uint8_t) atoi(v);
            cfg.esl_opts_valid = 1;    /* 关键：置位才会持久生效，否则重启回退默认 */
            esl_changed = true;
        } else if (EQ("esl_text")) {
            snprintf(cfg.esl_text, sizeof(cfg.esl_text), "%s", v);
            esl_changed = true;
        } else if (EQ("probe_sec")) {
            cfg.probe_sec = (uint16_t) atoi(v);
        } else if (EQ("probe_plugged")) {
            cfg.probe_plugged = (uint8_t) atoi(v);
        } else if (EQ("batt_low")) {
            cfg.batt_low_min = (uint8_t) atoi(v);
        } else if (EQ("batt_keep")) {
            cfg.batt_low_keepon = (uint8_t) atoi(v);
        } else if (EQ("batt_est")) {
            cfg.batt_est_hours = (uint8_t) atoi(v);
        } else if (strncmp(k, "ddl", 3) == 0 && k[3] >= '1' && k[3] <= '3' && k[4] == '\0') {
            int i = k[3] - '1';
            cfg.ddl_name[i][0] = '\0';
            cfg.ddl_md[i] = 0;
            if (v[0] != '\0') {
                const char *colon = strrchr(v, ':');
                int mm = 0, dd = 0;
                if (colon == NULL && strlen(v) >= 5) {
                    mm = atoi(v + strlen(v) - 5);
                    dd = atoi(v + strlen(v) - 2);
                } else if (colon != NULL) {
                    sscanf(colon + 1, "%d-%d", &mm, &dd);
                }
                if (mm >= 1 && mm <= 12 && dd >= 1 && dd <= 31) {
                    size_t n = colon ? (size_t) (colon - v) : (strlen(v) > 5 ? strlen(v) - 5 : 0);
                    if (n > sizeof(cfg.ddl_name[i]) - 1) n = sizeof(cfg.ddl_name[i]) - 1;
                    while (n > 0 && v[n - 1] == ' ') n--;
                    memcpy(cfg.ddl_name[i], v, n);
                    cfg.ddl_name[i][n] = '\0';
                    cfg.ddl_md[i] = (uint16_t) (mm * 100 + dd);
                }
            }
            cfg.ddl_valid = 1;
        } else if (strncmp(k, "tt", 2) == 0 && k[2] >= '1' && k[2] <= '7' && k[3] == '\0') {
            int d = k[2] - '1';
            snprintf(cfg.tt_line[d], sizeof(cfg.tt_line[d]), "%s", v);
            cfg.tt_valid = 1;
        } else if (strncmp(k, "alarm", 5) == 0 && k[5] >= '1' && k[5] <= '4' && k[6] == '\0') {
            /* 格式 "HH:MM,掩码,启用"（也兼容竖线分隔） */
            int hh = 0, mm = 0, mk = 0, en = 1;
            int n = sscanf(v, "%d:%d,%d,%d", &hh, &mm, &mk, &en);
            if (n < 2) {
                n = sscanf(v, "%d:%d|%d|%d", &hh, &mm, &mk, &en);
            }
            if (n >= 2 && hh >= 0 && hh < 24 && mm >= 0 && mm < 60) {
                alarm_set(k[5] - '1', hh, mm, mk, en != 0);
            }
        } else if (EQ("wifi2") || EQ("wifi3")) {
            /* 格式 "SSID,密码"（密码可空） */
            bool b2 = EQ("wifi2");
            char *ss = b2 ? cfg.wifi_ssid2 : cfg.wifi_ssid3;
            char *pp = b2 ? cfg.wifi_pass2 : cfg.wifi_pass3;
            size_t scap = b2 ? sizeof(cfg.wifi_ssid2) : sizeof(cfg.wifi_ssid3);
            size_t pcap = b2 ? sizeof(cfg.wifi_pass2) : sizeof(cfg.wifi_pass3);
            ss[0] = '\0';
            const char *comma = strchr(v, ',');
            if (comma != NULL) {
                size_t sl = (size_t) (comma - v);
                if (sl >= scap) {
                    sl = scap - 1;
                }
                memcpy(ss, v, sl);
                ss[sl] = '\0';
                snprintf(pp, pcap, "%s", comma + 1);
            } else {
                snprintf(ss, scap, "%s", v);
            }
            cfg.wifi_alt_valid = (cfg.wifi_ssid2[0] || cfg.wifi_ssid3[0]) ? 1 : 0;
        } else if (EQ("esl_partial")) {
            app_set_esl_partial(atoi(v) != 0);
        }
#undef EQ
    }
    cJSON_Delete(j);

    esp_err_t e = config_store_save(&cfg);
    if (profile_changed && e == ESP_OK) {
        portal_profile_select(cfg.portal_profile);
    }
    if (custom_changed && e == ESP_OK) {
        portal_set_custom(cfg.portal_custom_url, cfg.portal_custom_method,
                          cfg.portal_custom_body, cfg.portal_custom_ok,
                          cfg.portal_custom_fail);
    }
    app_ui_wake();
    if (esl_changed) {
        esl_ble_set_ui(cfg.esl_layout, config_esl_opts(&cfg), config_esl_text(&cfg));
    }
    if (net_changed) {
        app_state_request(APP_ACT_RECONNECT);
    }

    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":%s}", e == ESP_OK ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
}

/* /api/shot：240x240 RGB565 原始帧（小端） */
static esp_err_t shot_get(httpd_req_t *req)
{
    if (!require_auth(req)) return ESP_FAIL;
    const uint16_t *fb = bsp_display_framebuffer();
    if (fb == NULL) {
        return httpd_resp_send_500(req);
    }
    const uint8_t *p = (const uint8_t *) fb;
    size_t total = 240 * 240 * 2;
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    for (size_t off = 0; off < total; off += 8192) {
        size_t n = total - off > 8192 ? 8192 : total - off;
        if (httpd_resp_send_chunk(req, (const char *) (p + off), n) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* /api/cmd：纯文本命令（KEY n / PAGE n / ESL / ESLTEST / WXREFRESH / REBOOT） */
static esp_err_t cmd_post(httpd_req_t *req)
{
    if (!require_auth(req)) return ESP_FAIL;
    static char body[256];
    int ret = recv_body_full(req, body, sizeof(body));
    if (ret == -3) {
        httpd_resp_send_408(req);
        return ESP_FAIL;
    }
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body");
        return ESP_FAIL;
    }
    char resp[96];
    if (strncmp(body, "KEY ", 4) == 0) {
        int k = atoi(body + 4);
        if (k < 0 || k > 2) {
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"err\":\"key\"}");
        } else {
            ui_press(k);
            snprintf(resp, sizeof(resp), "{\"ok\":true}");
        }
    } else if (strncmp(body, "PAGE ", 5) == 0) {
        ui_goto(atoi(body + 5));
        snprintf(resp, sizeof(resp), "{\"ok\":true}");
    } else if (strcmp(body, "ESL") == 0) {
        esp_err_t e = esl_ble_push_manual(true);
        snprintf(resp, sizeof(resp), "{\"ok\":%s}", e == ESP_OK ? "true" : "false");
    } else if (strcmp(body, "ESLTEST") == 0) {
        esp_err_t e = esl_ble_push_test();
        snprintf(resp, sizeof(resp), "{\"ok\":%s}", e == ESP_OK ? "true" : "false");
    } else if (strcmp(body, "WXREFRESH") == 0) {
        time_weather_force_refresh();
        snprintf(resp, sizeof(resp), "{\"ok\":true}");
    } else if (strcmp(body, "REBOOT") == 0) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
        vTaskDelay(pdMS_TO_TICKS(400));
        esp_restart();
        return ESP_OK;
    } else {
        snprintf(resp, sizeof(resp), "{\"ok\":false,\"err\":\"cmd\"}");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

/* /api/log：拉 RAM 日志末尾 */
static esp_err_t log_get(httpd_req_t *req)
{
    if (!require_auth(req)) return ESP_FAIL;
    EXT_RAM_BSS_ATTR static char lbuf[4096];
    size_t n = flog_tail(lbuf, sizeof(lbuf) - 1, 60);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_send(req, lbuf, n);
}

/* ---------------- 认证详情页 ----------------
   目的：把"登录到底走到哪一步"摆到手机上能直接看的地方。
   数据全部来自已有的 RAM 日志环（flog），只挑认证/门户/WiFi 相关的行，
   不额外开缓冲、不在认证链路上加任何写日志的动作。 */
static const char AUTH_PAGE[] =
"<!doctype html><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>认证详情</title>"
"<style>body{font:13px system-ui;background:#0f1420;color:#dfe7f2;margin:0;padding:12px}"
"pre{background:#0b0f14;color:#c8d3e0;font:12px Consolas,monospace;padding:10px;"
"border-radius:8px;white-space:pre-wrap;word-break:break-all;max-height:66vh;overflow:auto}"
"button{font:inherit;padding:7px 10px;margin:2px;border-radius:6px;border:0;background:#2a6;color:#fff}"
"#h{opacity:.9;margin:6px 0 10px;line-height:1.7;font-size:13px}h2{margin:4px 0 2px}"
"a{color:#7fd}</style>"
"<h2>认证详情</h2><a href='/'>← 回控制台</a><div id=h>读取中…</div>"
"<button onclick=act('AUTH')>强制认证</button>"
"<button onclick=act('LOGOUT') style='background:#a33'>注销</button>"
"<button onclick=act('RECONNECT')>重连 WiFi</button>"
"<button onclick=act('WIFISCAN')>扫描</button>"
"<button onclick=load()>刷新日志</button>"
"<pre id=log>…</pre>"
"<script>"
"const $=id=>document.getElementById(id);"
"const T=new URLSearchParams(location.search).get('token')||localStorage.getItem('yw_token')||'';"
"if(T)localStorage.setItem('yw_token',T);"
"const API=(u,o)=>{o=o||{};o.headers=Object.assign({'X-Auth-Token':T},o.headers||{});return fetch(u,o)};"
"async function act(c){const t=$('log');t.textContent='执行 '+c+' …';"
"try{const r=await API('/api/cmd',{method:'POST',body:c});t.textContent=await r.text()}"
"catch(e){t.textContent='失败：'+e}setTimeout(load,2500)}"
"async function load(){const t=$('log');try{"
"const j=await (await API('/api/state')).json();const c=j.cfg||{};"
"$('h').innerHTML='<b>'+(j.state||'')+'</b> · '+(j.ssid||'未连接')+' · '+(j.ip||'-')"
"+' · RSSI '+j.rssi+'<br>门户 base='+(c.portal_base||'(未发现)')"
"+'<br>ac='+(c.portal_ac||'-')+' · 门户 ssid='+(c.portal_ssid||'-')"
"+'<br>账号='+(c.user||'-')+' · 今日成功 '+(j.stats?j.stats.today_ok:'?')"
"+' · 失败 '+(j.stats?j.stats.today_fail:'?');"
"t.textContent=await (await API('/api/authlog')).text()||'(暂无认证日志)';"
"}catch(e){t.textContent='连不上板子：'+e}}"
"setInterval(load,5000);load();"
"</script>";

static esp_err_t auth_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, AUTH_PAGE, HTTPD_RESP_USE_STRLEN);
}

/* 只挑认证相关行。lbuf 里放末尾 200 行，逐行切出来匹配，
   避免 strstr 跨行误命中。 */
static esp_err_t authlog_get(httpd_req_t *req)
{
    if (!require_auth(req)) return ESP_FAIL;
    EXT_RAM_BSS_ATTR static char lbuf[6144];
    EXT_RAM_BSS_ATTR static char obuf[6144];
    size_t n = flog_tail(lbuf, sizeof(lbuf) - 1, 200);
    lbuf[n] = '\0';

    size_t o = 0;
    char *line = lbuf;
    while (line != NULL && *line != '\0' && o + 260 < sizeof(obuf)) {
        char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t) (nl - line) : strlen(line);
        bool keep = (strstr(line, "portal") != NULL ||
                     strstr(line, "登录") != NULL ||
                     strstr(line, "注销") != NULL ||
                     strstr(line, "验证码") != NULL ||
                     strstr(line, "门户") != NULL ||
                     strstr(line, "认证") != NULL ||
                     strstr(line, "wifi:") != NULL ||
                     strstr(line, "断开") != NULL ||
                     strstr(line, "拿到 IP") != NULL);
        if (keep && len > 0 && len < 250) {
            memcpy(obuf + o, line, len);
            o += len;
            obuf[o++] = '\n';
        }
        if (nl == NULL) {
            break;
        }
        line = nl + 1;
    }
    obuf[o] = '\0';
    if (o == 0) {
        const char *tip = "(最近日志里没有认证相关记录；点「强制认证」再刷新)\n";
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_send(req, tip, HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, obuf, o);
}

/* /api/ota：body = yingwang.bin */
static esp_err_t ota_post(httpd_req_t *req)
{
    if (!require_auth(req)) return ESP_FAIL;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (part == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no ota part");
        return ESP_FAIL;
    }
    int total = req->content_len;
    if (total < 1024 || (size_t) total > part->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad size");
        return ESP_FAIL;
    }
    EXT_RAM_BSS_ATTR static char buf[4096];

    /* 先收第一块校验镜像头（0xE9）。
       原来直接 esp_ota_begin + 全量写入，传错文件时：
       先花几秒擦 6MB，写完才在 esp_ota_end 报 invalid magic，
       而且那会儿 httpd 已经把连接掐了，客户端只看到"连接被重置"，
       完全不知道发生了什么。提前判掉既省擦除也能回一句人话。 */
    int first = httpd_req_recv(req, buf, sizeof(buf));
    if (first <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv");
        return ESP_FAIL;
    }
    if ((uint8_t) buf[0] != 0xE9) {
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_send(req, "不是固件镜像（头字节应为 0xE9），已取消", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    esp_ota_handle_t h = 0;
    if (esp_ota_begin(part, total, &h) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota begin");
        return ESP_FAIL;
    }
    int got = 0;
    while (got < total) {
        int n = (got == 0) ? first : httpd_req_recv(req, buf, sizeof(buf));
        if (n <= 0) {
            esp_ota_abort(h);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv");
            return ESP_FAIL;
        }
        if (esp_ota_write(h, buf, n) != ESP_OK) {
            esp_ota_abort(h);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write");
            return ESP_FAIL;
        }
        got += n;
    }
    if (esp_ota_end(h) != ESP_OK || esp_ota_set_boot_partition(part) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota end");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "网页 OTA 完成 %d 字节，2 秒后重启", total);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "升级完成，板子重启中", HTTPD_RESP_USE_STRLEN);
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
    return ESP_OK;
}

esp_err_t webui_start(void)
{
    if (s_srv != NULL) {
        return ESP_OK;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 12;   /* 现在有 9 个路由（含 /auth、/api/authlog）；8 会漏注册并报 no slots left */
    cfg.max_open_sockets = 12;      /* 允许多连接/轮询，避免连接耗尽 */
    cfg.backlog_conn = 12;
    cfg.lru_purge_enable = true;    /* 连接满时回收最久未用，防卡死 */
    cfg.keep_alive_enable = true;   /* 复用连接，减少 TIME_WAIT/重连 */
    cfg.keep_alive_idle = 8;
    cfg.keep_alive_interval = 5;
    cfg.keep_alive_count = 3;
    cfg.stack_size = 10240;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    web_token_ensure();      /* 生成网页鉴权 token（串口 WEB 命令可查） */
    if (httpd_start(&s_srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "HTTP 服务启动失败");
        s_srv = NULL;
        return ESP_FAIL;
    }
    const httpd_uri_t u_root = { .uri = "/", .method = HTTP_GET, .handler = root_get };
    const httpd_uri_t u_state = { .uri = "/api/state", .method = HTTP_GET, .handler = state_get };
    const httpd_uri_t u_set = { .uri = "/api/set", .method = HTTP_POST, .handler = set_post };
    const httpd_uri_t u_shot = { .uri = "/api/shot", .method = HTTP_GET, .handler = shot_get };
    const httpd_uri_t u_ota = { .uri = "/api/ota", .method = HTTP_POST, .handler = ota_post };
    const httpd_uri_t u_cmd = { .uri = "/api/cmd", .method = HTTP_POST, .handler = cmd_post };
    const httpd_uri_t u_log = { .uri = "/api/log", .method = HTTP_GET, .handler = log_get };
    const httpd_uri_t u_auth = { .uri = "/auth", .method = HTTP_GET, .handler = auth_get };
    const httpd_uri_t u_authlog = { .uri = "/api/authlog", .method = HTTP_GET, .handler = authlog_get };
    httpd_register_uri_handler(s_srv, &u_root);
    httpd_register_uri_handler(s_srv, &u_state);
    httpd_register_uri_handler(s_srv, &u_set);
    httpd_register_uri_handler(s_srv, &u_shot);
    httpd_register_uri_handler(s_srv, &u_ota);
    httpd_register_uri_handler(s_srv, &u_cmd);
    httpd_register_uri_handler(s_srv, &u_log);
    httpd_register_uri_handler(s_srv, &u_auth);
    httpd_register_uri_handler(s_srv, &u_authlog);
    ESP_LOGI(TAG, "网页服务已启动：http://<板子IP>/");
    return ESP_OK;
}

void webui_stop(void)
{
    if (s_srv == NULL) {
        return;
    }
    httpd_stop(s_srv);
    s_srv = NULL;
    ESP_LOGI(TAG, "网页服务已停止");
}