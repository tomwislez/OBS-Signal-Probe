#include "signal-monitor-filter.h"
#include "dispatcher.h"
#include <plugin-support.h>
#include "detection.h"
#include <string.h>
#include <windows.h>
#include <shellapi.h>
#include <util/platform.h>

#pragma comment(lib, "shell32.lib")



struct signal_monitor_data 
{
	obs_source_t *source;
    uint8_t black_threshold;
    uint8_t freeze_pixel_diff_threshold;
	uint64_t black_duration_seconds;
	uint64_t freeze_duration_seconds;
	uint8_t freeze_match_percent;
	int audio_silence_threshold_dbfs;
	uint64_t audio_silence_duration_seconds;
	CRITICAL_SECTION audio_lock;
	struct audio_detection_state audio_detection_state;

	uint8_t *previous_frame_data[DETECTION_MAX_PLANES];
	uint32_t previous_frame_size[DETECTION_MAX_PLANES];
	bool has_previous_frame;
	uint64_t last_frame_ns;
	struct detection_result last_result;

	struct detection_state detection_state;

	uint64_t last_audio_ns;
};

static bool signal_monitor_open_dashboard(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	UNUSED_PARAMETER(data);
	ShellExecuteA(NULL, "open", dispatcher_get_dashboard_url(), NULL, NULL, SW_SHOWNORMAL);
	/* Returning false means no property values changed, so OBS doesn't
	 * need to refresh the properties view. */
	return false;
}

static obs_properties_t *signal_monitor_get_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();

	obs_property_t *prop;

	char open_dashboard_description[256];
	_snprintf_s(open_dashboard_description, sizeof(open_dashboard_description), _TRUNCATE,
		"Opens the web dashboard (%s) where you can see live status for all monitored sources and configure Slack and Teams alerts.", dispatcher_get_dashboard_url()
	);

	prop = obs_properties_add_button(props, "open_dashboard", "Open Signal Monitor Dashboard...", signal_monitor_open_dashboard);
	obs_property_set_long_description(prop, open_dashboard_description);

	prop = obs_properties_add_int_slider(props, "black_threshold", "Black Threshold (set minimal frame luma level)", 0, 255, 1);
	obs_property_set_long_description(prop, "All frames with a luma value lower than this setting will be treated as black.");

	prop = obs_properties_add_int(props, "black_duration_seconds", "Black Detection Duration (seconds)", 1, 60, 1);
	obs_property_set_long_description(prop, "Set how many seconds the video must remain black before the filter reports a black signal.");

	prop = obs_properties_add_int_slider(props, "freeze_pixel_diff_threshold", "Freeze Pixel Diff Threshold (pixel change tolerance)", 0, 255, 1);
	obs_property_set_long_description(prop, "Set how much per-pixel luma change is allowed between frames before they are treates as the same level. Higher values gives more false positives.");

	prop = obs_properties_add_int_slider(props, "freeze_match_percent", "Freeze Match Percent (frame similarity required)", 90, 100, 1);
	obs_property_set_long_description(prop, "Set what percent of pixels must stay within the pixel change tolerance for the current frame to count as a freeze.");

	prop = obs_properties_add_int(props, "freeze_detection_duration_seconds", "Freeze Detection Duration (seconds)", 1, 60, 1);
	obs_property_set_long_description(prop, "Set how many seconds the video must remain matching before the filter reports that the signal is frozen.");

	prop = obs_properties_add_int_slider(props, "audio_silence_threshold_dbfs", "Audio Silence Threshold (dBFS)", -96, 0, 1);
	obs_property_set_long_description(prop, "Audio at or below this RMS level is treated as silence.");

	prop = obs_properties_add_int(props, "audio_silence_duration_seconds", "Audio Silence Duration (seconds)", 1, 60, 1);
	obs_property_set_long_description(prop, "Set how many seconds the audio must remain below the threshold before the filter reports silence.");

	obs_properties_add_bool(props, "notify_black", "Send Black alarm notification");
	obs_properties_add_bool(props, "notify_freeze", "Send Freeze alarm notification");
	obs_properties_add_bool(props, "notify_silence", "Send Silence alarm notification");

	return props;
}

