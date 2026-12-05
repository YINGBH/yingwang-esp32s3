#include "wifi_sta.h"

#include <string.h>
#include <stdio.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "lwip/ip_addr.h"
#include "lwip/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

static const char *TAG = "wifi";
static void apply_dns_only(void);   /* 前置声明 */
static uint8_t s_mac[6];
static bool s_rate_1m = false;     /* 管理帧锁 1Mbps */
static bool s_mac_set = false;

#define BIT_CONNECTED  BIT0
#define BIT_FAIL       BIT1

static EventGroupHandle_t s_events;
static esp_netif_t *s_netif;
static char s_static_ip[32];                 /* 非空则用静态 IP，不走 DHCP */
void apply_static_ip__(void);               /* 前置声明 */
static int s_retry;
static int s_fail_streak;                  /* 连续失败次数（只用于日志） */
static volatile bool s_connecting;
static esp_timer_handle_t s_recon_tmo;     /* 退避重连定时器 */
static char s_ssid[33];
static char s_pass[65];                    /* 保存凭据，供彻底重启 re-init 使用 */
static volatile bool s_connected;
static volatile bool s_paused = false;   /* 主动扫描期间暂停自动重连 */
static bool s_wifi_inited = false;
static volatile bool s_full_restarting = false; /* 彻底重启进行中：防止重入 */

static bool s_hold_connect = false;   /* 夜间开机：初始化但暂不发起连接 */
static volatile int s_last_reason = -1;    /* 最近一次断连 reason，0 = 连着 */
static volatile int64_t s_connect_ms = 0;  /* 最近一次发起 connect 的时刻 */
static volatile bool s_dns_dirty = false;  /* 拿到 IP 后需要重设 DNS（由主任务补） */
static volatile bool s_user_disc = false;  /* 自己发起的断开：忽略紧随其后的 reason=8 */
static volatile bool s_scanning = false;   /* scan_all 正在扫描：主循环不要插手续 */

/* 扫描结果缓存：主循环每次断连都想知道 RSSI，但扫描一次要 2~3 秒，
   且会打断正在进行的关联。20 秒内复用同一 SSID 的结果。 */
#define SCAN_CACHE_MS 20000
static int8_t s_scan_rssi = WIFI_RSSI_UNKNOWN;
static int64_t s_scan_ms = 0;
static char s_scan_ssid[33];

/* 发起连接统一走这里：记时刻，供 RSSI 查询判断"是否正在关联" */
static void start_connect(void)
{
    s_connect_ms = esp_timer_get_time() / 1000;
    s_connecting = true;
}


/* 只设置 DNS（不碰 IP，避免再次触发 GOT_IP 事件）。
   顺序：公共 DNS 优先，网关兜底。带重入保护。 */
/* ---------------- DNS 候选与轮换 ----------------
   顺序：路由器（网关）→ 阿里 → 腾讯 → 114 → 百度。
   网关 DNS 失效时自动往下换，不再一根筋重设同一个。 */
static const char *kDnsCand[] = {
    NULL,               /* 0 = 网关，运行时取 */
    "223.5.5.5",        /* 阿里 */
    "119.29.29.29",     /* 腾讯 */
    "114.114.114.114",  /* 114 */
    "180.76.76.76",     /* 百度 */
};
#define DNS_CAND_N ((int) (sizeof(kDnsCand) / sizeof(kDnsCand[0])))
static int s_dns_rot = 0;
static char s_dhcp_dns[20] = { 0 };   /* 路由器通过 DHCP 下发的 DNS（优先使用它） */

const char *wifi_sta_dns_name(void)
{
    if (s_dns_rot == 0) {
        return "路由器";
    }
    return kDnsCand[s_dns_rot];
}

/* 按 s_dns_rot 设置 MAIN / BACKUP / FALLBACK */
static void dns_apply_rot(void)
{
    if (s_netif == NULL) {
        return;
    }
    esp_netif_ip_info_t ipi;
    bool got_gw = (esp_netif_get_ip_info(s_netif, &ipi) == ESP_OK && ipi.gw.addr != 0);

    esp_netif_dns_info_t d = { 0 };
    d.ip.type = ESP_IPADDR_TYPE_V4;

    /* 主 DNS：优先用路由器 DHCP 下发的 DNS；没有才用网关/公共 */
    if (s_dns_rot == 0) {
        if (s_dhcp_dns[0] != '\0') {
            d.ip.u_addr.ip4.addr = esp_ip4addr_aton(s_dhcp_dns);
        } else if (!got_gw) {
            s_dns_rot = 1;                  /* 没网关就直接用阿里 */
        } else {
            d.ip.u_addr.ip4.addr = ipi.gw.addr;
        }
    }
    if (s_dns_rot != 0) {
        d.ip.u_addr.ip4.addr = esp_ip4addr_aton(kDnsCand[s_dns_rot]);
    }
    esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &d);

    /* 备用 1、备用 2：主 DNS 之后的两个候选 */
    for (int k = 1; k <= 2; k++) {
        int idx = (s_dns_rot + k) % DNS_CAND_N;
        if (idx == 0) {
            if (!got_gw) {
                continue;
            }
            d.ip.u_addr.ip4.addr = ipi.gw.addr;
        } else {
            d.ip.u_addr.ip4.addr = esp_ip4addr_aton(kDnsCand[idx]);
        }
        esp_netif_set_dns_info(s_netif,
                               (k == 1) ? ESP_NETIF_DNS_BACKUP : ESP_NETIF_DNS_FALLBACK, &d);
    }
}

