/*
 * campus_portal —— 实现（零项目依赖，只用 C 标准库）
 */
#include "campus_portal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- 默认内置表 */
/* 由 campus_portal_builtin.c 提供；调用方可用 cp_set_builtin_profiles() 替换 */
extern const cp_profile_t cp_builtin_profiles[];
extern const size_t cp_builtin_count;

/* ------------------------------------------------------------------- 状态 */
#define CP_MAX_OWNED     32
#define CP_MAX_ADAPTERS   8

static const cp_profile_t *s_builtin = cp_builtin_profiles;
static size_t s_builtin_n = 0;            /* 首次使用前由 ensure_init 补齐 */

static cp_profile_t s_owned[CP_MAX_OWNED];
static char        *s_owned_str[CP_MAX_OWNED * 9];  /* 每条 profile 最多 9 个字符串 */
static size_t       s_owned_n = 0;

static char s_current_id[64];

static const cp_adapter_t *s_adapters[CP_MAX_ADAPTERS];
static size_t s_adapter_n = 0;

static cp_http_fn s_http_fn = NULL;
static void      *s_http_user = NULL;

/* custom 参数副本 */
static struct {
    char url[192];
    char method[8];
    char body[512];
    char ok[96];
    char fail[96];
    char probe[192];
} s_custom;
static bool s_custom_inited = false;

/* 可选日志回调（默认静默，保持零依赖） */
typedef void (*cp_log_fn)(const char *msg);
static cp_log_fn s_log = NULL;

void cp_set_log(cp_log_fn fn) { s_log = fn; }

static void cplog(const char *m) { if (s_log) s_log(m); }

/* ------------------------------------------------------------------ 工具 */
static char *cp_strdup(const char *s)
{
    if (s == NULL) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *) malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static void ensure_init(void)
{
    if (s_builtin_n == 0 && s_builtin != NULL) {
        s_builtin_n = cp_builtin_count;
    }
    if (!s_custom_inited) {
        s_custom_inited = true;
        snprintf(s_custom.method, sizeof(s_custom.method), "%s", "POST");
        snprintf(s_custom.body, sizeof(s_custom.body), "%s",
                 "userName={user}&passwd={pwd}&wlanAcIp={acip}&wlanUserIp={userip}");
        snprintf(s_custom.probe, sizeof(s_custom.probe), "%s",
                 "http://connectivitycheck.platform.hicloud.com/generate_204");
    }
}

/* --------------------------------------------------------------- 传输注入 */
void cp_set_http(cp_http_fn fn, void *user)
{
    s_http_fn = fn;
    s_http_user = user;
}

/* ------------------------------------------------------------- 家族/状态名 */
const char *cp_family_name(cp_family_t f)
{
    switch (f) {
        case CP_FAMILY_WLAN:       return "wlan";
        case CP_FAMILY_WLAN_EMBED: return "wlan-embed";
        case CP_FAMILY_EPORTAL:    return "eportal";
        case CP_FAMILY_SRUN:       return "srun";
        case CP_FAMILY_RUIJIE:     return "ruijie";
        case CP_FAMILY_CUSTOM:     return "custom";
        default:                   return "unknown";
    }
}

const char *cp_state_name(cp_state_t s)
{
    switch (s) {
        case CP_STATE_READY:      return "READY";
        case CP_STATE_PARTIAL:    return "PARTIAL";
        case CP_STATE_REGISTERED: return "REGISTERED";
        default:                  return "UNKNOWN";
    }
}

/* ------------------------------------------------------------ profile 表 */
void cp_set_builtin_profiles(const cp_profile_t *table, size_t count)
{
    if (table == NULL || count == 0) {
        s_builtin = cp_builtin_profiles;
        s_builtin_n = cp_builtin_count;
    } else {
        s_builtin = table;
        s_builtin_n = count;
    }
}

size_t cp_profile_count(void)
{
    ensure_init();
    return s_builtin_n + s_owned_n;
}