static void signal_monitor_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "black_threshold", 17);
    obs_data_set_default_int(settings, "black_duration_seconds", 5);
    obs_data_set_default_int(settings, "freeze_pixel_diff_threshold", 5);
    obs_data_set_default_int(settings, "freeze_match_percent", 99);
	obs_data_set_default_int(settings, "freeze_detection_duration_seconds", 5);
    obs_data_set_default_int(settings, "audio_silence_threshold_dbfs", -60);
    obs_data_set_default_int(settings, "audio_silence_duration_seconds", 5);
	obs_data_set_default_bool(settings, "notify_black", true);
	obs_data_set_default_bool(settings, "notify_freeze", true);
	obs_data_set_default_bool(settings, "notify_silence", true);
}

static void signal_monitor_update(void *data, obs_data_t *settings)
{
	struct signal_monitor_data *filter_data = data;
	filter_data->black_threshold = (uint8_t)obs_data_get_int(settings, "black_threshold");
	filter_data->black_duration_seconds = (uint64_t)obs_data_get_int(settings, "black_duration_seconds");
    filter_data->freeze_pixel_diff_threshold = (uint8_t)obs_data_get_int(settings, "freeze_pixel_diff_threshold");
    filter_data->freeze_duration_seconds = (uint64_t)obs_data_get_int(settings, "freeze_detection_duration_seconds");
	filter_data->freeze_match_percent = (uint8_t)obs_data_get_int(settings, "freeze_match_percent");
	EnterCriticalSection(&filter_data->audio_lock);
	filter_data->audio_silence_threshold_dbfs = (int)obs_data_get_int(settings, "audio_silence_threshold_dbfs");
	filter_data->audio_silence_duration_seconds = (uint64_t)obs_data_get_int(settings, "audio_silence_duration_seconds");
	LeaveCriticalSection(&filter_data->audio_lock);
}

static enum detection_pixel_format obs_format_to_detection_format(enum video_format format)
{
	switch (format) {
	case VIDEO_FORMAT_I420:
		return DETECTION_FORMAT_I420;
	case VIDEO_FORMAT_I422:
		return DETECTION_FORMAT_I422;
	case VIDEO_FORMAT_I444:
	    return DETECTION_FORMAT_I444; 
	case VIDEO_FORMAT_NV12:
		return DETECTION_FORMAT_NV12;
	case VIDEO_FORMAT_RGBA:
		return DETECTION_FORMAT_RGBA;
	case VIDEO_FORMAT_BGRA:
		return DETECTION_FORMAT_BGRA;
	case VIDEO_FORMAT_BGRX:
		return DETECTION_FORMAT_BGRX;
	case VIDEO_FORMAT_YVYU:
    case VIDEO_FORMAT_YUY2:
	    return DETECTION_FORMAT_YUY2;
	case VIDEO_FORMAT_UYVY:
	    return DETECTION_FORMAT_UYVY;
	case VIDEO_FORMAT_V210:
		return DETECTION_FORMAT_V210;
	default:
		return DETECTION_FORMAT_UNKNOWN;
	}
}

static const char *signal_monitor_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "Signal Probe";
}

static void signal_monitor_store_previous_frame(struct signal_monitor_data *filter_data, struct obs_source_frame *frame)
{
	if (frame->data[0] == NULL) {
		return;
	}

	uint32_t needed_size = frame->linesize[0] * frame->height;

	if (filter_data->previous_frame_size[0] != needed_size) {
		bfree(filter_data->previous_frame_data[0]);
		filter_data->previous_frame_data[0] = bzalloc(needed_size);
		filter_data->previous_frame_size[0] = needed_size;
	}

	memcpy(filter_data->previous_frame_data[0], frame->data[0], needed_size);
}