/* 换下一个候选 DNS（主循环在解析失败时调用） */
void wifi_sta_dns_rotate(void)
{
    /* 网关优先，但连续失败多次就允许切公共 DNS 自救：
       否则网关/DHCP 的 DNS 一旦失效，永远返回 202，探测全挂、反复重连。 */
    static int gw_fail = 0;

    if (s_netif != NULL) {
        esp_netif_ip_info_t ipi;
        if (esp_netif_get_ip_info(s_netif, &ipi) == ESP_OK && ipi.gw.addr != 0) {
            if (s_dns_rot == 0 && gw_fail < 3) {
                gw_fail++;
                dns_apply_rot();
                ESP_LOGW(TAG, "DNS 网关解析失败第 %d 次，暂仍用网关: %s",
                         gw_fail, wifi_sta_dns_name());
                return;
            }
            /* 网关连续失败达阈值：继续往下轮换到公共 DNS */
        }
    }
    s_dns_rot = (s_dns_rot + 1) % DNS_CAND_N;
    if (s_dns_rot == 0) {
        gw_fail = 0;      /* 轮回到网关时复位计数 */
    }
    dns_apply_rot();
    ESP_LOGW(TAG, "DNS 换到：%s", wifi_sta_dns_name());
}

void wifi_sta_dns_set(int idx)
{
    if (idx < 0 || idx >= DNS_CAND_N) {
        return;
    }
    s_dns_rot = idx;
    dns_apply_rot();
}

static void apply_dns_only(void)
{
    static volatile bool busy = false;
    if (busy || s_netif == NULL) {
        return;
    }
    busy = true;

    /* 统一由轮换逻辑设置 MAIN / BACKUP / FALLBACK（它内部会取网关、
       没有网关时退回公共 DNS）。原来这里先单独设一次 MAIN、顺手给一个
       用不上的变量赋了值，然后提前放开 busy —— 保护范围只覆盖前半段，
       等于没保护，还把 sys_evt 的栈多压了一层。 */
    dns_apply_rot();
    ESP_LOGI(TAG, "DNS = %s", wifi_sta_dns_name());
    busy = false;
}

static volatile uint32_t s_conn_cnt = 0;
static esp_err_t dbg_connect(const char *src)
{
    (void) src;
    s_conn_cnt++;
    return esp_wifi_connect();
}

static void recon_cb(void *arg)
{
    (void) arg;
    if (s_paused) {
        return;
    }
    /* 定时器触发时若已经有一路连接在进行，别再 connect：
       两次 connect 撞车（尤其 reason=203）会互相打断关联，
       表现为"第 13 次重连"越敲越被 AP 限流。 */
    if (!s_connected && !s_connecting) {
        start_connect();
        esp_err_t e = dbg_connect("recon_cb");
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "重连失败: %s", esp_err_to_name(e));
        }
    }
}

static void ensure_recon_timer(void)
{
    if (s_recon_tmo != NULL) {
        return;
    }
    const esp_timer_create_args_t args = {
        .callback = recon_cb,
        .name = "wifi_recon",
    };
    if (esp_timer_create(&args, &s_recon_tmo) == ESP_OK) {
        ESP_LOGI(TAG, "退避重连定时器已创建（5/10/20/30/60 秒）");
    } else {
        ESP_LOGE(TAG, "退避定时器创建失败，将用固定间隔重连");
    }
}

