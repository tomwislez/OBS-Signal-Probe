#include "notify.h"
#include <stdio.h>
#include <string.h>

#define TEAMS_HEAD "{\"type\":\"message\",\"attachments\":[{" \
    "\"contentType\":\"application/vnd.microsoft.card.adaptive\"," \
    "\"content\":{\"type\":\"AdaptiveCard\",\"version\":\"1.4\"," \
    "\"body\":[{\"type\":\"TextBlock\",\"wrap\":true,\"weight\":\"Bolder\",\"color\":\"%s\",\"text\":\""

#define TEAMS_TAIL "\"}]}}]}"

static bool teams_build_payload(const struct notification *n, char *out, size_t out_size)
{
    char message[512];
    const char *sep = n->extra_text[0] ? " -- " : "";
    const char *color = "Default";

    if (n->is_test) {
        _snprintf_s(message, sizeof(message), _TRUNCATE,
            "Signal Probe test message%s%s", sep, n->extra_text);
    } else {
        color = n->active ? "Attention" : "Good"; /* red : green */
        _snprintf_s(message, sizeof(message), _TRUNCATE, "%s alarm %s on source \"%s\"%s%s",
            n->alarm_type,
            n->active ? "triggered" : "cleared",
            n->source_name,
            sep,
            n->extra_text);
    }

    _snprintf_s(out, out_size, _TRUNCATE, TEAMS_HEAD, color);
    size_t offset = strlen(out);
    offset = json_append_escaped(out, out_size, offset, message);

    /* fail rather than send cut-off JSON */
    return _snprintf_s(out + offset, out_size - offset, _TRUNCATE, TEAMS_TAIL) >= 0;
}

const struct notifier teams_notifier = {
    .id = "teams",
    .build_payload = teams_build_payload,
};
