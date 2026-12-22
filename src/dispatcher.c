#include "dispatcher.h"
#include <obs-module.h>
#include <plugin-support.h>
#include <util/platform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <process.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winhttp.lib")

#define DISPATCHER_PORT "8080"
#define DISPATCHER_MAX_SOURCES 16

#define SLACK_WEBHOOK_URL_MAX 512
#define SLACK_EXTRA_TEXT_MAX 256
#define SLACK_QUEUE_CAPACITY 32

#define RESPONSE_JSON_TEMPLATE \
"HTTP/1.1 200 OK\r\n" \
"Content-Type: application/json; charset=UTF-8\r\n" \
"Cache-Control: no-cache, no-store, must-revalidate\r\n" \
"Pragma: no-cache\r\n" \
"Expires: 0\r\n" \
"Connection: close\r\n" \
"Content-Length: %zu\r\n\r\n" \
"%s"

struct dispatcher_source_state {
    bool active;
    bool registered;
    char source_name[128];
    obs_source_t *filter_source;
    struct detection_result result;
    struct audio_detection_result audio_result;
    uint8_t black_threshold;
    uint8_t freeze_pixel_diff_threshold;
    uint8_t freeze_match_percent;
    uint64_t freeze_duration_seconds;
    uint64_t black_duration_seconds;
    int audio_silence_threshold_dbfs;
    uint64_t audio_silence_duration_seconds;

    bool last_freeze_alarm;
    bool last_black_alarm;
    bool last_silence_alarm;
};

struct dispatcher_settings_update_task {
    obs_source_t *filter_source;
    const char *setting_name;
    int setting_value;
};

struct slack_config {
    bool enabled;
    char webhook_url[SLACK_WEBHOOK_URL_MAX];
    char extra_text[SLACK_EXTRA_TEXT_MAX];
};

static struct slack_config g_slack_config = {0};
static CRITICAL_SECTION slack_config_lock;
static CRITICAL_SECTION dispatcher_state_lock;

static char *slack_queue[SLACK_QUEUE_CAPACITY];
static size_t slack_queue_head = 0;
static size_t slack_queue_tail = 0;
static size_t slack_queue_count = 0;
static CRITICAL_SECTION slack_queue_lock;
static CONDITION_VARIABLE slack_queue_cond;
static HANDLE slack_thread_handle = NULL;
static volatile bool slack_thread_running = false;

static SOCKET server_socket = INVALID_SOCKET;
static struct dispatcher_source_state dispatcher_sources[DISPATCHER_MAX_SOURCES] = {0};

static void dispatcher_reset(void)
{
    for (size_t i = 0; i < DISPATCHER_MAX_SOURCES; i++) {
        dispatcher_sources[i].active = false;
        dispatcher_sources[i].registered = false;
        dispatcher_sources[i].source_name[0] = '\0';
        dispatcher_sources[i].filter_source = NULL;
        dispatcher_sources[i].result.format_supported = false;
        dispatcher_sources[i].result.format = DETECTION_FORMAT_UNKNOWN;
        dispatcher_sources[i].result.is_black = false;
        dispatcher_sources[i].result.luma_average = 0;
        dispatcher_sources[i].result.freeze_check_valid = false;
        dispatcher_sources[i].result.frames_match = false;
        dispatcher_sources[i].result.freeze_detected = false;
        dispatcher_sources[i].result.black_detected = false;
        dispatcher_sources[i].result.freeze_mad = 0;
        dispatcher_sources[i].result.freeze_elapsed_ns = 0;
        dispatcher_sources[i].result.black_elapsed_ns = 0;
        memset(&dispatcher_sources[i].audio_result, 0, sizeof(dispatcher_sources[i].audio_result));
        dispatcher_sources[i].black_threshold = 0;
        dispatcher_sources[i].freeze_pixel_diff_threshold = 0;
        dispatcher_sources[i].freeze_match_percent = 0;
        dispatcher_sources[i].freeze_duration_seconds = 0;
        dispatcher_sources[i].black_duration_seconds = 0;
        dispatcher_sources[i].audio_silence_threshold_dbfs = -60;
        dispatcher_sources[i].audio_silence_duration_seconds = 3;
        dispatcher_sources[i].last_freeze_alarm = false;
        dispatcher_sources[i].last_black_alarm = false;
        dispatcher_sources[i].last_silence_alarm = false;
    }
}

static size_t json_append_escaped(char *buffer, size_t buffer_size, size_t offset, const char *text)
{
    if (!text) {
        if (offset < buffer_size) {
            buffer[offset] = '\0';
        }
        return offset;
    }

    for (const char *p = text; *p != '\0' && offset + 2 < buffer_size; p++) {
        unsigned char c = (unsigned char)*p;
        switch (c) {
        case '"':
            buffer[offset++] = '\\';
            buffer[offset++] = '"';
            break;
        case '\\':
            buffer[offset++] = '\\';
            buffer[offset++] = '\\';
            break;
        case '\n':
            buffer[offset++] = '\\';
            buffer[offset++] = 'n';
            break;
        case '\r':
            break;
        default:
            if (c >= 0x20) {
                buffer[offset++] = (char)c;
            }
            break;
        }
    }

    buffer[offset] = '\0';
    return offset;
}

static void slack_mask_webhook_url(const char *url, char *masked_url, size_t masked_url_size)
{
    if (!masked_url || masked_url_size == 0) {
        return;
    }

    masked_url[0] = '\0';
    if (!url || !url[0]) {
        return;
    }

    const char *scheme_end = strstr(url, "://");
    const char *authority_start = scheme_end ? scheme_end + 3 : url;
    const char *authority_end = authority_start + strcspn(authority_start, "/?#");
    const char *userinfo_end = memchr(authority_start, '@', (size_t)(authority_end - authority_start));
    const char *host_start = userinfo_end ? userinfo_end + 1 : authority_start;
    const char *host_end = memchr(host_start, ':', (size_t)(authority_end - host_start));
    if (!host_end) {
        host_end = authority_end;
    }

    const char slack_host[] = "hooks.slack.com";
    bool is_slack_host = !userinfo_end &&
        (size_t)(host_end - host_start) == sizeof(slack_host) - 1 &&
        _strnicmp(host_start, slack_host, sizeof(slack_host) - 1) == 0;
    if (is_slack_host && *authority_end == '/') {
        const char *path_end = authority_end + strcspn(authority_end, "?#");
        const char *last_slash = NULL;
        for (const char *p = authority_end; p < path_end; p++) {
            if (*p == '/') {
                last_slash = p;
            }
        }

        if (last_slash && last_slash > authority_end) {
            _snprintf_s(masked_url, masked_url_size, _TRUNCATE, "%.*s/********",
                (int)(last_slash - url), url);
            return;
        }
    }

    size_t scheme_length = scheme_end ? (size_t)(scheme_end + 3 - url) : 0;
    size_t safe_authority_length = (size_t)(authority_end - host_start);
    const char *path_suffix = *authority_end == '/' ? "/(path hidden)" : "";
    _snprintf_s(masked_url, masked_url_size, _TRUNCATE, "%.*s%.*s%s",
        (int)scheme_length, url,
        (int)safe_authority_length, host_start,
        path_suffix);
}

static void slack_config_load(void)
{
    char *path = obs_module_config_path("slack_config.json");
    if (!path) {
        return;
    }

    obs_data_t *data = obs_data_create_from_json_file(path);
    bfree(path);
    if (!data) {
        return;
    }

    EnterCriticalSection(&slack_config_lock);
    g_slack_config.enabled = obs_data_get_bool(data, "enabled");
    const char *webhook = obs_data_get_string(data, "webhook_url");
    strncpy(g_slack_config.webhook_url, webhook ? webhook : "", sizeof(g_slack_config.webhook_url) - 1);
    g_slack_config.webhook_url[sizeof(g_slack_config.webhook_url) - 1] = '\0';
    const char *extra = obs_data_get_string(data, "extra_text");
    strncpy(g_slack_config.extra_text, extra ? extra : "", sizeof(g_slack_config.extra_text) - 1);
    g_slack_config.extra_text[sizeof(g_slack_config.extra_text) - 1] = '\0';
    LeaveCriticalSection(&slack_config_lock);

    obs_data_release(data);
    obs_log(LOG_INFO, "dispatcher: loaded slack config (enabled=%d, webhook_configured=%d)",
        g_slack_config.enabled, g_slack_config.webhook_url[0] != '\0');
}