static void event_handler(void *arg, esp_event_base_t base,
                          int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        /* 与原版一致：只关省电；不再强制 11bgn / inactive / 1Mbps。
           （实测强制这些在本 AP 上反而更容易触发 reason=2/4 关联失败） */
        /* 必须在 connect 之前改 MAC，否则会返回 ESP_ERR_WIFI_STATE */
        if (s_mac_set) {
            esp_err_t me = esp_wifi_set_mac(WIFI_IF_STA, s_mac);
            ESP_LOGW(TAG, "应用伪装 MAC: %s", esp_err_to_name(me));
        }
        esp_wifi_set_ps(WIFI_PS_NONE);                 /* 关省电 */

        if (s_hold_connect) {
            ESP_LOGI(TAG, "夜间启动：WiFi 驱动已就绪，暂不连接");
            return;
        }

        /* 一律走退避定时器，避免和正在进行的连接撞车 */
        if (s_recon_tmo) {
            esp_timer_stop(s_recon_tmo);
            esp_timer_start_once(s_recon_tmo, 1000);
        } else {
            start_connect();
            dbg_connect("STA_START");
        }

    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_paused) {          /* 主动扫描期间的断开：不重连、不计失败次数 */
            s_connected = false;
            s_connecting = false;
            return;
        }
        wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *) data;
        s_connected = false;
        s_connecting = false;
        int reason = e ? e->reason : -1;
        /* 自己主动断开（reload/强制重连/夜间关网）引起的 reason=8：
           不当作失败、不排退避，否则会和紧随其后的手动 connect 撞车
           （两次关联互相打断 → reason=203，越连越糟）。 */
        if (reason == 8 && s_user_disc) {
            s_user_disc = false;
            s_last_reason = 8;
            ESP_LOGI(TAG, "主动断开（reason=8），不重连、不计数");
            return;
        }
        s_retry++;
        s_fail_streak++;
        s_last_reason = reason;
        ESP_LOGW(TAG, "断开 reason=%d (%s) 第 %d 次重连",
                 reason, (reason == 8) ? "LOCAL_LEAVE" : "AP_OR_PROTO", s_retry);

        /* 按用户要求：**不再重启 WiFi 驱动**。
           原来连续 40 次失败会 esp_wifi_stop/start，但重启会重新走关联，
           反而可能再次撞上 AP 的限流；退避（5→60 秒）已经足够让 AP 恢复。
           这里只打一条日志，然后照常退避重连。 */
        if (s_fail_streak > 0 && (s_fail_streak % 20) == 0) {
            ESP_LOGW(TAG, "已连续失败 %d 次，继续按退避重连（不重启驱动）", s_fail_streak);
        }

        /* 退避：5s → 10s → 20s → 30s → 60s 封顶（与原版一致）。
           但 reason=2/4/203（AP 认证/关联超时、AP 限流）连续出现时，
           60 秒仍会把 AP 敲得更狠：这时拉到 2 分钟，给 AP 留恢复时间。
           实测（docs/可靠性报告.md）2/4/203 连发时越撞越糟。 */
        static const uint32_t steps[] = { 5000, 10000, 20000, 30000, 60000 };
        int idx = s_retry <= 1 ? 0 : (s_retry >= 5 ? 4 : s_retry - 1);
        uint32_t delay_ms = steps[idx];
        if ((reason == 2 || reason == 4 || reason == 203) && s_fail_streak >= 3) {
            delay_ms = 120000;
            ESP_LOGW(TAG, "AP 限流类断开（reason=%d）连续 %d 次，退避拉到 120 秒",
                     reason, s_fail_streak);
        }
        if (s_recon_tmo != NULL) {
            esp_timer_stop(s_recon_tmo);
            esp_timer_start_once(s_recon_tmo, (uint64_t) delay_ms * 1000);
        } else {
            dbg_connect("disc_no_timer");   /* 退避定时器缺失时的立即重连 */
        }

    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *) data;
        ESP_LOGI(TAG, "拿到 IP: " IPSTR, IP2STR(&e->ip_info.ip));
        /* 拿到 IP 后再确认一次关闭省电：开机那次设置常被驱动忽略 */
        esp_wifi_set_ps(WIFI_PS_NONE);
        /* 记录路由器通过 DHCP 下发的 DNS（在固件覆盖之前读，优先用它） */
        {
            esp_netif_dns_info_t di;
            memset(&di, 0, sizeof(di));
            if (esp_netif_get_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &di) == ESP_OK) {
                /* 必须判类型：DHCPv6/RA 下发的是 IPv6 DNS，此时 ip.u_addr 是 ip6，
                   按 ip4 读只会拿到 v6 地址的低 4 字节（垃圾但非 0），
                   一旦被当成主 DNS 写下去，所有 getaddrinfo 都返回 202，
                   表现就是"能连 WiFi、DNS 全挂、一直检测中"，只能重连才恢复。 */
                if (di.ip.type == ESP_IPADDR_TYPE_V4 && di.ip.u_addr.ip4.addr != 0) {
                    esp_ip4addr_ntoa(&di.ip.u_addr.ip4, s_dhcp_dns, sizeof(s_dhcp_dns));
                } else {
                    s_dhcp_dns[0] = '\0';   /* 非 IPv4：丢掉，回退用网关当 DNS */
                }
            }
        }
        /* 重连后要把 DNS 再设一遍（只设 DNS，不动 IP：
           动 IP 会再次触发 GOT_IP，形成无限递归）。

           但**不能在这里做**：这段跑在 sys_evt 任务里，而
           esp_netif_set_dns_info 每次都是一次跨任务 IPC（阻塞等 tcpip 线程），
           apply_dns_only 里连着 3 次 —— 实测把 sys_evt 的栈压到只剩 328 字节，
           离溢出只差一次稍深一点的调用。改成置标志，由主任务去补。 */
        s_dns_dirty = true;
        s_user_disc = false;
        s_retry = 0;
        s_fail_streak = 0;
        s_connecting = false;
        s_last_reason = 0;          /* 连着 = 没有"不在附近"这回事 */
        if (s_recon_tmo) {
            esp_timer_stop(s_recon_tmo);
        }
        s_connected = true;
        xEventGroupSetBits(s_events, BIT_CONNECTED);
    }
}

static esp_err_t wifi_sta_start_impl(const char *ssid, const char *password, bool connect_now)
{
    s_hold_connect = !connect_now;

    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    if (password) {
        strlcpy(s_pass, password, sizeof(s_pass));
    } else {
        s_pass[0] = '\0';
    }

    s_events = xEventGroupCreate();
    if (!s_events) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif = esp_netif_create_default_wifi_sta();
    if (s_netif == NULL) {
        ESP_LOGE(TAG, "创建 STA netif 失败（内存不足）");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t herr = esp_netif_set_hostname(s_netif, "esp32-portal");
    if (herr != ESP_OK) {
        ESP_LOGW(TAG, "设置 hostname 失败: %s", esp_err_to_name(herr));
    }
    apply_static_ip__();   /* 有静态 IP 就先配上，DHCP 不再参与 */ /* 路由器设备列表里显示为 YING */

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    /* 清除驱动 NVS 中可能残留的旧 PMK/BSSID/带宽设置。
       多次更换 MAC、改密码后，旧 PMK 可能让 AP 返回 reason=2 AUTH_EXPIRE；
       这里在每次 init 后恢复默认，再重新下发本次 SSID/密码。 */
    {
        esp_err_t re = esp_wifi_restore();
        if (re != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_restore 返回 %s", esp_err_to_name(re));
        } else {
            ESP_LOGI(TAG, "已清除 WiFi 驱动持久化设置，重新下发配置");
        }
    }
    s_wifi_inited = true;

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, event_handler, NULL, NULL));

    wifi_config_t cfg = { 0 };
    strlcpy((char *) cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    if (password) {
        strlcpy((char *) cfg.sta.password, password, sizeof(cfg.sta.password));
    }
    cfg.sta.threshold.authmode = password && password[0]
                                     ? WIFI_AUTH_WPA2_PSK
                                     : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ensure_recon_timer();      /* 必须先建好，否则断开时没有退避 */
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);   /* 关键：关模组省电，否则握手阶段射频打盹丢包 → reason=15 */
    if (connect_now) {
        ESP_LOGI(TAG, "开始连接 %s", ssid);
    } else {
        ESP_LOGI(TAG, "夜间初始化 WiFi（暂不连接）: %s", ssid);
    }
    return ESP_OK;
}

