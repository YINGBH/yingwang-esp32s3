/*
 * 多学校 profile 注册表实现（见 portal_profiles.h）
 *
 * 注意：这里只登记"公开资料里能确认的协议骨架"。状态不是 READY 的 profile
 * 会被 portal_login() 明确拒绝，不会假装登录成功，也不会误用 TYUT 的字段。
 */
#include "portal_profiles.h"

#include <string.h>
#include <stdio.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "portal_profile";

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static const portal_profile_t *s_current = NULL;

static const portal_profile_t s_profiles[] = {
    {
        .id = "tyut_unicom",
        .name = "太原理工大学 · 联通",
        .school = "太原理工大学",
        .isp = "中国联通",
        .family = PORTAL_FAMILY_WLAN,
        .crypto = PORTAL_CRYPT_RSA512_B64X2,
        .state = PORTAL_ADAPTER_READY,
        .probe_url = "http://connectivitycheck.platform.hicloud.com/generate_204",
        .index_path = "/index.wlan",
        .captcha_path = "/generateVerifyCode.wlan",
        .login_path = "/portalLogin.wlan",
        .force_path = "/portalForceLogin.wlan",
        .logout_path = "/portalLogout.wlan",
        .redirect_path = "/portalLoginRedirect.wlan",
        .captcha_required = true,
        .captcha_digits = 4,
        .captcha_width = 62,
        .captcha_height = 25,
        .captcha_chars = "012345678",
        .note = "真机跑通；RSA-512 + 双重 Base64；板载 CNN 62x25 / 4 位 / 0-8",
        .source_url = "https://github.com/YINGBH/yingwang-esp32s3",
    },
    {
        .id = "cmcc_ccut",
        .name = "长春工业大学 · 移动 CMCC",
        .school = "长春工业大学",
        .isp = "中国移动",
        .family = PORTAL_FAMILY_WLAN_EMBED,
        .crypto = PORTAL_CRYPT_NONE,
        .state = PORTAL_ADAPTER_REGISTERED,
        .probe_url = "http://connectivitycheck.platform.hicloud.com/generate_204",
        .index_path = "/indexs.wlan",
        .captcha_path = NULL,
        .login_path = "/portalLogin.wlan",
        .force_path = NULL,
        .logout_path = NULL,
        .redirect_path = "/portalLoginRedirect.wlan",
        .captcha_required = false,
        .note = "需实现 indexs.wlan 框架页解析、portal.wlan iframe、二次确认 POST；无验证码",
        .source_url = "https://github.com/Sorkai/CMCC-Campus-Login",
    },
    {
        .id = "scut_eportal",
        .name = "华南理工大学 · ePortal",
        .school = "华南理工大学",
        .isp = "校园网",
        .family = PORTAL_FAMILY_EPORTAL,
        .crypto = PORTAL_CRYPT_NONE,
        .state = PORTAL_ADAPTER_REGISTERED,
        .probe_url = "http://connectivitycheck.platform.hicloud.com/generate_204",
        .index_path = "/",
        .captcha_path = NULL,
        .login_path = "/eportal/",
        .force_path = NULL,
        .logout_path = NULL,
        .redirect_path = NULL,
        .captcha_required = false,
        .note = "JSONP 登录 c=Portal&a=login；user_account 需加 ',0,' 前缀；无验证码",
        .source_url = "https://github.com/sxdl/wifi-auto-login",
    },
    {
        .id = "cup_srun",
        .name = "中国石油大学(北京) · 深澜",
        .school = "中国石油大学(北京)",
        .isp = "校园网",
        .family = PORTAL_FAMILY_SRUN,
        .crypto = PORTAL_CRYPT_XENCODE,
        .state = PORTAL_ADAPTER_REGISTERED,
        .probe_url = "http://connectivitycheck.platform.hicloud.com/generate_204",
        .index_path = NULL,
        .captcha_path = NULL,
        .login_path = NULL,
        .force_path = NULL,
        .logout_path = NULL,
        .redirect_path = NULL,
        .captcha_required = false,
        .note = "深澜 challenge/login；需实现 xencode + MD5；ac_id 按学校配置",
        .source_url = "https://github.com/125pq/srun-CUP-esp32",
    },
    {
        .id = "ruijie_generic",
        .name = "锐捷 Web 认证（通用占位）",
        .school = "通用",
        .isp = "校园网",
        .family = PORTAL_FAMILY_RUIJIE,
        .crypto = PORTAL_CRYPT_MD5,
        .state = PORTAL_ADAPTER_REGISTERED,
        .probe_url = "http://connectivitycheck.platform.hicloud.com/generate_204",
        .index_path = NULL,
        .captcha_path = NULL,
        .login_path = NULL,
        .force_path = NULL,
        .logout_path = NULL,
        .redirect_path = NULL,
        .captcha_required = false,
        .note = "公开项目称理论上支持所有锐捷系统；字段未公开固化，需现场抓包确认。"
                "已知字段时可用 custom profile 直接接入",
        .source_url = "https://github.com/Gloridust/RuijieWIFI-AutoLogin",
    },
    {
        .id = "custom",
        .name = "自定义学校（任意门户）",
        .school = "任意",
        .isp = "任意",
        .family = PORTAL_FAMILY_CUSTOM,
        .crypto = PORTAL_CRYPT_NONE,
        .state = PORTAL_ADAPTER_READY,
        .probe_url = "http://connectivitycheck.platform.hicloud.com/generate_204",
        .index_path = NULL,
        .captcha_path = NULL,
        .login_path = NULL,
        .force_path = NULL,
        .logout_path = NULL,
        .redirect_path = NULL,
        .captcha_required = false,
        .note = "填 custom_url + custom_body 模板即可接入任意门户；明文提交，"
                "只适合校园内网/HTTP 门户；占位符 {user} {pwd} {userip} {acip} {ssid}",
        .source_url = "见 docs/多学校框架.md 的「自定义学校」一节",
    },
};