static void slack_config_save(void)
{
    char *config_dir = obs_module_config_path("");
    if (config_dir) {
        os_mkdirs(config_dir);
        bfree(config_dir);
    }

    char *file_path = obs_module_config_path("slack_config.json");
    if (!file_path) {
        return;
    }

    obs_data_t *data = obs_data_create();

    EnterCriticalSection(&slack_config_lock);
    obs_data_set_bool(data, "enabled", g_slack_config.enabled);
    obs_data_set_string(data, "webhook_url", g_slack_config.webhook_url);
    obs_data_set_string(data, "extra_text", g_slack_config.extra_text);
    LeaveCriticalSection(&slack_config_lock);

    obs_data_save_json(data, file_path);
    obs_data_release(data);
    bfree(file_path);
}

static bool slack_enqueue_message(const char *text)
{
    bool queued = false;

    EnterCriticalSection(&slack_queue_lock);
    if (slack_queue_count < SLACK_QUEUE_CAPACITY) {
        slack_queue[slack_queue_tail] = bstrdup(text);
        slack_queue_tail = (slack_queue_tail + 1) % SLACK_QUEUE_CAPACITY;
        slack_queue_count++;
        queued = true;
        WakeConditionVariable(&slack_queue_cond);
    } else {
        obs_log(LOG_WARNING, "dispatcher: slack message queue is full, dropping message");
    }
    LeaveCriticalSection(&slack_queue_lock);

    return queued;
}

static bool slack_send_webhook(const char *url, const char *text)
{
    bool success = false;

    char payload[1536];
    _snprintf_s(payload, sizeof(payload), _TRUNCATE, "{\"text\":\"");
    size_t offset = strlen(payload);
    offset = json_append_escaped(payload, sizeof(payload), offset, text);
    _snprintf_s(payload + offset, sizeof(payload) - offset, _TRUNCATE, "\"}");

    wchar_t wurl[SLACK_WEBHOOK_URL_MAX];
    if (MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, SLACK_WEBHOOK_URL_MAX) <= 0) {
        obs_log(LOG_WARNING, "dispatcher: slack webhook URL could not be converted");
        return false;
    }

    wchar_t host[256] = {0};
    wchar_t path[1024] = {0};
    URL_COMPONENTS components = {0};
    components.dwStructSize = sizeof(components);
    components.lpszHostName = host;
    components.dwHostNameLength = ARRAYSIZE(host);
    components.lpszUrlPath = path;
    components.dwUrlPathLength = ARRAYSIZE(path);
    components.dwSchemeLength = (DWORD)-1;

    if (!WinHttpCrackUrl(wurl, 0, 0, &components)) {
        obs_log(LOG_WARNING, "dispatcher: could not parse slack webhook URL (%lu)", GetLastError());
        return false;
    }

    bool use_https = (components.nScheme == INTERNET_SCHEME_HTTPS);

    HINTERNET session = WinHttpOpen(L"OBS-SignalMonitor/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        return false;
    }

    HINTERNET connect = WinHttpConnect(session, host, components.nPort, 0);
    if (!connect) {
        WinHttpCloseHandle(session);
        return false;
    }

    DWORD request_flags = use_https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = WinHttpOpenRequest(connect, L"POST", path, NULL, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, request_flags);
    if (!request) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return false;
    }

    const wchar_t *headers = L"Content-Type: application/json";
    BOOL sent = WinHttpSendRequest(request, headers, (DWORD)-1, (LPVOID)payload,
        (DWORD)strlen(payload), (DWORD)strlen(payload), 0);

    if (sent && WinHttpReceiveResponse(request, NULL)) {
        DWORD status_code = 0;
        DWORD size = sizeof(status_code);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_FLAG_NUMBER | WINHTTP_QUERY_STATUS_CODE,
            WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &size, WINHTTP_NO_HEADER_INDEX);
        success = (status_code >= 200 && status_code < 300);
        if (!success) {
            obs_log(LOG_WARNING, "dispatcher: slack webhook responded with status %lu", status_code);
        }
    } else {
        obs_log(LOG_WARNING, "dispatcher: slack webhook request failed (%lu)", GetLastError());
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return success;
}

static unsigned __stdcall slack_worker_thread_proc(void *param)
{
    UNUSED_PARAMETER(param);

    EnterCriticalSection(&slack_queue_lock);
    while (slack_thread_running) {
        while (slack_queue_count == 0 && slack_thread_running) {
            SleepConditionVariableCS(&slack_queue_cond, &slack_queue_lock, INFINITE);
        }
        if (!slack_thread_running) {
            break;
        }

        char *message = slack_queue[slack_queue_head];
        slack_queue_head = (slack_queue_head + 1) % SLACK_QUEUE_CAPACITY;
        slack_queue_count--;
        LeaveCriticalSection(&slack_queue_lock);

        char webhook_url_copy[SLACK_WEBHOOK_URL_MAX];
        EnterCriticalSection(&slack_config_lock);
        strncpy(webhook_url_copy, g_slack_config.webhook_url, sizeof(webhook_url_copy) - 1);
        webhook_url_copy[sizeof(webhook_url_copy) - 1] = '\0';
        LeaveCriticalSection(&slack_config_lock);

        if (webhook_url_copy[0] != '\0') {
            obs_log(LOG_INFO, "dispatcher: sending slack message: %s", message);
            bool success = slack_send_webhook(webhook_url_copy, message);
            if (!success) {
                obs_log(LOG_WARNING, "dispatcher: failed to send slack message");
            }
        } else {
            obs_log(LOG_WARNING, "dispatcher: no webhook URL configured, dropping message: %s", message);
        }
        bfree(message);

        EnterCriticalSection(&slack_queue_lock);
    }
    LeaveCriticalSection(&slack_queue_lock);

    return 0;
}

static void slack_notify_alarm_change(const char *source_name, const char *alarm_type, bool is_alarm)
{
    bool should_send;
    char extra_copy[SLACK_EXTRA_TEXT_MAX];

    EnterCriticalSection(&slack_config_lock);
    should_send = g_slack_config.enabled && g_slack_config.webhook_url[0] != '\0';
    strncpy(extra_copy, g_slack_config.extra_text, sizeof(extra_copy) - 1);
    extra_copy[sizeof(extra_copy) - 1] = '\0';
    LeaveCriticalSection(&slack_config_lock);

    if (!should_send) {
        return;
    }

    char message[512];
    _snprintf_s(message, sizeof(message), _TRUNCATE, "%s *%s alarm %s* on source \"%s\"%s%s",
        is_alarm ? ":red_circle:" : ":large_green_circle:",
        alarm_type,
        is_alarm ? "triggered" : "cleared",
        source_name,
        extra_copy[0] ? " -- " : "",
        extra_copy);

    slack_enqueue_message(message);
}

static SOCKET make_listen_socket(const char *port)
{
    struct addrinfo hints = {0};
    struct addrinfo *result = NULL;
    int status;
    SOCKET listen_socket = INVALID_SOCKET;

    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    status = getaddrinfo(NULL, port, &hints, &result);
    if (status != 0) {
        obs_log(LOG_WARNING, "dispatcher: getaddrinfo failed: %s", gai_strerrorA(status));
        return INVALID_SOCKET;
    }

    listen_socket = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (listen_socket == INVALID_SOCKET) {
        obs_log(LOG_WARNING, "dispatcher: socket failed: %d", WSAGetLastError());
        freeaddrinfo(result);
        return INVALID_SOCKET;
    }

    int opt = 1;
    setsockopt(listen_socket, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));

    if (bind(listen_socket, result->ai_addr, (int)result->ai_addrlen) == SOCKET_ERROR) {
        obs_log(LOG_WARNING, "dispatcher: bind failed: %d", WSAGetLastError());
        closesocket(listen_socket);
        freeaddrinfo(result);
        return INVALID_SOCKET;
    }

    freeaddrinfo(result);

    if (listen(listen_socket, SOMAXCONN) == SOCKET_ERROR) {
        obs_log(LOG_WARNING, "dispatcher: listen failed: %d", WSAGetLastError());
        closesocket(listen_socket);
        return INVALID_SOCKET;
    }

    return listen_socket;
}