esp_err_t wifi_sta_start(const char *ssid, const char *password)
{
    return wifi_sta_start_impl(ssid, password, true);
}

esp_err_t wifi_sta_start_no_connect(const char *ssid, const char *password)
{
    return wifi_sta_start_impl(ssid, password, false);
}

bool wifi_sta_connected(void)
{
    return s_connected;
}

bool wifi_sta_scanning(void)
{
    return s_scanning;
}

int8_t wifi_sta_rssi(void)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        return ap.rssi;
    }
    return WIFI_RSSI_UNKNOWN;   /* 0 dBm 不可能，别让 UI 误显示“信号满格” */
}

const char *wifi_sta_ssid(void)
{
    return s_ssid;
}

const char *wifi_sta_ip(void)
{
    static char s_ip[16] = {0};
    s_ip[0] = 0;

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == NULL) {
        return s_ip;
    }

    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(netif, &info) != ESP_OK) {
        return s_ip;
    }
    snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&info.ip));
    return s_ip;
}

/**
 * 用新的 SSID/密码重连。
 *
 * wifi_sta_start() 里做了 esp_wifi_init，只能调用一次（第二次会断言失败）。
 * 网页后台改了 WiFi 密码后走这个函数：只改配置、断开重连，不动驱动。
 */
esp_err_t wifi_sta_reload(const char *ssid, const char *password)
{
    if (s_full_restarting) {
        ESP_LOGW(TAG, "彻底重启进行中，忽略 reload");
        return ESP_ERR_INVALID_STATE;
    }
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_wifi_inited) {
        return wifi_sta_start(ssid, password);
    }

    /* ---- 去抖：同一组凭据不该反复断开重连 ----
       主循环在"以为掉线"的时序里会连续调用本函数，日志形态就是
       「配置已更新，正在连接 X」紧跟「断开（reason=8）」，
       表现为连上 4 秒又主动断开、循环不止（一周掉线 18 次的头号嫌疑）。
       两种情况直接返回：
       1) 凭据没变，而且当前就连着 —— 没有任何要重连的理由；
       2) 凭据没变，3 秒内刚重连过 —— 正在握手，再踢一次只会更糟。 */
    {
        static int64_t s_last_ms = 0;
        static char s_last_ssid[33] = { 0 };
        static char s_last_pass[65] = { 0 };
        const char *pw = password ? password : "";
        int64_t now_ms = esp_timer_get_time() / 1000;
        bool same = (strcmp(s_last_ssid, ssid) == 0 && strcmp(s_last_pass, pw) == 0);
        if (same && s_connected) {
            ESP_LOGI(TAG, "已在连接 %s，跳过重复 reload", ssid);
            return ESP_OK;
        }
        if (same && s_last_ms != 0 && now_ms - s_last_ms < 3000) {
            ESP_LOGW(TAG, "3 秒内重复 reload（%s），忽略", ssid);
            return ESP_OK;
        }
        strlcpy(s_last_ssid, ssid, sizeof(s_last_ssid));
        strlcpy(s_last_pass, pw, sizeof(s_last_pass));
        s_last_ms = now_ms;
        if (!same) {          /* 换了 AP/凭据：旧 AP 的失败计数不能带过来 */
            s_retry = 0;
            s_fail_streak = 0;
        }
    }

    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    if (password) {
        strlcpy(s_pass, password, sizeof(s_pass));
    } else {
        s_pass[0] = '\0';
    }

    wifi_config_t cfg = { 0 };
    strlcpy((char *) cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    if (password) {
        strlcpy((char *) cfg.sta.password, password, sizeof(cfg.sta.password));
    }
    cfg.sta.threshold.authmode = password && password[0]
                                     ? WIFI_AUTH_WPA2_PSK
                                     : WIFI_AUTH_OPEN;

    s_connected = false;
    s_user_disc = true;            /* 忽略这次自触发断开 */
    esp_err_t err = esp_wifi_disconnect();
    if (err == ESP_ERR_WIFI_NOT_CONNECT) {
        s_user_disc = false;       /* 本来就没连着，不会有 reason=8 事件 */
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "断开失败: %s", esp_err_to_name(err));
    }

    err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "设置新配置失败: %s", esp_err_to_name(err));
        return err;
    }

    /* 主循环直接 reload 发起 connect 时，必须停掉退避定时器，
       否则 5 秒后定时器又 connect 一次，和这次关联撞车 → reason=203。 */
    if (s_recon_tmo) {
        esp_timer_stop(s_recon_tmo);
    }
    ensure_recon_timer();
    start_connect();
    err = dbg_connect("reconfigure");
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "重连失败: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGW(TAG, "配置已更新，正在连接 %s", ssid);
    return ESP_OK;
}