const cp_profile_t *cp_profile_at(size_t idx)
{
    ensure_init();
    if (idx < s_builtin_n) return &s_builtin[idx];
    idx -= s_builtin_n;
    if (idx < s_owned_n) return &s_owned[idx];
    return NULL;
}

const cp_profile_t *cp_find_profile(const char *id)
{
    ensure_init();
    if (id == NULL || id[0] == '\0') return NULL;   /* 空 ID 视为无效 */
    for (size_t i = 0; i < s_builtin_n; i++) {
        if (s_builtin[i].id && strcmp(s_builtin[i].id, id) == 0) return &s_builtin[i];
    }
    for (size_t i = 0; i < s_owned_n; i++) {
        if (s_owned[i].id && strcmp(s_owned[i].id, id) == 0) return &s_owned[i];
    }
    return NULL;
}

bool cp_register_profile(const cp_profile_t *p)
{
    ensure_init();
    if (p == NULL || p->id == NULL || p->id[0] == '\0') return false;

    /* 已存在则拒绝重复登记，避免歧义 */
    if (cp_find_profile(p->id) != NULL) {
        cplog("profile id 已存在，忽略重复登记");
        return false;
    }
    if (s_owned_n >= CP_MAX_OWNED) {
        cplog("profile 表已满");
        return false;
    }

    cp_profile_t *dst = &s_owned[s_owned_n];
    size_t str_base = s_owned_n * 9;
    char **sp = &s_owned_str[str_base];
    size_t k = 0;

    dst->id         = sp[k++] = cp_strdup(p->id);
    dst->name       = sp[k++] = cp_strdup(p->name);
    dst->school     = sp[k++] = cp_strdup(p->school);
    dst->isp        = sp[k++] = cp_strdup(p->isp);
    dst->note       = sp[k++] = cp_strdup(p->note);
    dst->source_url = sp[k++] = cp_strdup(p->source_url);
    while (k < 9) sp[k++] = NULL;
    dst->family = p->family;
    dst->state  = p->state;
    dst->user   = p->user;

    if (dst->id == NULL) {           /* 至少 id 要拷成功 */
        return false;
    }
    s_owned_n++;
    if (s_current_id[0] == '\0') {
        snprintf(s_current_id, sizeof(s_current_id), "%s", dst->id);
    }
    return true;
}

bool cp_select_profile(const char *id)
{
    const cp_profile_t *p = cp_find_profile(id);
    if (p == NULL) {
        cplog("未知 profile ID");
        return false;
    }
    snprintf(s_current_id, sizeof(s_current_id), "%s", p->id);
    return true;
}

const cp_profile_t *cp_current_profile(void)
{
    ensure_init();
    if (s_current_id[0] != '\0') {
        const cp_profile_t *p = cp_find_profile(s_current_id);
        if (p) return p;
    }
    return cp_profile_at(0);
}

/* ------------------------------------------------------------- 适配器表 */
bool cp_register_adapter(const cp_adapter_t *a)
{
    if (a == NULL || a->family == CP_FAMILY_UNKNOWN) return false;

    for (size_t i = 0; i < s_adapter_n; i++) {
        if (s_adapters[i] && s_adapters[i]->family == a->family) {
            return s_adapters[i]->login != NULL;    /* 幂等 */
        }
    }
    if (s_adapter_n >= CP_MAX_ADAPTERS) {
        cplog("适配器表已满");
        return false;
    }
    s_adapters[s_adapter_n++] = a;
    return a->login != NULL;
}

const cp_adapter_t *cp_find_adapter(cp_family_t f)
{
    for (size_t i = 0; i < s_adapter_n; i++) {
        if (s_adapters[i] && s_adapters[i]->family == f) return s_adapters[i];
    }
    return NULL;
}

size_t cp_adapter_count(void) { return s_adapter_n; }

const cp_adapter_t *cp_adapter_at(size_t idx)
{
    return idx < s_adapter_n ? s_adapters[idx] : NULL;
}