static bool serve_static_file(SOCKET client_socket, const char *filename, const char *content_type)
{
    char *file_path = obs_module_file(filename);
    if (!file_path) {
        obs_log(LOG_WARNING, "dispatcher: could not resolve data file '%s'", filename);
        return false;
    }

    FILE *f = fopen(file_path, "rb");
    bfree(file_path);
    if (!f) {
        obs_log(LOG_WARNING, "dispatcher: could not open data file '%s'", filename);
        return false;
    }

    fseek(f, 0, SEEK_END);
    long file_size = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (file_size < 0) {
        fclose(f);
        return false;
    }

    char *file_contents = bzalloc((size_t)file_size);
    size_t read_bytes = fread(file_contents, 1, (size_t)file_size, f);
    fclose(f);

    if (read_bytes != (size_t)file_size) {
        bfree(file_contents);
        return false;
    }

    char header[512];
    int header_len = _snprintf_s(header, sizeof(header), _TRUNCATE,
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %s\r\n"
        "Cache-Control: no-cache, no-store, must-revalidate\r\n"
        "Connection: close\r\n"
        "Content-Length: %ld\r\n\r\n",
        content_type, file_size);

    send(client_socket, header, header_len, 0);
    send(client_socket, file_contents, (int)file_size, 0);

    bfree(file_contents);
    return true;
}

static struct dispatcher_source_state *dispatcher_find_slot(const char *source_name)
{
    if (!source_name || !*source_name) {
        return NULL;
    }

    struct dispatcher_source_state *fallback = NULL;
    for (size_t i = 0; i < DISPATCHER_MAX_SOURCES; i++) {
        if (dispatcher_sources[i].source_name[0] == '\0') {
            continue;
        }

        if (strcmp(dispatcher_sources[i].source_name, source_name) != 0) {
            continue;
        }

        if (dispatcher_sources[i].filter_source) {
            return &dispatcher_sources[i];
        }

        if (!fallback) {
            fallback = &dispatcher_sources[i];
        }
    }

    return fallback;
}

static struct dispatcher_source_state *dispatcher_find_slot_by_filter(obs_source_t *filter_source)
{
    if (!filter_source) {
        return NULL;
    }

    for (size_t i = 0; i < DISPATCHER_MAX_SOURCES; i++) {
        if (dispatcher_sources[i].filter_source == filter_source) {
            return &dispatcher_sources[i];
        }
    }

    return NULL;
}

static struct dispatcher_source_state *dispatcher_get_or_create_slot(const char *source_name, bool make_active)
{
    struct dispatcher_source_state *slot = dispatcher_find_slot(source_name);
    if (slot) {
        if (make_active) {
            slot->active = true;
        }
        return slot;
    }

    for (size_t i = 0; i < DISPATCHER_MAX_SOURCES; i++) {
        if (!dispatcher_sources[i].registered && !dispatcher_sources[i].active) {
            slot = &dispatcher_sources[i];
            slot->active = make_active;
            slot->registered = true;
            strncpy(slot->source_name, source_name, sizeof(slot->source_name) - 1);
            slot->source_name[sizeof(slot->source_name) - 1] = '\0';
            slot->audio_silence_threshold_dbfs = -60;
            slot->audio_silence_duration_seconds = 3;
            return slot;
        }
    }

    return NULL;
}

static bool slack_wanted(obs_source_t *filter_source, const char *key)
{
    obs_data_t *settings = obs_source_get_settings(filter_source);
    bool wanted = obs_data_get_bool(settings, key);
    obs_data_release(settings);
    return wanted;
}


static void build_json(char *buffer, size_t buffer_size)
{
    EnterCriticalSection(&dispatcher_state_lock);
    size_t offset = 0;
    offset += _snprintf_s(buffer + offset, buffer_size - offset, _TRUNCATE, "[");
    for (size_t i = 0; i < DISPATCHER_MAX_SOURCES; i++) {
        if (!dispatcher_sources[i].active) {
            continue;
        }

        const struct dispatcher_source_state *src = &dispatcher_sources[i];
        const char *format_name = "unknown";
        switch (src->result.format) {
        case DETECTION_FORMAT_I420: format_name = "I420"; break;
        case DETECTION_FORMAT_I422: format_name = "I422"; break;
        case DETECTION_FORMAT_I444: format_name = "I444"; break;
        case DETECTION_FORMAT_NV12: format_name = "NV12"; break;
        case DETECTION_FORMAT_YUY2: format_name = "YUY2"; break;
        case DETECTION_FORMAT_RGBA: format_name = "RGBA"; break;
        case DETECTION_FORMAT_BGRA: format_name = "BGRA"; break;
        case DETECTION_FORMAT_BGRX: format_name = "BGRX"; break;
        case DETECTION_FORMAT_UYVY: format_name = "UYVY"; break;
        case DETECTION_FORMAT_V210: format_name = "V210"; break;
        default: break;
        }

        const char *is_black = src->result.is_black ? "true" : "false";
        const char *freeze_check_valid = src->result.freeze_check_valid ? "true" : "false";
        const char *frames_match = src->result.frames_match ? "true" : "false";
        const char *freeze_detected = src->result.freeze_detected ? "true" : "false";
        const char *black_detected = src->result.black_detected ? "true" : "false";
        const char *audio_valid = src->audio_result.valid ? "true" : "false";
        const char *is_silent = src->audio_result.is_silent ? "true" : "false";
        const char *silence_detected = src->audio_result.silence_detected ? "true" : "false";

        if (offset < buffer_size - 1) {
            offset += _snprintf_s(buffer + offset, buffer_size - offset, _TRUNCATE,
                "%s{\"source\":\"%s\",\"format\":\"%s\",\"luma_average\":%llu,"
                "\"is_black\":%s,\"freeze_check_valid\":%s,\"frames_match\":%s,\"freeze_detected\":%s,\"black_detected\":%s,"
                "\"freeze_elapsed_ns\":%llu,\"black_elapsed_ns\":%llu,\"black_threshold\":%u,\"freeze_pixel_diff_threshold\":%u,"
                "\"freeze_match_percent\":%u,\"freeze_duration_seconds\":%llu,\"black_duration_seconds\":%llu,"
                "\"audio_valid\":%s,\"audio_level_dbfs\":%.1f,\"is_silent\":%s,\"silence_detected\":%s,"
                "\"silence_elapsed_ns\":%llu,\"audio_silence_threshold_dbfs\":%d,\"audio_silence_duration_seconds\":%llu,"
                "\"slack_freeze\":%s,\"slack_black\":%s,\"slack_silence\":%s}",
                (offset > 1) ? "," : "",
                src->source_name,
                format_name,
                src->result.luma_average,
                is_black,
                freeze_check_valid,
                frames_match,
                freeze_detected,
                black_detected,
                src->result.freeze_elapsed_ns,
                src->result.black_elapsed_ns,
                src->black_threshold,
                src->freeze_pixel_diff_threshold,
                src->freeze_match_percent,
                src->freeze_duration_seconds,
                src->black_duration_seconds,
                audio_valid,
                src->audio_result.level_dbfs,
                is_silent,
                silence_detected,
                src->audio_result.silence_elapsed_ns,
                src->audio_silence_threshold_dbfs,
                src->audio_silence_duration_seconds,
                slack_wanted(src->filter_source, "slack_freeze") ? "true" : "false",
                slack_wanted(src->filter_source, "slack_black") ? "true" : "false",
                slack_wanted(src->filter_source, "slack_silence") ? "true" : "false");
        }
    }
    if (offset < buffer_size - 1) {
        offset += _snprintf_s(buffer + offset, buffer_size - offset, _TRUNCATE, "]");
    }
    LeaveCriticalSection(&dispatcher_state_lock);
}

