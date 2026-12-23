#include "dispatcher.h"
#include "notify.h"
#include "config.h"
#include <obs-module.h>
#include <plugin-support.h>
#include <util/platform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <process.h>

#pragma comment(lib, "ws2_32.lib")

#define DISPATCHER_DEFAULT_PORT 8080
#define DISPATCHER_MAX_SOURCES 16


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

static CRITICAL_SECTION dispatcher_state_lock;

static SOCKET server_socket = INVALID_SOCKET;
static int g_port = DISPATCHER_DEFAULT_PORT;
static struct dispatcher_source_state dispatcher_sources[DISPATCHER_MAX_SOURCES] = {0};
static HANDLE server_thread = NULL;
static volatile bool server_running = false;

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
    setsockopt(listen_socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&opt, sizeof(opt));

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

static bool notify_wanted(obs_source_t *filter_source, const char *key)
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
                "\"notify_freeze\":%s,\"notify_black\":%s,\"notify_silence\":%s}",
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
                notify_wanted(src->filter_source, "notify_freeze") ? "true" : "false",
                notify_wanted(src->filter_source, "notify_black") ? "true" : "false",
                notify_wanted(src->filter_source, "notify_silence") ? "true" : "false");
        }
    }
    if (offset < buffer_size - 1) {
        offset += _snprintf_s(buffer + offset, buffer_size - offset, _TRUNCATE, "]");
    }
    LeaveCriticalSection(&dispatcher_state_lock);
}

