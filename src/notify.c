#include "notify.h"
#include <obs-module.h>
#include <plugin-support.h>
#include <util/platform.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <winhttp.h>
#include <process.h>

#pragma comment(lib, "winhttp.lib")

#define NOTIFY_QUEUE_CAPACITY 32

struct slack_config {
    bool enabled;
    char webhook_url[NOTIFY_URL_MAX];
    char extra_text[NOTIFY_EXTRA_TEXT_MAX];
};

static struct slack_config g_slack_config = {0};
static CRITICAL_SECTION slack_config_lock;

static struct notification queue[NOTIFY_QUEUE_CAPACITY];
static size_t queue_head = 0;
static size_t queue_tail = 0;
static size_t queue_count = 0;
static CRITICAL_SECTION queue_lock;
static CONDITION_VARIABLE queue_cond;
static HANDLE worker_handle = NULL;
static volatile bool worker_running = false;

size_t json_append_escaped(char *buffer, size_t buffer_size, size_t offset, const char *text)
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
    obs_log(LOG_INFO, "notify: loaded slack config (enabled=%d, webhook_configured=%d)",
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

static void enqueue(const struct notification *n)
{
    EnterCriticalSection(&queue_lock);
    if (queue_count < NOTIFY_QUEUE_CAPACITY) {
        queue[queue_tail] = *n;
        queue_tail = (queue_tail + 1) % NOTIFY_QUEUE_CAPACITY;
        queue_count++;
        WakeConditionVariable(&queue_cond);
    } else {
        obs_log(LOG_WARNING, "notify: queue is full, dropping message");
    }
    LeaveCriticalSection(&queue_lock);
}

static bool http_post_json(const char *url, const char *payload)
{
    bool success = false;

    wchar_t wurl[NOTIFY_URL_MAX];
    if (MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, NOTIFY_URL_MAX) <= 0) {
        obs_log(LOG_WARNING, "notify: slack webhook URL could not be converted");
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
        obs_log(LOG_WARNING, "notify: could not parse slack webhook URL (%lu)", GetLastError());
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
            obs_log(LOG_WARNING, "notify: slack webhook responded with status %lu", status_code);
        }
    } else {
        obs_log(LOG_WARNING, "notify: slack webhook request failed (%lu)", GetLastError());
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return success;
}

static void deliver(const struct notification *n)
{
    char url[NOTIFY_URL_MAX];
    notify_get_config(NULL, url, sizeof(url), NULL, 0);
    if (url[0] == '\0') {
        obs_log(LOG_WARNING, "notify: no webhook URL configured, dropping message");
        return;
    }

    char payload[1536];
    if (!slack_notifier.build_payload(n, payload, sizeof(payload))) {
        return;
    }

    obs_log(LOG_INFO, "notify: sending %s message: %s", slack_notifier.id, payload);
    if (!http_post_json(url, payload)) {
        obs_log(LOG_WARNING, "notify: failed to send %s message", slack_notifier.id);
    }
}

static unsigned __stdcall worker_thread_proc(void *param)
{
    UNUSED_PARAMETER(param);

    EnterCriticalSection(&queue_lock);
    while (worker_running) {
        while (queue_count == 0 && worker_running) {
            SleepConditionVariableCS(&queue_cond, &queue_lock, INFINITE);
        }
        if (!worker_running) {
            break;
        }

        struct notification n = queue[queue_head];
        queue_head = (queue_head + 1) % NOTIFY_QUEUE_CAPACITY;
        queue_count--;
        LeaveCriticalSection(&queue_lock);

        deliver(&n);

        EnterCriticalSection(&queue_lock);
    }
    LeaveCriticalSection(&queue_lock);

    return 0;
}

void notify_start(void)
{
    InitializeCriticalSection(&slack_config_lock);
    InitializeCriticalSection(&queue_lock);
    InitializeConditionVariable(&queue_cond);
    slack_config_load();

    worker_running = true;
    worker_handle = (HANDLE)_beginthreadex(NULL, 0, worker_thread_proc, NULL, 0, NULL);
    if (!worker_handle) {
        obs_log(LOG_WARNING, "notify: failed to start worker thread");
        worker_running = false;
    }
}

void notify_stop(void)
{
    if (worker_handle) {
        EnterCriticalSection(&queue_lock);
        worker_running = false;
        LeaveCriticalSection(&queue_lock);
        WakeAllConditionVariable(&queue_cond);

        WaitForSingleObject(worker_handle, 2000);
        CloseHandle(worker_handle);
        worker_handle = NULL;
    }

    queue_head = queue_tail = queue_count = 0;
    DeleteCriticalSection(&queue_lock);
    DeleteCriticalSection(&slack_config_lock);
}

void notify_get_config(bool *enabled, char *url, size_t url_size, char *extra, size_t extra_size)
{
    EnterCriticalSection(&slack_config_lock);
    if (enabled) {
        *enabled = g_slack_config.enabled;
    }
    if (url && url_size) {
        _snprintf_s(url, url_size, _TRUNCATE, "%s", g_slack_config.webhook_url);
    }
    if (extra && extra_size) {
        _snprintf_s(extra, extra_size, _TRUNCATE, "%s", g_slack_config.extra_text);
    }
    LeaveCriticalSection(&slack_config_lock);
}

void notify_set_config(bool enabled, const char *url, const char *extra)
{
    EnterCriticalSection(&slack_config_lock);
    g_slack_config.enabled = enabled;
    if (url && url[0] != '\0') {
        _snprintf_s(g_slack_config.webhook_url, sizeof(g_slack_config.webhook_url), _TRUNCATE, "%s", url);
    }
    if (extra) {
        _snprintf_s(g_slack_config.extra_text, sizeof(g_slack_config.extra_text), _TRUNCATE, "%s", extra);
    }
    LeaveCriticalSection(&slack_config_lock);

    slack_config_save();
    obs_log(LOG_INFO, "notify: slack config updated (enabled=%d, webhook_configured=%d)",
        g_slack_config.enabled, g_slack_config.webhook_url[0] != '\0');
}

void notify_mask_url(const char *url, char *out, size_t out_size)
{
    slack_notifier.mask_url(url, out, out_size);
}

void notify_alarm(const char *source_name, const char *alarm_type, bool active)
{
    bool enabled;
    char url[NOTIFY_URL_MAX];
    struct notification n = {0};

    notify_get_config(&enabled, url, sizeof(url), n.extra_text, sizeof(n.extra_text));
    if (!enabled || url[0] == '\0') {
        return;
    }

    _snprintf_s(n.source_name, sizeof(n.source_name), _TRUNCATE, "%s", source_name);
    n.alarm_type = alarm_type;
    n.active = active;
    enqueue(&n);
}

bool notify_test(void)
{
    char url[NOTIFY_URL_MAX];
    struct notification n = {0};

    notify_get_config(NULL, url, sizeof(url), n.extra_text, sizeof(n.extra_text));
    if (url[0] == '\0') {
        return false;
    }

    n.is_test = true;
    enqueue(&n);
    return true;
}