static bool extract_json_string(const char *body, const char *key, char *out, size_t out_size)
{
    if (!body || !key || !out || out_size == 0) {
        return false;
    }

    char needle[64];
    int written = _snprintf_s(needle, sizeof(needle), _TRUNCATE, "\"%s\"", key);
    if (written <= 0) {
        return false;
    }

    const char *key_pos = strstr(body, needle);
    if (!key_pos) {
        return false;
    }

    const char *value_pos = strchr(key_pos, ':');
    if (!value_pos) {
        return false;
    }

    value_pos++;
    while (*value_pos != '\0' && isspace((unsigned char)*value_pos)) {
        value_pos++;
    }

    if (*value_pos != '"') {
        return false;
    }

    value_pos++;
    const char *end = strchr(value_pos, '"');
    if (!end) {
        return false;
    }

    size_t len = (size_t)(end - value_pos);
    if (len >= out_size) {
        len = out_size - 1;
    }

    memcpy(out, value_pos, len);
    out[len] = '\0';
    return true;
}

static bool extract_json_int(const char *body, const char *key, int *out_value)
{
    if (!body || !key || !out_value) {
        return false;
    }

    char needle[64];
    int written = _snprintf_s(needle, sizeof(needle), _TRUNCATE, "\"%s\"", key);
    if (written <= 0) {
        return false;
    }

    const char *key_pos = strstr(body, needle);
    if (!key_pos) {
        return false;
    }

    const char *value_pos = strchr(key_pos, ':');
    if (!value_pos) {
        return false;
    }

    value_pos++;
    while (*value_pos != '\0' && isspace((unsigned char)*value_pos)) {
        value_pos++;
    }

    char *end = NULL;
    long value = strtol(value_pos, &end, 10);
    if (end == value_pos) {
        return false;
    }

    *out_value = (int)value;
    return true;
}

static bool extract_json_bool(const char *body, const char *key, bool *out_value)
{
    if (!body || !key || !out_value) {
        return false;
    }

    char needle[64];
    int written = _snprintf_s(needle, sizeof(needle), _TRUNCATE, "\"%s\"", key);
    if (written <= 0) {
        return false;
    }

    const char *key_pos = strstr(body, needle);
    if (!key_pos) {
        return false;
    }

    const char *value_pos = strchr(key_pos, ':');
    if (!value_pos) {
        return false;
    }

    value_pos++;
    while (*value_pos != '\0' && isspace((unsigned char)*value_pos)) {
        value_pos++;
    }

    if (strncmp(value_pos, "true", 4) == 0) {
        *out_value = true;
        return true;
    }
    if (strncmp(value_pos, "false", 5) == 0) {
        *out_value = false;
        return true;
    }

    return false;
}

static bool validate_setting_value(const char *setting_name, int value)
{
    if (strcmp(setting_name, "black_threshold") == 0) {
        return value >= 0 && value <= 255;
    }
    if (strcmp(setting_name, "black_duration_seconds") == 0) {
        return value >= 1 && value <= 60;
    }
    if (strcmp(setting_name, "freeze_pixel_diff_threshold") == 0) {
        return value >= 0 && value <= 255;
    }
    if (strcmp(setting_name, "freeze_match_percent") == 0) {
        return value >= 90 && value <= 100;
    }
    if (strcmp(setting_name, "freeze_duration_seconds") == 0 ||
        strcmp(setting_name, "freeze_detection_duration_seconds") == 0) {
        return value >= 1 && value <= 60;
    }
    if (strcmp(setting_name, "audio_silence_threshold_dbfs") == 0) {
        return value >= -96 && value <= 0;
    }
    if (strcmp(setting_name, "audio_silence_duration_seconds") == 0) {
        return value >= 1 && value <= 60;
    }
    if (strncmp(setting_name, "slack_", 6) == 0) {
        return value == 0 || value == 1;
    }
    return false;
}

static void dispatcher_apply_settings_update(void *param)
{
    struct dispatcher_settings_update_task *task = param;
    if (!task || !task->filter_source) {
        return;
    }

    obs_data_t *settings = obs_source_get_settings(task->filter_source);
    if (!settings) {
        bfree(task);
        return;
    }

    obs_data_t *updated_settings = obs_data_create();
    obs_data_apply(updated_settings, settings);

    if (task->setting_name) {
        if (strcmp(task->setting_name, "black_threshold") == 0) {
            obs_data_set_int(updated_settings, "black_threshold", task->setting_value);
        } else if (strcmp(task->setting_name, "black_duration_seconds") == 0) {
            obs_data_set_int(updated_settings, "black_duration_seconds", task->setting_value);
        } else if (strcmp(task->setting_name, "freeze_pixel_diff_threshold") == 0) {
            obs_data_set_int(updated_settings, "freeze_pixel_diff_threshold", task->setting_value);
        } else if (strcmp(task->setting_name, "freeze_match_percent") == 0) {
            obs_data_set_int(updated_settings, "freeze_match_percent", task->setting_value);
        } else if (strcmp(task->setting_name, "freeze_detection_duration_seconds") == 0 ||
            strcmp(task->setting_name, "freeze_duration_seconds") == 0) {
            obs_data_set_int(updated_settings, "freeze_detection_duration_seconds", task->setting_value);
        } else if (strcmp(task->setting_name, "audio_silence_threshold_dbfs") == 0) {
            obs_data_set_int(updated_settings, "audio_silence_threshold_dbfs", task->setting_value);
        } else if (strcmp(task->setting_name, "audio_silence_duration_seconds") == 0) {
            obs_data_set_int(updated_settings, "audio_silence_duration_seconds", task->setting_value);
        } else if (strncmp(task->setting_name, "slack_", 6) == 0) {
            obs_data_set_bool(updated_settings, task->setting_name, task->setting_value != 0); 
        }
    }

    obs_log(LOG_INFO, "dispatcher: applying update to filter source (%s=%d)", task->setting_name ? task->setting_name : "<none>", task->setting_value);
    obs_source_update(task->filter_source, updated_settings);
    obs_data_release(updated_settings);
    bfree(task);
}

static bool get_http_header_value(const char *request, const char *headers_end,
    const char *header_name, char *value, size_t value_size)
{
    const char *line = strstr(request, "\r\n");
    if (!line) {
        return false;
    }
    line += 2;

    const size_t name_length = strlen(header_name);
    while (line < headers_end) {
        const char *line_end = strstr(line, "\r\n");
        if (!line_end || line_end > headers_end) {
            return false;
        }

        const char *colon = memchr(line, ':', (size_t)(line_end - line));
        if (colon && (size_t)(colon - line) == name_length &&
            _strnicmp(line, header_name, name_length) == 0) {
            const char *value_start = colon + 1;
            while (value_start < line_end && (*value_start == ' ' || *value_start == '\t')) {
                value_start++;
            }

            const char *value_end = line_end;
            while (value_end > value_start && (value_end[-1] == ' ' || value_end[-1] == '\t')) {
                value_end--;
            }

            size_t length = (size_t)(value_end - value_start);
            if (length >= value_size) {
                return false;
            }
            memcpy(value, value_start, length);
            value[length] = '\0';
            return true;
        }

        line = line_end + 2;
    }

    return false;
}

enum chunk_line_result {
    CHUNK_LINE_INVALID = -1,
    CHUNK_LINE_INCOMPLETE = 0,
    CHUNK_LINE_VALID = 1,
};

