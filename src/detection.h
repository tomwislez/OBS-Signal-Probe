#pragma once

#include <stdbool.h>
#include <stdint.h>

#define DETECTION_MAX_PLANES 4
#define SAMPLE_STEP 4

enum detection_pixel_format {
	DETECTION_FORMAT_UNKNOWN = 0,
	DETECTION_FORMAT_I420,
	DETECTION_FORMAT_I422,
	DETECTION_FORMAT_I444,
	DETECTION_FORMAT_NV12,
	DETECTION_FORMAT_YUY2,
	DETECTION_FORMAT_RGBA,
	DETECTION_FORMAT_BGRA,
	DETECTION_FORMAT_BGRX,
	DETECTION_FORMAT_UYVY,
	DETECTION_FORMAT_V210
};

struct detection_state {
	uint64_t freeze_streak_start_ts;
	bool in_freeze_streak;
	uint64_t black_streak_start_ts;
	bool in_black_streak;
};

struct detection_result {
	bool format_supported;
	enum detection_pixel_format format;
	bool is_black;
	uint64_t luma_average;
	bool freeze_check_valid;
	bool frames_match;
	bool freeze_detected;
	bool black_detected;
	uint64_t freeze_mad;
	uint64_t freeze_elapsed_ns;
	uint64_t black_elapsed_ns;
};

struct audio_detection_state {
	uint64_t silence_streak_start_ts;
	bool in_silence_streak;
};

struct audio_detection_result {
	bool valid;
	double level_dbfs;
	bool is_silent;
	bool silence_detected;
	uint64_t silence_elapsed_ns;
};

struct detection_result detection_check_frame(
	const uint8_t *plane_data[DETECTION_MAX_PLANES],
	const uint32_t plane_linesize[DETECTION_MAX_PLANES],
	const uint8_t *previous_plane_data[DETECTION_MAX_PLANES],
	uint32_t width, uint32_t height,
	enum detection_pixel_format format,
	uint8_t black_threshold,
	uint8_t freeze_pixel_diff_threshold,
	uint8_t freeze_match_percent,
	uint8_t freeze_duration_seconds,
	uint8_t black_duration_seconds,
	uint64_t timestamp,
	struct detection_state *state);

struct audio_detection_result detection_check_audio(
	const float *const *channels,
	uint32_t channel_count,
	uint32_t frames,
	int silence_threshold_dbfs,
	uint64_t silence_duration_seconds,
	uint64_t timestamp,
	struct audio_detection_state *state);