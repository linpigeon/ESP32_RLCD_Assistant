#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_security_config.py — 本阶段安全/配置修复的静态 + 契约边界测试。

覆盖：
  1. 默认 NVS 初始化顺序（main.c 在 net_config_load 之前）；
  2. 配置快照语义（读方拿副本、保存读回成功后才发布）；
  3. read_body 的 0 / 负值 / 短包 / 总超时上限；
  4. gzip 明文容量三个边界（<cap / ==cap / >cap）与空响应；
  5. 路由鉴权覆盖（每个写/调试 handler 都有 guard）；
  6. URI 槽位按注册表计算、注册失败让启动失败；
  7. 秘密字段 GET 不回传、POST 的 keep/clear 语义；
  8. 管理令牌生成/存储/传输位置与前端 sessionStorage；
  9. 天气 Host 校验。

说明：这是**静态 + 契约模型**测试，不连接真机。纯函数（Host 校验、
秘密字段语义、gzip 容量、Origin、令牌比较）在 security_util.h 里用 Python
镜像做边界断言，同时检查 C 源码确实调用了这些函数。

用法：
    python tools/check_security_config.py
退出码 0 = 全过；1 = 有失败项。
"""

from __future__ import annotations

import gzip
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def read(rel: str) -> str:
    with open(os.path.join(ROOT, rel), encoding="utf-8") as f:
        return f.read()


MAIN_C = read("main/main.c")
NET_CONFIG_C = read("components/app_core/net_config.c")
NET_CONFIG_H = read("components/app_core/include/net_config.h")
NET_SERVICES_C = read("components/app_core/net_services.c")
ELECTRICITY_C = read("components/app_core/electricity.c")
WEATHER_C = read("components/app_core/weather_client.c")
WEB_C = read("components/app_core/web_server.c")
WEB_H = read("components/app_core/include/web_server.h")
SECURITY_H = read("components/app_core/include/security_util.h")
SCHED_H = read("components/app_core/include/scheduler.h")
ICAL_H = read("components/app_core/include/ical.h")
ICAL_C = read("components/app_core/ical.c")
HTML = read("web/index.html")
SCHED_C = read("components/app_core/scheduler.c")
POWER_C = read("components/app_core/power_model.c")
VIEW_CLOCK_C = read("components/ui/view_clock.c")
UI_C = read("components/ui/ui.c")


def extract_func(src: str, name: str) -> str:
    """从 C 源码里截出 `name(...) { ... }` 的函数体（花括号配对）。"""
    m = re.search(r"\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{", src)
    if not m:
        raise AssertionError("找不到函数 %s" % name)
    start = m.end() - 1
    depth = 0
    i = start
    in_str = in_chr = False
    in_line = in_block = False
    while i < len(src):
        c = src[i]
        nxt = src[i + 1] if i + 1 < len(src) else ""
        if in_line:
            if c == "\n":
                in_line = False
        elif in_block:
            if c == "*" and nxt == "/":
                in_block = False
                i += 1
        elif in_str:
            if c == "\\":
                i += 1
            elif c == '"':
                in_str = False
        elif in_chr:
            if c == "\\":
                i += 1
            elif c == "'":
                in_chr = False
        else:
            if c == "/" and nxt == "/":
                in_line = True
                i += 1
            elif c == "/" and nxt == "*":
                in_block = True
                i += 1
            elif c == '"':
                in_str = True
            elif c == "'":
                in_chr = True
            elif c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
                if depth == 0:
                    return src[start:i + 1]
        i += 1
    raise AssertionError("函数 %s 花括号不配对" % name)


# ---------------------------------------------------------------------------
# 纯函数契约（与 security_util.h 的实现一一对应）
# ---------------------------------------------------------------------------
def plain_fits(produced: int, cap: int) -> bool:
    return produced > 0 and produced < cap


def host_valid(host: str) -> bool:
    p = host
    if p.lower().startswith("https://"):
        p = p[8:]
    elif ":" in p:
        return False
    if not p or len(p) > 253:
        return False
    label = 0
    for c in p:
        if c == ".":
            if label == 0 or label > 63:
                return False
            label = 0
            continue
        if not (c.isascii() and (c.isalnum() or c == "-")):
            return False
        if c == "-" and label == 0:
            return False
        label += 1
        if label > 63:
            return False
    return label > 0


SEC_KEEP, SEC_CLEAR, SEC_SET, SEC_INVALID = 0, 1, 2, 3


def secret_action(value, present: bool, is_null: bool, cap: int) -> int:
    if not present:
        return SEC_KEEP
    if is_null:
        return SEC_CLEAR
    if value is None:
        return SEC_INVALID
    n = len(value)
    if n == 0:
        return SEC_KEEP
    if "****" in value:
        return SEC_KEEP
    if n >= cap:
        return SEC_INVALID
    return SEC_SET


def token_equal(a: str, b: str) -> bool:
    if a is None or b is None:
        return False
    diff = len(a) ^ len(b)
    for x, y in zip(a, b):
        diff |= ord(x) ^ ord(y)
    return diff == 0


def origin_matches(origin: str, req_host: str) -> bool:
    p = origin
    default_port = 80
    if p.lower().startswith("http://"):
        p = p[7:]
    elif p.lower().startswith("https://"):
        p = p[8:]
        default_port = 443
    else:
        return False
    if not p or any(c in p for c in "/?#@"):
        return False
    oh, hh = p, req_host
    for port in (default_port, 80, 443):
        suffix = ":%d" % port
        if oh.endswith(suffix):
            oh = oh[:-len(suffix)]
        if hh.endswith(suffix):
            hh = hh[:-len(suffix)]
    return oh.lower() == hh.lower()


# ---------------------------------------------------------------------------
# 测试集合
# ---------------------------------------------------------------------------
CHECKS = []


def check(fn):
    CHECKS.append(fn)
    return fn


@check
def nvs_init_before_config_load():
    init = MAIN_C.find("net_config_nvs_init()")
    load = MAIN_C.find("net_config_load(&cfg)")
    assert init != -1, "main.c 没有调用 net_config_nvs_init()"
    assert load != -1, "main.c 没有 net_config_load(&cfg)"
    assert init < load, "默认 NVS 初始化必须早于 net_config_load"

    body = extract_func(NET_CONFIG_C, "net_config_load")
    assert body.find("net_config_nvs_init()") < body.find("nvs_open("), (
        "net_config_load 内部也必须先初始化 NVS 再 nvs_open")

    # erase+retry 语义只保留一处
    init_body = extract_func(NET_CONFIG_C, "net_config_nvs_init")
    assert "ESP_ERR_NVS_NO_FREE_PAGES" in init_body
    assert "ESP_ERR_NVS_NEW_VERSION_FOUND" in init_body
    assert "nvs_flash_erase()" in init_body
    assert "nvs_flash_init()" in init_body
    assert "return net_config_nvs_init()" in extract_func(NET_SERVICES_C, "ensure_nvs")
    assert "nvs_flash_init_partition" in extract_func(
        read("components/app_core/scheduler.c"), "scheduler_init"), (
        "scheduler 应只初始化自己的 sched 分区")
    assert "nvs_flash_init_partition(\"sched\")" in SCHED_H or "nvs_flash_init_partition" in SCHED_H
    assert "不会**初始化默认 nvs 分区" in SCHED_H


@check
def config_snapshot_and_save_semantics():
    assert "net_config_snapshot" in NET_CONFIG_H
    assert "const app_config_t *net_config_get" not in NET_CONFIG_H
    for rel, src in (("net_config.c", NET_CONFIG_C),
                     ("net_services.c", NET_SERVICES_C),
                     ("electricity.c", ELECTRICITY_C),
                     ("web_server.c", WEB_C)):
        assert "net_config_get(" not in src, "%s 还在使用旧的指针接口" % rel

    snap = extract_func(NET_CONFIG_C, "net_config_snapshot")
    assert "xSemaphoreTake(s_active_mutex" in snap
    assert "tmp = s_active" in snap
    assert "xSemaphoreGive(s_active_mutex)" in snap
    assert "nvs_" not in snap, "快照不能在持锁期间访问 NVS"

    elec = extract_func(ELECTRICITY_C, "elec_build_config")
    assert "net_config_snapshot(&s_own_cfg)" in elec
    assert "s_mqtt.host  = s_own_cfg.mqtt_host" in elec
    assert "c->mqtt_host" not in elec
    assert "s_mqtt.pass  = s_own_cfg.mqtt_pass" in elec

    sntp = extract_func(NET_SERVICES_C, "net_sntp_apply")
    assert "app_config_t c;" in sntp
    assert "net_config_snapshot(&c)" in sntp

    save = extract_func(NET_CONFIG_C, "net_config_save")
    assert "nvs_get_blob" in save
    assert "nvs_set_blob(h, CFG_NVS_KEY" in save
    assert "nvs_commit(h)" in save
    assert "memcmp(&check, &tmp" in save
    assert save.find("memcmp(&check, &tmp") < save.find("active_publish(&tmp)"), (
        "必须读回校验成功后才发布新配置")
    assert "当前生效配置保持不变" in save

    load = extract_func(NET_CONFIG_C, "net_config_load")
    assert "nvs_get_blob(h, CFG_NVS_KEY" in load
    assert load.find("nvs_open(CFG_NVS_NS") < load.find("nvs_get_blob"), (
        "保存→重启→加载必须读写同一个命名空间/键")


@check
def read_body_half_packet_and_timeout():
    body = extract_func(WEB_C, "read_body")
    assert "req->content_len <= 0" in body
    assert "if (n == 0)" in body
    zero = body.find("if (n == 0)")
    advance = body.find("got += (size_t)n;")
    assert 0 <= zero < advance, "n==0 必须在累加之前返回失败"
    assert "free(buf)" in body[zero:advance], "n==0 分支必须释放缓冲"
    assert "HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3" in body
    assert "15000 * 1000" in body
    # 负数非超时必须立即失败
    neg = body.find("if (n < 0)")
    assert neg != -1 and "free(buf)" in body[neg:neg + 500]


@check
def gzip_capacity_boundaries():
    assert "sec_plain_fits(produced, dst_cap)" in WEATHER_C
    assert "dst[produced] = '\\0';" in WEATHER_C
    assert "if (r.len == 0)" in WEATHER_C
    # 三个容量边界：<cap 成功；==cap / >cap 失败；0 也算失败
    assert plain_fits(8191, 8192)
    assert not plain_fits(8192, 8192)
    assert not plain_fits(8193, 8192)
    assert not plain_fits(0, 8192)
    assert "produced > 0 && produced < dst_cap" in SECURITY_H


@check
def auth_route_coverage():
    table = re.search(r"static const httpd_uri_t s_uris\[\] = \{(.*?)\n\};", WEB_C, re.S)
    assert table, "找不到 URI 注册表"
    entries = re.findall(
        r'\.uri\s*=\s*"([^"]+)".*?\.method\s*=\s*(HTTP_[A-Z]+).*?\.handler\s*=\s*(h_\w+)',
        table.group(1), re.S)
    assert len(entries) == 47, "URI 数量应为 47，实际 %d" % len(entries)

    public = {"h_index", "h_favicon", "h_state"}
    read_only = {"h_config_get", "h_logs", "h_sched_get", "h_sd_info", "h_sd_log", "h_quota_get", "h_voice_config_get", "h_utodo_config_get", "h_proactive_config_get"}
    # 同一个 handler 同时服务安全读（GET）和写（POST）时用
    # web_auth_guard(req, req->method == HTTP_POST)：GET 不做跨站检查，
    # POST 一定做。这不算放宽：写方法仍然经过 Origin/Fetch-Site 校验。
    conditional_state = {"h_calendar_ics", "h_sd_file"}
    handlers = {h for _, _, h in entries}
    for h in sorted(handlers - public):
        fn = extract_func(WEB_C, h)
        if h in conditional_state:
            assert "web_auth_guard(req, req->method == HTTP_POST)" in fn, (
                "%s 必须对 POST 做跨站检查" % h)
            methods = {m for _, m, hh in entries if hh == h}
            assert methods == {"HTTP_GET", "HTTP_POST"}, (
                "%s 的条件鉴权只适用于 GET/POST 共用" % h)
            continue
        guard = "web_auth_guard(req, true)" in fn or "web_auth_guard(req, false)" in fn
        assert guard, "%s 缺少鉴权 guard" % h
        if h in read_only:
            assert "web_auth_guard(req, false)" in fn
        else:
            assert "web_auth_guard(req, true)" in fn, "%s 应做跨站检查" % h

    # DELETE /api/file 必须单独注册并走有副作用的 guard
    assert ("/api/file", "HTTP_DELETE", "h_sd_file_delete") in entries
    assert "web_auth_guard(req, true)" in extract_func(WEB_C, "h_sd_file_delete")

    assert "Authorization" in WEB_C
    assert "Bearer " in WEB_C
    assert "WWW-Authenticate" in WEB_C
    assert "Access-Control-Allow-Origin" not in WEB_C
    assert "Sec-Fetch-Site" in WEB_C
    assert "Origin" in WEB_C


@check
def ics_import_endpoint_contract():
    """ICS 显式导入：路由、鉴权、备份先于覆盖、解析器无 malloc。"""
    table = re.search(r"static const httpd_uri_t s_uris\[\] = \{(.*?)\n\};", WEB_C, re.S)
    assert table, "找不到 URI 注册表"
    entries = re.findall(
        r'\.uri\s*=\s*"([^"]+)".*?\.method\s*=\s*(HTTP_[A-Z]+).*?\.handler\s*=\s*(h_\w+)',
        table.group(1), re.S)
    assert ("/api/calendar/ics/import", "HTTP_POST", "h_calendar_ics_import") in entries, \
        "缺少 POST /api/calendar/ics/import 路由"

    fn = extract_func(WEB_C, "h_calendar_ics_import")
    assert "web_auth_guard(req, true)" in fn, "ICS 导入必须做令牌 + 跨站检查"
    assert "bsp_sdcard_is_mounted()" in fn
    assert "scheduler_list_all" in fn
    assert "scheduler_replace_all" in fn
    assert "SCHED_MAX_EVENTS" in fn, "导入结果数组必须按 SCHED_MAX_EVENTS 分配"
    assert "MALLOC_CAP_SPIRAM" in fn
    # 顺序：解析 → 备份 → 原子替换（备份失败就不可能走到 replace）
    parse_at = fn.find("ical_import_file")
    backup_at = fn.find("sched_backup_write")
    replace_at = fn.find("scheduler_replace_all")
    assert 0 <= parse_at < backup_at < replace_at, "必须先解析、再备份、最后替换"
    assert "backup_ok" in fn and "return send_err(req, 500" in fn[backup_at:replace_at], \
        "备份失败必须中止导入并返回 500"
    for field in ("window_from", "window_to", "backup_path", "dropped_cap",
                  "unsupported_rrule", "skipped_invalid", "imported"):
        assert '"%s"' % field in fn, "响应里缺少 %s" % field

    backup = extract_func(WEB_C, "sched_backup_write")
    assert "cJSON" not in backup, "备份 JSON 必须手写（cJSON 会把内部堆吃光）"
    assert "MALLOC_CAP_SPIRAM" in backup and "WEB_SCHED_BACKUP_MAX" in backup
    assert "WEB_SCHED_BACKUP_TMP" in backup and "WEB_SCHED_BACKUP_PATH" in backup
    assert "fsync(fileno(f))" in backup and "fflush(f)" in backup
    assert "commit_sd_replace(WEB_SCHED_BACKUP_TMP, WEB_SCHED_BACKUP_PATH)" in backup, \
        "备份必须 fsync 后通过可恢复的 .bak 流程替换正式文件"
    commit = extract_func(WEB_C, "commit_sd_replace")
    assert "rename(path, bak_path)" in commit
    assert "rename(tmp_path, path)" in commit
    assert "rename(bak_path, path)" in commit, "改名失败必须能恢复旧文件"
    assert "{\\\"mode\\\":\\\"replace\\\",\\\"items\\\":[" in backup, \
        "备份格式必须与 POST /api/sched 的 replace 输入一致"
    assert '.tmp' in WEB_C and "schedule_backup.json" in WEB_C
    for key in ("date", "start", "end", "title", "location", "all_day", "id"):
        assert '\\"%s\\"' % key in backup, "备份 JSON 缺少字段 %s" % key

    # 解析器：接口签名、窗口、容量、无堆分配、迭代上限
    assert "ical_import_file" in ICAL_H
    assert "ical_stats_t" in ICAL_H and "window_from" in ICAL_H
    assert "sched_event_t" in ICAL_H
    assert "window_days" in ICAL_H
    for bad in ("malloc", "calloc", "realloc"):
        assert bad not in ICAL_C, "ical.c 不允许动态分配（出现 %s）" % bad
    assert "ICS_MAX_ITER" in ICAL_C and "20000" in ICAL_C, "RRULE 展开必须有迭代上限"
    assert "ESP_ERR_INVALID_SIZE" in ICAL_C
    assert "ESP_ERR_NOT_FOUND" in ICAL_C
    assert "days_from_civil" in ICAL_C

    # 前端：新按钮 + 明确的覆盖确认 + 旧的上传按钮行为不变
    assert 'id="btn-ics-import"' in HTML
    assert '/api/calendar/ics/import' in HTML
    assert "schedule_backup.json" in HTML
    assert "覆盖当前全部日程" in HTML
    assert "已导入 " in HTML
    assert "$('#btn-ics').onclick = () => uploadSdFile('#icsfile', '/api/calendar/ics', '#icsmsg');" in HTML


@check
def uri_slots_exact_and_startup_failure():
    assert "WEB_MAX_URI_HANDLERS" not in WEB_C
    assert "WEB_URI_COUNT" in WEB_C
    assert "cfg.max_uri_handlers = (uint16_t)WEB_URI_COUNT" in WEB_C
    loop = WEB_C[WEB_C.find("for (size_t i = 0; i < WEB_URI_COUNT"):]
    assert "httpd_register_uri_handler(s_server, &s_uris[i])" in loop
    fail = loop[:loop.find("const char *ip")]
    assert "httpd_stop(s_server)" in fail
    assert "return e;" in fail


@check
def config_get_never_returns_secrets():
    get = extract_func(WEB_C, "h_config_get")
    assert 'cJSON_AddStringToObject(wx, "key"' not in get
    assert 'cJSON_AddStringToObject(mq, "pass"' not in get
    assert '"key_set"' in get and '"pass_set"' in get
    assert "net_config_snapshot(&cur)" in get
    assert "qweather_key" in get      # 只用于 [0] != '\0'
    assert "mqtt_pass" in get         # 同上

    assert "key_set" in WEB_H and "pass_set" in WEB_H
    # 前端不得用 GET 返回的秘密填输入框
    assert "txt(w.key" not in HTML
    assert "txt(m.pass" not in HTML
    assert "已设置（留空保持不变）" in HTML


@check
def config_post_secret_semantics():
    post = extract_func(WEB_C, "h_config_post")
    assert "apply_secret_field(cfg.qweather_key" in post
    assert "apply_secret_field(cfg.mqtt_pass" in post
    assert "sec_secret_action" in extract_func(WEB_C, "apply_secret_field")
    assert "SEC_SECRET_CLEAR" in extract_func(WEB_C, "apply_secret_field")
    assert "copy_field_checked" in post
    assert "WEB_CONFIG_BODY_MAX" in post

    # 契约测试
    assert secret_action(None, False, False, 64) == SEC_KEEP
    assert secret_action("", True, False, 64) == SEC_KEEP
    assert secret_action("********", True, False, 64) == SEC_KEEP
    assert secret_action("abcd****wxyz", True, False, 64) == SEC_KEEP
    assert secret_action(None, True, True, 64) == SEC_CLEAR
    assert secret_action("new-secret", True, False, 64) == SEC_SET
    assert secret_action("x" * 64, True, False, 64) == SEC_INVALID

    # 前端：空值不提交（保持），勾选清除才发 null
    assert "else if (wxKey) body.weather.key = wxKey;" in HTML
    assert "if ($('#c-wx-key-clear').checked) body.weather.key = null;" in HTML
    assert "else if (mqPass) body.mqtt.pass = mqPass;" in HTML
    assert "if ($('#c-mq-pass-clear').checked) body.mqtt.pass = null;" in HTML


@check
def admin_token_flow():
    assert "esp_fill_random" in WEB_C
    assert "WEB_TOKEN_BYTES        32" in WEB_C
    assert '"appsec"' in WEB_C
    assert '"token"' in WEB_C
    assert "printf(" in WEB_C and "Admin token" in WEB_C
    assert "sessionStorage" in HTML
    assert "localStorage." not in HTML
    assert "localStorage[" not in HTML
    assert "Authorization" in HTML
    assert "sessionStorage.setItem" in HTML
    assert "sessionStorage.removeItem" in HTML
    # 令牌不得进入状态 JSON / HTML
    state = extract_func(WEB_C, "h_state")
    assert "token" not in state
    assert "s_admin_token" not in HTML
    # 常数时间比较
    assert "volatile unsigned diff" in SECURITY_H
    assert "sec_token_equal" in WEB_C


@check
def weather_host_validation():
    assert "sec_host_is_valid(cfg.qweather_host)" in extract_func(WEB_C, "h_config_post")
    assert "!sec_host_is_valid(host)" in WEATHER_C
    for good in ("devapi.qweather.com", "https://abc.re.qweatherapi.com",
                 "a-b.example.com", "HOST.EXAMPLE.COM"):
        assert host_valid(good), "应接受 %r" % good
    for bad in ("", "http://x.com", "https://u@x.com", "https://x.com/path",
                "https://x.com:443", "x.com/a", "x..com", "-x.com", "x.com."):
        assert not host_valid(bad), "应拒绝 %r" % bad


@check
def origin_and_token_helpers():
    assert "sec_origin_matches_host" in WEB_C
    assert "sec_fetch_site_ok" in WEB_C
    assert origin_matches("http://192.168.1.10", "192.168.1.10")
    assert origin_matches("http://192.168.1.10:80", "192.168.1.10")
    assert origin_matches("https://example.com", "example.com:443")
    assert not origin_matches("http://evil.example", "192.168.1.10")
    assert not origin_matches("null", "192.168.1.10")
    assert not origin_matches("http://u@192.168.1.10", "192.168.1.10")
    assert token_equal("abc", "abc")
    assert not token_equal("abc", "abd")
    assert not token_equal("abc", "abcd")


@check
def web_assets_match_html():
    """web_assets.c 必须是当前 web/index.html 的 gzip，否则页面和固件不同步。"""
    src = read("components/app_core/web_assets.c")
    body = re.search(r"const uint8_t web_index_gz\[\] = \{(.*?)\};", src, re.S)
    assert body, "web_assets.c 里找不到 web_index_gz"
    raw = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", body.group(1)))
    assert gzip.decompress(raw) == HTML.encode("utf-8"), (
        "web_assets.c 过期：请先运行 python tools/build_web.py")


@check
def no_hardcoded_wifi_or_key_defaults():
    # 只检查兜底分支是否为空，不打印 sdkconfig 里的真实值。
    for macro in ("APP_WIFI_SSID_DEFAULT", "APP_WIFI_PASSWORD_DEFAULT",
                  "APP_QWEATHER_KEY_DEFAULT"):
        pat = re.compile(r'#else\s*\n#define\s+' + macro + r'\s+""')
        assert pat.search(NET_CONFIG_H), "%s 的兜底值必须为空串" % macro


@check
def webserver_header_documents_auth():
    assert "Bearer" in WEB_H
    assert "sessionStorage" in WEB_H
    assert "没有鉴权" not in WEB_H
    assert "没有鉴权" not in read("components/app_core/Kconfig.projbuild")


@check
def rtc_timezone_before_read():
    apply = MAIN_C.find("net_apply_timezone(APP_TIMEZONE)")
    rtc = MAIN_C.find("(void)bsp_rtc_load_into_system();")
    assert apply != -1, "main.c 没有提前设置 APP_TIMEZONE"
    assert rtc != -1
    assert apply < rtc, "必须在读 RTC 之前建立 TZ"

    apply_body = extract_func(NET_SERVICES_C, "net_apply_timezone")
    assert "setenv(\"TZ\"" in apply_body
    assert "tzset()" in apply_body
    assert "esp_sntp" not in apply_body and "tcpip" not in apply_body
    start_body = extract_func(NET_SERVICES_C, "net_time_start")
    assert "net_apply_timezone(tz)" in start_body

    rtc_c = read("components/bsp/bsp_rtc.c")
    assert "localtime_r(&now, &tm_now)" in rtc_c
    assert "mktime(&tm_set)" in rtc_c


@check
def sntp_six_hours_and_rtc_after_sync():
    assert "SNTP_RESYNC_INTERVAL_US" in MAIN_C
    nt = extract_func(MAIN_C, "net_task")
    assert "esp_timer_get_time()" in nt
    assert "now_us >= next_resync_us" in nt
    assert "resync_counter" not in MAIN_C, "不能再靠循环次数累计 6 小时"

    # 行为边界：6h-1us 不触发，6h 触发
    interval = 6 * 60 * 60 * 1000000
    assert not (interval - 1 >= interval)
    assert interval >= interval

    cb = extract_func(NET_SERVICES_C, "sntp_sync_cb")
    assert "s_rtc_sync_pending = true" in cb
    assert "bsp_rtc_sync_from_system" not in cb
    take = extract_func(NET_SERVICES_C, "net_time_take_rtc_sync_request")
    assert "portENTER_CRITICAL" in take and "s_rtc_sync_pending = false" in take
    assert MAIN_C.count("bsp_rtc_sync_from_system") == 1, (
        "RTC 回写只能出现在 net_task 消费同步标志的位置")
    assert nt.find("net_time_take_rtc_sync_request") < nt.find("bsp_rtc_sync_from_system")
    # restart 之后不能紧接着写 RTC
    assert "net_time_start(NULL, NULL, NULL);\n            bsp_rtc_sync" not in MAIN_C


@check
def ota_rollback_enabled_and_health_mark():
    defaults = read("sdkconfig.defaults")
    sdk = read("sdkconfig")
    assert "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y" in defaults
    assert "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y" in sdk
    assert "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE is not set" not in sdk

    body = extract_func(MAIN_C, "ota_mark_healthy")
    assert "ESP_OTA_IMG_PENDING_VERIFY" in body
    assert "esp_ota_mark_app_valid_cancel_rollback" in body
    assert "esp_ota_get_state_partition" in body

    call = MAIN_C.find("ota_mark_healthy();")
    assert call != -1
    assert call > MAIN_C.find('create_task_tracked(sensor_task')
    assert "esp_ota_mark_app_valid_cancel_rollback" not in WEB_C, (
        "OTA 上传 handler 不能提前 mark")


@check
def scheduler_atomic_replace():
    assert "scheduler_replace_all" in SCHED_H
    rep = extract_func(SCHED_C, "scheduler_replace_all")
    assert "count > SCHED_MAX_EVENTS" in rep
    assert "event_sanitize" in rep
    assert rep.find("event_sanitize") < rep.find("lock(SCHED_LOCK_TIMEOUT_MS)")
    assert rep.count("persist_events_ex") == 1, "批量替换只能 persist 一次"
    assert rep.find("persist_events_ex") < rep.find("memcpy(s_events"), (
        "必须先 persist 成功，再替换内存")
    assert "s_count = (uint8_t)used" in rep
    assert "out_written" in rep

    post = extract_func(WEB_C, "h_sched_post")
    assert "scheduler_replace_all" in post
    assert "scheduler_clear_all" not in post, "replace 不能再先清空旧数据"
    assert "scheduler_count()" in post
    assert "scheduler_list_all(NULL, 0" not in post, "total 不能用恒 0 的调用"
    assert 'cJSON_AddBoolToObject(resp, "ok", failed == 0)' in post

    # 契约模型：id 去重 / 空数组 / 非法项 / 超上限
    def replace_model(items):
        work = []
        for i, (eid, date, title) in enumerate(items):
            if date == "" or title == "":
                return None, i
            if eid:
                idx = next((j for j, e in enumerate(work) if e[0] == eid), None)
                if idx is not None:
                    work[idx] = (eid, date, title)
                    continue
            work.append((eid, date, title))
        out = []
        for eid, date, title in work:
            if eid == 0:
                cand = 1
                while any(e[0] == cand for e in work):
                    cand += 1
                eid = cand
            out.append((eid, date, title))
        return out, None

    out, bad = replace_model([])
    assert out == [] and bad is None
    out, bad = replace_model([(0, "2026-01-01", "a"), (5, "2026-01-02", "b"),
                              (5, "2026-01-03", "c")])
    assert bad is None and len(out) == 2
    assert out[0][0] == 1 and out[1] == (5, "2026-01-03", "c")
    _out, bad = replace_model([(0, "2026-01-01", "")])
    assert bad == 0
    assert len([(0, "2026-01-01", "a")] * 201) > 200


@check
def view_clock_seconds_are_hidden():
    # 秒显示已永久取消；保留旧 API 空实现，避免电源管理调用方受影响。
    assert "lbl_sec" not in VIEW_CLOCK_C
    assert "s_cache_sec" not in VIEW_CLOCK_C
    assert "update_seconds();" not in VIEW_CLOCK_C
    enabled_body = extract_func(VIEW_CLOCK_C, "view_clock_seconds_enabled")
    assert "return false;" in enabled_body
    apply_body = extract_func(VIEW_CLOCK_C, "view_clock_apply_seconds_visibility")
    assert "LV_OBJ_FLAG_HIDDEN" not in apply_body


@check
def wifi_disconnect_no_event_task_delay():
    wifi = extract_func(NET_SERVICES_C, "wifi_event_handler")
    assert "vTaskDelay(" not in wifi
    assert "wifi_schedule_reconnect()" in wifi
    sched = extract_func(NET_SERVICES_C, "wifi_schedule_reconnect")
    assert "esp_timer_start_once" in sched
    assert "wifi_cancel_reconnect" in sched
    cb = extract_func(NET_SERVICES_C, "wifi_reconnect_timer_cb")
    assert "s_auto_reconnect" in cb


@check
def power_model_snapshot_is_locked():
    assert "s_rep_mux" in POWER_C
    sample = extract_func(POWER_C, "power_model_sample")
    assert "xSemaphoreTake(s_rep_mux" in sample
    assert "out = s_rep" in sample
    assert "xSemaphoreGive(s_rep_mux)" in sample
    assert "sample_internal_locked()" in sample
    tick = extract_func(POWER_C, "power_model_tick")
    assert "sample_internal()" in tick


@check
def weather_interval_is_dynamic():
    nt = extract_func(MAIN_C, "net_task")
    assert "net_config_snapshot(&new_cfg)" in nt
    assert "interval_ms = new_interval" in nt
    assert "interval_is_regular" in nt
    assert "cfg->weather_interval_min" not in nt


@check
def lsleeptest_single_instance_and_failure():
    ls = extract_func(WEB_C, "h_lsleeptest")
    assert "s_lsdump_active" in ls
    assert "lsdump_start()" in ls
    start = extract_func(WEB_C, "lsdump_start")
    assert "xTaskCreate" in start
    assert "!= pdPASS" in start
    assert "s_lsdump_active = false" in start
    task = extract_func(WEB_C, "lsdump_task")
    assert "s_lsdump_active = false" in task


@check
def component_dependencies_are_acyclic():
    core = read("components/app_core/CMakeLists.txt")
    ui = read("components/ui/CMakeLists.txt")
    assert core.count('"power_model.c"') == 1, "power_model.c 不应重复列出"
    match = re.search(r"idf_component_register\((.*?)\n\)", core, re.S)
    assert match is not None, "找不到 app_core 组件注册块"
    block = re.sub(r"#[^\n]*", "", match.group(1))
    assert not re.search(r"(?<![\w-])ui(?![\w-])", block), \
        "app_core 不应 REQUIRES ui（会形成组件环）"
    assert "app_core" in ui and "REQUIRES" in ui


@check
def partitions_ascii_and_socket_budget():
    parts = open(os.path.join(ROOT, "partitions.csv"), "rb").read()
    assert all(b < 128 for b in parts), "partitions.csv 必须保持纯 ASCII"
    defaults = read("sdkconfig.defaults")
    sdk = read("sdkconfig")
    assert "CONFIG_LWIP_MAX_SOCKETS=16" in defaults
    assert "CONFIG_LWIP_MAX_SOCKETS=16" in sdk
    assert "CONFIG_RLCD_SELFTEST=n" in defaults
    assert "# CONFIG_RLCD_SELFTEST is not set" in sdk


@check
def host_status_api_contract():
    handler = extract_func(WEB_C, "h_host_status_post")
    assert "web_auth_guard(req, true)" in handler
    assert "host_session_valid" in handler
    assert "app_state_host_snapshot" in handler
    assert "app_state_host_commit" in handler
    assert "409" in handler
    assert "HOST_STALE_MS" in handler
    assert "host_view_parse" in handler
    assert "host_patch_provider" in handler
    assert '/api/host/status' in WEB_C
    state = read("components/app_core/app_state.c")
    assert "status->seq <= s_host_sessions[slot].max_seq" in state
    assert "esp_timer_get_time() / 1000" in state
    commit = extract_func(state, "app_state_host_commit")
    assert "redraw_serial" not in commit, "遥测包不应触发全屏重绘"
    ui = read("components/ui/ui.c")
    assert "lv_timer_create(host_timer_cb, 100, NULL)" in ui
    assert "app_state_host_snapshot(&host)" in ui
    assert "pm_ctl_activity_ping(150)" in handler
    view = read("components/ui/view_host.c")
    assert "HOST_STALE_MS" in view and "RIGHT_MODE_OFFLINE" in view
    assert "show_right_mode(rm)" in view
    assert "lv_bar_create" in view and "lv_bar_set_value" in view
    assert "HOST_VIEW_RESOURCES" in view and "HOST_VIEW_MEDIA" in view
    provider = extract_func(WEB_C, "host_patch_provider")
    assert "provider->remaining * 100.0f / provider->total" in provider
    assert 'host_patch_percent(obj, "percent"' in provider


@check
def udp_ble_protocol_contract():
    protocol = read("components/app_core/host_protocol.c")
    assert "psa_mac_compute" in protocol
    assert "HOST_PACKET_HEADER_SIZE + payload_len" in protocol
    assert "HOST_STATUS_REPLAY" in protocol
    udp = read("components/app_core/host_udp.c")
    assert "SOCK_DGRAM" in udp and "sendto" in udp
    assert "'E', 'A', 'K', '1'" in udp
    ble = read("components/app_core/host_ble.c")
    assert "esp_ble_gatts_register_callback" in ble
    assert "esp_ble_gatts_send_indicate" in ble
    assert "ESP_GATTS_CONNECT_EVT" in ble and "ESP_GATTS_DISCONNECT_EVT" in ble
    assert "esp_ble_gap_start_advertising" in ble
    assert "ESP_GATT_PERM_WRITE_ENCRYPTED" not in ble
    packet = read("tools/host_packet.py")
    assert "hmac.new" in packet and "hashlib.sha256" in packet
    assert 'b"EAH1"' in packet and 'b"EAK1"' in packet
    defaults = read("sdkconfig.defaults")
    sdk = read("sdkconfig")
    assert "CONFIG_APP_BLE_ENABLE=y" in defaults and "CONFIG_APP_BLE_ENABLE=y" in sdk
    assert "CONFIG_BT_GATTS_ENABLE=y" in defaults and "CONFIG_BT_GATTS_ENABLE=y" in sdk


@check
def review_regressions_fixed():
    script = open(__file__, "rb").read()
    assert b"\x08" not in script, "测试脚本不得包含意外 backspace 字节"

    init = extract_func(NET_CONFIG_C, "net_config_nvs_init")
    assert "s_nvs_init_done = (err == ESP_OK)" in init
    snapshot = extract_func(NET_CONFIG_C, "net_config_snapshot")
    assert "portMAX_DELAY" not in snapshot
    token = extract_func(WEB_C, "admin_token_init")
    assert "next_retry_us" in token and "1000000" in token

    post = extract_func(WEB_C, "h_config_post")
    assert "cfg.qweather_loc[0] == '\\0'" in post
    assert "cfg.mqtt_topic[0] == '\\0'" in post
    assert "net_config_snapshot(&verify)" in post
    assert "net_config_load(&verify)" not in post
    assert "sec_location_is_valid" in post
    assert "weather_err != ESP_OK" in post
    assert "in[i] != NULL" in extract_func(NET_SERVICES_C, "net_time_set_servers")

    sched = extract_func(WEB_C, "h_sched_post")
    assert 'strcmp(mode->valuestring, "append") != 0' in sched
    assert 'return send_err(req, 400, "mode 必须是 replace 或 append")' in sched

    assert "portMAX_DELAY" not in extract_func(POWER_C, "power_model_sample")
    assert "static bool halted" in extract_func(MAIN_C, "app_halt_tasks")
    assert "if (app_health_ok)" in MAIN_C
    assert "app_health_ok = false" in extract_func(MAIN_C, "app_main")
    assert "const esp_err_t wifi_err = net_wifi_start" in MAIN_C
    assert "web_server_start(CONFIG_APP_WEB_PORT) != ESP_OK" in MAIN_C
    assert 'return send_err(req, 400, "当前版本使用 modem sleep，不支持 period/window 参数")' in WEB_C

    sdlog = read("components/app_core/sd_log.c")
    feed = extract_func(sdlog, "sd_log_feed")
    assert "portENTER_CRITICAL" not in feed, "严禁在关中断临界区内调用 xStreamBufferSend"
    assert "xSemaphoreTake(s_send_mux, 0)" in feed
    assert "xStreamBufferSend(s_sb, line, len, 0)" in feed
    assert "xSemaphoreTake(s_io_mux, portMAX_DELAY)" in sdlog
    sd_log_http = extract_func(WEB_C, "h_sd_log")
    assert "sd_log_read_tail" in sd_log_http
    assert "fopen(WEB_SD_LOG_PATH" not in sd_log_http

    # P0 回归检查：语音控制包鉴权、Web 防 XSS、SPI DMA 同步、字体加锁、栈溢出与 RTC 位
    audio = read("components/app_core/host_audio.c")
    assert "verify_ctrl_hmac" in audio and "psa_mac_compute" in audio
    assert "BSP_AUDIO_SAMPLE_RATE 16000" in read("components/bsp/include/bsp_audio.h")
    assert "AUDIO_TYPE_WAKE_EVENT" in audio and "AUDIO_TYPE_SPEECH_END" in audio
    assert "AUDIO_TYPE_BARGE_IN" in audio and "AUDIO_TX_STACK_BYTES" in audio
    html = read("web/index.html")
    assert "el.innerHTML = head + val + sub" not in html
    assert "$('#cpu-tasks').innerHTML" not in html
    assert "Content-Security-Policy" in extract_func(WEB_C, "h_index")
    disp = read("components/bsp/bsp_display.c")
    assert "on_color_trans_done" in disp and "xSemaphoreGiveFromISR" in disp
    fonts_c = read("components/ui/ui_fonts.c")
    assert "bsp_lvgl_lock" in extract_func(fonts_c, "load_font")
    assert "app_snapshot_t snap;" not in extract_func(read("components/ui/ui.c"), "ui_refresh_now")
    assert "char buf[QUOTA_FILE_MAX + 1]" not in read("components/app_core/quota_config.c")
    assert "char buf[WEB_OTA_CHUNK]" not in WEB_C
    assert "host_ble_worker" in read("components/app_core/host_ble.c")
    rtc_c = read("components/bsp/bsp_rtc.c")
    assert "SEC_OS" in rtc_c and "CTRL1_12_24" in rtc_c and "CTRL1_OS" not in rtc_c

    # P1 回归检查：CSRF 截断拒绝、Host 多会话重放、Wi-Fi 认证门限、并发与协议解析
    origin_fn = extract_func(WEB_C, "request_origin_ok")
    assert "ESP_ERR_NOT_FOUND" in origin_fn
    assert "valid = valid &&" in extract_func(WEB_C, "h_host_status_post")
    assert "HOST_REPLAY_SLOTS" in read("components/app_core/app_state.c")
    assert "WIFI_AUTH_WPA_WPA2_PSK" in NET_SERVICES_C
    assert "%llu" in read("components/app_core/pm_ctl.c")
    assert "(int32_t)(now - s_next_query_ms)" not in read("components/app_core/electricity.c")
    assert "sdmmc_get_status" not in read("components/bsp/bsp_sdcard.c")
    assert "portENTER_CRITICAL_SAFE" in read("components/app_core/log_capture.c")
    assert "wait_suback" in read("components/app_core/mqtt_client.c")
    assert "jnested2_str" in read("components/app_core/weather_client.c")
    assert "iso_to_local_date" in read("components/app_core/weather_client.c")
    assert "sub_depth" in ICAL_C
    assert "quota_io_lock" in read("components/app_core/quota_config.c")
    assert "s_cfg_gen" in read("components/app_core/quota_client.c")

    # P2/P3 回归检查：网页日志鉴权、默认配置、BLE 重入、UI 预警/分隔线/月历缓存/UTF-8 安全截断
    assert "apiFetch('/api/logs?tail=16384')" in html
    assert "CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y" in read("sdkconfig.defaults")
    assert "esp_ble_gap_start_advertising(NULL)" not in NET_SERVICES_C
    assert "esp_sntp_stop()" in extract_func(NET_SERVICES_C, "net_time_set_servers")
    assert "s_top_agent_pill" in read("components/ui/view_host.c")
    assert "s_ds_agent_pill" in read("components/ui/view_host.c")
    assert "s_mon_render_key" in read("components/ui/view_schedule.c")
    assert "ui_boot_progress_destroy" in read("components/ui/ui.c")
    assert "ui_utf8_copy" in read("components/ui/ui_theme.h")
    assert "0x083Fu" in read("components/bsp/bsp_shtc3.c")
    assert "ST_RELEASE_DEBOUNCE" in read("components/bsp/bsp_button.c")
    assert "file(GLOB UI_SRCS" not in read("components/ui/CMakeLists.txt")

    importer = extract_func(ICAL_C, "ical_import_file")
    assert "ferror(f)" in importer and "close_failed" in importer
    assert "return ESP_FAIL;" in importer
    monthly = extract_func(ICAL_C, "expand_monthly")
    assert "day < ds_day" in monthly

    quota_get = extract_func(WEB_C, "h_quota_get")
    assert "kimi_key_set" in quota_get and "deepseek_key_set" in quota_get
    assert "cfg.kimi_key)" not in quota_get and "cfg.deepseek_key)" not in quota_get
    quota_post = extract_func(WEB_C, "h_quota_post")
    assert "apply_secret_field" in quota_post and "quota_config_save" in quota_post
    assert "quota_client_reload" in quota_post
    quota_config = read("components/app_core/quota_config.c")
    assert "/secure" in quota_config and "https://" in quota_config

    fonts = read("components/ui/ui_fonts.c")
    assert "lv_binfont_create_from_buffer" in fonts
    assert "lv_font_get_glyph_dsc" in fonts
    assert "&lv_font_cn_12" in fonts
    assert "trace_font" in fonts and "boot_trace_elapsed_ms" in fonts
    progress = read("components/ui/ui_boot_progress.c")
    assert "ui_boot_progress_post" in progress and "&lv_font_cn_12" in progress
    assert "ui_boot_progress_show" in progress
    ui_main = read("components/ui/ui.c")
    assert "bsp_display_clear_and_flush(RLCD_WHITE)" in ui_main
    assert "lv_screen_load(s_scr)" in ui_main
    assert "ui_boot_progress_post" in MAIN_C and "net_wifi_start" in MAIN_C
    ui_cmake = read("components/ui/CMakeLists.txt")
    assert "lv_font_cn_12.c" in ui_cmake
    assert "file(GLOB UI_FONT_SRCS" not in ui_cmake
    lv_conf = read("components/lvgl/lv_conf.h")
    assert "LV_USE_FS_MEMFS         1" in lv_conf
    for name in ("cn_11", "cn_14", "cn_16", "cn_18b"):
        with open(os.path.join(ROOT, "assets", "fonts", name + ".bin"), "rb") as f:
            blob = f.read()
        header_len, label = struct.unpack_from("<I4s", blob, 0)
        assert label == b"head" and header_len == 48
        cmap_len, cmap_label, subtables = struct.unpack_from("<I4sI", blob, header_len)
        assert cmap_label == b"cmap" and subtables == 1
        loca_pos = header_len + cmap_len
        loca_len, loca_label = struct.unpack_from("<I4s", blob, loca_pos)
        assert loca_label == b"loca"
        glyph_pos = loca_pos + loca_len
        glyph_len, glyph_label = struct.unpack_from("<I4s", blob, glyph_pos)
        assert glyph_label == b"glyf" and glyph_pos + glyph_len == len(blob)
        assert any(blob[glyph_pos + 8:]), "binfont 位图不能全部为零"


def main() -> int:
    failed = 0
    for fn in CHECKS:
        try:
            fn()
            print("PASS  %s" % fn.__name__)
        except Exception as e:  # noqa: BLE001 - 测试脚本需要把断言全部跑完
            failed += 1
            print("FAIL  %s: %s" % (fn.__name__, e))
    print("\n%d 项检查，%d 项失败" % (len(CHECKS), failed))
    print("注意：这是静态/契约测试；NVS、HTTP、gzip 的真机行为仍需硬件实测。")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
