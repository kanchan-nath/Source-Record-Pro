/*
 * Source Record Pro — Lightweight, Apple Silicon-Optimized Separate-Source Recorder
 * Built cleanly for OBS Studio 33.0.3 (macOS arm64)
 *
 * Key engineering improvements over upstream obs-source-record:
 *   1. Lazy obs_view_t allocation: 0% idle GPU/CPU overhead when not recording.
 *   2. Apple VideoToolbox Media Engine defaults (H.264 / HEVC / ProRes) + CoreAudio AAC.
 *   3. Per-source FPS Divisor (e.g., 30fps facecam on a 60fps canvas) & GPU Rescale.
 *   4. Synchronized Timestamped Session Folder + Auto Source Prefix (zero filename collisions).
 *   5. Crash-safe Hybrid MP4 default (DaVinci Resolve / SilenceCut ready without remuxing).
 *   6. Non-blocking async stop/teardown eliminating the macOS "Stopping Recording" hang.
 *   7. 100% local, zero network calls, zero external processes.
 */

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>
#include <util/dstr.h>
#include <util/threading.h>
#include <media-io/audio-io.h>
#include <media-io/video-io.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("source-record-pro", "en-US")

MODULE_EXPORT const char *obs_module_name(void)
{
	return "Source Record Pro";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Lightweight, hardware-accelerated separate-source recorder for OBS Studio 33.x on macOS.";
}

#define LOG_PREFIX "[Source Record Pro] "
#define BACKGROUND_CHANNEL 0
#define SOURCE_CHANNEL 1

enum record_mode {
	RECORD_MODE_NONE = 0,
	RECORD_MODE_ALWAYS = 1,
	RECORD_MODE_STREAMING = 2,
	RECORD_MODE_RECORDING = 3,
	RECORD_MODE_STREAMING_OR_RECORDING = 4,
	RECORD_MODE_VIRTUAL_CAMERA = 5,
};

enum audio_mode {
	AUDIO_MODE_TRACK = 0,
	AUDIO_MODE_MULTITRACK = 1,
	AUDIO_MODE_SOURCE = 2,
	AUDIO_MODE_NONE = 3,
};

struct srp_context {
	obs_source_t *source;

	/* Lazy isolated render pipeline (allocated only while recording) */
	obs_view_t *view;
	video_t *video_output;
	audio_t *audio_output; /* Only used in AUDIO_MODE_SOURCE */
	uint32_t width;
	uint32_t height;

	/* Active recording state */
	obs_output_t *file_output;
	obs_encoder_t *video_encoder;
	obs_encoder_t *audio_encoders[MAX_AUDIO_MIXES];
	obs_weak_source_t *audio_source;

	bool want_record;
	bool output_active;
	bool starting_output;
	bool stopping_output;
	bool restart_pending;
	bool closing;
	bool exiting;
	int start_failures;
	uint64_t next_retry_ns;
	volatile long active_stop_threads;

	/* Cached settings */
	enum record_mode rec_mode;
	enum audio_mode aud_mode;
	int audio_track;
	uint32_t audio_track_mask;
	long long max_time_sec;

	/* Hotkeys */
	obs_hotkey_pair_id enable_hotkey;
	obs_hotkey_pair_id pause_hotkey;
	obs_hotkey_id split_hotkey;
	obs_hotkey_id chapter_hotkey;
};

struct srp_stop_job {
	struct srp_context *ctx;
	obs_weak_source_t *weak_source;
	obs_output_t *output;
};

/* Shared session folder timestamp so Facecam + Screen land in the same take folder */
static pthread_mutex_t g_session_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_session_folder[64] = {0};

/* Forward declarations */
static void srp_teardown_view(struct srp_context *ctx);
static void srp_release_encoders(struct srp_context *ctx);
static void srp_close_custom_audio(struct srp_context *ctx);
static void srp_stop_output_async(struct srp_context *ctx);
static void srp_update(void *data, obs_data_t *settings);

/* ------------------------------------------------------------------------- */
/* Utility helpers                                                           */
/* ------------------------------------------------------------------------- */

static bool srp_encoder_available(const char *encoder_id)
{
	if (!encoder_id || !*encoder_id)
		return false;
	const char *val = NULL;
	size_t i = 0;
	while (obs_enum_encoder_types(i++, &val)) {
		if (val && strcmp(val, encoder_id) == 0)
			return true;
	}
	return false;
}

static const char *srp_resolve_video_encoder_id(const char *choice)
{
	if (!choice || !*choice || strcmp(choice, "apple_h264") == 0) {
		if (srp_encoder_available("com.apple.videotoolbox.videoencoder.ave.avc"))
			return "com.apple.videotoolbox.videoencoder.ave.avc";
		if (srp_encoder_available("com.apple.videotoolbox.videoencoder.h264"))
			return "com.apple.videotoolbox.videoencoder.h264";
		return "obs_x264";
	}
	if (strcmp(choice, "apple_hevc") == 0) {
		if (srp_encoder_available("com.apple.videotoolbox.videoencoder.ave.hevc"))
			return "com.apple.videotoolbox.videoencoder.ave.hevc";
		if (srp_encoder_available("com.apple.videotoolbox.videoencoder.hevc"))
			return "com.apple.videotoolbox.videoencoder.hevc";
		return "obs_x264";
	}
	if (strcmp(choice, "apple_prores") == 0) {
		if (srp_encoder_available("com.apple.videotoolbox.videoencoder.prores"))
			return "com.apple.videotoolbox.videoencoder.prores";
		if (srp_encoder_available("com.apple.videotoolbox.videoencoder.ave.avc"))
			return "com.apple.videotoolbox.videoencoder.ave.avc";
		return "obs_x264";
	}
	return "obs_x264";
}

static const char *srp_resolve_audio_encoder_id(void)
{
	if (srp_encoder_available("CoreAudio_aac"))
		return "CoreAudio_aac";
	return "ffmpeg_aac";
}

static const char *srp_format_extension(const char *format)
{
	if (!format || !*format)
		return "mp4";
	if (strcmp(format, "hybrid_mp4") == 0 || strcmp(format, "mp4") == 0)
		return "mp4";
	if (strcmp(format, "hybrid_mov") == 0 || strcmp(format, "mov") == 0)
		return "mov";
	if (strcmp(format, "mkv") == 0)
		return "mkv";
	if (strcmp(format, "flv") == 0)
		return "flv";
	if (strcmp(format, "ts") == 0)
		return "ts";
	return "mp4";
}

static const char *srp_output_id_for_format(const char *format)
{
	if (!format || strcmp(format, "hybrid_mp4") == 0)
		return "mp4_output";
	if (strcmp(format, "hybrid_mov") == 0)
		return "mov_output";
	return "ffmpeg_muxer";
}

static void srp_sanitize_filename(const char *in, char *out, size_t out_size)
{
	if (!out || out_size == 0)
		return;
	if (!in || !*in) {
		snprintf(out, out_size, "Source");
		return;
	}
	size_t j = 0;
	for (size_t i = 0; in[i] != '\0' && j + 1 < out_size; i++) {
		unsigned char c = (unsigned char)in[i];
		if (isalnum(c) || c == '-' || c == '_') {
			out[j++] = (char)c;
		} else if (c == ' ') {
			if (j > 0 && out[j - 1] != '_')
				out[j++] = '_';
		}
	}
	while (j > 0 && out[j - 1] == '_')
		j--;
	if (j == 0)
		snprintf(out, out_size, "Source");
	else
		out[j] = '\0';
}

static void srp_stamp_session_folder(bool force_new)
{
	pthread_mutex_lock(&g_session_mutex);
	if (force_new || g_session_folder[0] == '\0') {
		time_t now = time(NULL);
		struct tm t;
		localtime_r(&now, &t);
		strftime(g_session_folder, sizeof(g_session_folder), "%Y-%m-%d_%H-%M-%S", &t);
	}
	pthread_mutex_unlock(&g_session_mutex);
}

static void srp_clear_session_folder(void)
{
	pthread_mutex_lock(&g_session_mutex);
	g_session_folder[0] = '\0';
	pthread_mutex_unlock(&g_session_mutex);
}

