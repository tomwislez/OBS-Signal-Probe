#include "notify.h"
#include <stdio.h>
#include <string.h>

static bool slack_build_payload(const struct notification *n, char *out, size_t out_size)
{
    char message[512];
    const char *sep = n->extra_text[0] ? " -- " : "";

    if (n->is_test) {
        _snprintf_s(message, sizeof(message), _TRUNCATE,
            ":test_tube: Signal Probe test message%s%s", sep, n->extra_text);
    } else {
        _snprintf_s(message, sizeof(message), _TRUNCATE, "%s *%s alarm %s* on source \"%s\"%s%s",
            n->active ? ":red_circle:" : ":large_green_circle:",
            n->alarm_type,
            n->active ? "triggered" : "cleared",
            n->source_name,
            sep,
            n->extra_text);
    }

    _snprintf_s(out, out_size, _TRUNCATE, "{\"text\":\"");
    size_t offset = strlen(out);
    offset = json_append_escaped(out, out_size, offset, message);
    _snprintf_s(out + offset, out_size - offset, _TRUNCATE, "\"}");

    return true;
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

const struct notifier slack_notifier = {
    .id = "slack",
    .build_payload = slack_build_payload,
    .mask_url = slack_mask_webhook_url,
};
