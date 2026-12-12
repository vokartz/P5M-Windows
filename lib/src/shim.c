/* shim.c — implementation of ps5shim.h over the chiaki engine.
 * Built into chiaki.dll (target chiaki-engine) with PS5SHIM_BUILD defined.
 * Only ps5_* symbols are exported (CHIAKI_EXPORT is empty).
 * SPDX-License-Identifier: AGPL-3.0-only */
#ifndef PS5SHIM_BUILD
#define PS5SHIM_BUILD
#endif
#include <chiaki/ps5shim.h>

#include <chiaki/config.h>
#include <chiaki/session.h>
#include <chiaki/opusdecoder.h>
#include <chiaki/remote/holepunch.h>
#include <chiaki/time.h>

#include <curl/curl.h>

/* Without FFmpeg (Android) the shim hands the compressed frames to the caller
 * (PS5_PIX_ENCODED); the platform's own decoder does the rest. */
#if CHIAKI_LIB_ENABLE_FFMPEG_DECODER
#define PS5SHIM_FFMPEG 1
#include <chiaki/ffmpegdecoder.h>
#include <libavutil/hwcontext.h>
#include <libavutil/frame.h>
#else
#define PS5SHIM_FFMPEG 0
#endif

#ifdef _WIN32
#define COBJMACROS
#include <d3d11.h>
#include <libavutil/hwcontext_d3d11va.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Ps5Session {
	ChiakiLog log;
	ChiakiSession session;
#if PS5SHIM_FFMPEG
	ChiakiFfmpegDecoder decoder;
	AVFrame *sw_frame;           /* reused for hw -> RAM transfer */
#endif
	ChiakiOpusDecoder opus;
	ChiakiHolepunchSession holepunch;
	uint32_t width, height;      /* requested stream size (PS5_PIX_ENCODED) */
	Ps5EventCb ev;
	Ps5FrameCb frame;
	Ps5AudioCb audio;
	void *user;
	uint32_t audio_channels;
	int session_inited, decoder_inited, opus_inited;
	int zero_copy;
	int32_t haptic_l, haptic_r;  /* last rumble sent from the haptics stream */
	uint64_t hap_last_ms;        /* when the last haptics frame came */
	/* haptics numbers for the 10 s log line */
	uint64_t hap_t0_ms;
	uint32_t hap_frames, hap_loud, hap_events;
	int32_t hap_peak, hap_mean_max;
#ifdef _WIN32
	struct D3dConv *conv;        /* zero-copy: NV12 slice -> RGBA ring on the GPU */
#endif
};

static void log_cb(ChiakiLogLevel level, const char *msg, void *user)
{
	Ps5Session *s = user;
	if(s->ev)
		s->ev(PS5_EV_LOG, (int32_t)level, 0, msg, s->user);
}

/* ---- haptics ----
 * With enable_dualsense the console sends vibration as a haptics audio stream (16-bit stereo
 * PCM at 3 kHz) instead of rumble events. Pads other than a wired DualSense cannot play that,
 * so each frame's strength per channel becomes an ordinary rumble event (as chiaki-ng does). */
static void haptics_frame_cb(uint8_t *buf, size_t size, void *user)
{
	Ps5Session *s = user;
	if(!s->ev || !buf || size < 4)
		return;
	size_t n = size / 4;
	int64_t sl = 0, sr = 0;
	int32_t pl = 0, pr = 0;
	for(size_t i = 0; i < n; i++)
	{
		int16_t l = (int16_t)(buf[i * 4] | (buf[i * 4 + 1] << 8));
		int16_t r = (int16_t)(buf[i * 4 + 2] | (buf[i * 4 + 3] << 8));
		int32_t al = l < 0 ? -(int32_t)l : l;
		int32_t ar = r < 0 ? -(int32_t)r : r;
		sl += al; sr += ar;
		if(al > pl) pl = al;
		if(ar > pr) pr = ar;
	}
	int32_t ml = (int32_t)(sl / (int64_t)n), mr = (int32_t)(sr / (int64_t)n);
	/* As chiaki-ng does it at its "Normal" strength (gui/src/streamsession.cpp): the mean x2
	 * as a 16-bit motor value, nothing at 100 or less, at least 512, and the 8 high bits of it
	 * go to the pad. (P5M had the stronger of mean x6 and the peak here, because the pad never
	 * moved; the pad was a DualShock 4 copy that ignores Android's vibration road, and with
	 * it moving every light knock felt hard.) */
	int32_t vl = ml * 2, vr = mr * 2;
	if(vl <= 100) vl = 0; else if(vl < 512) vl = 512;
	if(vr <= 100) vr = 0; else if(vr < 512) vr = 512;
	int32_t L = vl >> 8, R = vr >> 8;
	if(L > 255) L = 255;
	if(R > 255) R = 255;

	const uint64_t now = chiaki_time_now_monotonic_ms();
	s->hap_last_ms = now;
	if(!s->hap_t0_ms)
		s->hap_t0_ms = now;
	s->hap_frames++;
	if(L || R)
		s->hap_loud++;
	if(pl > s->hap_peak) s->hap_peak = pl;
	if(pr > s->hap_peak) s->hap_peak = pr;
	if(ml > s->hap_mean_max) s->hap_mean_max = ml;
	if(mr > s->hap_mean_max) s->hap_mean_max = mr;

	/* only on a real change: a stream of identical events would restart the motors (the
	 * levels are small now, so a small step counts) */
	if((L == 0) != (s->haptic_l == 0) || (R == 0) != (s->haptic_r == 0)
		|| abs(L - s->haptic_l) > 3 || abs(R - s->haptic_r) > 3)
	{
		s->haptic_l = L;
		s->haptic_r = R;
		s->hap_events++;
		s->ev(PS5_EV_RUMBLE, L, R, NULL, s->user);
	}

	if(now - s->hap_t0_ms >= 10000)
	{
		CHIAKI_LOGI(&s->log, "[haptics] 10s: %u frames (%zu bytes each), %u strong enough to feel, peak %d, mean max %d (of 32767), %u rumble events sent",
			s->hap_frames, size, s->hap_loud, (int)s->hap_peak, (int)s->hap_mean_max, s->hap_events);
		s->hap_t0_ms = now;
		s->hap_frames = s->hap_loud = s->hap_events = 0;
		s->hap_peak = s->hap_mean_max = 0;
	}
}