static void srp_get_session_folder(char *buf, size_t len)
{
	pthread_mutex_lock(&g_session_mutex);
	if (g_session_folder[0] == '\0') {
		time_t now = time(NULL);
		struct tm t;
		localtime_r(&now, &t);
		strftime(g_session_folder, sizeof(g_session_folder), "%Y-%m-%d_%H-%M-%S", &t);
	}
	snprintf(buf, len, "%s", g_session_folder);
	pthread_mutex_unlock(&g_session_mutex);
}

static void srp_ensure_parent_dir(const char *filepath)
{
	if (!filepath || !*filepath)
		return;
	struct dstr dir = {0};
	dstr_copy(&dir, filepath);
	char *slash = strrchr(dir.array, '/');
	if (slash && slash > dir.array) {
		*slash = '\0';
		os_mkdirs(dir.array);
	}
	dstr_free(&dir);
}

static void srp_run_on_graphics(obs_task_t task, void *param)
{
	if (obs_in_task_thread(OBS_TASK_GRAPHICS)) {
		task(param);
	} else {
		obs_queue_task(OBS_TASK_GRAPHICS, task, param, false);
	}
}

/* ------------------------------------------------------------------------- */
/* Custom audio source callback (used ONLY in AUDIO_MODE_SOURCE)             */
/* ------------------------------------------------------------------------- */

static void srp_calc_min_ts(obs_source_t *parent, obs_source_t *child, void *param)
{
	UNUSED_PARAMETER(parent);
	uint64_t *min_ts = param;
	if (!child || obs_source_audio_pending(child))
		return;
	const uint64_t ts = obs_source_get_audio_timestamp(child);
	if (!ts)
		return;
	if (!*min_ts || ts < *min_ts)
		*min_ts = ts;
}

static void srp_mix_child_audio(obs_source_t *parent, obs_source_t *child, void *param)
{
	UNUSED_PARAMETER(parent);
	struct obs_source_audio *mixed = param;
	if (!child || obs_source_audio_pending(child))
		return;
	const uint64_t ts = obs_source_get_audio_timestamp(child);
	if (!ts)
		return;

	struct obs_source_audio_mix child_audio;
	obs_source_get_audio_mix(child, &child_audio);

	const size_t channels = (size_t)mixed->speakers;
	const uint64_t diff_ns = (ts > mixed->timestamp) ? (ts - mixed->timestamp) : 0;
	const size_t offset = (size_t)util_mul_div64(diff_ns, mixed->samples_per_sec, 1000000000ULL);
	if (offset >= AUDIO_OUTPUT_FRAMES)
		return;

	const size_t count = AUDIO_OUTPUT_FRAMES - offset;
	for (size_t ch = 0; ch < channels; ch++) {
		float *dst = ((float *)mixed->data[ch]) + offset;
		const float *src = child_audio.output[0].data[ch];
		if (!dst || !src)
			continue;
		for (size_t i = 0; i < count; i++) {
			dst[i] += src[i];
		}
	}
}

/* Zero-overhead silent audio callback so mp4_output/mov_output/ffmpeg_muxer can start in No Audio mode */
static bool srp_silent_audio_callback(void *param, uint64_t start_ts_in, uint64_t end_ts_in,
				      uint64_t *out_ts, uint32_t mixers,
				      struct audio_output_data *mixes)
{
	UNUSED_PARAMETER(param);
	UNUSED_PARAMETER(end_ts_in);
	UNUSED_PARAMETER(mixers);
	UNUSED_PARAMETER(mixes);
	*out_ts = start_ts_in;
	return true;
}

static bool srp_audio_input_callback(void *param, uint64_t start_ts_in, uint64_t end_ts_in,
				     uint64_t *out_ts, uint32_t mixers,
				     struct audio_output_data *mixes)
{
	UNUSED_PARAMETER(end_ts_in);
	struct srp_context *ctx = param;
	if (!ctx || ctx->closing || !ctx->source || obs_source_removed(ctx->source)) {
		*out_ts = start_ts_in;
		return true;
	}

	obs_source_t *audio_src = NULL;
	bool release_src = false;
	if (ctx->audio_source) {
		audio_src = obs_weak_source_get_source(ctx->audio_source);
		if (audio_src)
			release_src = true;
	} else {
		audio_src = obs_filter_get_parent(ctx->source);
	}

	if (!audio_src || obs_source_removed(audio_src)) {
		*out_ts = start_ts_in;
		if (release_src)
			obs_source_release(audio_src);
		return true;
	}

	const uint32_t flags = obs_source_get_output_flags(audio_src);
	if ((flags & OBS_SOURCE_COMPOSITE) != 0) {
		uint64_t min_ts = 0;
		obs_source_enum_active_tree(audio_src, srp_calc_min_ts, &min_ts);
		if (min_ts) {
			struct obs_source_audio mixed = {0};
			for (size_t i = 0; i < MAX_AUDIO_CHANNELS; i++)
				mixed.data[i] = (uint8_t *)mixes[0].data[i];
			mixed.timestamp = min_ts;
			mixed.speakers = audio_output_get_channels(ctx->audio_output);
			mixed.samples_per_sec = audio_output_get_sample_rate(ctx->audio_output);
			mixed.format = AUDIO_FORMAT_FLOAT_PLANAR;
			obs_source_enum_active_tree(audio_src, srp_mix_child_audio, &mixed);

			for (size_t m = 0; m < MAX_AUDIO_MIXES; m++) {
				if ((mixers & (1u << m)) == 0)
					continue;
				for (size_t ch = 0; ch < (size_t)mixed.speakers; ch++) {
					float *p = mixes[m].data[ch];
					if (m > 0 && p && mixes[0].data[ch])
						memcpy(p, mixes[0].data[ch], AUDIO_OUTPUT_FRAMES * sizeof(float));
					for (size_t i = 0; i < AUDIO_OUTPUT_FRAMES; i++) {
						if (p[i] > 1.0f)
							p[i] = 1.0f;
						else if (p[i] < -1.0f)
							p[i] = -1.0f;
					}
				}
			}
			*out_ts = min_ts;
		} else {
			*out_ts = start_ts_in;
		}
		if (release_src)
			obs_source_release(audio_src);
		return true;
	}

	if ((flags & OBS_SOURCE_AUDIO) == 0) {
		*out_ts = start_ts_in;
		if (release_src)
			obs_source_release(audio_src);
		return true;
	}

	const uint64_t source_ts = obs_source_get_audio_timestamp(audio_src);
	if (!source_ts) {
		*out_ts = start_ts_in;
		if (release_src)
			obs_source_release(audio_src);
		return true;
	}

	if (obs_source_audio_pending(audio_src)) {
		if (release_src)
			obs_source_release(audio_src);
		return false;
	}

	struct obs_source_audio_mix audio;
	obs_source_get_audio_mix(audio_src, &audio);

	const size_t channels = audio_output_get_channels(ctx->audio_output);
	for (size_t m = 0; m < MAX_AUDIO_MIXES; m++) {
		if ((mixers & (1u << m)) == 0)
			continue;
		for (size_t ch = 0; ch < channels; ch++) {
			float *out = mixes[m].data[ch];
			const float *in = audio.output[0].data[ch];
			if (!out || !in)
				continue;
			for (size_t i = 0; i < AUDIO_OUTPUT_FRAMES; i++) {
				float v = in[i];
				if (v > 1.0f)
					v = 1.0f;
				else if (v < -1.0f)
					v = -1.0f;
				out[i] = v;
			}
		}
	}

	*out_ts = source_ts;
	if (release_src)
		obs_source_release(audio_src);
	return true;
}

/* ------------------------------------------------------------------------- */
/* Lazy obs_view_t & audio_output lifecycle                                  */
/* ------------------------------------------------------------------------- */

