#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "detection.h"
#include <obs-module.h>

bool dispatcher_start(void);
void dispatcher_stop(void);
void dispatcher_poll(void);

void dispatcher_register_filter(obs_source_t *filter_source);
void dispatcher_unregister_filter(obs_source_t *filter_source);
void dispatcher_update_detection(const char *source_name,
    obs_source_t *filter_source,
    const struct detection_result *result,
    uint8_t black_threshold,
    uint8_t freeze_pixel_diff_threshold,
    uint8_t freeze_match_percent,
    uint64_t freeze_duration_seconds,
    uint64_t black_duration_seconds);
void dispatcher_update_audio_detection(const char *source_name,
    obs_source_t *filter_source,
    const struct audio_detection_result *result,
    int silence_threshold_dbfs,
    uint64_t silence_duration_seconds);

const char *dispatcher_get_dashboard_url(void);