/* --------------------------------------------------------- custom 参数 */
void cp_set_custom(const cp_custom_cfg_t *cfg)
{
    ensure_init();
    if (cfg == NULL) return;
    snprintf(s_custom.url, sizeof(s_custom.url), "%s", cfg->url ? cfg->url : "");
    snprintf(s_custom.method, sizeof(s_custom.method), "%s",
             (cfg->method && cfg->method[0]) ? cfg->method : "POST");
    snprintf(s_custom.body, sizeof(s_custom.body), "%s", cfg->body ? cfg->body : "");
    snprintf(s_custom.ok, sizeof(s_custom.ok), "%s", cfg->ok ? cfg->ok : "");
    snprintf(s_custom.fail, sizeof(s_custom.fail), "%s", cfg->fail ? cfg->fail : "");
    snprintf(s_custom.probe, sizeof(s_custom.probe), "%s",
             (cfg->probe_url && cfg->probe_url[0]) ? cfg->probe_url
             : "http://connectivitycheck.platform.hicloud.com/generate_204");
}

/* ------------------------------------------------------- custom 实现细节 */
/* form-urlencode：保留 unreserved，其余 %XX（中文/&/=/+ 都能安全进 body） */
static void url_encode_into(const char *s, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    if (s == NULL) { if (cap) out[0] = '\0'; return; }
    for (const unsigned char *p = (const unsigned char *) s; *p; p++) {
        unsigned char c = *p;
        bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                    c == '.' || c == '~';
        if (keep) {
            if (o + 1 >= cap) break;
            out[o++] = (char) c;
        } else {
            if (o + 3 >= cap) break;
            out[o++] = '%'; out[o++] = hex[c >> 4]; out[o++] = hex[c & 15];
        }
    }
    out[o] = '\0';
}

static bool tpl_expand(const char *tpl, const char *user, const char *pwd,
                       const cp_ctx_t *ctx, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; tpl[i] != '\0'; ) {
        const char *rep = NULL; size_t skip = 0;
        if      (strncmp(tpl + i, "{user}", 6) == 0)   { rep = user ? user : ""; skip = 6; }
        else if (strncmp(tpl + i, "{pwd}", 5) == 0)    { rep = pwd ? pwd : "";   skip = 5; }
        else if (ctx && strncmp(tpl + i, "{userip}", 8) == 0) { rep = ctx->user_ip ? ctx->user_ip : ""; skip = 8; }
        else if (ctx && strncmp(tpl + i, "{acip}", 6) == 0)   { rep = ctx->ac_ip ? ctx->ac_ip : "";   skip = 6; }
        else if (ctx && strncmp(tpl + i, "{ssid}", 6) == 0)   { rep = ctx->ssid ? ctx->ssid : "";     skip = 6; }

        if (rep == NULL) {
            if (o + 1 >= cap) return false;
            out[o++] = tpl[i++];
        } else {
            size_t n = strlen(rep);
            if (o + n >= cap) return false;
            memcpy(out + o, rep, n);
            o += n; i += skip;
        }
    }
    out[o] = '\0';
    return true;
}