static bool srp_ensure_view(struct srp_context *ctx, obs_source_t *parent, obs_data_t *settings)
{
	uint32_t w = obs_source_get_width(parent);
	uint32_t h = obs_source_get_height(parent);
	if (w == 0 || h == 0)
		return false;

	/* Ensure even dimensions for hardware YUV420 encoders */
	w = (w + 1u) & ~1u;
	h = (h + 1u) & ~1u;

	if (!ctx->view)
		ctx->view = obs_view_create();
	if (!ctx->view)
		return false;

	if (!ctx->video_output || ctx->width != w || ctx->height != h) {
		if (ctx->video_output) {
			obs_view_remove(ctx->view);
			ctx->video_output = NULL;
		}
		struct obs_video_info ovi = {0};
		obs_get_video_info(&ovi);
		ovi.base_width = w;
		ovi.base_height = h;
		ovi.output_width = w;
		ovi.output_height = h;
		ovi.output_format = VIDEO_FORMAT_NV12;

		ctx->video_output = obs_view_add2(ctx->view, &ovi);
		if (!ctx->video_output) {
			blog(LOG_ERROR, LOG_PREFIX "Failed to bind obs_view_add2 (%ux%u)", w, h);
			return false;
		}
		ctx->width = w;
		ctx->height = h;
	}

	/* Background color source for transparent/alpha sources */
	obs_source_t *bg = obs_view_get_source(ctx->view, BACKGROUND_CHANNEL);
	if (!bg) {
		bg = obs_source_create_private("color_source", "SRP Background", NULL);
		if (bg)
			obs_view_set_source(ctx->view, BACKGROUND_CHANNEL, bg);
	}
	if (bg) {
		obs_data_t *cs = obs_source_get_settings(bg);
		const long long color = obs_data_get_int(settings, "background_color");
		if (obs_data_get_int(cs, "color") != color ||
		    obs_data_get_int(cs, "width") != (long long)w ||
		    obs_data_get_int(cs, "height") != (long long)h) {
			obs_data_set_int(cs, "color", color);
			obs_data_set_int(cs, "width", (long long)w);
			obs_data_set_int(cs, "height", (long long)h);
			obs_source_update(bg, cs);
		}
		obs_data_release(cs);
		obs_source_release(bg);
	}

	obs_source_t *cur = obs_view_get_source(ctx->view, SOURCE_CHANNEL);
	if (cur != parent)
		obs_view_set_source(ctx->view, SOURCE_CHANNEL, parent);
	if (cur)
		obs_source_release(cur);

	return true;
}

static void srp_teardown_view(struct srp_context *ctx)
{
	if (!ctx || !ctx->view)
		return;
	obs_view_set_source(ctx->view, SOURCE_CHANNEL, NULL);
	obs_view_set_source(ctx->view, BACKGROUND_CHANNEL, NULL);
	if (ctx->video_output) {
		obs_view_remove(ctx->view);
		ctx->video_output = NULL;
	}
	obs_view_destroy(ctx->view);
	ctx->view = NULL;
	ctx->width = 0;
	ctx->height = 0;
}

static void srp_close_custom_audio(struct srp_context *ctx)
{
	if (ctx->audio_output) {
		audio_output_close(ctx->audio_output);
		ctx->audio_output = NULL;
	}
}

static void srp_release_encoders(struct srp_context *ctx)
{
	if (ctx->video_encoder) {
		obs_encoder_release(ctx->video_encoder);
		ctx->video_encoder = NULL;
	}
	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		if (ctx->audio_encoders[i]) {
			obs_encoder_release(ctx->audio_encoders[i]);
			ctx->audio_encoders[i] = NULL;
		}
	}
}

/* ------------------------------------------------------------------------- */
/* Non-blocking async output stop (prevents macOS "Stopping Recording" hang) */
/* ------------------------------------------------------------------------- */

static void srp_stop_complete_task(void *data)
{
	struct srp_stop_job *job = data;
	if (!job)
		return;

	obs_source_t *source = obs_weak_source_get_source(job->weak_source);
	if (source) {
		struct srp_context *ctx = obs_obj_get_data(source);
		if (ctx) {
			ctx->stopping_output = false;
			if (ctx->output_active) {
				ctx->output_active = false;
				obs_source_t *parent = obs_filter_get_parent(ctx->source);
				if (parent)
					obs_source_dec_showing(parent);
			}
			srp_release_encoders(ctx);
			srp_close_custom_audio(ctx);

			/* Lazy teardown: drop GPU/CPU render overhead back to 0% when idle */
			if (!ctx->want_record || ctx->closing) {
				srp_teardown_view(ctx);
			}
		}
		obs_source_release(source);
	}
	obs_weak_source_release(job->weak_source);
	bfree(job);
}

static void *srp_stop_thread_fn(void *data)
{
	struct srp_stop_job *job = data;
	if (!job)
		return NULL;

	if (job->output) {
		if (obs_output_active(job->output)) {
			obs_output_stop(job->output);
			const uint64_t t0 = os_gettime_ns();
			bool forced = false;
			while (obs_output_active(job->output)) {
				os_sleep_ms(10);
				const uint64_t elapsed = os_gettime_ns() - t0;
				if (!forced && elapsed > 5000000000ULL) {
					blog(LOG_WARNING, LOG_PREFIX "Output stop exceeded 5s; forcing stop.");
					obs_output_force_stop(job->output);
					forced = true;
				}
				if (forced && elapsed > 10000000000ULL) {
					blog(LOG_ERROR, LOG_PREFIX "Output timed out after 10s.");
					break;
				}
			}
		}
		obs_output_release(job->output);
		job->output = NULL;
	}

	if (job->ctx)
		os_atomic_dec_long(&job->ctx->active_stop_threads);

	srp_run_on_graphics(srp_stop_complete_task, job);
	return NULL;
}

static void srp_stop_output_async(struct srp_context *ctx)
{
	if (!ctx || !ctx->file_output)
		return;

	obs_output_t *out = ctx->file_output;
	ctx->file_output = NULL;
	ctx->stopping_output = true;

	struct srp_stop_job *job = bzalloc(sizeof(struct srp_stop_job));
	job->ctx = ctx;
	job->weak_source = obs_source_get_weak_source(ctx->source);
	job->output = out;

	os_atomic_inc_long(&ctx->active_stop_threads);

	pthread_t th;
	if (pthread_create(&th, NULL, srp_stop_thread_fn, job) == 0) {
		pthread_detach(th);
	} else {
		srp_stop_thread_fn(job);
	}
}

/* ------------------------------------------------------------------------- */
/* Encoder & output creation                                                 */
/* ------------------------------------------------------------------------- */