static enum chunk_line_result parse_chunk_size_line(const char *body, size_t available,
    size_t *line_length, size_t *chunk_size)
{
    size_t end = 0;
    while (end + 1 < available && !(body[end] == '\r' && body[end + 1] == '\n')) {
        end++;
    }
    if (end + 1 >= available) {
        return available >= 128 ? CHUNK_LINE_INVALID : CHUNK_LINE_INCOMPLETE;
    }
    if (end == 0 || end >= 128) {
        return CHUNK_LINE_INVALID;
    }

    char line[128];
    memcpy(line, body, end);
    line[end] = '\0';
    char *extension = strchr(line, ';');
    if (extension) {
        *extension = '\0';
    }

    errno = 0;
    char *parsed_end = NULL;
    unsigned long long parsed_size = strtoull(line, &parsed_end, 16);
    if (errno == ERANGE || parsed_end == line || *parsed_end != '\0' ||
        parsed_size > SIZE_MAX) {
        return CHUNK_LINE_INVALID;
    }

    *line_length = end + 2;
    *chunk_size = (size_t)parsed_size;
    return CHUNK_LINE_VALID;
}

enum chunked_body_result {
    CHUNKED_BODY_INVALID = -1,
    CHUNKED_BODY_INCOMPLETE = 0,
    CHUNKED_BODY_COMPLETE = 1,
};

static enum chunked_body_result inspect_chunked_body(const char *body, size_t available,
    size_t body_capacity, size_t *framed_length)
{
    size_t offset = 0;
    size_t decoded_length = 0;

    while (offset < available) {
        size_t line_length = 0;
        size_t chunk_size = 0;
        enum chunk_line_result line_result =
            parse_chunk_size_line(body + offset, available - offset, &line_length, &chunk_size);
        if (line_result == CHUNK_LINE_INCOMPLETE) {
            return CHUNKED_BODY_INCOMPLETE;
        }
        if (line_result == CHUNK_LINE_INVALID) {
            return CHUNKED_BODY_INVALID;
        }

        offset += line_length;
        if (chunk_size == 0) {
            if (available - offset < 2) {
                return CHUNKED_BODY_INCOMPLETE;
            }
            if (body[offset] == '\r' && body[offset + 1] == '\n') {
                *framed_length = offset + 2;
                return CHUNKED_BODY_COMPLETE;
            }
            for (size_t i = offset; i + 3 < available; i++) {
                if (body[i] == '\r' && body[i + 1] == '\n' &&
                    body[i + 2] == '\r' && body[i + 3] == '\n') {
                    *framed_length = i + 4;
                    return CHUNKED_BODY_COMPLETE;
                }
            }
            return CHUNKED_BODY_INCOMPLETE;
        }

        if (chunk_size > body_capacity - decoded_length) {
            return CHUNKED_BODY_INVALID;
        }
        if (chunk_size > available - offset || available - offset - chunk_size < 2) {
            return CHUNKED_BODY_INCOMPLETE;
        }
        if (body[offset + chunk_size] != '\r' || body[offset + chunk_size + 1] != '\n') {
            return CHUNKED_BODY_INVALID;
        }

        decoded_length += chunk_size;
        offset += chunk_size + 2;
    }

    return CHUNKED_BODY_INCOMPLETE;
}

static bool decode_chunked_body(char *body, size_t available, size_t body_capacity,
    size_t framed_length, size_t *decoded_length)
{
    size_t read_offset = 0;
    size_t write_offset = 0;

    while (read_offset < framed_length) {
        size_t line_length = 0;
        size_t chunk_size = 0;
        if (parse_chunk_size_line(body + read_offset, framed_length - read_offset,
                &line_length, &chunk_size) != CHUNK_LINE_VALID) {
            return false;
        }

        read_offset += line_length;
        if (chunk_size == 0) {
            break;
        }
        if (chunk_size > body_capacity - write_offset ||
            chunk_size > available - read_offset) {
            return false;
        }

        memmove(body + write_offset, body + read_offset, chunk_size);
        write_offset += chunk_size;
        read_offset += chunk_size + 2;
    }

    body[write_offset] = '\0';
    *decoded_length = write_offset;
    return true;
}

static bool read_http_request(SOCKET client_socket, char *buffer, size_t buffer_size)
{
    size_t total = 0;
    size_t header_length = 0;
    size_t content_length = 0;
    bool headers_parsed = false;
    bool is_chunked = false;

    while (total < buffer_size - 1) {
        int received = recv(client_socket, buffer + total, (int)(buffer_size - 1 - total), 0);
        if (received <= 0) {
            obs_log(LOG_WARNING, "dispatcher: request ended before its body was complete (bytes=%zu)", total);
            return false;
        }

        total += (size_t)received;
        buffer[total] = '\0';

        if (!headers_parsed) {
            char *header_end = strstr(buffer, "\r\n\r\n");
            if (!header_end) {
                continue;
            }

            header_length = (size_t)(header_end - buffer) + 4;
            char content_length_value[32];
            char transfer_encoding[64];
            bool has_content_length = get_http_header_value(
                buffer, header_end, "Content-Length", content_length_value, sizeof(content_length_value));
            bool has_transfer_encoding = get_http_header_value(
                buffer, header_end, "Transfer-Encoding", transfer_encoding, sizeof(transfer_encoding));

            if (has_content_length && has_transfer_encoding) {
                obs_log(LOG_WARNING, "dispatcher: request includes both Content-Length and Transfer-Encoding");
                return false;
            }

            if (has_transfer_encoding) {
                if (_stricmp(transfer_encoding, "chunked") != 0) {
                    obs_log(LOG_WARNING, "dispatcher: unsupported Transfer-Encoding '%s'", transfer_encoding);
                    return false;
                }
                is_chunked = true;
            } else if (has_content_length) {
                errno = 0;
                char *parsed_end = NULL;
                unsigned long long parsed_length = strtoull(content_length_value, &parsed_end, 10);
                while (parsed_end && (*parsed_end == ' ' || *parsed_end == '\t')) {
                    parsed_end++;
                }
                if (errno == ERANGE || parsed_end == content_length_value ||
                    !parsed_end || *parsed_end != '\0' ||
                    parsed_length > buffer_size - header_length - 1) {
                    obs_log(LOG_WARNING, "dispatcher: invalid Content-Length '%s'", content_length_value);
                    return false;
                }
                content_length = (size_t)parsed_length;
            } else {
                return true;
            }

            headers_parsed = true;
        }

        if (is_chunked) {
            size_t framed_length = 0;
            size_t body_capacity = buffer_size - header_length - 1;
            enum chunked_body_result body_result = inspect_chunked_body(
                buffer + header_length, total - header_length, body_capacity, &framed_length);
            if (body_result == CHUNKED_BODY_INVALID) {
                obs_log(LOG_WARNING, "dispatcher: invalid chunked request body");
                return false;
            }
            if (body_result == CHUNKED_BODY_COMPLETE) {
                size_t decoded_length = 0;
                if (!decode_chunked_body(buffer + header_length, total - header_length,
                        body_capacity, framed_length, &decoded_length)) {
                    obs_log(LOG_WARNING, "dispatcher: failed to decode chunked request body");
                    return false;
                }
                buffer[header_length + decoded_length] = '\0';
                return true;
            }
        } else if (total - header_length >= content_length) {
            buffer[header_length + content_length] = '\0';
            return true;
        }
    }

    return false;
}

