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

struct provider_config {
    bool enabled;
    char url[NOTIFY_URL_MAX];
};

/* Same order as enum notify_provider */
static const struct notifier *const providers[NOTIFY_PROVIDER_COUNT] = {&slack_notifier, &teams_notifier};
static const char *const enabled_keys[NOTIFY_PROVIDER_COUNT] = {"enabled", "teams_enabled"};
static const char *const url_keys[NOTIFY_PROVIDER_COUNT] = {"webhook_url", "teams_webhook_url"};

static struct provider_config g_providers[NOTIFY_PROVIDER_COUNT];
static char g_extra_text[NOTIFY_EXTRA_TEXT_MAX];
static CRITICAL_SECTION config_lock;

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

static void config_load(void)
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

    for (int i = 0; i < NOTIFY_PROVIDER_COUNT; i++) {
        bool enabled = obs_data_get_bool(data, enabled_keys[i]);
        notify_set_config((enum notify_provider)i, &enabled, obs_data_get_string(data, url_keys[i]));
    }
    notify_set_extra_text(obs_data_get_string(data, "extra_text"));

    obs_data_release(data);
    obs_log(LOG_INFO, "notify: config loaded");
}

void notify_save_config(void)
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

    EnterCriticalSection(&config_lock);
    for (int i = 0; i < NOTIFY_PROVIDER_COUNT; i++) {
        obs_data_set_bool(data, enabled_keys[i], g_providers[i].enabled);
        obs_data_set_string(data, url_keys[i], g_providers[i].url);
    }
    obs_data_set_string(data, "extra_text", g_extra_text);
    LeaveCriticalSection(&config_lock);

    obs_data_save_json(data, file_path);
    obs_data_release(data);
    bfree(file_path);
    obs_log(LOG_INFO, "notify: config saved");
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
        obs_log(LOG_WARNING, "notify: webhook URL could not be converted");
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
        obs_log(LOG_WARNING, "notify: could not parse webhook URL (%lu)", GetLastError());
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
            obs_log(LOG_WARNING, "notify: webhook responded with status %lu", status_code);
        }
    } else {
        obs_log(LOG_WARNING, "notify: webhook request failed (%lu)", GetLastError());
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return success;
}

static void deliver(const struct notification *n)
{
    for (int i = 0; i < NOTIFY_PROVIDER_COUNT; i++) {
        const struct notifier *provider = providers[i];
        bool enabled;
        char url[NOTIFY_URL_MAX];
        notify_get_config((enum notify_provider)i, &enabled, url, sizeof(url));

        /* a test goes to one provider, even if it is not enabled yet */
        bool wanted = n->only ? n->only == provider : enabled;
        if (!wanted || url[0] == '\0') {
            continue;
        }

        char payload[1536];
        if (!provider->build_payload(n, payload, sizeof(payload))) {
            obs_log(LOG_WARNING, "notify: could not build %s message", provider->id);
            continue;
        }

        obs_log(LOG_INFO, "notify: sending %s message: %s", provider->id, payload);
        if (!http_post_json(url, payload)) {
            obs_log(LOG_WARNING, "notify: failed to send %s message", provider->id);
        }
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
    InitializeCriticalSection(&config_lock);
    InitializeCriticalSection(&queue_lock);
    InitializeConditionVariable(&queue_cond);
    config_load();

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
    DeleteCriticalSection(&config_lock);
}

void notify_get_config(enum notify_provider provider, bool *enabled, char *url, size_t url_size)
{
    EnterCriticalSection(&config_lock);
    if (enabled) {
        *enabled = g_providers[provider].enabled;
    }
    if (url && url_size) {
        _snprintf_s(url, url_size, _TRUNCATE, "%s", g_providers[provider].url);
    }
    LeaveCriticalSection(&config_lock);
}

void notify_get_extra_text(char *out, size_t out_size)
{
    EnterCriticalSection(&config_lock);
    _snprintf_s(out, out_size, _TRUNCATE, "%s", g_extra_text);
    LeaveCriticalSection(&config_lock);
}

void notify_set_config(enum notify_provider provider, const bool *enabled, const char *url)
{
    EnterCriticalSection(&config_lock);
    if (enabled) {
        g_providers[provider].enabled = *enabled;
    }
    if (url && url[0] != '\0') {
        _snprintf_s(g_providers[provider].url, sizeof(g_providers[provider].url), _TRUNCATE, "%s", url);
    }
    LeaveCriticalSection(&config_lock);
}

void notify_set_extra_text(const char *extra)
{
    EnterCriticalSection(&config_lock);
    _snprintf_s(g_extra_text, sizeof(g_extra_text), _TRUNCATE, "%s", extra ? extra : "");
    LeaveCriticalSection(&config_lock);
}

void notify_mask_url(const char *url, char *out, size_t out_size)
{
    /* also hides the path and signature of non-Slack URLs */
    slack_notifier.mask_url(url, out, out_size);
}

void notify_alarm(const char *source_name, const char *alarm_type, bool active)
{
    bool any_active = false;
    for (int i = 0; i < NOTIFY_PROVIDER_COUNT; i++) {
        bool enabled;
        char url[NOTIFY_URL_MAX];
        notify_get_config((enum notify_provider)i, &enabled, url, sizeof(url));
        any_active |= enabled && url[0] != '\0';
    }
    if (!any_active) {
        return;
    }

    struct notification n = {0};
    notify_get_extra_text(n.extra_text, sizeof(n.extra_text));
    _snprintf_s(n.source_name, sizeof(n.source_name), _TRUNCATE, "%s", source_name);
    n.alarm_type = alarm_type;
    n.active = active;
    enqueue(&n);
}

bool notify_test(enum notify_provider provider)
{
    char url[NOTIFY_URL_MAX];
    notify_get_config(provider, NULL, url, sizeof(url));
    if (url[0] == '\0') {
        return false;
    }

    struct notification n = {0};
    notify_get_extra_text(n.extra_text, sizeof(n.extra_text));
    n.is_test = true;
    n.only = providers[provider];
    enqueue(&n);
    return true;
}