static bool srp_setup_encoders(struct srp_context *ctx, obs_source_t *parent, obs_data_t *settings)
{
	srp_release_encoders(ctx);
	srp_close_custom_audio(ctx);

	const char *parent_name = parent ? obs_source_get_name(parent) : "Source";
	const char *enc_choice = obs_data_get_string(settings, "encoder");
	const char *enc_id = NULL;

	/* Progressive fallback if a hardware encoder rejects Retina resolution or hits a session limit */
	if (ctx->start_failures == 0) {
		enc_id = srp_resolve_video_encoder_id(enc_choice);
	} else if (ctx->start_failures == 1) {
		if (!enc_choice || strcmp(enc_choice, "apple_hevc") != 0)
			enc_id = srp_resolve_video_encoder_id("apple_hevc");
		else
			enc_id = srp_resolve_video_encoder_id("apple_h264");
		blog(LOG_WARNING, LOG_PREFIX "Retrying '%s' (%ux%u) with fallback encoder '%s'",
		     parent_name, ctx->width, ctx->height, enc_id);
	} else {
		enc_id = "obs_x264";
		blog(LOG_WARNING, LOG_PREFIX "Retrying '%s' (%ux%u) with software fallback 'obs_x264'",
		     parent_name, ctx->width, ctx->height);
	}

	const char *rate_ctrl = obs_data_get_string(settings, "rate_control");
	const long long quality = obs_data_get_int(settings, "quality");
	const long long bitrate = obs_data_get_int(settings, "bitrate");
	const long long keyint = obs_data_get_int(settings, "keyint_sec");
	const bool use_bframes = obs_data_get_bool(settings, "use_bframes");

	obs_data_t *vset = obs_data_create();
	if (strstr(enc_id, "videotoolbox") != NULL) {
		if (strcmp(rate_ctrl, "CBR") == 0) {
			obs_data_set_string(vset, "rate_control", "CBR");
			obs_data_set_int(vset, "bitrate", bitrate > 0 ? bitrate : 12000);
		} else {
			obs_data_set_string(vset, "rate_control", "CRF");
			obs_data_set_int(vset, "quality", quality > 0 ? quality : 68);
		}
		obs_data_set_int(vset, "keyint_sec", keyint > 0 ? keyint : 2);
		obs_data_set_bool(vset, "bframes", use_bframes);
		/* Do not force profile="high" — let VideoToolbox pick the valid profile/level for Retina & HEVC/ProRes */
	} else {
		/* obs_x264 software fallback tuned for low CPU load */
		obs_data_set_string(vset, "preset", "veryfast");
		if (strcmp(rate_ctrl, "CBR") == 0) {
			obs_data_set_string(vset, "rate_control", "CBR");
			obs_data_set_int(vset, "bitrate", bitrate > 0 ? bitrate : 10000);
		} else {
			/* Map 1-100 quality to x264 CRF 32..14 */
			long long crf = 32 - ((quality * 18) / 100);
			if (crf < 14)
				crf = 14;
			if (crf > 32)
				crf = 32;
			obs_data_set_string(vset, "rate_control", "CRF");
			obs_data_set_int(vset, "crf", crf);
		}
		obs_data_set_int(vset, "keyint_sec", keyint > 0 ? keyint : 2);
	}

	char venc_name[160];
	snprintf(venc_name, sizeof(venc_name), "SRP Video (%s)", parent_name);
	ctx->video_encoder = obs_video_encoder_create(enc_id, venc_name, vset, NULL);
	obs_data_release(vset);
	if (!ctx->video_encoder) {
		blog(LOG_ERROR, LOG_PREFIX "Could not create video encoder '%s' for '%s'", enc_id, parent_name);
		return false;
	}

	obs_encoder_set_video(ctx->video_encoder, ctx->video_output);

	/* Laptop-saver: optional FPS divisor (e.g., 2x = 30fps facecam on 60fps canvas) */
	uint32_t fps_div = (uint32_t)obs_data_get_int(settings, "fps_divisor");
	if (fps_div >= 1 && fps_div <= 3)
		obs_encoder_set_frame_rate_divisor(ctx->video_encoder, fps_div);

	/* Laptop-saver: optional GPU hardware rescale */
	if (obs_data_get_bool(settings, "enable_scale")) {
		uint32_t sw = (uint32_t)obs_data_get_int(settings, "scale_width");
		uint32_t sh = (uint32_t)obs_data_get_int(settings, "scale_height");
		sw = (sw + 1u) & ~1u;
		sh = (sh + 1u) & ~1u;
		if (sw >= 64 && sh >= 64) {
			obs_encoder_set_scaled_size(ctx->video_encoder, sw, sh);
			obs_encoder_set_gpu_scale_type(ctx->video_encoder, OBS_SCALE_BICUBIC);
		}
	}

	/* Audio encoder setup */
	const char *aenc_id = srp_resolve_audio_encoder_id();
	const long long abitrate = obs_data_get_int(settings, "audio_bitrate");

	if (ctx->aud_mode == AUDIO_MODE_NONE) {
		/*
		 * OBS mp4_output/mov_output/ffmpeg_muxer declare OBS_OUTPUT_AUDIO and require
		 * at least one audio encoder to pass obs_output_can_begin_data_capture().
		 * Attach a lightweight silent audio track so Video-Only mode starts reliably.
		 */
		struct obs_audio_info oai = {0};
		obs_get_audio_info(&oai);

		char aout_name[160];
		snprintf(aout_name, sizeof(aout_name), "SRP SilentOut (%s)", parent_name);
		struct audio_output_info ai = {0};
		ai.name = aout_name;
		ai.samples_per_sec = oai.samples_per_sec ? oai.samples_per_sec : 48000;
		ai.format = AUDIO_FORMAT_FLOAT_PLANAR;
		ai.speakers = oai.speakers ? oai.speakers : SPEAKERS_STEREO;
		ai.input_callback = srp_silent_audio_callback;
		ai.input_param = ctx;

		if (audio_output_open(&ctx->audio_output, &ai) == 0) {
			char aenc_name[160];
			snprintf(aenc_name, sizeof(aenc_name), "SRP Silent Audio (%s)", parent_name);
			obs_data_t *aset = obs_data_create();
			obs_data_set_int(aset, "bitrate", 64);
			ctx->audio_encoders[0] = obs_audio_encoder_create(aenc_id, aenc_name, aset, 0, NULL);
			obs_data_release(aset);
			if (ctx->audio_encoders[0])
				obs_encoder_set_audio(ctx->audio_encoders[0], ctx->audio_output);
		} else {
			blog(LOG_ERROR, LOG_PREFIX "Failed to open silent audio_output for '%s'", parent_name);
			return false;
		}
		return true;
	}

	if (ctx->aud_mode == AUDIO_MODE_SOURCE) {
		struct obs_audio_info oai = {0};
		obs_get_audio_info(&oai);

		char aout_name[160];
		snprintf(aout_name, sizeof(aout_name), "SRP AudioOut (%s)", parent_name);
		struct audio_output_info ai = {0};
		ai.name = aout_name;
		ai.samples_per_sec = oai.samples_per_sec ? oai.samples_per_sec : 48000;
		ai.format = AUDIO_FORMAT_FLOAT_PLANAR;
		ai.speakers = oai.speakers ? oai.speakers : SPEAKERS_STEREO;
		ai.input_callback = srp_audio_input_callback;
		ai.input_param = ctx;

		if (audio_output_open(&ctx->audio_output, &ai) != 0) {
			blog(LOG_ERROR, LOG_PREFIX "Failed to open custom audio_output for '%s'", parent_name);
			return true; /* Proceed video-only rather than failing recording */
		}

		char aenc_name[160];
		snprintf(aenc_name, sizeof(aenc_name), "SRP Audio (%s)", parent_name);
		obs_data_t *aset = obs_data_create();
		obs_data_set_int(aset, "bitrate", abitrate > 0 ? abitrate : 160);
		ctx->audio_encoders[0] = obs_audio_encoder_create(aenc_id, aenc_name, aset, 0, NULL);
		obs_data_release(aset);
		if (ctx->audio_encoders[0])
			obs_encoder_set_audio(ctx->audio_encoders[0], ctx->audio_output);
	} else if (ctx->aud_mode == AUDIO_MODE_TRACK) {
		size_t mixer_idx = (ctx->audio_track >= 1 && ctx->audio_track <= MAX_AUDIO_MIXES)
					   ? (size_t)(ctx->audio_track - 1)
					   : 0;
		char aenc_name[160];
		snprintf(aenc_name, sizeof(aenc_name), "SRP Audio Track (%s)", parent_name);
		obs_data_t *aset = obs_data_create();
		obs_data_set_int(aset, "bitrate", abitrate > 0 ? abitrate : 160);
		ctx->audio_encoders[0] = obs_audio_encoder_create(aenc_id, aenc_name, aset, mixer_idx, NULL);
		obs_data_release(aset);
		if (ctx->audio_encoders[0])
			obs_encoder_set_audio(ctx->audio_encoders[0], obs_get_audio());
	} else if (ctx->aud_mode == AUDIO_MODE_MULTITRACK) {
		for (size_t idx = 0; idx < MAX_AUDIO_MIXES; idx++) {
			if ((ctx->audio_track_mask & (1u << idx)) == 0)
				continue;
			char name[160];
			snprintf(name, sizeof(name), "SRP Audio Track %zu (%s)", idx + 1, parent_name);
			obs_data_t *aset = obs_data_create();
			obs_data_set_int(aset, "bitrate", abitrate > 0 ? abitrate : 160);
			ctx->audio_encoders[idx] = obs_audio_encoder_create(aenc_id, name, aset, idx, NULL);
			obs_data_release(aset);
			if (ctx->audio_encoders[idx])
				obs_encoder_set_audio(ctx->audio_encoders[idx], obs_get_audio());
		}
	}

	return true;
}