/**
 * 扫一下目标 SSID 在不在附近，返回信号强度（dBm）；不在返回 WIFI_RSSI_ABSENT。
 *
 * 关键约束：**扫描要切信道，会把握手打断**。所以：
 *   1. 已连接：直接问驱动要关联信息，绝不扫（扫一下就把连接踢了）；
 *   2. 发起 connect 后 15 秒内：正在关联，返回 BUSY 让调用方别插手；
 *   3. 20 秒内查过同一个 SSID：复用缓存，主循环每轮都扫会把关联踩死；
 *   4. 扫描失败：返回 UNKNOWN，**不能**当成"不在附近"（原来一律返回 -127，
 *      导致日志里出现"附近没有 HomeWiFi"，1 秒后其实自己连上了）。
 */
int8_t wifi_sta_target_rssi(const char *ssid)
{
    if (ssid == NULL || ssid[0] == 0 || !s_wifi_inited) {
        return WIFI_RSSI_UNKNOWN;
    }

    int64_t now = esp_timer_get_time() / 1000;

    /* 1) 已经连着：从关联信息里读，不扫描 */
    if (s_connected) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            return ap.rssi;
        }
        return WIFI_RSSI_UNKNOWN;
    }

    /* 2) 正在关联（刚发起 connect 15 秒内）：别扫，扫了就把握手打断 */
    if (s_connecting) {
        if (s_connect_ms > 0 && now - s_connect_ms < 30000) {
            return WIFI_RSSI_BUSY;   /* 正在关联：绝不扫描（扫描切信道会打断握手） */
        }
        s_connecting = false;        /* 30 秒无结果：认定卡死，允许扫描/重连兜底 */
    }

    /* 3) 缓存命中 */
    if (s_scan_ms > 0 && now - s_scan_ms < SCAN_CACHE_MS
        && strcmp(s_scan_ssid, ssid) == 0) {
        return s_scan_rssi;
    }

    /* 4) 真正的阻塞扫描 */
    wifi_scan_config_t cfg = { 0 };
    cfg.show_hidden = true;
    esp_err_t err = esp_wifi_scan_start(&cfg, true);
    if (err != ESP_OK) {
        /* 驱动忙 / 状态不对：什么都不知道，交给调用方决定 */
        ESP_LOGW(TAG, "扫描没成功 %s（结论未知，不判「不在附近」）",
                 esp_err_to_name(err));
        return WIFI_RSSI_UNKNOWN;
    }
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n == 0) {
        s_scan_ms = esp_timer_get_time() / 1000;
        s_scan_rssi = WIFI_RSSI_ABSENT;
        strlcpy(s_scan_ssid, ssid, sizeof(s_scan_ssid));
        return WIFI_RSSI_ABSENT;
    }
    if (n > 32) {
        n = 32;
    }
    wifi_ap_record_t *recs = calloc(n, sizeof(wifi_ap_record_t));
    if (recs == NULL) {
        return WIFI_RSSI_UNKNOWN;
    }
    int8_t best = WIFI_RSSI_ABSENT;
    uint16_t got = n;
    if (esp_wifi_scan_get_ap_records(&got, recs) == ESP_OK) {
        for (uint16_t i = 0; i < got; i++) {
            if (strcmp((const char *) recs[i].ssid, ssid) == 0
                && recs[i].rssi > best) {
                best = recs[i].rssi;
            }
        }
    }
    free(recs);

    /* 结果入缓存：20 秒内不再重复扫 */
    s_scan_ms = esp_timer_get_time() / 1000;
    s_scan_rssi = best;
    strlcpy(s_scan_ssid, ssid, sizeof(s_scan_ssid));
    return best;
}

esp_err_t wifi_sta_scan_all(wifi_ap_record_t *out, uint16_t max, uint16_t *total)
{
    if (s_full_restarting) {
        if (total != NULL) {
            *total = 0;
        }
        return ESP_ERR_INVALID_STATE;
    }
    if (total != NULL) {
        *total = 0;
    }
    s_scanning = true;
    s_paused = true;                 /* 压住自动重连，避免扫描时 STA 处于 connecting */
    if (s_recon_tmo) {
        esp_timer_stop(s_recon_tmo);
    }
    s_connecting = false;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));

    wifi_scan_config_t cfg = { 0 };
    cfg.show_hidden = true;
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 6; i++) {
        err = esp_wifi_scan_start(&cfg, true);
        if (err == ESP_OK) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(400));
    }
    if (err == ESP_OK) {
        uint16_t n = 0;
        esp_wifi_scan_get_ap_num(&n);
        if (total != NULL) {
            *total = n;
        }
        if (n > max) {
            n = max;
        }
        if (n > 0 && out != NULL) {
            esp_wifi_scan_get_ap_records(&n, out);
        }
    }

    s_scanning = false;
    s_paused = false;                /* 恢复自动重连 */
    if (!s_connected) {
        start_connect();
        dbg_connect("scan_all_end");
    }
    return err;
}

int wifi_sta_last_reason(void)
{
    return s_last_reason;
}

