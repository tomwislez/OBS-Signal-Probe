#pragma once
#include <stdbool.h>
#include <stddef.h>

#define NOTIFY_URL_MAX 512
#define NOTIFY_EXTRA_TEXT_MAX 256

/* What happened, with no provider formatting */
struct notification {
    char source_name[128];
    const char *alarm_type;   /* "Freeze", "Black", "Silence": string literals only */
    bool active;              /* true = triggered, false = cleared */
    bool is_test;
    char extra_text[NOTIFY_EXTRA_TEXT_MAX];
};

/* One per provider */
struct notifier {
    const char *id;           /* "slack", "teams" */
    bool (*build_payload)(const struct notification *n, char *out, size_t out_size);
    void (*mask_url)(const char *url, char *out, size_t out_size);
};

extern const struct notifier slack_notifier;

void notify_start(void);
void notify_stop(void);
void notify_alarm(const char *source_name, const char *alarm_type, bool active);
bool notify_test(void); /* false if no webhook is configured */

void notify_get_config(bool *enabled, char *url, size_t url_size, char *extra, size_t extra_size);
void notify_set_config(bool enabled, const char *url, const char *extra); /* empty url keeps the saved one */
void notify_mask_url(const char *url, char *out, size_t out_size);

size_t json_append_escaped(char *buffer, size_t buffer_size, size_t offset, const char *text);