static void srp_start_output_task(void *param)
{
	obs_weak_source_t *weak = param;
	obs_source_t *source = weak ? obs_weak_source_get_source(weak) : NULL;
	if (weak)
		obs_weak_source_release(weak);
	if (!source)
		return;

	struct srp_context *ctx = obs_obj_get_data(source);
	if (!ctx || ctx->closing || ctx->exiting) {
		obs_source_release(source);
		return;
	}

	obs_source_t *parent = obs_filter_get_parent(ctx->source);
	const char *parent_name = parent ? obs_source_get_name(parent) : obs_source_get_name(ctx->source);

	if (ctx->file_output && !obs_output_active(ctx->file_output)) {
		if (obs_output_start(ctx->file_output)) {
			ctx->start_failures = 0;
			ctx->next_retry_ns = 0;
			if (!ctx->output_active) {
				ctx->output_active = true;
				if (parent)
					obs_source_inc_showing(parent);
			}
			blog(LOG_INFO, LOG_PREFIX "Started recording source '%s' (%ux%u)",
			     parent_name, ctx->width, ctx->height);
		} else {
			const char *err = obs_output_get_last_error(ctx->file_output);
			ctx->start_failures++;
			ctx->next_retry_ns = os_gettime_ns() + 500000000ULL;
			blog(LOG_ERROR, LOG_PREFIX "obs_output_start failed for '%s' (%ux%u, attempt %d): %s",
			     parent_name, ctx->width, ctx->height, ctx->start_failures,
			     err ? err : "unknown error");

			/* Release failed output & encoders so srp_tick can cleanly retry with fallback */
			obs_output_release(ctx->file_output);
			ctx->file_output = NULL;
			srp_release_encoders(ctx);
			srp_close_custom_audio(ctx);
		}
	}
	ctx->starting_output = false;
	obs_source_release(source);
}

static void srp_start_file_output(struct srp_context *ctx, obs_source_t *parent, obs_data_t *settings)
{
	if (ctx->stopping_output || ctx->starting_output)
		return;

	const char *parent_name = parent ? obs_source_get_name(parent) : "Source";
	const char *base_path = obs_data_get_string(settings, "path");
	char *default_obs_path = NULL;
	if (!base_path || !*base_path) {
		default_obs_path = obs_frontend_get_current_record_output_path();
		if (default_obs_path && *default_obs_path) {
			base_path = default_obs_path;
		} else {
			const char *home = getenv("HOME");
			base_path = home ? home : "/tmp";
		}
	}

	const char *format = obs_data_get_string(settings, "rec_format");
	const char *ext = srp_format_extension(format);
	const char *fmt_str = obs_data_get_string(settings, "filename_formatting");
	if (!fmt_str || !*fmt_str)
		fmt_str = "%CCYY-%MM-%DD_%hh-%mm-%ss";

	char *formatted = os_generate_formatted_filename(ext, false, fmt_str);

	char src_prefix[128] = {0};
	if (obs_data_get_bool(settings, "auto_source_prefix")) {
		srp_sanitize_filename(parent_name, src_prefix, sizeof(src_prefix));
		/* Avoid doubling prefix (e.g. WebCam_WebCam_) if user also typed it in Filename Formatting */
		size_t plen = strlen(src_prefix);
		if (plen > 0 && strncasecmp(formatted, src_prefix, plen) == 0 &&
		    (formatted[plen] == '_' || formatted[plen] == '-' || formatted[plen] == ' ')) {
			src_prefix[0] = '\0';
		}
	}

	struct dstr dir = {0};
	dstr_copy(&dir, base_path);
	while (dir.len > 1 && dir.array[dir.len - 1] == '/')
		dstr_resize(&dir, dir.len - 1);

	if (obs_data_get_bool(settings, "group_session_folder")) {
		char session_dir[64];
		srp_get_session_folder(session_dir, sizeof(session_dir));
		dstr_catf(&dir, "/%s", session_dir);
	}

	struct dstr full_path = {0};
	if (src_prefix[0] != '\0')
		dstr_catf(&full_path, "%s/%s_%s", dir.array, src_prefix, formatted);
	else
		dstr_catf(&full_path, "%s/%s", dir.array, formatted);

	bfree(formatted);
	if (default_obs_path)
		bfree(default_obs_path);

	srp_ensure_parent_dir(full_path.array);
	blog(LOG_INFO, LOG_PREFIX "Preparing output for '%s' (%ux%u) -> %s",
	     parent_name, ctx->width, ctx->height, full_path.array);

	const char *output_id = srp_output_id_for_format(format);
	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "path", full_path.array);
	obs_data_set_string(s, "directory", dir.array);
	obs_data_set_string(s, "format", fmt_str);
	obs_data_set_string(s, "extension", ext);

	const bool split_file = obs_data_get_bool(settings, "split_file");
	obs_data_set_bool(s, "split_file", split_file);
	if (split_file) {
		obs_data_set_int(s, "max_time_sec", obs_data_get_int(settings, "max_time_sec"));
		obs_data_set_int(s, "max_size_mb", obs_data_get_int(settings, "max_size_mb"));
	}

	dstr_free(&dir);
	dstr_free(&full_path);

	if (ctx->file_output && strcmp(obs_output_get_id(ctx->file_output), output_id) != 0) {
		obs_output_release(ctx->file_output);
		ctx->file_output = NULL;
	}

	char out_name[160];
	snprintf(out_name, sizeof(out_name), "SRP Output (%s)", parent_name);
	if (!ctx->file_output)
		ctx->file_output = obs_output_create(output_id, out_name, s, NULL);
	else
		obs_output_update(ctx->file_output, s);

	obs_data_release(s);

	if (!ctx->file_output) {
		blog(LOG_ERROR, LOG_PREFIX "Failed to create output '%s' for '%s'", output_id, parent_name);
		srp_release_encoders(ctx);
		srp_close_custom_audio(ctx);
		ctx->start_failures++;
		ctx->next_retry_ns = os_gettime_ns() + 500000000ULL;
		return;
	}

	obs_output_set_video_encoder(ctx->file_output, ctx->video_encoder);

	size_t audio_slot = 0;
	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		if (ctx->audio_encoders[i])
			obs_output_set_audio_encoder(ctx->file_output, ctx->audio_encoders[i], audio_slot++);
	}

	ctx->starting_output = true;
	obs_queue_task(OBS_TASK_GRAPHICS, srp_start_output_task,
		       obs_source_get_weak_source(ctx->source), false);
}

/* ------------------------------------------------------------------------- */
/* Record mode evaluation & frontend sync                                    */
/* ------------------------------------------------------------------------- */

static bool srp_evaluate_should_record(struct srp_context *ctx)
{
	if (!ctx || ctx->closing || ctx->exiting)
		return false;
	if (!obs_source_enabled(ctx->source))
		return false;

	switch (ctx->rec_mode) {
	case RECORD_MODE_ALWAYS:
		return true;
	case RECORD_MODE_STREAMING:
		return obs_frontend_streaming_active();
	case RECORD_MODE_RECORDING:
		return obs_frontend_recording_active();
	case RECORD_MODE_STREAMING_OR_RECORDING:
		return obs_frontend_streaming_active() || obs_frontend_recording_active();
	case RECORD_MODE_VIRTUAL_CAMERA:
		return obs_frontend_virtualcam_active();
	case RECORD_MODE_NONE:
	default:
		return false;
	}
}

static void srp_frontend_update_task(void *param)
{
	obs_weak_source_t *weak = param;
	obs_source_t *source = obs_weak_source_get_source(weak);
	if (source) {
		obs_data_t *s = obs_source_get_settings(source);
		srp_update(obs_obj_get_data(source), s);
		obs_data_release(s);
		obs_source_release(source);
	}
	obs_weak_source_release(weak);
}