int wifi_sta_fail_streak(void)
{
    return s_fail_streak;
}

void apply_static_ip__(void)
{
    if (s_static_ip[0] == '\0' || s_netif == NULL) {
        return;
    }
    /* 支持 "192.168.1.240" 或 "192.168.1.240/24"（默认 /24） */
    char iponly[40];
    int prefix = 24;
    const char *slash = strchr(s_static_ip, '/');
    if (slash != NULL) {
        size_t n = (size_t) (slash - s_static_ip);
        if (n >= sizeof(iponly)) {
            n = sizeof(iponly) - 1;
        }
        /* 防御：strchr 命中位置理论上不可能越过源缓冲区，但显式夹紧可避免
         * 上游缓冲区意外未终止时 memcpy 越界读（GCC -fanalyzer CWE-126）。 */
        if (n > sizeof(s_static_ip) - 1) {
            n = sizeof(s_static_ip) - 1;
        }
        memcpy(iponly, s_static_ip, n);
        iponly[n] = '\0';
        int p = atoi(slash + 1);
        if (p >= 8 && p <= 30) {
            prefix = p;
        } else {
            ESP_LOGW(TAG, "前缀 /%d 不合理，按 /24 处理", p);
        }
    } else {
        snprintf(iponly, sizeof(iponly), "%s", s_static_ip);
    }

    esp_netif_ip_info_t info = { 0 };
    if (esp_netif_str_to_ip4(iponly, &info.ip) != ESP_OK) {
        ESP_LOGW(TAG, "静态 IP 格式不对: %s", s_static_ip);
        return;
    }
    uint32_t mask = (prefix >= 32) ? 0xFFFFFFFFu : (0xFFFFFFFFu << (32 - prefix));
    uint32_t ip = info.ip.addr;
    info.netmask.addr = htonl(mask);
    info.gw.addr = (ip & htonl(mask)) | htonl(1U);

    esp_netif_dhcpc_stop(s_netif);
    if (esp_netif_set_ip_info(s_netif, &info) != ESP_OK) {
        ESP_LOGW(TAG, "设置静态 IP 失败，回退 DHCP");
        esp_netif_dhcpc_start(s_netif);
        return;
    }
    /* DNS：网关优先（内网域名要靠它），再挂两个公共 DNS 兜底。
       之前只设了网关，路由器 DNS 一卡就所有域名解析失败
       （日志里 getaddrinfo() returns 202）。 */
    apply_dns_only();
    ESP_LOGI(TAG, "DNS: 网关 + 223.5.5.5 + 119.29.29.29");
    char ipbuf[16], gwbuf[16], maskbuf[16];
    esp_ip4addr_ntoa(&info.ip, ipbuf, sizeof(ipbuf));
    esp_ip4addr_ntoa(&info.gw, gwbuf, sizeof(gwbuf));
    esp_ip4addr_ntoa(&info.netmask, maskbuf, sizeof(maskbuf));
    ESP_LOGI(TAG, "使用静态 IP %s 掩码 %s 网关 %s", ipbuf, maskbuf, gwbuf);
}

void wifi_sta_set_static_ip(const char *ip)
{
    snprintf(s_static_ip, sizeof(s_static_ip), "%s", ip ? ip : "");
    ESP_LOGI(TAG, "静态 IP: %s", s_static_ip[0] ? s_static_ip : "(DHCP)");

    /* 运行时改地址要立刻落到 netif 上。
       apply_static_ip__() 原来只在 wifi_sta_init() 里调一次，
       于是 SET static_ip / 网页改 IP 之后，配置显示"已保存"，
       实际连接还在用旧地址，必须重启才生效。 */
    if (s_netif == NULL) {
        return;
    }
    if (s_static_ip[0] == '\0') {
        esp_err_t de = esp_netif_dhcpc_start(s_netif);   /* 切回 DHCP */
        if (de != ESP_OK && de != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            ESP_LOGW(TAG, "恢复 DHCP 失败: %s", esp_err_to_name(de));
        } else {
            ESP_LOGI(TAG, "已切回 DHCP");
        }
        return;
    }
    apply_static_ip__();
}

/* 强制断开再连：状态页连按 3 次 BOOT 时用，
   走完整的 认证 → 关联 → DHCP/静态 IP → 门户探测 流程 */
/* 夜间休眠：直接把 WiFi 关掉/打开。
   路由器夜里关机时，板子会一直 reason=201 重连（实测两小时几百次），
   既费电又刷日志，所以干脆关掉射频，早上再开。 */
void wifi_sta_power(bool on)
{
    if (on) {
        s_paused = false;
        s_hold_connect = false;      /* 正常上电连接，解除“夜间只初始化不连接” */
        ESP_LOGW(TAG, "夜间结束：打开 WiFi");
        esp_err_t e = esp_wifi_start();
        if (e != ESP_OK && e != ESP_ERR_WIFI_INIT_STATE) {
            ESP_LOGW(TAG, "esp_wifi_start: %s", esp_err_to_name(e));
        }
        start_connect();
        s_connected = false;
        esp_wifi_connect();
    } else {
        ESP_LOGW(TAG, "进入夜间：关闭 WiFi");
        s_paused = true;             /* 夜间不要自动重连 */
        s_hold_connect = true;       /* 夜间彻底重启也只初始化，不发起连接 */
        if (s_connected) {
            s_user_disc = true;      /* stop 触发的 reason=8 不计数 */
        }
        s_connected = false;
        s_connecting = false;
        if (s_recon_tmo) {
            esp_timer_stop(s_recon_tmo);
        }
        esp_wifi_stop();
    }
}