static void signal_monitor_publish_result(struct signal_monitor_data *filter_data,
	const struct detection_result *result)
{
	obs_source_t *parent = obs_filter_get_parent(filter_data->source);
	if (!parent) {
		return;
	}

	const char *parent_name = obs_source_get_name(parent);
	if (!parent_name || !*parent_name) {
		return;
	}

	dispatcher_update_detection(
		parent_name,
		filter_data->source,
		result,
		filter_data->black_threshold,
		filter_data->freeze_pixel_diff_threshold,
		filter_data->freeze_match_percent,
		filter_data->freeze_duration_seconds,
		filter_data->black_duration_seconds
	);
}

static void signal_monitor_publish_audio_result(struct signal_monitor_data *filter_data,
	const struct audio_detection_result *result,
	int silence_threshold_dbfs,
	uint64_t silence_duration_seconds)
{
	obs_source_t *parent = obs_filter_get_parent(filter_data->source);
	if (!parent) {
		return;
	}

	const char *parent_name = obs_source_get_name(parent);
	if (!parent_name || !*parent_name) {
		return;
	}

	dispatcher_update_audio_detection(
		parent_name,
		filter_data->source,
		result,
		silence_threshold_dbfs,
		silence_duration_seconds
	);
}

static struct obs_audio_data *signal_monitor_filter_audio(void *data, struct obs_audio_data *audio)
{
	if (!data || !audio) {
		return audio;
	}

	struct signal_monitor_data *filter_data = data;
	const float *channels[MAX_AV_PLANES] = {0};
	for (size_t i = 0; i < MAX_AV_PLANES; i++) {
		channels[i] = (const float *)audio->data[i];
	}

	EnterCriticalSection(&filter_data->audio_lock);
	filter_data->last_audio_ns = os_gettime_ns();
	int threshold_dbfs = filter_data->audio_silence_threshold_dbfs;
	uint64_t duration_seconds = filter_data->audio_silence_duration_seconds;
	struct audio_detection_result result = detection_check_audio(
		channels,
		MAX_AV_PLANES,
		audio->frames,
		threshold_dbfs,
		duration_seconds,
		os_gettime_ns(),
		&filter_data->audio_detection_state
	);
	LeaveCriticalSection(&filter_data->audio_lock);

	signal_monitor_publish_audio_result(filter_data, &result, threshold_dbfs, duration_seconds);
	return audio;
}

static struct obs_source_frame *signal_monitor_filter_video(void *data, struct obs_source_frame *frame)
{
    if (frame == NULL) {
		return frame;
	}
	struct signal_monitor_data *filter_data = data;

	enum detection_pixel_format format = obs_format_to_detection_format(frame->format);
	
	const uint8_t *previous_plane_data[DETECTION_MAX_PLANES] = {0};
	const uint8_t **previous_ptr = NULL;

	if (filter_data->has_previous_frame && filter_data->previous_frame_size[0] == frame->linesize[0] * frame->height) {
		for (size_t i = 0; i < DETECTION_MAX_PLANES; i++) {
			previous_plane_data[i] = filter_data->previous_frame_data[i];
		}
		previous_ptr = previous_plane_data;
	}


	struct detection_result result = detection_check_frame(
		frame->data,
		frame->linesize,
		previous_ptr,
		frame->width,
		frame->height,
		format,
		filter_data->black_threshold,
		filter_data->freeze_pixel_diff_threshold,
		filter_data->freeze_match_percent,
		(uint8_t)filter_data->freeze_duration_seconds,
		(uint8_t)filter_data->black_duration_seconds,
		os_gettime_ns(),
		&filter_data->detection_state
	);
	signal_monitor_publish_result(filter_data, &result);
	dispatcher_poll();
    /*
	obs_log(LOG_INFO, 
        "[%s] luma average = %llu, black=%d, freeze_valid=%d, match=%d, freeze_detected=%d, black_detected=%d, freeze_elapsed_ns=%llu, black_elapsed_ns=%llu",
		parent_name, result.luma_average, result.is_black, result.freeze_check_valid, result.frames_match,
		result.freeze_detected, result.black_detected, result.freeze_elapsed_ns, result.black_elapsed_ns);
	*/
	signal_monitor_store_previous_frame(filter_data, frame);
	filter_data->has_previous_frame = true;
	filter_data->last_frame_ns = os_gettime_ns();
	filter_data->last_result = result;
	return frame;
}