static cp_login_t custom_login(const cp_profile_t *p, const cp_ctx_t *ctx,
                               char *msg, size_t msg_len)
{
    (void) p;
    ensure_init();

    if (s_http_fn == NULL) {
        if (msg && msg_len) snprintf(msg, msg_len, "未注入 HTTP 回调（先 cp_set_http）");
        return CP_LOGIN_NETERR;
    }
    if (s_custom.url[0] == '\0') {
        if (msg && msg_len) snprintf(msg, msg_len, "custom 未配置 URL");
        return CP_LOGIN_NETERR;
    }

    char enc_user[256], enc_pwd[256];
    url_encode_into(ctx ? ctx->user : "", enc_user, sizeof(enc_user));
    url_encode_into(ctx ? ctx->password : "", enc_pwd, sizeof(enc_pwd));

    char *form = (char *) malloc(2048);
    char *full = (char *) malloc(2304);
    char *resp = (char *) malloc(4096);
    if (!form || !full || !resp) { free(form); free(full); free(resp);
        if (msg && msg_len) snprintf(msg, msg_len, "内存不足");
        return CP_LOGIN_NETERR; }

    cp_login_t ret = CP_LOGIN_NETERR;
    resp[0] = '\0';

    if (!tpl_expand(s_custom.body, enc_user, enc_pwd, ctx, form, 2048)) {
        if (msg && msg_len) snprintf(msg, msg_len, "custom body 模板过长");
        goto out;
    }

    bool is_get = (s_custom.method[0] == 'G' || s_custom.method[0] == 'g');
    if (is_get) {
        snprintf(full, 2304, "%s%s%s", s_custom.url,
                 strchr(s_custom.url, '?') ? "&" : "?", form);
    } else {
        snprintf(full, 2304, "%s", s_custom.url);
    }

    size_t rlen = 0;
    int status = s_http_fn(s_http_user, full, is_get ? "GET" : "POST",
                           is_get ? NULL : form, is_get ? 0 : strlen(form),
                           resp, 4096, &rlen);
    if (status <= 0) {
        if (msg && msg_len) snprintf(msg, msg_len, "custom 请求失败（%d）", status);
        goto out;
    }

    /* 判定顺序：fail 先于 ok（避免"失败文案里含成功词"误判） */
    if (s_custom.fail[0] && strstr(resp, s_custom.fail) != NULL) {
        if (msg && msg_len) snprintf(msg, msg_len, "custom 命中失败关键字");
        ret = CP_LOGIN_FAILED; goto out;
    }
    if (s_custom.ok[0] && strstr(resp, s_custom.ok) != NULL) {
        if (msg && msg_len) snprintf(msg, msg_len, "custom 命中成功关键字");
        ret = CP_LOGIN_OK; goto out;
    }

    /* 都没命中：用 204 探针确认真实放行，不猜 */
    char probe_body[8];
    int chk = s_http_fn(s_http_user, s_custom.probe, "GET", NULL, 0,
                        probe_body, sizeof(probe_body), NULL);
    if (chk == 204) {
        if (msg && msg_len) snprintf(msg, msg_len, "custom 204 已放行");
        ret = CP_LOGIN_OK;
    } else {
        if (msg && msg_len) snprintf(msg, msg_len, "custom 未放行（HTTP %d）", chk);
        ret = CP_LOGIN_FAILED;
    }

out:
    free(form); free(full); free(resp);
    return ret;
}

static const cp_adapter_t s_custom_adapter = {
    .family = CP_FAMILY_CUSTOM,
    .name   = "custom",
    .login  = custom_login,
};

/* ------------------------------------------------------------------ 执行 */
cp_login_t cp_login(const cp_ctx_t *ctx, char *msg, size_t msg_len)
{
    ensure_init();

    /* 内置 custom 适配器按需注册一次（幂等） */
    if (cp_find_adapter(CP_FAMILY_CUSTOM) == NULL) {
        cp_register_adapter(&s_custom_adapter);
    }

    const cp_profile_t *p = cp_current_profile();
    if (p == NULL) {
        if (msg && msg_len) snprintf(msg, msg_len, "没有可用 profile");
        return CP_LOGIN_NETERR;
    }
    if (p->state != CP_STATE_READY) {
        if (msg && msg_len) {
            snprintf(msg, msg_len, "profile %s 未就绪（%s）",
                     p->id ? p->id : "?", p->note ? p->note : "-");
        }
        return CP_LOGIN_NOT_READY;
    }

    const cp_adapter_t *ad = cp_find_adapter(p->family);
    if (ad == NULL || ad->login == NULL) {
        if (msg && msg_len) {
            snprintf(msg, msg_len, "家族 %s 无适配器（profile %s）",
                     cp_family_name(p->family), p->id ? p->id : "?");
        }
        return CP_LOGIN_NOT_READY;
    }
    return ad->login(p, ctx, msg, msg_len);
}