static void srp_frontend_event(enum obs_frontend_event event, void *data)
{
	struct srp_context *ctx = data;
	if (!ctx)
		return;

	switch (event) {
	case OBS_FRONTEND_EVENT_RECORDING_STARTING:
	case OBS_FRONTEND_EVENT_RECORDING_STARTED:
	case OBS_FRONTEND_EVENT_STREAMING_STARTING:
	case OBS_FRONTEND_EVENT_STREAMING_STARTED:
	case OBS_FRONTEND_EVENT_VIRTUALCAM_STARTED:
		srp_stamp_session_folder(event == OBS_FRONTEND_EVENT_RECORDING_STARTING ||
					 event == OBS_FRONTEND_EVENT_STREAMING_STARTING);
		obs_queue_task(OBS_TASK_GRAPHICS, srp_frontend_update_task,
			       obs_source_get_weak_source(ctx->source), false);
		break;

	case OBS_FRONTEND_EVENT_RECORDING_STOPPING:
	case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
	case OBS_FRONTEND_EVENT_STREAMING_STOPPING:
	case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
	case OBS_FRONTEND_EVENT_VIRTUALCAM_STOPPED:
		if (event == OBS_FRONTEND_EVENT_RECORDING_STOPPED)
			srp_clear_session_folder();
		obs_queue_task(OBS_TASK_GRAPHICS, srp_frontend_update_task,
			       obs_source_get_weak_source(ctx->source), false);
		break;

	case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
		if (ctx->file_output && obs_output_can_pause(ctx->file_output))
			obs_output_pause(ctx->file_output, true);
		break;

	case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
		if (ctx->file_output && obs_output_can_pause(ctx->file_output))
			obs_output_pause(ctx->file_output, false);
		break;

	case OBS_FRONTEND_EVENT_EXIT:
	case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
		ctx->exiting = true;
		ctx->want_record = false;
		srp_stop_output_async(ctx);
		break;

	default:
		break;
	}
}

/* ------------------------------------------------------------------------- */
/* Hotkeys                                                                   */
/* ------------------------------------------------------------------------- */

static bool srp_enable_hotkey(void *data, obs_hotkey_pair_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return false;
	struct srp_context *ctx = data;
	if (!obs_source_enabled(ctx->source)) {
		obs_source_set_enabled(ctx->source, true);
		return true;
	}
	return false;
}

static bool srp_disable_hotkey(void *data, obs_hotkey_pair_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return false;
	struct srp_context *ctx = data;
	if (obs_source_enabled(ctx->source)) {
		obs_source_set_enabled(ctx->source, false);
		return true;
	}
	return false;
}

static bool srp_pause_hotkey(void *data, obs_hotkey_pair_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return false;
	struct srp_context *ctx = data;
	if (ctx->file_output && obs_output_can_pause(ctx->file_output) && !obs_output_paused(ctx->file_output)) {
		obs_output_pause(ctx->file_output, true);
		return true;
	}
	return false;
}

static bool srp_unpause_hotkey(void *data, obs_hotkey_pair_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return false;
	struct srp_context *ctx = data;
	if (ctx->file_output && obs_output_can_pause(ctx->file_output) && obs_output_paused(ctx->file_output)) {
		obs_output_pause(ctx->file_output, false);
		return true;
	}
	return false;
}

static void srp_split_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return;
	struct srp_context *ctx = data;
	if (ctx->file_output && obs_output_active(ctx->file_output)) {
		proc_handler_t *ph = obs_output_get_proc_handler(ctx->file_output);
		calldata_t cd = {0};
		proc_handler_call(ph, "split_file", &cd);
		calldata_free(&cd);
	}
}

static void srp_chapter_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return;
	struct srp_context *ctx = data;
	if (ctx->file_output && obs_output_active(ctx->file_output)) {
		proc_handler_t *ph = obs_output_get_proc_handler(ctx->file_output);
		calldata_t cd = {0};
		proc_handler_call(ph, "add_chapter", &cd);
		calldata_free(&cd);
	}
}

/* ------------------------------------------------------------------------- */
/* Filter callbacks                                                          */
/* ------------------------------------------------------------------------- */

static const char *srp_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("SourceRecordPro");
}

static void srp_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "record_mode", RECORD_MODE_RECORDING);

	char *obs_rec_path = obs_frontend_get_current_record_output_path();
	if (obs_rec_path && *obs_rec_path) {
		obs_data_set_default_string(settings, "path", obs_rec_path);
		bfree(obs_rec_path);
	} else {
		if (obs_rec_path)
			bfree(obs_rec_path);
		const char *home = getenv("HOME");
		struct dstr movies = {0};
		dstr_printf(&movies, "%s/Movies", home ? home : "/tmp");
		obs_data_set_default_string(settings, "path", movies.array);
		dstr_free(&movies);
	}

	obs_data_set_default_bool(settings, "group_session_folder", true);
	obs_data_set_default_bool(settings, "auto_source_prefix", true);
	obs_data_set_default_string(settings, "filename_formatting", "%CCYY-%MM-%DD_%hh-%mm-%ss");
	obs_data_set_default_string(settings, "rec_format", "hybrid_mp4");
	obs_data_set_default_bool(settings, "split_file", false);
	obs_data_set_default_int(settings, "max_time_sec", 0);
	obs_data_set_default_int(settings, "max_size_mb", 0);

	obs_data_set_default_string(settings, "encoder", "apple_h264");
	obs_data_set_default_string(settings, "rate_control", "CRF");
	obs_data_set_default_int(settings, "quality", 68);
	obs_data_set_default_int(settings, "bitrate", 12000);
	obs_data_set_default_int(settings, "keyint_sec", 2);
	obs_data_set_default_bool(settings, "use_bframes", false);
	obs_data_set_default_int(settings, "fps_divisor", 1);
	obs_data_set_default_bool(settings, "enable_scale", false);
	obs_data_set_default_int(settings, "scale_width", 1920);
	obs_data_set_default_int(settings, "scale_height", 1080);
	obs_data_set_default_int(settings, "background_color", 0xFF000000);

	obs_data_set_default_int(settings, "audio_mode", AUDIO_MODE_TRACK);
	obs_data_set_default_int(settings, "audio_track", 1);
	obs_data_set_default_bool(settings, "track_1", true);
	obs_data_set_default_bool(settings, "track_2", true);
	obs_data_set_default_bool(settings, "track_3", false);
	obs_data_set_default_bool(settings, "track_4", false);
	obs_data_set_default_bool(settings, "track_5", false);
	obs_data_set_default_bool(settings, "track_6", false);
	obs_data_set_default_int(settings, "audio_bitrate", 160);
}

static void srp_update(void *data, obs_data_t *settings)
{
	struct srp_context *ctx = data;
	if (!ctx || !settings)
		return;

	ctx->start_failures = 0;
	ctx->next_retry_ns = 0;
	ctx->rec_mode = (enum record_mode)obs_data_get_int(settings, "record_mode");
	ctx->aud_mode = (enum audio_mode)obs_data_get_int(settings, "audio_mode");
	ctx->audio_track = (int)obs_data_get_int(settings, "audio_track");
	ctx->max_time_sec = obs_data_get_int(settings, "max_time_sec");

	uint32_t mask = 0;
	for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
		char key[16];
		snprintf(key, sizeof(key), "track_%d", i + 1);
		if (obs_data_get_bool(settings, key))
			mask |= (1u << i);
	}
	if (mask == 0)
		mask = 1u;
	ctx->audio_track_mask = mask;

	if (ctx->audio_source) {
		obs_weak_source_release(ctx->audio_source);
		ctx->audio_source = NULL;
	}
	if (ctx->aud_mode == AUDIO_MODE_SOURCE) {
		const char *asrc_name = obs_data_get_string(settings, "audio_source");
		if (asrc_name && *asrc_name) {
			obs_source_t *asrc = obs_get_source_by_name(asrc_name);
			if (asrc) {
				ctx->audio_source = obs_source_get_weak_source(asrc);
				obs_source_release(asrc);
			}
		}
	}

	const bool should_rec = srp_evaluate_should_record(ctx);
	ctx->want_record = should_rec;

	if (!should_rec && ctx->file_output) {
		srp_stop_output_async(ctx);
	}
}

static void *srp_create(obs_data_t *settings, obs_source_t *source)
{
	struct srp_context *ctx = bzalloc(sizeof(struct srp_context));
	ctx->source = source;
	ctx->enable_hotkey = OBS_INVALID_HOTKEY_PAIR_ID;
	ctx->pause_hotkey = OBS_INVALID_HOTKEY_PAIR_ID;
	ctx->split_hotkey = OBS_INVALID_HOTKEY_ID;
	ctx->chapter_hotkey = OBS_INVALID_HOTKEY_ID;

	obs_frontend_add_event_callback(srp_frontend_event, ctx);
	srp_update(ctx, settings);
	return ctx;
}