/* ---- video ---- */
#ifdef _WIN32
/* Zero-copy path: D3D11 Video Processor converts the decoded NV12 array slice to an RGBA8
 * texture (BT.709 limited -> full range RGB) that GL reads through WGL_NV_DX_interop2.
 * No GPU->RAM copy, no CPU conversion. */
#define CONV_SLICES 64
typedef struct D3dConv {
	AVD3D11VADeviceContext *hw;
	ID3D11VideoDevice *vdev;
	ID3D11VideoContext *vctx;
	ID3D11VideoProcessorEnumerator *venum;
	ID3D11VideoProcessor *vp;
	ID3D11Texture2D *out[PS5_D3D11_RING];
	ID3D11VideoProcessorOutputView *outv[PS5_D3D11_RING];
	ID3D11Texture2D *in_tex;      /* decoder texture array the input views belong to */
	ID3D11VideoProcessorInputView *inv[CONV_SLICES];
	int w, h, next;
} D3dConv;

static void conv_free(D3dConv *c)
{
	if(!c)
		return;
	for(int i = 0; i < CONV_SLICES; i++)
		if(c->inv[i]) ID3D11VideoProcessorInputView_Release(c->inv[i]);
	for(int i = 0; i < PS5_D3D11_RING; i++)
	{
		if(c->outv[i]) ID3D11VideoProcessorOutputView_Release(c->outv[i]);
		if(c->out[i]) ID3D11Texture2D_Release(c->out[i]);
	}
	if(c->vp) ID3D11VideoProcessor_Release(c->vp);
	if(c->venum) ID3D11VideoProcessorEnumerator_Release(c->venum);
	if(c->vctx) ID3D11VideoContext_Release(c->vctx);
	if(c->vdev) ID3D11VideoDevice_Release(c->vdev);
	free(c);
}

