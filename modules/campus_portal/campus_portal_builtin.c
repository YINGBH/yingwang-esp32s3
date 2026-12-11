/*
 * campus_portal 内置 profile 表（默认值，可被 cp_set_builtin_profiles 替换）
 *
 * 注意 state 的语义是「本模块内是否有可用适配器」：
 *   - custom 由本模块自带通用适配器 -> READY
 *   - wlan 等家族的具体协议（含验证码）不在本模块内，需要调用方注册 adapter，
 *     因此这里标 PARTIAL / REGISTERED，绝不假装能直接用。
 * 调用方注册了对应 adapter 后，可 cp_register_profile() 追加一条 READY 的同名覆盖，
 * 或直接用 cp_set_builtin_profiles() 换成自己的表。
 */
#include "campus_portal.h"

const cp_profile_t cp_builtin_profiles[] = {
    {
        .id = "tyut_unicom",
        .name = "太原理工大学 · 联通",
        .school = "太原理工大学",
        .isp = "中国联通",
        .family = CP_FAMILY_WLAN,
        .state = CP_STATE_PARTIAL,
        .note = "RSA-512 + 双重 Base64 + 62x25/4 位/0-8 验证码；"
                "需调用方注册 CP_FAMILY_WLAN 适配器（本项目见 components/portal）",
        .source_url = "https://github.com/YINGBH/yingwang-esp32s3",
    },
    {
        .id = "cmcc_ccut",
        .name = "长春工业大学 · 移动 CMCC",
        .school = "长春工业大学",
        .isp = "中国移动",
        .family = CP_FAMILY_WLAN_EMBED,
        .state = CP_STATE_REGISTERED,
        .note = "indexs.wlan 框架页 + portal.wlan iframe + 二次确认 POST；无验证码",
        .source_url = "https://github.com/Sorkai/CMCC-Campus-Login",
    },
    {
        .id = "scut_eportal",
        .name = "华南理工大学 · ePortal",
        .school = "华南理工大学",
        .isp = "校园网",
        .family = CP_FAMILY_EPORTAL,
        .state = CP_STATE_REGISTERED,
        .note = "JSONP c=Portal&a=login；user_account 需加 ',0,' 前缀",
        .source_url = "https://github.com/sxdl/wifi-auto-login",
    },
    {
        .id = "cup_srun",
        .name = "中国石油大学(北京) · 深澜",
        .school = "中国石油大学(北京)",
        .isp = "校园网",
        .family = CP_FAMILY_SRUN,
        .state = CP_STATE_REGISTERED,
        .note = "深澜 challenge/login；xencode + MD5；ac_id 按学校配置",
        .source_url = "https://github.com/125pq/srun-CUP-esp32",
    },
    {
        .id = "ruijie_generic",
        .name = "锐捷 Web 认证（通用占位）",
        .school = "通用",
        .isp = "校园网",
        .family = CP_FAMILY_RUIJIE,
        .state = CP_STATE_REGISTERED,
        .note = "字段未公开固化，需现场抓包；已知字段时可直接用 custom",
        .source_url = "https://github.com/Gloridust/RuijieWIFI-AutoLogin",
    },
    {
        .id = "custom",
        .name = "自定义学校（任意门户）",
        .school = "任意",
        .isp = "任意",
        .family = CP_FAMILY_CUSTOM,
        .state = CP_STATE_READY,
        .note = "填 custom url + 字段模板即可接入任意门户；明文表单；"
                "占位符 {user} {pwd} {userip} {acip} {ssid}",
        .source_url = NULL,
    },
};

const size_t cp_builtin_count = sizeof(cp_builtin_profiles) / sizeof(cp_builtin_profiles[0]);
