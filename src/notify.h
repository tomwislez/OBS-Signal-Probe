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
    const struct notifier *only; /* NULL = every enabled provider */
    char extra_text[NOTIFY_EXTRA_TEXT_MAX];
};

/* One per provider */
struct notifier {
    const char *id;           /* "slack", "teams" */
    bool (*build_payload)(const struct notification *n, char *out, size_t out_size);
    void (*mask_url)(const char *url, char *out, size_t out_size);
};

extern const struct notifier slack_notifier;
extern const struct notifier teams_notifier;

enum notify_provider { NOTIFY_SLACK, NOTIFY_TEAMS, NOTIFY_PROVIDER_COUNT };

void notify_start(void);
void notify_stop(void);
void notify_alarm(const char *source_name, const char *alarm_type, bool active);
bool notify_test(enum notify_provider provider); /* false if no webhook is configured */

void notify_get_config(enum notify_provider provider, bool *enabled, char *url, size_t url_size);
void notify_get_extra_text(char *out, size_t out_size);
/* NULL enabled, or NULL/empty url, keeps the saved value */
void notify_set_config(enum notify_provider provider, const bool *enabled, const char *url);
void notify_set_extra_text(const char *extra);
void notify_save_config(void);
void notify_mask_url(const char *url, char *out, size_t out_size);

size_t json_append_escaped(char *buffer, size_t buffer_size, size_t offset, const char *text);