static D3dConv *conv_new(ChiakiLog *log, AVFrame *f)
{
	AVHWFramesContext *fc = (AVHWFramesContext *)f->hw_frames_ctx->data;
	AVD3D11VADeviceContext *hw = fc->device_ctx->hwctx;
	D3dConv *c = calloc(1, sizeof(*c));
	if(!c)
		return NULL;
	c->hw = hw;
	c->w = f->width;
	c->h = f->height;
	HRESULT hr = ID3D11Device_QueryInterface(hw->device, &IID_ID3D11VideoDevice, (void **)&c->vdev);
	if(FAILED(hr)) goto fail;
	hr = ID3D11DeviceContext_QueryInterface(hw->device_context, &IID_ID3D11VideoContext, (void **)&c->vctx);
	if(FAILED(hr)) goto fail;
	D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {0};
	cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
	cd.InputWidth = c->w; cd.InputHeight = c->h;
	cd.OutputWidth = c->w; cd.OutputHeight = c->h;
	cd.InputFrameRate.Numerator = 60; cd.InputFrameRate.Denominator = 1;
	cd.OutputFrameRate = cd.InputFrameRate;
	cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
	hr = ID3D11VideoDevice_CreateVideoProcessorEnumerator(c->vdev, &cd, &c->venum);
	if(FAILED(hr)) goto fail;
	hr = ID3D11VideoDevice_CreateVideoProcessor(c->vdev, c->venum, 0, &c->vp);
	if(FAILED(hr)) goto fail;
	for(int i = 0; i < PS5_D3D11_RING; i++)
	{
		D3D11_TEXTURE2D_DESC td = {0};
		td.Width = c->w; td.Height = c->h;
		td.MipLevels = 1; td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
		hr = ID3D11Device_CreateTexture2D(hw->device, &td, NULL, &c->out[i]);
		if(FAILED(hr)) goto fail;
		D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov = {0};
		ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
		hr = ID3D11VideoDevice_CreateVideoProcessorOutputView(c->vdev, (ID3D11Resource *)c->out[i], c->venum, &ov, &c->outv[i]);
		if(FAILED(hr)) goto fail;
	}
	// PS5 SDR stream: BT.709, limited range in; full-range RGB out. No driver "enhancements".
	D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs = {0};
	in_cs.YCbCr_Matrix = 1;
	in_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
	D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs = {0};
	out_cs.RGB_Range = 0;
	out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
	ID3D11VideoContext_VideoProcessorSetStreamColorSpace(c->vctx, c->vp, 0, &in_cs);
	ID3D11VideoContext_VideoProcessorSetOutputColorSpace(c->vctx, c->vp, &out_cs);
	ID3D11VideoContext_VideoProcessorSetStreamAutoProcessingMode(c->vctx, c->vp, 0, FALSE);
	ID3D11VideoContext_VideoProcessorSetStreamFrameFormat(c->vctx, c->vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
	CHIAKI_LOGI(log, "shim: zero-copy D3D11 video processor ready (%dx%d, ring %d)", c->w, c->h, PS5_D3D11_RING);
	return c;
fail:
	CHIAKI_LOGE(log, "shim: zero-copy setup failed (hr 0x%08lx), using the GPU->RAM copy", (unsigned long)hr);
	conv_free(c);
	return NULL;
}

/* Converts one decoded frame; returns the RGBA texture or NULL. Holds the device lock. */
static ID3D11Texture2D *conv_run(ChiakiLog *log, D3dConv *c, AVFrame *f)
{
	ID3D11Texture2D *tex = (ID3D11Texture2D *)f->data[0];
	int slice = (int)(intptr_t)f->data[1];
	if(slice < 0 || slice >= CONV_SLICES)
		return NULL;
	c->hw->lock(c->hw->lock_ctx);
	if(tex != c->in_tex)
	{
		for(int i = 0; i < CONV_SLICES; i++)
			if(c->inv[i]) { ID3D11VideoProcessorInputView_Release(c->inv[i]); c->inv[i] = NULL; }
		c->in_tex = tex;
	}
	if(!c->inv[slice])
	{
		D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv = {0};
		iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
		iv.Texture2D.ArraySlice = slice;
		HRESULT hr = ID3D11VideoDevice_CreateVideoProcessorInputView(c->vdev, (ID3D11Resource *)tex, c->venum, &iv, &c->inv[slice]);
		if(FAILED(hr))
		{
			c->hw->unlock(c->hw->lock_ctx);
			CHIAKI_LOGE(log, "shim: input view failed (hr 0x%08lx)", (unsigned long)hr);
			return NULL;
		}
	}
	int i = c->next;
	c->next = (c->next + 1) % PS5_D3D11_RING;
	// The decoder texture is taller than the picture (alignment rows): use only the picture.
	RECT r = { 0, 0, c->w, c->h };
	ID3D11VideoContext_VideoProcessorSetStreamSourceRect(c->vctx, c->vp, 0, TRUE, &r);
	ID3D11VideoContext_VideoProcessorSetStreamDestRect(c->vctx, c->vp, 0, TRUE, &r);
	ID3D11VideoContext_VideoProcessorSetOutputTargetRect(c->vctx, c->vp, TRUE, &r);
	D3D11_VIDEO_PROCESSOR_STREAM st = {0};
	st.Enable = TRUE;
	st.pInputSurface = c->inv[slice];
	HRESULT hr = ID3D11VideoContext_VideoProcessorBlt(c->vctx, c->vp, c->outv[i], 0, 1, &st);
	ID3D11DeviceContext_Flush(c->hw->device_context); // start the GPU work now
	c->hw->unlock(c->hw->lock_ctx);
	if(FAILED(hr))
	{
		CHIAKI_LOGE(log, "shim: VideoProcessorBlt failed (hr 0x%08lx)", (unsigned long)hr);
		return NULL;
	}
	return c->out[i];
}
#endif

#if PS5SHIM_FFMPEG
static void frame_available_cb(ChiakiFfmpegDecoder *dec, void *user)
{
	Ps5Session *s = user;
	int32_t lost = 0;
	ChiakiFfmpegFrame f = chiaki_ffmpeg_decoder_pull_frame(dec, &lost);
	if(!f.frame)
		return;
	uint64_t t0 = chiaki_time_now_monotonic_us();
	AVFrame *src = f.frame;
	uint32_t transfer_us = 0;
#ifdef _WIN32
	if(s->zero_copy && src->format == AV_PIX_FMT_D3D11 && src->hw_frames_ctx)
	{
		if(s->conv && (s->conv->w != src->width || s->conv->h != src->height))
		{
			conv_free(s->conv);
			s->conv = NULL;
		}
		if(!s->conv && !(s->conv = conv_new(&s->log, src)))
			s->zero_copy = 0; // fall back to the copy below for the rest of the session
		ID3D11Texture2D *rgba = s->conv ? conv_run(&s->log, s->conv, src) : NULL;
		if(rgba)
		{
			Ps5Frame out = {0};
			out.width = src->width;
			out.height = src->height;
			out.format = PS5_PIX_D3D11_RGBA;
			out.data[0] = (const uint8_t *)rgba;
			out.data[1] = (const uint8_t *)s->conv->hw->device;
			out.frames_lost = lost;
			out.recovered = f.recovered;
			out.decoded_us = t0;
			out.transfer_us = (uint32_t)(chiaki_time_now_monotonic_us() - t0);
			if(s->frame)
				s->frame(&out, s->user);
			av_frame_free(&f.frame);
			return;
		}
	}
#endif
	if(src->hw_frames_ctx)
	{
		if(!s->sw_frame)
			s->sw_frame = av_frame_alloc();
		av_frame_unref(s->sw_frame);
		if(!s->sw_frame || av_hwframe_transfer_data(s->sw_frame, src, 0) < 0)
		{
			CHIAKI_LOGE(&s->log, "shim: hw frame transfer failed");
			av_frame_free(&f.frame);
			return;
		}
		src = s->sw_frame;
		transfer_us = (uint32_t)(chiaki_time_now_monotonic_us() - t0);
	}
	Ps5Frame out = {0};
	out.width = src->width;
	out.height = src->height;
	if(src->format == AV_PIX_FMT_NV12)
		out.format = PS5_PIX_NV12;
	else if(src->format == AV_PIX_FMT_YUV420P || src->format == AV_PIX_FMT_YUVJ420P)
		out.format = PS5_PIX_YUV420P;
	else
	{
		CHIAKI_LOGE(&s->log, "shim: unsupported pixel format %d", src->format);
		av_frame_free(&f.frame);
		return;
	}
	for(int i = 0; i < 3; i++)
	{
		out.data[i] = src->data[i];
		out.linesize[i] = src->linesize[i];
	}
	out.frames_lost = lost;
	out.recovered = f.recovered;
	out.decoded_us = t0;
	out.transfer_us = transfer_us;
	if(s->frame)
		s->frame(&out, s->user);
	av_frame_free(&f.frame);
}
#else
/* Compressed frame straight from the engine's video receiver (its own thread). */
static bool encoded_sample_cb(uint8_t *buf, size_t buf_size, int32_t frames_lost, bool frame_recovered, void *user)
{
	Ps5Session *s = user;
	if(!s->frame)
		return true;
	Ps5Frame out = {0};
	out.width = (int32_t)s->width;
	out.height = (int32_t)s->height;
	out.format = PS5_PIX_ENCODED;
	out.data[0] = buf;
	out.linesize[0] = (int32_t)buf_size;
	out.frames_lost = frames_lost;
	out.recovered = frame_recovered;
	out.decoded_us = chiaki_time_now_monotonic_us();
	s->frame(&out, s->user);
	return true;
}
#endif

/* ---- audio ---- */
static void audio_settings_cb(uint32_t channels, uint32_t rate, void *user)
{
	Ps5Session *s = user;
	s->audio_channels = channels;
	if(s->ev)
		s->ev(PS5_EV_AUDIO_FORMAT, (int32_t)channels, (int32_t)rate, NULL, s->user);
}

static void audio_frame_cb(int16_t *buf, size_t samples_count, void *user)
{
	Ps5Session *s = user;
	if(s->audio)
		s->audio(buf, (uint32_t)samples_count, s->user);
	/* P5M: the haptics stream sends frames only while there is something to feel, and its
	 * last frame is often not silent. Without this the pad kept the last strength until
	 * the app's effect ran out (seconds). The game's sound comes all the time, so it is
	 * the clock here: no haptics frame for 150 ms means the vibration is over. */
	if((s->haptic_l || s->haptic_r) && s->ev
		&& chiaki_time_now_monotonic_ms() - s->hap_last_ms > 150)
	{
		s->haptic_l = 0;
		s->haptic_r = 0;
		s->hap_events++;
		s->ev(PS5_EV_RUMBLE, 0, 0, NULL, s->user);
	}
}

/* ---- session events ---- */
static void event_cb(ChiakiEvent *e, void *user)
{
	Ps5Session *s = user;
	if(!s->ev)
		return;
	switch(e->type)
	{
		case CHIAKI_EVENT_CONNECTED:
			s->ev(PS5_EV_CONNECTED, 0, 0, NULL, s->user);
			break;
		case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
			s->ev(PS5_EV_PIN_REQUEST, e->login_pin_request.pin_incorrect, 0, NULL, s->user);
			break;
		case CHIAKI_EVENT_HOLEPUNCH:
			s->ev(PS5_EV_HOLEPUNCH, e->data_holepunch.finished, 0, NULL, s->user);
			break;
		case CHIAKI_EVENT_QUIT:
			s->ev(PS5_EV_QUIT, (int32_t)e->quit.reason, chiaki_quit_reason_is_error(e->quit.reason),
					e->quit.reason_str ? e->quit.reason_str : chiaki_quit_reason_string(e->quit.reason), s->user);
			break;
		case CHIAKI_EVENT_RUMBLE:
			s->ev(PS5_EV_RUMBLE, e->rumble.left, e->rumble.right, NULL, s->user);
			break;
		case CHIAKI_EVENT_TRIGGER_EFFECTS:
		{
			/* P5M: what the game does with the adaptive triggers (resistance, a weapon's
			 * break point, vibration), for an app that can make it felt some other way */
			static const char digits[] = "0123456789abcdef";
			char hex[41];
			for(int i = 0; i < 10; i++)
			{
				hex[i * 2] = digits[e->trigger_effects.left[i] >> 4];
				hex[i * 2 + 1] = digits[e->trigger_effects.left[i] & 0xf];
				hex[20 + i * 2] = digits[e->trigger_effects.right[i] >> 4];
				hex[20 + i * 2 + 1] = digits[e->trigger_effects.right[i] & 0xf];
			}
			hex[40] = 0;
			s->ev(PS5_EV_TRIGGER, e->trigger_effects.type_left | (e->trigger_effects.type_right << 8), 0, hex, s->user);
			break;
		}
		case CHIAKI_EVENT_PAD_SEAT:
		{
			static const char digits[] = "0123456789abcdef";
			char hex[2 * sizeof(e->pad_seat.data) + 1];
			size_t n = e->pad_seat.size;
			for(size_t i = 0; i < n; i++)
			{
				hex[i * 2] = digits[e->pad_seat.data[i] >> 4];
				hex[i * 2 + 1] = digits[e->pad_seat.data[i] & 0xf];
			}
			hex[n * 2] = 0;
			s->ev(PS5_EV_PAD_SEAT, e->pad_seat.msg_type, (int32_t)n, hex, s->user);
			break;
		}
		default:
			break;
	}
}

/* ---- PSN ---- */
static int hex_to_bytes(const char *hex, uint8_t *out, size_t max)
{
	size_t n = strlen(hex);
	if(n % 2 || n / 2 > max)
		return -1;
	for(size_t i = 0; i < n / 2; i++)
	{
		unsigned v;
		if(sscanf(hex + 2 * i, "%2x", &v) != 1)
			return -1;
		out[i] = (uint8_t)v;
	}
	return (int)(n / 2);
}

static ChiakiErrorCode psn_connect(Ps5Session *s, const Ps5ConnectInfo *info)
{
	s->holepunch = chiaki_holepunch_session_init(info->psn_token, &s->log);
	if(!s->holepunch)
		return CHIAKI_ERR_MEMORY;
	chiaki_holepunch_session_force_port_guessing(s->holepunch, info->port_guessing != 0);

	uint8_t duid[64];
	int duid_len = hex_to_bytes(info->duid_hex, duid, sizeof(duid));
	if(duid_len <= 0)
		return CHIAKI_ERR_INVALID_DATA;
	ChiakiHolepunchConsoleType type = info->ps5 ? CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5 : CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS4;

	ChiakiErrorCode err;
	if((err = chiaki_holepunch_upnp_discover(s->holepunch)) != CHIAKI_ERR_SUCCESS) return err;
	if((err = chiaki_holepunch_session_create(s->holepunch)) != CHIAKI_ERR_SUCCESS) return err;
	if((err = holepunch_session_create_offer(s->holepunch)) != CHIAKI_ERR_SUCCESS) return err;
	if((err = chiaki_holepunch_session_start(s->holepunch, duid, type)) != CHIAKI_ERR_SUCCESS) return err;
	return chiaki_holepunch_session_punch_hole(s->holepunch, CHIAKI_HOLEPUNCH_PORT_TYPE_CTRL);
}

/* ---- API ---- */
/* set by ps5_pad2_enable before a session is created (a new field in Ps5ConnectInfo would
 * change its layout for callers built against the older header) */
static int pad2_wanted = 0;

PS5SHIM_API void ps5_pad2_enable(int32_t mode) { pad2_wanted = (mode >= 0 && mode <= STREAM_CONNECTION_PAD2_MODES) || mode == 255 ? mode : 0; }

PS5SHIM_API int32_t ps5_version(void) { return PS5SHIM_VERSION; }

PS5SHIM_API const char *ps5_error_string(int32_t err) { return chiaki_error_string((ChiakiErrorCode)err); }

PS5SHIM_API Ps5Session *ps5_session_create(const Ps5ConnectInfo *info,
		Ps5EventCb ev, Ps5FrameCb frame, Ps5AudioCb audio, void *user)
{
	static int lib_inited = 0;
	if(!lib_inited)
	{
		if(chiaki_lib_init() != CHIAKI_ERR_SUCCESS)
			return NULL;
		lib_inited = 1;
	}
	Ps5Session *s = calloc(1, sizeof(*s));
	if(!s)
		return NULL;
	s->ev = ev; s->frame = frame; s->audio = audio; s->user = user;
	uint32_t mask = info->log_level_mask ? (uint32_t)info->log_level_mask
		: (CHIAKI_LOG_INFO | CHIAKI_LOG_WARNING | CHIAKI_LOG_ERROR);
	chiaki_log_init(&s->log, mask, log_cb, s);

	const int psn = info->duid_hex && info->duid_hex[0];
	ChiakiConnectInfo ci;
	memset(&ci, 0, sizeof(ci));
	ci.ps5 = info->ps5 != 0;
	ci.host = info->host;
	memcpy(ci.regist_key, info->regist_key, sizeof(ci.regist_key));
	memcpy(ci.morning, info->morning, sizeof(ci.morning));
	ci.video_profile.width = info->width;
	ci.video_profile.height = info->height;
	ci.video_profile.max_fps = info->fps;
	ci.video_profile.bitrate = info->bitrate_kbps;
	ci.video_profile.codec = (ChiakiCodec)info->codec;
	ci.video_profile_auto_downgrade = true;
	ci.enable_keyboard = false;
	/* P5M does the same: the console then treats the pad as a DualSense (touchpad and motion
	 * reach PS5 games; with DUALSHOCK4 many PS5 games ignore them) */
	ci.enable_dualsense = true;
	ci.packet_loss_max = info->packet_loss_max > 0 ? info->packet_loss_max : 0.05;
	ci.enable_idr_on_fec_failure = true;
	s->zero_copy = info->zero_copy != 0;
	s->width = info->width;
	s->height = info->height;

	ChiakiErrorCode err;
#if PS5SHIM_FFMPEG
	err = chiaki_ffmpeg_decoder_init(&s->decoder, &s->log, ci.video_profile.codec,
			info->fps, info->hw_decoder, NULL, frame_available_cb, s);
	if(err != CHIAKI_ERR_SUCCESS)
		goto fail;
	s->decoder_inited = 1;
#endif

	chiaki_opus_decoder_init(&s->opus, &s->log);
	chiaki_opus_decoder_set_cb(&s->opus, audio_settings_cb, audio_frame_cb, s);
	s->opus_inited = 1;

	if(psn)
	{
		memcpy(ci.psn_account_id, info->psn_account_id, CHIAKI_PSN_ACCOUNT_ID_SIZE);
		err = psn_connect(s, info);   /* hole punch before session init, as P5M does */
		if(err != CHIAKI_ERR_SUCCESS)
		{
			CHIAKI_LOGE(&s->log, "shim: PSN connection failed: %s", chiaki_error_string(err));
			goto fail;
		}
		ci.holepunch_session = s->holepunch;
	}

	err = chiaki_session_init(&s->session, &ci, &s->log);
	if(err != CHIAKI_ERR_SUCCESS)
		goto fail;
	s->session_inited = 1;
	s->holepunch = NULL; /* owned by the session now */
	s->session.pad2_mode = (uint8_t)pad2_wanted;

	ChiakiAudioSink sink;
	chiaki_opus_decoder_get_sink(&s->opus, &sink);
	chiaki_session_set_audio_sink(&s->session, &sink);
	ChiakiAudioSink haptics = { 0 };
	haptics.user = s;
	haptics.frame_cb = haptics_frame_cb;
	chiaki_session_set_haptics_sink(&s->session, &haptics);
#if PS5SHIM_FFMPEG
	chiaki_session_set_video_sample_cb(&s->session, chiaki_ffmpeg_decoder_video_sample_cb, &s->decoder);
#else
	chiaki_session_set_video_sample_cb(&s->session, encoded_sample_cb, s);
#endif
	chiaki_session_set_event_cb(&s->session, event_cb, s);
	return s;

fail:
	ps5_session_destroy(s);
	return NULL;
}

PS5SHIM_API int32_t ps5_session_start(Ps5Session *s) { return chiaki_session_start(&s->session); }

PS5SHIM_API void ps5_session_stop(Ps5Session *s) { if(s->session_inited) chiaki_session_stop(&s->session); }

PS5SHIM_API void ps5_session_cancel_holepunch(Ps5Session *s)
{
	ChiakiHolepunchSession hp = s->session_inited ? s->session.holepunch_session : s->holepunch;
	if(hp)
		chiaki_holepunch_main_thread_cancel(hp, true);
}

PS5SHIM_API void ps5_session_destroy(Ps5Session *s)
{
	if(!s)
		return;
	if(s->session_inited)
	{
		chiaki_session_join(&s->session);
		chiaki_session_fini(&s->session);
	}
	else if(s->holepunch)
		chiaki_holepunch_session_fini(s->holepunch);
	if(s->opus_inited)
		chiaki_opus_decoder_fini(&s->opus);
#if PS5SHIM_FFMPEG
	if(s->decoder_inited)
		chiaki_ffmpeg_decoder_fini(&s->decoder);
	av_frame_free(&s->sw_frame);
#endif
#ifdef _WIN32
	conv_free(s->conv);
#endif
	free(s);
}

static void pad_to_state(const Ps5Pad *p, ChiakiControllerState *out)
{
	ChiakiControllerState st;
	chiaki_controller_state_set_idle(&st);
	st.buttons = p->buttons;
	st.l2_state = p->l2;
	st.r2_state = p->r2;
	st.left_x = p->lx; st.left_y = p->ly;
	st.right_x = p->rx; st.right_y = p->ry;
	for(int i = 0; i < 2; i++)
	{
		st.touches[i].id = p->touch_id[i];
		st.touches[i].x = p->touch_x[i];
		st.touches[i].y = p->touch_y[i];
	}
	st.gyro_x = p->gyro[0]; st.gyro_y = p->gyro[1]; st.gyro_z = p->gyro[2];
	st.accel_x = p->accel[0]; st.accel_y = p->accel[1]; st.accel_z = p->accel[2];
	st.orient_x = p->orient[0]; st.orient_y = p->orient[1];
	st.orient_z = p->orient[2]; st.orient_w = p->orient[3];
	*out = st;
}

PS5SHIM_API int32_t ps5_session_set_pad(Ps5Session *s, const Ps5Pad *p)
{
	ChiakiControllerState st;
	pad_to_state(p, &st);
	return chiaki_session_set_controller_state(&s->session, &st);
}

PS5SHIM_API int32_t ps5_session_pad2_mode(Ps5Session *s, int32_t mode)
{
	if(!s->session_inited || !s->session.pad2_mode)
		return CHIAKI_ERR_UNINITIALIZED;
	return stream_connection_set_pad2_mode(&s->session.stream_connection, (uint8_t)(mode >= 0 && mode <= STREAM_CONNECTION_PAD2_MODES ? mode : 0));
}

PS5SHIM_API int32_t ps5_session_set_pad2(Ps5Session *s, const Ps5Pad *p)
{
	if(!s->session_inited || !s->session.pad2_mode)
		return CHIAKI_ERR_SUCCESS;
	ChiakiControllerState st;
	pad_to_state(p, &st);
	return chiaki_session_set_controller_state2(&s->session, &st);
}

PS5SHIM_API int32_t ps5_session_pad_seat(Ps5Session *s, int32_t kind, const uint8_t *account_id, int32_t pad)
{
	if(!s->session_inited || !s->session.pad2_mode)
		return CHIAKI_ERR_UNINITIALIZED;
	if(pad < 1 || pad > 3)
		return CHIAKI_ERR_INVALID_DATA;
	if(kind == 3)
	{
		// the PS4-era join in full: steps 1 and 2 on the stream, step 3 is 0x08 on ctrl
		if(pad != 1)
			return CHIAKI_ERR_INVALID_DATA;
		ChiakiErrorCode err = stream_connection_ps4_join_prepare(&s->session.stream_connection);
		if(err != CHIAKI_ERR_SUCCESS)
			return err;
		kind = 1;
	}
	return chiaki_ctrl_pad_seat(&s->session.ctrl, kind, account_id, (uint8_t)pad);
}

PS5SHIM_API int32_t ps5_session_set_pin(Ps5Session *s, const char *pin)
{
	return chiaki_session_set_login_pin(&s->session, (const uint8_t *)pin, strlen(pin));
}

PS5SHIM_API int32_t ps5_session_request_idr(Ps5Session *s) { return chiaki_session_request_idr(&s->session); }

PS5SHIM_API int32_t ps5_session_goto_bed(Ps5Session *s) { return chiaki_session_goto_bed(&s->session); }

PS5SHIM_API void ps5_session_stats(Ps5Session *s, Ps5Stats *out)
{
	memset(out, 0, sizeof(*out));
	if(!s->session_inited)
		return;
	/* Read without locks: doubles/ints written by engine threads; a torn read only skews one log line. */
	ChiakiStreamConnection *sc = &s->session.stream_connection;
	out->measured_mbps = sc->measured_bitrate;
	out->target_mbps = sc->quality_target_bitrate / 1e6;
	out->rtt_ms = sc->quality_rtt_ms;
	out->packet_loss = sc->congestion_control.packet_loss;
	if(sc->video_receiver)
		out->frames_lost_total = chiaki_video_receiver_get_frames_lost_total(sc->video_receiver);
}

#ifdef _MSC_VER
#define PS5_THREAD_LOCAL __declspec(thread)
#else
#define PS5_THREAD_LOCAL _Thread_local
#endif
/* last engine error of ps5_psn_list_devices on this thread (curl / HTTP / JSON reason) */
static PS5_THREAD_LOCAL char list_error[256];

static void list_log_cb(ChiakiLogLevel level, const char *msg, void *user)
{
	(void)user;
	if(level == CHIAKI_LOG_ERROR && msg)
		snprintf(list_error, sizeof(list_error), "%s", msg);
}

PS5SHIM_API const char *ps5_psn_last_error(void) { return list_error; }

#ifdef __ANDROID__
/* Every curl handle of the engine comes from here on Android (lib/CMakeLists.txt redirects
 * curl_easy_init for chiaki-lib): the certificate file is set directly, see there. */
CURL *chiaki_curl_easy_init(void)
{
	CURL *c = curl_easy_init();
	const char *f = getenv("SSL_CERT_FILE");
	if(c && f && f[0])
		curl_easy_setopt(c, CURLOPT_CAINFO, f);
	return c;
}
#define PS5_CURL_INIT chiaki_curl_easy_init
#else
#define PS5_CURL_INIT curl_easy_init
#endif

static size_t discard_cb(char *p, size_t size, size_t n, void *user)
{
	(void)p; (void)user;
	return size * n;
}

/* One HTTPS request through the engine's own curl / TLS, for finding out why PSN requests
 * fail on a platform: writes curl and TLS versions, the curl result with its detailed error
 * text, the certificate check result and where certificates are read from. */
PS5SHIM_API int32_t ps5_https_check(const char *url, char *out, int32_t out_len)
{
	char eb[CURL_ERROR_SIZE];
	eb[0] = 0;
	CURL *c = PS5_CURL_INIT();
	if(!c)
	{
		snprintf(out, (size_t)out_len, "curl could not start");
		return -1;
	}
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_ERRORBUFFER, eb);
	curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, discard_cb);
	CURLcode r = curl_easy_perform(c);
	long verify = 0, code = 0;
	curl_easy_getinfo(c, CURLINFO_SSL_VERIFYRESULT, &verify);
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
	char *ca = NULL;
	curl_easy_getinfo(c, CURLINFO_CAINFO, &ca);
	const curl_version_info_data *v = curl_version_info(CURLVERSION_NOW);
	const char *env = getenv("SSL_CERT_FILE");
	snprintf(out, (size_t)out_len, "curl %s with %s; result %d (%s): %s; certificate check %ld; HTTP %ld; CA file %s; SSL_CERT_FILE %s",
		v ? v->version : "?", v && v->ssl_version ? v->ssl_version : "?", (int)r, curl_easy_strerror(r), eb,
		verify, code, ca ? ca : "none", env ? env : "unset");
	curl_easy_cleanup(c);
	return (int32_t)r;
}