/* 硬重启 WiFi：stop → start → connect。
   比 force_reconnect 彻底：会把驱动状态、扫描缓存、BSSID 关联全部清掉。
   早上路由器刚起来、一直对着同一个 AP 重试连不上时用这个。 */
void wifi_sta_hard_restart(void)
{
    if (s_full_restarting) {
        ESP_LOGW(TAG, "彻底重启进行中，忽略硬重启");
        return;
    }
    ESP_LOGW(TAG, "硬重启 WiFi：disconnect → stop → start → connect");
    if (s_recon_tmo) {
        esp_timer_stop(s_recon_tmo);
    }
    s_connected = false;
    s_connecting = false;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_wifi_stop();
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_wifi_start();

    /* esp_wifi_start() 是异步的：驱动还没把 STA 拉到 START 状态时
       esp_wifi_connect() 会返回 ESP_ERR_WIFI_CONN。这里重试几次等它就绪。 */
    s_retry = 0;
    s_fail_streak = 0;
    start_connect();
    esp_err_t e = ESP_ERR_WIFI_CONN;
    for (int i = 0; i < 10; i++) {
        vTaskDelay(pdMS_TO_TICKS(300));
        e = esp_wifi_connect();
        if (e != ESP_ERR_WIFI_CONN) {
            break;
        }
    }
    ESP_LOGW(TAG, "硬重启完成，重连发起: %s", esp_err_to_name(e));
}

/* ---- 彻底重启 WiFi 驱动 ----
   普通 hard_restart 只做 stop/start，驱动内部状态（扫描缓存、关联上下文、
   限流计数）仍然保留。这里再往下走一层 esp_wifi_deinit()/esp_wifi_init()，
   把整个 WiFi 驱动重新初始化，用于反复 reason=2/201/203、驱动卡死、
   扫描/关联一直失败但重启板子能恢复的场景。

   必须在独立任务里做：deinit 会等 WiFi 任务退出，不能在事件回调或
   sys_evt 里调用；同时用 s_full_restarting 防止重入。 */
static void full_restart_task(void *arg)
{
    (void) arg;
    esp_err_t e;

    ESP_LOGW(TAG, "彻底重启 WiFi：disconnect → stop → deinit → init → start");

    /* 先停掉所有自动重连入口，避免 deinit 过程中又有 connect 撞进来 */
    s_paused = true;
    s_connected = false;
    s_connecting = false;
    if (s_recon_tmo) {
        esp_timer_stop(s_recon_tmo);
    }
    esp_wifi_scan_stop();          /* 扫描可能正在跑，先停掉 */
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));

    e = esp_wifi_stop();
    if (e != ESP_OK && e != ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGW(TAG, "WiFi stop 返回 %s（继续 deinit）", esp_err_to_name(e));
    }
    vTaskDelay(pdMS_TO_TICKS(500));

    e = esp_wifi_deinit();
    if (e == ESP_OK || e == ESP_ERR_WIFI_NOT_INIT) {
        s_wifi_inited = false;
        ESP_LOGI(TAG, "WiFi 驱动已 deinit");
    } else {
        ESP_LOGW(TAG, "WiFi deinit 返回 %s（按已 deinit 继续）", esp_err_to_name(e));
        s_wifi_inited = false;
    }
    vTaskDelay(pdMS_TO_TICKS(800));

    /* 重新 init：netif / 事件循环保留，不能重复 create_default_wifi_sta，
       否则会多建一个 STA netif；事件处理器也已经在 start_impl 注册过，
       这里只重建驱动 + 配置 + start。 */
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    bool inited = false;
    for (int i = 0; i < 3; i++) {
        e = esp_wifi_init(&init_cfg);
        if (e == ESP_OK) {
            inited = true;
            break;
        }
        ESP_LOGE(TAG, "WiFi init 第 %d 次失败: %s", i + 1, esp_err_to_name(e));
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (!inited) {
        ESP_LOGE(TAG, "彻底重启失败：WiFi 驱动无法重新初始化");
        s_full_restarting = false;
        s_paused = false;
        vTaskDelete(NULL);
        return;
    }
    s_wifi_inited = true;
    esp_wifi_restore();

    wifi_config_t cfg = { 0 };
    strlcpy((char *) cfg.sta.ssid, s_ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *) cfg.sta.password, s_pass, sizeof(cfg.sta.password));
    cfg.sta.threshold.authmode = s_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    e = esp_wifi_set_mode(WIFI_MODE_STA);
    if (e == ESP_OK) {
        e = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    }
    if (e == ESP_OK) {
        e = esp_wifi_start();
    }
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "彻底重启失败：重新配置/启动返回 %s", esp_err_to_name(e));
        s_full_restarting = false;
        s_paused = false;
        vTaskDelete(NULL);
        return;
    }

    esp_wifi_set_ps(WIFI_PS_NONE);
    ensure_recon_timer();
    s_retry = 0;
    s_fail_streak = 0;
    s_last_reason = -1;
    s_scanning = false;

    /* start 是异步的：等驱动把 STA 拉到 START 再 connect，否则返回
       ESP_ERR_WIFI_CONN。夜间暂不连接时只保持驱动就绪。 */
    if (!s_hold_connect) {
        start_connect();
        e = ESP_ERR_WIFI_CONN;
        for (int i = 0; i < 15; i++) {
            vTaskDelay(pdMS_TO_TICKS(300));
            e = esp_wifi_connect();
            if (e != ESP_ERR_WIFI_CONN) {
                break;
            }
        }
        ESP_LOGW(TAG, "彻底重启完成，重连发起: %s", esp_err_to_name(e));
    } else {
        ESP_LOGI(TAG, "彻底重启完成（夜间保持不连接）");
    }

    s_paused = false;
    s_full_restarting = false;
    vTaskDelete(NULL);
}