static void handle_request(SOCKET client_socket)
{
    char request[8192] = {0};
    if (!read_http_request(client_socket, request, sizeof(request))) {
        const char *body = "{\"error\":\"Malformed or incomplete HTTP request\"}";
        char response[256];
        int length = _snprintf_s(response, sizeof(response), _TRUNCATE,
            "HTTP/1.1 400 Bad Request\r\n"
            "Content-Type: application/json; charset=UTF-8\r\n"
            "Connection: close\r\n"
            "Content-Length: %zu\r\n\r\n"
            "%s",
            strlen(body), body);
        if (length > 0) {
            send(client_socket, response, length, 0);
        }
        closesocket(client_socket);
        return;
    }

    char method[16] = {0};
    char path[256] = {0};
    const char *request_line_end = strstr(request, "\r\n");
    const char *method_end = strchr(request, ' ');
    if (request_line_end && method_end && method_end < request_line_end) {
        size_t method_length = (size_t)(method_end - request);
        const char *path_start = method_end + 1;
        const char *path_end = memchr(path_start, ' ', (size_t)(request_line_end - path_start));
        if (path_end) {
            size_t path_length = (size_t)(path_end - path_start);
            if (method_length < sizeof(method) && path_length < sizeof(path)) {
                memcpy(method, request, method_length);
                memcpy(path, path_start, path_length);
            }
        }
    }

    if (method[0] && path[0]) {
        if (strcmp(method, "GET") == 0) {
            if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
                if (serve_static_file(client_socket, "index.html", "text/html; charset=UTF-8")) {
                    closesocket(client_socket);
                    return;
                }
            } else if (strcmp(path, "/style.css") == 0) {
                if (serve_static_file(client_socket, "style.css", "text/css")) {
                    closesocket(client_socket);
                    return;
                }
            } else if (strcmp(path, "/app.js") == 0) {
                if (serve_static_file(client_socket, "app.js", "application/javascript")) {
                    closesocket(client_socket);
                    return;
                }
            } else if (strcmp(path, "/status") == 0) {
                char json[16384];
                build_json(json, sizeof(json));
                size_t content_len = strlen(json);
                char response[sizeof(json) + 512];
                int length = _snprintf_s(response, sizeof(response), _TRUNCATE,
                    RESPONSE_JSON_TEMPLATE, content_len, json);
                if (length > 0) {
                    send(client_socket, response, length, 0);
                }
                closesocket(client_socket);
                return;
            } else if (strcmp(path, "/slack-config") == 0) {
                bool enabled;
                bool configured;
                char webhook_copy[SLACK_WEBHOOK_URL_MAX];
                char extra_copy[SLACK_EXTRA_TEXT_MAX];

                EnterCriticalSection(&slack_config_lock);
                enabled = g_slack_config.enabled;
                configured = g_slack_config.webhook_url[0] != '\0';
                strncpy(webhook_copy, g_slack_config.webhook_url, sizeof(webhook_copy) - 1);
                webhook_copy[sizeof(webhook_copy) - 1] = '\0';
                strncpy(extra_copy, g_slack_config.extra_text, sizeof(extra_copy) - 1);
                extra_copy[sizeof(extra_copy) - 1] = '\0';
                LeaveCriticalSection(&slack_config_lock);

                char masked_webhook[SLACK_WEBHOOK_URL_MAX];
                slack_mask_webhook_url(webhook_copy, masked_webhook, sizeof(masked_webhook));
                char escaped_webhook[SLACK_WEBHOOK_URL_MAX * 2];
                json_append_escaped(escaped_webhook, sizeof(escaped_webhook), 0, masked_webhook);
                char escaped_extra[SLACK_EXTRA_TEXT_MAX * 2];
                json_append_escaped(escaped_extra, sizeof(escaped_extra), 0, extra_copy);

                char json[SLACK_WEBHOOK_URL_MAX * 2 + SLACK_EXTRA_TEXT_MAX * 2 + 256];
                int length = _snprintf_s(json, sizeof(json), _TRUNCATE,
                    "{\"enabled\":%s,\"webhook_configured\":%s,\"webhook_display\":\"%s\",\"extra_text\":\"%s\"}",
                    enabled ? "true" : "false",
                    configured ? "true" : "false",
                    escaped_webhook,
                    escaped_extra);

                char response[sizeof(json) + 512];
                int resp_len = _snprintf_s(response, sizeof(response), _TRUNCATE, RESPONSE_JSON_TEMPLATE,
                    (size_t)length, json);
                if (resp_len > 0) {
                    send(client_socket, response, resp_len, 0);
                }
                closesocket(client_socket);
                return;
            } else if (strcmp(path, "/slack-webhook") == 0) {
                char webhook_copy[SLACK_WEBHOOK_URL_MAX];
                EnterCriticalSection(&slack_config_lock);
                strncpy(webhook_copy, g_slack_config.webhook_url, sizeof(webhook_copy) - 1);
                webhook_copy[sizeof(webhook_copy) - 1] = '\0';
                LeaveCriticalSection(&slack_config_lock);

                char escaped_webhook[SLACK_WEBHOOK_URL_MAX * 2];
                json_append_escaped(escaped_webhook, sizeof(escaped_webhook), 0, webhook_copy);
                char json[SLACK_WEBHOOK_URL_MAX * 2 + 32];
                int length = _snprintf_s(json, sizeof(json), _TRUNCATE,
                    "{\"webhook_url\":\"%s\"}", escaped_webhook);

                char response[sizeof(json) + 512];
                int resp_len = _snprintf_s(response, sizeof(response), _TRUNCATE, RESPONSE_JSON_TEMPLATE,
                    (size_t)length, json);
                if (resp_len > 0) {
                    send(client_socket, response, resp_len, 0);
                }
                closesocket(client_socket);
                return;
            }
        } else if (strcmp(method, "POST") == 0) {
            if (strcmp(path, "/settings") == 0) {
                char *body = strstr(request, "\r\n\r\n");
                if (!body) {
                    closesocket(client_socket);
                    return;
                }
                body += 4;

                char source_name[128] = {0};
                char setting_name[64] = {0};
                int value = 0;
                bool have_source = extract_json_string(body, "source", source_name, sizeof(source_name));
                bool have_setting = extract_json_string(body, "setting", setting_name, sizeof(setting_name));
                bool have_value = extract_json_int(body, "value", &value);
                obs_log(LOG_INFO, "dispatcher: parsed POST body source='%s' setting='%s' value=%d", source_name, setting_name, value);
                if (!have_source || !have_setting || !have_value || !validate_setting_value(setting_name, value)) {
                    const char *error_body = "{\"success\":false,\"error\":\"Invalid settings request\"}";
                    char response[384];
                    size_t content_len = strlen(error_body);
                    int length = _snprintf_s(response, sizeof(response), _TRUNCATE,
                        "HTTP/1.1 400 Bad Request\r\n"
                        "Content-Type: application/json; charset=UTF-8\r\n"
                        "Connection: close\r\n"
                        "Content-Length: %zu\r\n\r\n"
                        "%s",
                        content_len, error_body);
                    if (length > 0) {
                        send(client_socket, response, length, 0);
                    }
                    closesocket(client_socket);
                    return;
                }

                EnterCriticalSection(&dispatcher_state_lock);
                struct dispatcher_source_state *slot = dispatcher_find_slot(source_name);
                if (!slot) {
                    slot = dispatcher_get_or_create_slot(source_name, false);
                }

                if (slot && slot->filter_source) {
                    obs_log(LOG_INFO, "dispatcher: routing setting '%s'=%d to source '%s'",
                        setting_name, value, source_name);
                } else if (slot) {
                    obs_log(LOG_WARNING, "dispatcher: matched slot for '%s' but filter source is not attached yet", source_name);
                } else {
                    obs_log(LOG_WARNING, "dispatcher: no registered filter slot for source '%s'", source_name);
                }

                if (slot && slot->filter_source) {
                    bool should_update = false;
                    const char *settings_key = NULL;

                    if (strcmp(setting_name, "black_threshold") == 0) {
                        settings_key = "black_threshold";
                        slot->black_threshold = (uint8_t)value;
                        should_update = true;
                    } else if (strcmp(setting_name, "black_duration_seconds") == 0) {
                        settings_key = "black_duration_seconds";
                        slot->black_duration_seconds = (uint64_t)value;
                        should_update = true;
                    } else if (strcmp(setting_name, "freeze_pixel_diff_threshold") == 0) {
                        settings_key = "freeze_pixel_diff_threshold";
                        slot->freeze_pixel_diff_threshold = (uint8_t)value;
                        should_update = true;
                    } else if (strcmp(setting_name, "freeze_match_percent") == 0) {
                        settings_key = "freeze_match_percent";
                        slot->freeze_match_percent = (uint8_t)value;
                        should_update = true;
                    } else if (strcmp(setting_name, "freeze_duration_seconds") == 0 ||
                        strcmp(setting_name, "freeze_detection_duration_seconds") == 0) {
                        settings_key = "freeze_detection_duration_seconds";
                        slot->freeze_duration_seconds = (uint64_t)value;
                        should_update = true;
                    } else if (strcmp(setting_name, "audio_silence_threshold_dbfs") == 0) {
                        settings_key = "audio_silence_threshold_dbfs";
                        slot->audio_silence_threshold_dbfs = value;
                        should_update = true;
                    } else if (strcmp(setting_name, "audio_silence_duration_seconds") == 0) {
                        settings_key = "audio_silence_duration_seconds";
                        slot->audio_silence_duration_seconds = (uint64_t)value;
                        should_update = true;
                    } else if (strcmp(setting_name, "slack_freeze") == 0) {
                        settings_key = "slack_freeze";
                        should_update = true;
                    } else if (strcmp(setting_name, "slack_black") == 0) {
                        settings_key = "slack_black";
                        should_update = true;
                    } else if (strcmp(setting_name, "slack_silence") == 0) {
                        settings_key = "slack_silence";
                        should_update = true;
                    }

                    if (should_update) {
                        struct dispatcher_settings_update_task *task = bmalloc(sizeof(*task));
                        task->filter_source = slot->filter_source;
                        task->setting_name = settings_key;
                        task->setting_value = value;
                        obs_queue_task(OBS_TASK_UI, dispatcher_apply_settings_update, task, false);
                    }
                }
                LeaveCriticalSection(&dispatcher_state_lock);

                const char *ok_body = "{\"success\":true}";
                char response[256];
                size_t content_len = strlen(ok_body);
                int length = _snprintf_s(response, sizeof(response), _TRUNCATE,
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json; charset=UTF-8\r\n"
                    "Cache-Control: no-cache, no-store, must-revalidate\r\n"
                    "Connection: close\r\n"
                    "Content-Length: %zu\r\n\r\n"
                    "%s",
                    content_len, ok_body);
                if (length > 0) {
                    send(client_socket, response, length, 0);
                }
                closesocket(client_socket);
                return;

            } else if (strcmp(path, "/slack-config") == 0) {
                char *body = strstr(request, "\r\n\r\n");
                if (!body) {
                    closesocket(client_socket);
                    return;
                }
                body += 4;

                // Parse the JSON body using OBS's built-in JSON parser
                obs_data_t *json_body = obs_data_create_from_json(body);
                if (json_body) {
                    bool enabled = false;
                    const char *webhook = NULL;
                    const char *extra = NULL;

                    enabled = obs_data_get_bool(json_body, "enabled");
                    webhook = obs_data_get_string(json_body, "webhook_url");
                    extra = obs_data_get_string(json_body, "extra_text");

                    EnterCriticalSection(&slack_config_lock);
                    g_slack_config.enabled = enabled;
                    if (webhook && webhook[0] != '\0') {
                        strncpy(g_slack_config.webhook_url, webhook, sizeof(g_slack_config.webhook_url) - 1);
                        g_slack_config.webhook_url[sizeof(g_slack_config.webhook_url) - 1] = '\0';
                    }
                    if (extra) {
                        strncpy(g_slack_config.extra_text, extra, sizeof(g_slack_config.extra_text) - 1);
                        g_slack_config.extra_text[sizeof(g_slack_config.extra_text) - 1] = '\0';
                    }
                    LeaveCriticalSection(&slack_config_lock);

                    slack_config_save();
                    obs_data_release(json_body);

                    obs_log(LOG_INFO, "dispatcher: slack config updated (enabled=%d, webhook_configured=%d)",
                        g_slack_config.enabled, g_slack_config.webhook_url[0] != '\0');
                } else {
                    obs_log(LOG_WARNING, "dispatcher: failed to parse slack config JSON");
                }

                // Send response
                const char *ok_body = "{\"success\":true}";
                char response[512];
                size_t content_len = strlen(ok_body);
                int length = _snprintf_s(response, sizeof(response), _TRUNCATE,
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json; charset=UTF-8\r\n"
                    "Cache-Control: no-cache, no-store, must-revalidate\r\n"
                    "Connection: close\r\n"
                    "Content-Length: %zu\r\n\r\n"
                    "%s",
                    content_len, ok_body);
                if (length > 0) {
                    send(client_socket, response, length, 0);
                }
                closesocket(client_socket);
                return;

            } else if (strcmp(path, "/slack-test") == 0) {
                bool configured;
                char extra_copy[SLACK_EXTRA_TEXT_MAX];

                EnterCriticalSection(&slack_config_lock);
                configured = g_slack_config.webhook_url[0] != '\0';
                strncpy(extra_copy, g_slack_config.extra_text, sizeof(extra_copy) - 1);
                extra_copy[sizeof(extra_copy) - 1] = '\0';
                LeaveCriticalSection(&slack_config_lock);

                if (!configured) {
                    const char *err_body = "{\"success\":false,\"error\":\"webhook not configured\"}";
                    char response[512];
                    size_t content_len = strlen(err_body);
                    int length = _snprintf_s(response, sizeof(response), _TRUNCATE,
                        "HTTP/1.1 400 Bad Request\r\n"
                        "Content-Type: application/json; charset=UTF-8\r\n"
                        "Connection: close\r\n"
                        "Content-Length: %zu\r\n\r\n"
                        "%s",
                        content_len, err_body);
                    if (length > 0) {
                        send(client_socket, response, length, 0);
                    }
                    closesocket(client_socket);
                    return;
                }

                char test_message[400];
                _snprintf_s(test_message, sizeof(test_message), _TRUNCATE,
                    ":test_tube: Signal Probe test message%s%s",
                    extra_copy[0] ? " -- " : "", extra_copy);
                slack_enqueue_message(test_message);

                const char *ok_body = "{\"success\":true}";
                char response[512];
                size_t content_len = strlen(ok_body);
                int length = _snprintf_s(response, sizeof(response), _TRUNCATE,
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json; charset=UTF-8\r\n"
                    "Cache-Control: no-cache, no-store, must-revalidate\r\n"
                    "Connection: close\r\n"
                    "Content-Length: %zu\r\n\r\n"
                    "%s",
                    content_len, ok_body);
                if (length > 0) {
                    send(client_socket, response, length, 0);
                }
                closesocket(client_socket);
                return;
            }
        }
    }

    // Unknown route or a static file failed to load: respond 404
    const char *not_found_body = "404 Not Found";
    char response[256];
    int length = _snprintf_s(response, sizeof(response), _TRUNCATE,
        "HTTP/1.1 404 Not Found\r\n"
        "Content-Type: text/plain\r\n"
        "Connection: close\r\n"
        "Content-Length: %zu\r\n\r\n"
        "%s",
        strlen(not_found_body), not_found_body);
    if (length > 0) {
        send(client_socket, response, length, 0);
    }
    closesocket(client_socket);
}