PS5SHIM_API int32_t ps5_psn_list_devices(const char *psn_token, int32_t ps5, Ps5Device *out, int32_t max)
{
	ChiakiLog log;
	list_error[0] = 0;
	chiaki_log_init(&log, CHIAKI_LOG_ERROR | CHIAKI_LOG_WARNING, list_log_cb, NULL);
	ChiakiHolepunchDeviceInfo *devs = NULL;
	size_t count = 0;
	ChiakiErrorCode err = chiaki_holepunch_list_devices(psn_token,
			ps5 ? CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5 : CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS4, &devs, &count, &log);
	if(err != CHIAKI_ERR_SUCCESS)
		return -(int32_t)err;
	int32_t n = 0;
	for(size_t i = 0; i < count && n < max; i++, n++)
	{
		memset(&out[n], 0, sizeof(out[n]));
		snprintf(out[n].name, sizeof(out[n].name), "%.31s", devs[i].device_name);
		for(int b = 0; b < 32; b++)
			snprintf(out[n].duid_hex + 2 * b, 3, "%02x", devs[i].device_uid[b]);
		out[n].ps5 = devs[i].type == CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5;
		out[n].remoteplay_enabled = devs[i].remoteplay_enabled;
	}
	chiaki_holepunch_free_device_list(&devs);
	return n;
}