void wifi_sta_full_restart(void)
{
    if (!s_wifi_inited) {
        ESP_LOGW(TAG, "彻底重启被忽略：WiFi 尚未初始化");
        return;
    }
    if (s_full_restarting) {
        ESP_LOGW(TAG, "彻底重启正在进行，忽略重复请求");
        return;
    }
    s_full_restarting = true;
    if (xTaskCreate(full_restart_task, "wifi_reinit", 4096, NULL, 5, NULL) != pdPASS) {
        s_full_restarting = false;
        ESP_LOGE(TAG, "彻底重启任务创建失败（内存不足）");
    }
}

void wifi_sta_force_reconnect(void)
{
    if (s_full_restarting) {
        ESP_LOGW(TAG, "彻底重启进行中，忽略强制重连");
        return;
    }
    /* 全局最小间隔 30 秒：手动重连本身是"立刻试"，但主循环多个看门狗
       （离线 5 分钟 / 3 分钟无探测 / UNREACHABLE）可能在同一轮都触发，
       连着发几次 connect 会把 AP 敲进限流（reason=2/203 越敲越多）。
       这里统一节流，真正的"我要立刻重连"最多等 30 秒。 */
    static int64_t s_last_force_ms = 0;
    int64_t now = esp_timer_get_time() / 1000;
    if (s_last_force_ms != 0 && now - s_last_force_ms < 30000) {
        ESP_LOGW(TAG, "强制重连 30 秒内刚做过，忽略本次（防 AP 限流）");
        return;
    }
    s_last_force_ms = now;
    ESP_LOGW(TAG, "强制重连（手动重新认证）");
    s_retry = 0;
    s_fail_streak = 0;
    s_connected = false;
    if (s_recon_tmo) {
        esp_timer_stop(s_recon_tmo);
    }
    s_user_disc = true;
    esp_err_t derr = esp_wifi_disconnect();
    if (derr == ESP_ERR_WIFI_NOT_CONNECT) {
        s_user_disc = false;
    }
    vTaskDelay(pdMS_TO_TICKS(200));
    start_connect();
    esp_err_t e = esp_wifi_connect();
    ESP_LOGW(TAG, "强制重连发起: %s", esp_err_to_name(e));
}

void wifi_sta_set_rate_1m(bool on)
{
    s_rate_1m = on;
    ESP_LOGW(TAG, "管理帧速率策略: %s", on ? "锁 1Mbps（抗干扰）" : "自动");
}

esp_err_t wifi_sta_set_mac(const char *macstr)
{
    if (macstr == NULL || macstr[0] == '\0' ||
        strcmp(macstr, "reset") == 0 || strcmp(macstr, "0") == 0) {
        s_mac_set = false;
        memset(s_mac, 0, sizeof(s_mac));
        ESP_LOGI(TAG, "MAC 伪装已关闭，使用芯片真实 MAC");
        return ESP_OK;
    }
    unsigned v[6];
    if (sscanf(macstr, "%x:%x:%x:%x:%x:%x",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        ESP_LOGW(TAG, "MAC 格式不对: %s", macstr);
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < 6; i++) {
        if (v[i] > 0xFF) {
            ESP_LOGW(TAG, "MAC 某一段超出 0xFF: %s", macstr);
            return ESP_ERR_INVALID_ARG;
        }
        s_mac[i] = (uint8_t) v[i];
    }
    s_mac_set = true;
    ESP_LOGI(TAG, "MAC 伪装: %02X:%02X:%02X:%02X:%02X:%02X",
             s_mac[0], s_mac[1], s_mac[2], s_mac[3], s_mac[4], s_mac[5]);
    return ESP_OK;
}


/* 打印当前 lwIP 里的 DNS 服务器（诊断用） */
void wifi_sta_dump_dns(void)
{
    if (s_netif == NULL) {
        ESP_LOGW(TAG, "netif 还没创建");
        return;
    }
    static const char *names[] = { "MAIN", "BACKUP", "FALLBACK" };
    for (int i = 0; i < 3; i++) {
        esp_netif_dns_info_t d;
        memset(&d, 0, sizeof(d));
        if (esp_netif_get_dns_info(s_netif, (esp_netif_dns_type_t) i, &d) == ESP_OK) {
            char b[20] = { 0 };
            esp_ip4addr_ntoa(&d.ip.u_addr.ip4, b, sizeof(b));
            ESP_LOGI(TAG, "DNS %-8s = %s", names[i], b);
        }
    }
}


/* 供主循环调用：重新灌一遍 DNS 服务器 */
void wifi_sta_reapply_dns(void)
{
    apply_dns_only();
}

/* 主任务侧：拿到 IP 后的 DNS 设置由这里补（见 event_handler 里的说明） */
bool wifi_sta_take_dns_dirty(void)
{
    if (!s_dns_dirty) {
        return false;
    }
    s_dns_dirty = false;
    return true;
}