static const portal_profile_t *find_locked(const char *id)
{
    if (id == NULL || id[0] == '\0') {
        /* 空 ID 不是"默认"，是无效输入：让 select/do_set/网页统一报错，
           而不是静默落回默认 profile */
        return NULL;
    }
    for (size_t i = 0; i < sizeof(s_profiles) / sizeof(s_profiles[0]); i++) {
        if (strcmp(s_profiles[i].id, id) == 0) {
            return &s_profiles[i];
        }
    }
    return NULL;
}

/* ---------------- 家族适配器注册表（公用框架） ---------------- */
#define PORTAL_MAX_ADAPTERS 8
static const portal_family_adapter_t *s_adapters[PORTAL_MAX_ADAPTERS];
static size_t s_adapter_count = 0;

bool portal_family_register(const portal_family_adapter_t *ad)
{
    if (ad == NULL || ad->family == PORTAL_FAMILY_UNKNOWN) {
        return false;
    }

    bool inserted = false;
    bool duplicate = false;

    portENTER_CRITICAL(&s_mux);
    for (size_t i = 0; i < s_adapter_count; i++) {
        if (s_adapters[i] != NULL && s_adapters[i]->family == ad->family) {
            duplicate = true;
            break;
        }
    }
    if (!duplicate) {
        if (s_adapter_count < PORTAL_MAX_ADAPTERS) {
            s_adapters[s_adapter_count++] = ad;
            inserted = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);

    if (duplicate) {
        return ad->login != NULL;      /* 幂等：重复注册直接忽略 */
    }
    if (!inserted) {
        ESP_LOGE(TAG, "适配器表已满（最多 %d 个），丢弃 %s",
                 PORTAL_MAX_ADAPTERS, portal_profile_family_name(ad->family));
        return false;
    }

    ESP_LOGI(TAG, "注册家族适配器：%s（login=%s）",
             portal_profile_family_name(ad->family),
             ad->login != NULL ? "已实现" : "未实现");
    return ad->login != NULL;
}

const portal_family_adapter_t *portal_family_lookup(portal_family_t f)
{
    const portal_family_adapter_t *found = NULL;
    portENTER_CRITICAL(&s_mux);
    for (size_t i = 0; i < s_adapter_count; i++) {
        if (s_adapters[i] != NULL && s_adapters[i]->family == f) {
            found = s_adapters[i];
            break;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return found;
}

size_t portal_family_adapter_count(void)
{
    portENTER_CRITICAL(&s_mux);
    size_t n = s_adapter_count;
    portEXIT_CRITICAL(&s_mux);
    return n;
}

const portal_family_adapter_t *portal_family_adapter_at(size_t idx)
{
    const portal_family_adapter_t *ad = NULL;
    portENTER_CRITICAL(&s_mux);
    if (idx < s_adapter_count) {
        ad = s_adapters[idx];
    }
    portEXIT_CRITICAL(&s_mux);
    return ad;
}

const portal_profile_t *portal_profile_find(const char *id)
{
    return find_locked(id);           /* 注册表只读，无需加锁 */
}

const portal_profile_t *portal_profile_current(void)
{
    portENTER_CRITICAL(&s_mux);
    const portal_profile_t *p = s_current;
    portEXIT_CRITICAL(&s_mux);
    return p != NULL ? p : &s_profiles[0];
}

bool portal_profile_select(const char *id)
{
    const portal_profile_t *p = find_locked(id);
    if (p == NULL) {
        ESP_LOGW(TAG, "未知 profile: %s；可用 ID：", id != NULL ? id : "(null)");
        for (size_t i = 0; i < portal_profile_count(); i++) {
            ESP_LOGW(TAG, "  %s  [%s]", s_profiles[i].id,
                     portal_profile_state_name(s_profiles[i].state));
        }
        return false;
    }

    portENTER_CRITICAL(&s_mux);
    s_current = p;
    portEXIT_CRITICAL(&s_mux);

    ESP_LOGI(TAG, "已选 profile: %s（%s / %s，适配器=%s）",
             p->id, p->school, p->isp, portal_profile_state_name(p->state));
    if (p->state != PORTAL_ADAPTER_READY) {
        ESP_LOGW(TAG, "该 profile 尚未实现完整适配器：%s", p->note);
    }
    return true;
}

size_t portal_profile_count(void)
{
    return sizeof(s_profiles) / sizeof(s_profiles[0]);
}

const portal_profile_t *portal_profile_at(size_t idx)
{
    if (idx >= portal_profile_count()) {
        return NULL;
    }
    return &s_profiles[idx];
}

bool portal_profile_ready(const portal_profile_t *p)
{
    return p != NULL && p->state == PORTAL_ADAPTER_READY;
}

const char *portal_profile_family_name(portal_family_t f)
{
    switch (f) {
        case PORTAL_FAMILY_WLAN:      return "wlan";
        case PORTAL_FAMILY_WLAN_EMBED: return "wlan-embed";
        case PORTAL_FAMILY_EPORTAL:   return "eportal";
        case PORTAL_FAMILY_SRUN:      return "srun";
        case PORTAL_FAMILY_RUIJIE:    return "ruijie";
        default:                      return "unknown";
    }
}

const char *portal_profile_state_name(portal_adapter_state_t s)
{
    switch (s) {
        case PORTAL_ADAPTER_READY:     return "READY";
        case PORTAL_ADAPTER_PARTIAL:   return "PARTIAL";
        case PORTAL_ADAPTER_REGISTERED: return "REGISTERED";
        default:                       return "UNKNOWN";
    }
}