static void signal_monitor_video_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	struct signal_monitor_data *filter_data = data;
	if (!filter_data) {
		return;
	}

	if (filter_data->has_previous_frame) {
		uint64_t now = os_gettime_ns();
		uint64_t required_ns = filter_data->freeze_duration_seconds * 1000000000ULL;
		if (now - filter_data->last_frame_ns >= required_ns) {
			if (!filter_data->detection_state.in_freeze_streak) {
				filter_data->detection_state.freeze_streak_start_ts = filter_data->last_frame_ns;
				filter_data->detection_state.in_freeze_streak = true;
			}

			struct detection_result result = filter_data->last_result;
			result.freeze_check_valid = true;
			result.frames_match = true;
			result.freeze_elapsed_ns = now - filter_data->detection_state.freeze_streak_start_ts;
			result.freeze_detected = result.freeze_elapsed_ns >= required_ns;
			filter_data->last_result = result;
			signal_monitor_publish_result(filter_data, &result);
		}
	}

	struct audio_detection_result audio_result = {0};
	bool audio_stopped = false;
	int threshold_dbfs = 0;
	uint64_t duration_seconds = 0;

	EnterCriticalSection(&filter_data->audio_lock);
	uint64_t audio_now = os_gettime_ns();
	if (filter_data->last_audio_ns != 0 &&
		audio_now - filter_data->last_audio_ns > 500000000ULL) { /*500ms*/
		if (!filter_data->audio_detection_state.in_silence_streak) {
			filter_data->audio_detection_state.silence_streak_start_ts = filter_data->last_audio_ns;
			filter_data->audio_detection_state.in_silence_streak = true;
		}
		audio_result.valid = true;
		audio_result.is_silent = true;
		audio_result.level_dbfs = -120.0; /* our "nothing at all" value */
		audio_result.silence_elapsed_ns = audio_now - filter_data->audio_detection_state.silence_streak_start_ts;
		audio_result.silence_detected = audio_result.silence_elapsed_ns >= (filter_data->audio_silence_duration_seconds * 1000000000ULL);
		audio_stopped = true;
		threshold_dbfs = filter_data->audio_silence_threshold_dbfs;
		duration_seconds = filter_data->audio_silence_duration_seconds;
	}


	LeaveCriticalSection(&filter_data->audio_lock);

	if (audio_stopped){
		signal_monitor_publish_audio_result(filter_data, &audio_result, threshold_dbfs, duration_seconds);
	}



	dispatcher_poll();
}

static void *signal_monitor_create(obs_data_t *settings, obs_source_t *source)
{
	struct signal_monitor_data *data = bzalloc(sizeof(struct signal_monitor_data));
	data->source = source;
	InitializeCriticalSection(&data->audio_lock);
    dispatcher_register_filter(source);
    signal_monitor_update(data, settings);
	return data;
}

static void signal_monitor_destroy(void *data)
{
	struct signal_monitor_data *filter_data = data;
	dispatcher_unregister_filter(filter_data->source);

	for (size_t i = 0; i < DETECTION_MAX_PLANES; i++) {
		bfree(filter_data->previous_frame_data[i]);
	}

	DeleteCriticalSection(&filter_data->audio_lock);
	bfree(filter_data);
}

struct obs_source_info signal_monitor_filter = {
	.id = "signal_monitor_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO,
	.get_name = signal_monitor_get_name,
	.create = signal_monitor_create,
	.destroy = signal_monitor_destroy,
	.filter_video = signal_monitor_filter_video,
	.filter_audio = signal_monitor_filter_audio,
    .get_properties = signal_monitor_get_properties,
	.get_defaults = signal_monitor_get_defaults,
	.update = signal_monitor_update,
	.video_tick = signal_monitor_video_tick,
};