bool dispatcher_start(void)
{
    InitializeCriticalSection(&dispatcher_state_lock);
    dispatcher_reset();

    InitializeCriticalSection(&slack_config_lock);
    InitializeCriticalSection(&slack_queue_lock);
    InitializeConditionVariable(&slack_queue_cond);
    slack_config_load();

    slack_thread_running = true;
    slack_thread_handle = (HANDLE)_beginthreadex(NULL, 0, slack_worker_thread_proc, NULL, 0, NULL);
    if (!slack_thread_handle) {
        obs_log(LOG_WARNING, "dispatcher: failed to start slack worker thread");
        slack_thread_running = false;
    }

    WSADATA wsa_data;
    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
        obs_log(LOG_WARNING, "dispatcher: WSAStartup failed");
        return false;
    }

    server_socket = make_listen_socket(DISPATCHER_PORT);
    if (server_socket == INVALID_SOCKET) {
        WSACleanup();
        return false;
    }

    obs_log(LOG_INFO, "dispatcher: webserver listening on http://localhost:%s/", DISPATCHER_PORT);
    return true;
}

void dispatcher_stop(void)
{
    if (server_socket != INVALID_SOCKET) {
        closesocket(server_socket);
        server_socket = INVALID_SOCKET;
    }
    WSACleanup();

    if (slack_thread_handle) {
        EnterCriticalSection(&slack_queue_lock);
        slack_thread_running = false;
        LeaveCriticalSection(&slack_queue_lock);
        WakeAllConditionVariable(&slack_queue_cond);

        WaitForSingleObject(slack_thread_handle, 2000);
        CloseHandle(slack_thread_handle);
        slack_thread_handle = NULL;
    }

    // Free any messages left queued if the thread didn't drain them in time.
    while (slack_queue_count > 0) {
        bfree(slack_queue[slack_queue_head]);
        slack_queue_head = (slack_queue_head + 1) % SLACK_QUEUE_CAPACITY;
        slack_queue_count--;
    }

    DeleteCriticalSection(&slack_queue_lock);
    DeleteCriticalSection(&slack_config_lock);
    DeleteCriticalSection(&dispatcher_state_lock);
}

