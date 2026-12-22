#include "detection.h"
#include <math.h>
#include <stddef.h>
#include <string.h>

static inline int read_luma(const uint8_t *pixel, bool is_bgr) //helper used by BGRX to calculate luma from pixels.
{
	if (!is_bgr) {
		return pixel[0];
	}

	int b = pixel[0];
	int g = pixel[1];
	int r = pixel[2];
	return 16 + ((47 * r + 157 * g + 16 * b) >> 8); //add 16 to keep it inline with the YUV formats.
}

static inline int read_v210(const uint8_t *row, uint32_t x)
{
	static const uint32_t word_index[6] = {0, 1, 1, 2, 3, 3};
	static const uint32_t shift[6]      = {10, 0, 20, 10, 0, 20};

	uint32_t group = x / 6;
	uint32_t pixel = x % 6;

	uint32_t word;
	memcpy(&word, row + group * 16 + word_index[pixel] * 4, 4);

	return (int)(((word >> shift[pixel]) & 0x3FF) >> 2);
}

static inline int read_pixel(const uint8_t *row, uint32_t x, uint32_t luma_stride, bool is_bgr, bool is_v210)
{
	if (is_v210) {
		return read_v210(row, x);
	}
	return read_luma(row + x * luma_stride, is_bgr);
}

static bool detection_check_black_luma(const uint8_t *data, uint32_t linesize, uint32_t width, uint32_t height, uint32_t luma_stride, uint8_t black_threshold, uint64_t *out_average, bool is_bgr, bool is_v210)
{
	uint64_t sum = 0;
	uint64_t samples = 0;

	for (uint32_t y = 0; y < height; y += SAMPLE_STEP) {
		const uint8_t *row = data + y * linesize;
		for (uint32_t x = 0; x < width; x += SAMPLE_STEP) {
			sum += read_pixel(row, x, luma_stride, is_bgr, is_v210);
			samples++;
		}
	}

	uint64_t average = sum / samples;
	*out_average = average;
	return average < black_threshold;
}

static bool detection_frames_match(const uint8_t *current, const uint8_t *previous, uint32_t linesize, uint32_t width, uint32_t height, uint32_t luma_stride, uint8_t pixel_diff_threshold, uint8_t freeze_match_percent, uint64_t *out_mad, bool is_bgr, bool is_v210)
{
	uint64_t sum_abs_diff = 0;
	uint64_t within_threshold_count = 0;
	uint64_t samples = 0;

	for (uint32_t y = 0; y < height; y += SAMPLE_STEP) {
		const uint8_t *current_row = current + y * linesize;
		const uint8_t *previous_row = previous + y * linesize;

		for (uint32_t x = 0; x < width; x += SAMPLE_STEP) {
			int cur = read_pixel(current_row, x, luma_stride, is_bgr, is_v210);
			int prev = read_pixel(previous_row, x, luma_stride, is_bgr, is_v210);
			int diff = cur - prev;
			int absdiff = diff < 0 ? -diff : diff;
			sum_abs_diff += (uint64_t)absdiff;
			if (absdiff <= (int)pixel_diff_threshold) {
				within_threshold_count++;
			}
			samples++;
		}
	}

	uint64_t mad = sum_abs_diff / samples;
	*out_mad = mad;
	/*
	 * Require both a low mean absolute difference AND a high fraction of
	 * pixels that differ by no more than the configured pixel diff threshold.
	 * This helps avoid false positives when a live camera shows a very still scene.
	 */
	uint64_t required_within_threshold_ppm = (uint64_t)freeze_match_percent * 10000ULL; /* percent * 10,000 = ppm */
	uint64_t within_ppm = (within_threshold_count * 1000000ULL) / samples;

	return (mad < pixel_diff_threshold) && (within_ppm >= required_within_threshold_ppm);
}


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
	struct detection_state *state)
{
	struct detection_result result = {0};
	result.format = format;
	result.freeze_detected = false;
	result.freeze_elapsed_ns = 0;
	result.black_detected = false;
	result.black_elapsed_ns = 0;

	uint32_t luma_stride = 0;
	uint32_t luma_offset = 0;
	bool is_bgr = false;
	bool is_v210 = false;