static void srp_destroy(void *data)
{
	struct srp_context *ctx = data;
	if (!ctx)
		return;

	ctx->closing = true;
	ctx->want_record = false;
	obs_frontend_remove_event_callback(srp_frontend_event, ctx);

	if (ctx->enable_hotkey != OBS_INVALID_HOTKEY_PAIR_ID)
		obs_hotkey_pair_unregister(ctx->enable_hotkey);
	if (ctx->pause_hotkey != OBS_INVALID_HOTKEY_PAIR_ID)
		obs_hotkey_pair_unregister(ctx->pause_hotkey);
	if (ctx->split_hotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(ctx->split_hotkey);
	if (ctx->chapter_hotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(ctx->chapter_hotkey);

	if (ctx->file_output) {
		if (obs_output_active(ctx->file_output))
			obs_output_force_stop(ctx->file_output);
		obs_output_release(ctx->file_output);
		ctx->file_output = NULL;
	}

	/* Wait up to 3s for any detached stop worker to finish cleanly */
	uint64_t wait_start = os_gettime_ns();
	while (os_atomic_load_long(&ctx->active_stop_threads) > 0 &&
	       (os_gettime_ns() - wait_start < 3000000000ULL)) {
		os_sleep_ms(10);
	}

	if (ctx->output_active) {
		ctx->output_active = false;
		obs_source_t *parent = obs_filter_get_parent(ctx->source);
		if (parent)
			obs_source_dec_showing(parent);
	}

	srp_release_encoders(ctx);
	srp_close_custom_audio(ctx);
	srp_teardown_view(ctx);

	if (ctx->audio_source) {
		obs_weak_source_release(ctx->audio_source);
		ctx->audio_source = NULL;
	}

	bfree(ctx);
}

static void srp_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	struct srp_context *ctx = data;
	if (!ctx || ctx->closing || ctx->exiting)
		return;

	obs_source_t *parent = obs_filter_get_parent(ctx->source);
	if (!parent || obs_obj_is_private(parent))
		return;

	/* Register source-scoped hotkeys once */
	if (ctx->enable_hotkey == OBS_INVALID_HOTKEY_PAIR_ID) {
		ctx->enable_hotkey = obs_hotkey_pair_register_source(
			parent, "srp.enable", obs_module_text("Hotkey.Enable"),
			"srp.disable", obs_module_text("Hotkey.Disable"),
			srp_enable_hotkey, srp_disable_hotkey, ctx, ctx);
	}
	if (ctx->pause_hotkey == OBS_INVALID_HOTKEY_PAIR_ID) {
		ctx->pause_hotkey = obs_hotkey_pair_register_source(
			parent, "srp.pause", obs_module_text("Hotkey.Pause"),
			"srp.unpause", obs_module_text("Hotkey.Unpause"),
			srp_pause_hotkey, srp_unpause_hotkey, ctx, ctx);
	}
	if (ctx->split_hotkey == OBS_INVALID_HOTKEY_ID) {
		ctx->split_hotkey = obs_hotkey_register_source(
			parent, "srp.split", obs_module_text("Hotkey.Split"),
			srp_split_hotkey, ctx);
	}
	if (ctx->chapter_hotkey == OBS_INVALID_HOTKEY_ID) {
		ctx->chapter_hotkey = obs_hotkey_register_source(
			parent, "srp.chapter", obs_module_text("Hotkey.Chapter"),
			srp_chapter_hotkey, ctx);
	}

	/* Re-evaluate live state in case filter eye-icon was toggled */
	const bool should_rec = srp_evaluate_should_record(ctx);
	ctx->want_record = should_rec;

	if (!should_rec) {
		if (ctx->file_output && !ctx->stopping_output) {
			srp_stop_output_async(ctx);
		} else if (!ctx->file_output && !ctx->stopping_output && !ctx->starting_output && ctx->view) {
			srp_teardown_view(ctx);
		}
		return;
	}

	/* Detect source resolution change mid-recording */
	uint32_t w = (obs_source_get_width(parent) + 1u) & ~1u;
	uint32_t h = (obs_source_get_height(parent) + 1u) & ~1u;
	if (ctx->output_active && ctx->file_output && w > 0 && h > 0 && (w != ctx->width || h != ctx->height)) {
		blog(LOG_INFO, LOG_PREFIX "Source resized (%ux%u -> %ux%u); restarting output cleanly.",
		     ctx->width, ctx->height, w, h);
		srp_stop_output_async(ctx);
		return;
	}

	/* Start recording lazily when needed */
	if (!ctx->file_output && !ctx->starting_output && !ctx->stopping_output) {
		if (ctx->start_failures >= 5)
			return;
		if (ctx->next_retry_ns && os_gettime_ns() < ctx->next_retry_ns)
			return;
		if (ctx->video_encoder && obs_encoder_active(ctx->video_encoder))
			return;

		obs_data_t *s = obs_source_get_settings(ctx->source);
		if (srp_ensure_view(ctx, parent, s)) {
			if (srp_setup_encoders(ctx, parent, s)) {
				srp_start_file_output(ctx, parent, s);
			} else {
				ctx->start_failures++;
				ctx->next_retry_ns = os_gettime_ns() + 500000000ULL;
			}
		}
		obs_data_release(s);
	}
}

static void srp_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct srp_context *ctx = data;
	obs_source_skip_video_filter(ctx->source);
}

static void srp_filter_remove(void *data, obs_source_t *parent)
{
	UNUSED_PARAMETER(parent);
	struct srp_context *ctx = data;
	if (!ctx)
		return;
	ctx->closing = true;
	ctx->want_record = false;
	srp_stop_output_async(ctx);
}

/* ------------------------------------------------------------------------- */
/* OBS Properties UI                                                         */
/* ------------------------------------------------------------------------- */

static bool srp_add_audio_source_cb(void *data, obs_source_t *source)
{
	obs_property_t *prop = data;
	const uint32_t flags = obs_source_get_output_flags(source);
	if ((flags & OBS_SOURCE_AUDIO) != 0 || (flags & OBS_SOURCE_COMPOSITE) != 0) {
		const char *name = obs_source_get_name(source);
		obs_property_list_add_string(prop, name, name);
	}
	return true;
}

static bool srp_split_button_clicked(obs_properties_t *props, obs_property_t *p, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(p);
	struct srp_context *ctx = data;
	if (ctx && ctx->file_output && obs_output_active(ctx->file_output)) {
		proc_handler_t *ph = obs_output_get_proc_handler(ctx->file_output);
		calldata_t cd = {0};
		proc_handler_call(ph, "split_file", &cd);
		calldata_free(&cd);
	}
	return false;
}

static bool srp_props_visibility_cb(obs_properties_t *props, obs_property_t *p, obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	const char *rc = obs_data_get_string(settings, "rate_control");
	const bool is_cbr = (rc && strcmp(rc, "CBR") == 0);
	obs_property_set_visible(obs_properties_get(props, "quality"), !is_cbr);
	obs_property_set_visible(obs_properties_get(props, "bitrate"), is_cbr);

	const bool scale = obs_data_get_bool(settings, "enable_scale");
	obs_property_set_visible(obs_properties_get(props, "scale_width"), scale);
	obs_property_set_visible(obs_properties_get(props, "scale_height"), scale);

	const bool split = obs_data_get_bool(settings, "split_file");
	obs_property_set_visible(obs_properties_get(props, "max_time_sec"), split);
	obs_property_set_visible(obs_properties_get(props, "max_size_mb"), split);

	const enum audio_mode am = (enum audio_mode)obs_data_get_int(settings, "audio_mode");
	obs_property_set_visible(obs_properties_get(props, "audio_track"), am == AUDIO_MODE_TRACK);
	obs_property_set_visible(obs_properties_get(props, "audio_source"), am == AUDIO_MODE_SOURCE);
	obs_property_set_visible(obs_properties_get(props, "audio_bitrate"), am != AUDIO_MODE_NONE);
	for (int i = 1; i <= MAX_AUDIO_MIXES; i++) {
		char key[16];
		snprintf(key, sizeof(key), "track_%d", i);
		obs_property_set_visible(obs_properties_get(props, key), am == AUDIO_MODE_MULTITRACK);
	}
	return true;
}