void dispatcher_register_filter(obs_source_t *filter_source)
{
    if (!filter_source) {
        return;
    }

    obs_source_t *parent = obs_filter_get_parent(filter_source);
    if (!parent) {
        return;
    }
    const char *source_name = obs_source_get_name(parent);
    if (!source_name || !*source_name) {
        return;
    }

    EnterCriticalSection(&dispatcher_state_lock);
    struct dispatcher_source_state *slot = dispatcher_find_slot_by_filter(filter_source);
    if (!slot) {
        slot = dispatcher_find_slot(source_name);
    }
    if (!slot) {
        slot = dispatcher_get_or_create_slot(source_name, false);
    }

    if (!slot) {
        LeaveCriticalSection(&dispatcher_state_lock);
        return;
    }

    strncpy(slot->source_name, source_name, sizeof(slot->source_name) - 1);
    slot->source_name[sizeof(slot->source_name) - 1] = '\0';
    slot->filter_source = filter_source;
    slot->registered = true;
    slot->active = false;
    obs_log(LOG_INFO, "dispatcher: registered filter for source '%s'", source_name);
    LeaveCriticalSection(&dispatcher_state_lock);
}

void dispatcher_unregister_filter(obs_source_t *filter_source)
{
    if (!filter_source) {
        return;
    }

    EnterCriticalSection(&dispatcher_state_lock);
    for (size_t i = 0; i < DISPATCHER_MAX_SOURCES; i++) {
        struct dispatcher_source_state *slot = &dispatcher_sources[i];
        if (slot->filter_source != filter_source) {
            continue;
        }

        obs_log(LOG_INFO, "dispatcher: unregistered filter for source '%s'", slot->source_name);
        slot->active = false;
        slot->registered = false;
        slot->source_name[0] = '\0';
        slot->filter_source = NULL;
        memset(&slot->result, 0, sizeof(slot->result));
        memset(&slot->audio_result, 0, sizeof(slot->audio_result));
        slot->black_threshold = 0;
        slot->freeze_pixel_diff_threshold = 0;
        slot->freeze_match_percent = 0;
        slot->freeze_duration_seconds = 0;
        slot->black_duration_seconds = 0;
        slot->audio_silence_threshold_dbfs = -60;
        slot->audio_silence_duration_seconds = 3;
        slot->last_freeze_alarm = false;
        slot->last_black_alarm = false;
        slot->last_silence_alarm = false;
    }
    LeaveCriticalSection(&dispatcher_state_lock);
}




void dispatcher_update_detection(const char *source_name,
    obs_source_t *filter_source,
    const struct detection_result *result,
    uint8_t black_threshold,
    uint8_t freeze_pixel_diff_threshold,
    uint8_t freeze_match_percent,
    uint64_t freeze_duration_seconds,
    uint64_t black_duration_seconds)
{
    if (!source_name || !result) {
        return;
    }

    EnterCriticalSection(&dispatcher_state_lock);
    struct dispatcher_source_state *slot = dispatcher_find_slot_by_filter(filter_source);
    if (!slot) {
        slot = dispatcher_find_slot(source_name);
    }
    if (!slot) {
        slot = dispatcher_get_or_create_slot(source_name, true);
    }

    if (!slot) {
        LeaveCriticalSection(&dispatcher_state_lock);
        return;
    }

    strncpy(slot->source_name, source_name, sizeof(slot->source_name) - 1);
    slot->source_name[sizeof(slot->source_name) - 1] = '\0';
    slot->filter_source = filter_source;
    slot->registered = true;
    slot->active = true;
    slot->result = *result;
    slot->black_threshold = black_threshold;
    slot->freeze_pixel_diff_threshold = freeze_pixel_diff_threshold;
    slot->freeze_match_percent = freeze_match_percent;
    slot->freeze_duration_seconds = freeze_duration_seconds;
    slot->black_duration_seconds = black_duration_seconds;

    // Only message Slack on the edge (alarm just started / just cleared),
    // not on every frame while the alarm is held.
    if (result->freeze_detected != slot->last_freeze_alarm) {
        if (slack_wanted(slot->filter_source, "slack_freeze")) {
            slack_notify_alarm_change(slot->source_name, "Freeze", result->freeze_detected);
        }
        slot->last_freeze_alarm = result->freeze_detected;
    }
    if (result->black_detected != slot->last_black_alarm) {
        if (slack_wanted(slot->filter_source, "slack_black")) {
            slack_notify_alarm_change(slot->source_name, "Black", result->black_detected);
        }
        slot->last_black_alarm = result->black_detected;
    }
    LeaveCriticalSection(&dispatcher_state_lock);
}

void dispatcher_update_audio_detection(const char *source_name,
    obs_source_t *filter_source,
    const struct audio_detection_result *result,
    int silence_threshold_dbfs,
    uint64_t silence_duration_seconds)
{
    if (!source_name || !result) {
        return;
    }

    EnterCriticalSection(&dispatcher_state_lock);
    struct dispatcher_source_state *slot = dispatcher_find_slot_by_filter(filter_source);
    if (!slot) {
        slot = dispatcher_find_slot(source_name);
    }
    if (!slot) {
        slot = dispatcher_get_or_create_slot(source_name, true);
    }

    if (!slot) {
        LeaveCriticalSection(&dispatcher_state_lock);
        return;
    }

    strncpy(slot->source_name, source_name, sizeof(slot->source_name) - 1);
    slot->source_name[sizeof(slot->source_name) - 1] = '\0';
    slot->filter_source = filter_source;
    slot->registered = true;
    slot->active = true;
    slot->audio_result = *result;
    slot->audio_silence_threshold_dbfs = silence_threshold_dbfs;
    slot->audio_silence_duration_seconds = silence_duration_seconds;

    if (result->silence_detected != slot->last_silence_alarm) {
        if (slack_wanted(slot->filter_source, "slack_silence")) {
            slack_notify_alarm_change(slot->source_name, "Silence", result->silence_detected);
        }
        slot->last_silence_alarm = result->silence_detected;
    }
    LeaveCriticalSection(&dispatcher_state_lock);
}

void dispatcher_poll(void)
{
    if (server_socket == INVALID_SOCKET) {
        return;
    }

    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(server_socket, &read_fds);

    struct timeval timeout = {0};
    timeout.tv_sec = 0;
    timeout.tv_usec = 1000;

    int result = select((int)server_socket + 1, &read_fds, NULL, NULL, &timeout);
    if (result == SOCKET_ERROR) {
        return;
    }

    if (FD_ISSET(server_socket, &read_fds)) {
        SOCKET client_socket = accept(server_socket, NULL, NULL);
        if (client_socket != INVALID_SOCKET) {
            handle_request(client_socket);
        }
    }
}