	switch (format) {
	case DETECTION_FORMAT_I420:
	case DETECTION_FORMAT_I422:
	case DETECTION_FORMAT_I444:
	case DETECTION_FORMAT_NV12:
		luma_stride = 1;
		result.format_supported = true;
		break;
	case DETECTION_FORMAT_YUY2:
		luma_stride = 2;
		result.format_supported = true;
		break;
	case DETECTION_FORMAT_UYVY:
		luma_stride = 2;
		luma_offset = 1;
		result.format_supported = true;
		break;
	case DETECTION_FORMAT_RGBA:
	case DETECTION_FORMAT_BGRA:
	case DETECTION_FORMAT_BGRX:
		luma_stride = 4;
		is_bgr = true;
		result.format_supported = true;
		break;
	case DETECTION_FORMAT_V210:
		luma_stride = 0;
		is_v210 = true;
		result.format_supported = true;
		break;
	default:
		result.format_supported = false;
		break;
	}

	if (result.format_supported) {
		result.is_black = detection_check_black_luma(plane_data[0] + luma_offset, plane_linesize[0], width, height, luma_stride, black_threshold, &result.luma_average, is_bgr, is_v210);

		if (state != NULL) {
			if (result.is_black) {
				if (!state->in_black_streak) {
					state->black_streak_start_ts = timestamp;
					state->in_black_streak = true;
					result.black_elapsed_ns = 0;
					result.black_detected = false;
				} else {
					result.black_elapsed_ns = timestamp - state->black_streak_start_ts;
					uint64_t required_ns = (uint64_t)black_duration_seconds * 1000000000ULL;
					result.black_detected = (result.black_elapsed_ns >= required_ns);
				}
			} else {
				state->in_black_streak = false;
				result.black_elapsed_ns = 0;
				result.black_detected = false;
			}
		}

		if (previous_plane_data != NULL) {
			result.freeze_check_valid = true;
			result.frames_match = detection_frames_match(plane_data[0] + luma_offset, previous_plane_data[0] + luma_offset, plane_linesize[0], width, height, luma_stride, freeze_pixel_diff_threshold, freeze_match_percent, &result.freeze_mad, is_bgr, is_v210);

			if (result.frames_match) {
				if (state == NULL) {
					result.freeze_elapsed_ns = 0;
					result.freeze_detected = false;
				} else {
					if (!state->in_freeze_streak) {
						state->freeze_streak_start_ts = timestamp;
						state->in_freeze_streak = true;
						result.freeze_elapsed_ns = 0;
						result.freeze_detected = false;
					} else {
						result.freeze_elapsed_ns = timestamp - state->freeze_streak_start_ts;
						uint64_t required_ns = (uint64_t)freeze_duration_seconds * 1000000000ULL;
						result.freeze_detected = (result.freeze_elapsed_ns >= required_ns);
					}
				}
			} else {
				state->in_freeze_streak = false;
				result.freeze_elapsed_ns = 0;
				result.freeze_detected = false;
			}
		}
	}

	return result;
}

struct audio_detection_result detection_check_audio(
	const float *const *channels,
	uint32_t channel_count,
	uint32_t frames,
	int silence_threshold_dbfs,
	uint64_t silence_duration_seconds,
	uint64_t timestamp,
	struct audio_detection_state *state)
{
	struct audio_detection_result result = {0};
	double sum_squares = 0.0;
	uint64_t sample_count = 0;

	if (!channels || !state || frames == 0) {
		if (state) {
			state->in_silence_streak = false;
		}
		return result;
	}

	for (uint32_t channel = 0; channel < channel_count; channel++) {
		if (!channels[channel]) {
			continue;
		}

		for (uint32_t frame = 0; frame < frames; frame++) {
			double sample = channels[channel][frame];
			if (!isfinite(sample)) {
				continue;
			}
			sum_squares += sample * sample;
			sample_count++;
		}
	}

	if (sample_count == 0) {
		state->in_silence_streak = false;
		return result;
	}

	double rms = sqrt(sum_squares / (double)sample_count);
	result.valid = true;
	result.level_dbfs = rms > 0.0 ? 20.0 * log10(rms) : -120.0;
	if (result.level_dbfs < -120.0) {
		result.level_dbfs = -120.0;
	}
	result.is_silent = result.level_dbfs <= (double)silence_threshold_dbfs;

	if (result.is_silent) {
		if (!state->in_silence_streak) {
			state->silence_streak_start_ts = timestamp;
			state->in_silence_streak = true;
		} else {
			result.silence_elapsed_ns = timestamp - state->silence_streak_start_ts;
			uint64_t required_ns = silence_duration_seconds * 1000000000ULL;
			result.silence_detected = result.silence_elapsed_ns >= required_ns;
		}
	} else {
		state->in_silence_streak = false;
	}

	return result;
}