static obs_properties_t *srp_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();

	/* Record Mode */
	obs_property_t *mode = obs_properties_add_list(props, "record_mode", obs_module_text("RecordMode"),
						       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(mode, obs_module_text("RecordMode.None"), RECORD_MODE_NONE);
	obs_property_list_add_int(mode, obs_module_text("RecordMode.Always"), RECORD_MODE_ALWAYS);
	obs_property_list_add_int(mode, obs_module_text("RecordMode.Streaming"), RECORD_MODE_STREAMING);
	obs_property_list_add_int(mode, obs_module_text("RecordMode.Recording"), RECORD_MODE_RECORDING);
	obs_property_list_add_int(mode, obs_module_text("RecordMode.StreamingOrRecording"),
				  RECORD_MODE_STREAMING_OR_RECORDING);
	obs_property_list_add_int(mode, obs_module_text("RecordMode.VirtualCamera"), RECORD_MODE_VIRTUAL_CAMERA);

	/* Output & File Settings */
	obs_properties_t *out_grp = obs_properties_create();
	obs_properties_add_path(out_grp, "path", obs_module_text("Path"), OBS_PATH_DIRECTORY, NULL, NULL);
	obs_properties_add_bool(out_grp, "group_session_folder", obs_module_text("GroupSessionFolder"));
	obs_properties_add_bool(out_grp, "auto_source_prefix", obs_module_text("AutoSourcePrefix"));
	obs_properties_add_text(out_grp, "filename_formatting", obs_module_text("FilenameFormatting"),
				OBS_TEXT_DEFAULT);

	obs_property_t *fmt = obs_properties_add_list(out_grp, "rec_format", obs_module_text("RecFormat"),
						      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(fmt, "Hybrid MP4 (.mp4 — Crash-Safe + DaVinci Ready)", "hybrid_mp4");
	obs_property_list_add_string(fmt, "Matroska Video (.mkv — Crash-Safe)", "mkv");
	obs_property_list_add_string(fmt, "Hybrid MOV (.mov — Crash-Safe + Apple ProRes)", "hybrid_mov");
	obs_property_list_add_string(fmt, "MPEG-4 (.mp4)", "mp4");
	obs_property_list_add_string(fmt, "QuickTime (.mov)", "mov");
	obs_property_list_add_string(fmt, "MPEG-TS (.ts)", "ts");

	obs_property_t *split_p = obs_properties_add_bool(out_grp, "split_file", obs_module_text("SplitFile"));
	obs_property_set_modified_callback(split_p, srp_props_visibility_cb);
	obs_properties_add_int(out_grp, "max_time_sec", obs_module_text("MaxTimeSec"), 0, 86400, 60);
	obs_properties_add_int(out_grp, "max_size_mb", obs_module_text("MaxSizeMB"), 0, 102400, 500);
	obs_properties_add_button2(out_grp, "split_now", obs_module_text("SplitNow"),
				   srp_split_button_clicked, data);
	obs_properties_add_group(props, "output_group", obs_module_text("OutputGroup"), OBS_GROUP_NORMAL, out_grp);

	/* Video & Apple Silicon Performance */
	obs_properties_t *vid_grp = obs_properties_create();
	obs_property_t *enc = obs_properties_add_list(vid_grp, "encoder", obs_module_text("Encoder"),
						      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(enc, obs_module_text("Encoder.AppleH264"), "apple_h264");
	obs_property_list_add_string(enc, obs_module_text("Encoder.AppleHEVC"), "apple_hevc");
	obs_property_list_add_string(enc, obs_module_text("Encoder.AppleProRes"), "apple_prores");
	obs_property_list_add_string(enc, obs_module_text("Encoder.x264"), "x264");

	obs_property_t *rc = obs_properties_add_list(vid_grp, "rate_control", obs_module_text("RateControl"),
						     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(rc, obs_module_text("RateControl.CRF"), "CRF");
	obs_property_list_add_string(rc, obs_module_text("RateControl.CBR"), "CBR");
	obs_property_set_modified_callback(rc, srp_props_visibility_cb);

	obs_properties_add_int_slider(vid_grp, "quality", obs_module_text("Quality"), 1, 100, 1);
	obs_properties_add_int(vid_grp, "bitrate", obs_module_text("Bitrate"), 1000, 100000, 500);
	obs_properties_add_int(vid_grp, "keyint_sec", obs_module_text("KeyframeInterval"), 1, 10, 1);
	obs_properties_add_bool(vid_grp, "use_bframes", obs_module_text("UseBFrames"));

	obs_property_t *fpsd = obs_properties_add_list(vid_grp, "fps_divisor", obs_module_text("FpsDivisor"),
						       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(fpsd, obs_module_text("FpsDivisor.1"), 1);
	obs_property_list_add_int(fpsd, obs_module_text("FpsDivisor.2"), 2);
	obs_property_list_add_int(fpsd, obs_module_text("FpsDivisor.3"), 3);

	obs_property_t *scl = obs_properties_add_bool(vid_grp, "enable_scale", obs_module_text("EnableScale"));
	obs_property_set_modified_callback(scl, srp_props_visibility_cb);
	obs_properties_add_int(vid_grp, "scale_width", obs_module_text("ScaleWidth"), 128, 7680, 2);
	obs_properties_add_int(vid_grp, "scale_height", obs_module_text("ScaleHeight"), 128, 4320, 2);
	obs_properties_add_color(vid_grp, "background_color", obs_module_text("BackgroundColor"));
	obs_properties_add_group(props, "video_group", obs_module_text("VideoGroup"), OBS_GROUP_NORMAL, vid_grp);

	/* Audio Routing */
	obs_properties_t *aud_grp = obs_properties_create();
	obs_property_t *am = obs_properties_add_list(aud_grp, "audio_mode", obs_module_text("AudioMode"),
						     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(am, obs_module_text("AudioMode.Track"), AUDIO_MODE_TRACK);
	obs_property_list_add_int(am, obs_module_text("AudioMode.MultiTrack"), AUDIO_MODE_MULTITRACK);
	obs_property_list_add_int(am, obs_module_text("AudioMode.Source"), AUDIO_MODE_SOURCE);
	obs_property_list_add_int(am, obs_module_text("AudioMode.None"), AUDIO_MODE_NONE);
	obs_property_set_modified_callback(am, srp_props_visibility_cb);

	obs_properties_add_int(aud_grp, "audio_track", obs_module_text("AudioTrack"), 1, MAX_AUDIO_MIXES, 1);

	for (int i = 1; i <= MAX_AUDIO_MIXES; i++) {
		char key[16], loc[16];
		snprintf(key, sizeof(key), "track_%d", i);
		snprintf(loc, sizeof(loc), "Track%d", i);
		obs_properties_add_bool(aud_grp, key, obs_module_text(loc));
	}

	obs_property_t *asrc = obs_properties_add_list(aud_grp, "audio_source", obs_module_text("AudioSource"),
						       OBS_COMBO_TYPE_EDITABLE, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(asrc, "", "");
	obs_enum_sources(srp_add_audio_source_cb, asrc);

	obs_properties_add_int(aud_grp, "audio_bitrate", obs_module_text("AudioBitrate"), 64, 320, 32);
	obs_properties_add_group(props, "audio_group", obs_module_text("AudioGroup"), OBS_GROUP_NORMAL, aud_grp);

	return props;
}

static struct obs_source_info srp_filter_info = {
	.id = "source_record_pro_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO,
	.get_name = srp_get_name,
	.create = srp_create,
	.destroy = srp_destroy,
	.get_defaults = srp_defaults,
	.update = srp_update,
	.get_properties = srp_properties,
	.video_tick = srp_tick,
	.video_render = srp_render,
	.filter_remove = srp_filter_remove,
};

bool obs_module_load(void)
{
	blog(LOG_INFO, LOG_PREFIX "Loaded v1.1.1 (OBS API %u.%u.%u, Apple Silicon arm64)",
	     LIBOBS_API_MAJOR_VER, LIBOBS_API_MINOR_VER, LIBOBS_API_PATCH_VER);
	obs_register_source(&srp_filter_info);
	return true;
}

void obs_module_unload(void)
{
	blog(LOG_INFO, LOG_PREFIX "Unloaded cleanly.");
}