static void build_alarms_json(char *buffer, size_t buffer_size)
{
    char sources[8192] = "";
    size_t offset = 0;
    bool any = false;

    EnterCriticalSection(&dispatcher_state_lock);
    for (size_t i = 0; i < DISPATCHER_MAX_SOURCES; i++) {
        const struct dispatcher_source_state *src = &dispatcher_sources[i];
        if (!src->active) {
            continue;
        }

        bool freeze = src->result.freeze_detected;
        bool black = src->result.black_detected;
        bool silence = src->audio_result.valid && src->audio_result.silence_detected;
        any = any || freeze || black || silence;

        char name[sizeof(src->source_name) * 2];
        json_append_escaped(name, sizeof(name), 0, src->source_name);

        offset += _snprintf_s(sources + offset, sizeof(sources) - offset, _TRUNCATE,
            "%s\"%s\":{\"freeze\":%s,\"black\":%s,\"silence\":%s}",
            offset ? "," : "", name,
            freeze ? "true" : "false",
            black ? "true" : "false",
            silence ? "true" : "false");
    }
    LeaveCriticalSection(&dispatcher_state_lock);

    _snprintf_s(buffer, buffer_size, _TRUNCATE, "{\"any\":%s,\"sources\":{%s}}",
        any ? "true" : "false", sources);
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
    if (strncmp(setting_name, "notify_", 7) == 0) {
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
        } else if (strncmp(task->setting_name, "notify_", 7) == 0) {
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
            } else if (strcmp(path, "/alarms") == 0) {
                char json[9000];
                build_alarms_json(json, sizeof(json));
                size_t content_len = strlen(json);
                char response[sizeof(json) + 512];
                int length = _snprintf_s(response, sizeof(response), _TRUNCATE,
                    RESPONSE_JSON_TEMPLATE, content_len, json);
                if (length > 0) {
                    send(client_socket, response, length, 0);
                }
                closesocket(client_socket);
                return;
            } else if (strcmp(path, "/notify-config") == 0) {
                bool enabled, teams_enabled;
                char url[NOTIFY_URL_MAX], teams_url[NOTIFY_URL_MAX];
                char masked[NOTIFY_URL_MAX], teams_masked[NOTIFY_URL_MAX];
                char extra_copy[NOTIFY_EXTRA_TEXT_MAX];

                notify_get_config(NOTIFY_SLACK, &enabled, url, sizeof(url));
                notify_get_config(NOTIFY_TEAMS, &teams_enabled, teams_url, sizeof(teams_url));
                notify_get_extra_text(extra_copy, sizeof(extra_copy));
                notify_mask_url(url, masked, sizeof(masked));
                notify_mask_url(teams_url, teams_masked, sizeof(teams_masked));

                char escaped_webhook[NOTIFY_URL_MAX * 2];
                json_append_escaped(escaped_webhook, sizeof(escaped_webhook), 0, masked);
                char escaped_teams[NOTIFY_URL_MAX * 2];
                json_append_escaped(escaped_teams, sizeof(escaped_teams), 0, teams_masked);
                char escaped_extra[NOTIFY_EXTRA_TEXT_MAX * 2];
                json_append_escaped(escaped_extra, sizeof(escaped_extra), 0, extra_copy);

                char json[NOTIFY_URL_MAX * 4 + NOTIFY_EXTRA_TEXT_MAX * 2 + 512];
                int length = _snprintf_s(json, sizeof(json), _TRUNCATE,
                    "{\"enabled\":%s,\"webhook_configured\":%s,\"webhook_display\":\"%s\","
                    "\"teams_enabled\":%s,\"teams_webhook_configured\":%s,\"teams_webhook_display\":\"%s\","
                    "\"extra_text\":\"%s\"}",
                    enabled ? "true" : "false",
                    url[0] ? "true" : "false",
                    escaped_webhook,
                    teams_enabled ? "true" : "false",
                    teams_url[0] ? "true" : "false",
                    escaped_teams,
                    escaped_extra);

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
                    } else if (strcmp(setting_name, "notify_freeze") == 0) {
                        settings_key = "notify_freeze";
                        should_update = true;
                    } else if (strcmp(setting_name, "notify_black") == 0) {
                        settings_key = "notify_black";
                        should_update = true;
                    } else if (strcmp(setting_name, "notify_silence") == 0) {
                        settings_key = "notify_silence";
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

            } else if (strcmp(path, "/notify-config") == 0) {
                char *body = strstr(request, "\r\n\r\n");
                if (!body) {
                    closesocket(client_socket);
                    return;
                }
                body += 4;

                // Parse the JSON body using OBS's built-in JSON parser
                obs_data_t *json_body = obs_data_create_from_json(body);
                if (json_body) {
                    /* only change what the request actually contains */
                    if (obs_data_has_user_value(json_body, "enabled")) {
                        bool enabled = obs_data_get_bool(json_body, "enabled");
                        notify_set_config(NOTIFY_SLACK, &enabled, NULL);
                    }
                    if (obs_data_has_user_value(json_body, "teams_enabled")) {
                        bool enabled = obs_data_get_bool(json_body, "teams_enabled");
                        notify_set_config(NOTIFY_TEAMS, &enabled, NULL);
                    }
                    notify_set_config(NOTIFY_SLACK, NULL, obs_data_get_string(json_body, "webhook_url"));
                    notify_set_config(NOTIFY_TEAMS, NULL, obs_data_get_string(json_body, "teams_webhook_url"));
                    if (obs_data_has_user_value(json_body, "extra_text")) {
                        notify_set_extra_text(obs_data_get_string(json_body, "extra_text"));
                    }
                    notify_save_config();
                    obs_data_release(json_body);
                } else {
                    obs_log(LOG_WARNING, "dispatcher: failed to parse notification config JSON");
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

            } else if (strcmp(path, "/slack-test") == 0 || strcmp(path, "/teams-test") == 0) {
                bool configured = notify_test(strcmp(path, "/teams-test") == 0 ? NOTIFY_TEAMS : NOTIFY_SLACK);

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

static void settings_load(void)
{
    obs_data_t *data = config_open();
    obs_data_set_default_int(data, "port", DISPATCHER_DEFAULT_PORT);

    long long port = obs_data_get_int(data, "port");
    if (port < 1 || port > 65535) {
        obs_log(LOG_WARNING, "dispatcher: invalid port %lld, using %d", port, DISPATCHER_DEFAULT_PORT);
        port = DISPATCHER_DEFAULT_PORT;
    }
    g_port = (int)port;

    /* Write the key once, so users have something to edit */
    if (!obs_data_has_user_value(data, "port")) {
        obs_data_set_int(data, "port", g_port);
        config_write(data);
    }

    obs_data_release(data);
}

static unsigned __stdcall server_thread_proc(void *param)
{
    UNUSED_PARAMETER(param);

    while (server_running) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(server_socket, &read_fds);
        struct timeval timeout = {0, 200000}; /* 200 ms, so we notice a stop */

        if (select(0, &read_fds, NULL, NULL, &timeout) <= 0) {
            continue;
        }

        SOCKET client_socket = accept(server_socket, NULL, NULL);
        if (client_socket == INVALID_SOCKET) {
            continue;
        }

        DWORD io_timeout_ms = 2000; /* a silent client can't hang the server */
        setsockopt(client_socket, SOL_SOCKET, SO_RCVTIMEO, (const char *)&io_timeout_ms, sizeof(io_timeout_ms));
        setsockopt(client_socket, SOL_SOCKET, SO_SNDTIMEO, (const char *)&io_timeout_ms, sizeof(io_timeout_ms));
        handle_request(client_socket);
    }
    return 0;
}


const char *dispatcher_get_dashboard_url(void)
{
    static char url[64];
    _snprintf_s(url, sizeof(url), _TRUNCATE, "http://localhost:%d/", g_port);
    return url;
}

bool dispatcher_start(void)
{
    InitializeCriticalSection(&dispatcher_state_lock);
    dispatcher_reset();

    notify_start();

    WSADATA wsa_data;
    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
        obs_log(LOG_WARNING, "dispatcher: WSAStartup failed");
        return false;
    }

    settings_load();
    char port[8];
    _snprintf_s(port, sizeof(port), _TRUNCATE, "%d", g_port);
    server_socket = make_listen_socket(port);
    
    if (server_socket == INVALID_SOCKET) {
        WSACleanup();
        return false;
    }
    server_running = true;
    server_thread = (HANDLE)_beginthreadex(NULL, 0, server_thread_proc, NULL, 0, NULL);
    if (!server_thread) {
        obs_log(LOG_WARNING, "dispatcher: failed to start web server thread");
        return false;
    }

    obs_log(LOG_INFO, "dispatcher: webserver listening on http://localhost:%d/", g_port);
    return true;
}

void dispatcher_stop(void)
{
    server_running = false;
    if (server_thread) {
        WaitForSingleObject(server_thread, INFINITE);
        CloseHandle(server_thread);
        server_thread = NULL;
    }
    if (server_socket != INVALID_SOCKET) {
        closesocket(server_socket);
        server_socket = INVALID_SOCKET;
    }
    WSACleanup();

    notify_stop();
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

    // Only message Slack/Teams etc on the edge (alarm just started / just cleared),
    // not on every frame while the alarm is held.
    if (result->freeze_detected != slot->last_freeze_alarm) {
        if (notify_wanted(slot->filter_source, "notify_freeze")) {
            notify_alarm(slot->source_name, "Freeze", result->freeze_detected);
        }
        slot->last_freeze_alarm = result->freeze_detected;
    }
    if (result->black_detected != slot->last_black_alarm) {
        if (notify_wanted(slot->filter_source, "notify_black")) {
            notify_alarm(slot->source_name, "Black", result->black_detected);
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
        if (notify_wanted(slot->filter_source, "notify_silence")) {
            notify_alarm(slot->source_name, "Silence", result->silence_detected);
        }
        slot->last_silence_alarm = result->silence_detected;
    }
    LeaveCriticalSection(&dispatcher_state_lock);
}

