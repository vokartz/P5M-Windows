// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef CHIAKI_STREAMCONNECTION_H
#define CHIAKI_STREAMCONNECTION_H

#include "feedbacksender.h"
#include "takion.h"
#include "log.h"
#include "ecdh.h"
#include "gkcrypt.h"
#include "audioreceiver.h"
#include "videoreceiver.h"
#include "congestioncontrol.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct chiaki_session_t ChiakiSession;

typedef enum chiaki_dualsense_effect_intensity_t
{
	Off = 0,
	Weak = 3,
	Medium = 2,
	Strong = 1,
} ChiakiDualSenseEffectIntensity;
typedef struct chiaki_stream_connection_t
{
	struct chiaki_session_t *session;
	ChiakiLog *log;
	ChiakiTakion takion;
	uint64_t corrupt_last_ms;         // P5M: when the last corrupt frame report was sent
	ChiakiSeqNum16 corrupt_last_start; // P5M: and where its range began
	uint8_t *ecdh_secret;
	size_t ecdh_secret_size;
	/** Key exchange on secp521r1 for Takion 13 and later, replacing session->ecdh for this connection. */
	ChiakiECDH ecdh_p521;
	bool ecdh_p521_active;
	ChiakiGKCrypt *gkcrypt_local;
	ChiakiGKCrypt *gkcrypt_remote;
	uint8_t *streaminfo_early_buf;
	size_t streaminfo_early_buf_size;

	ChiakiPacketStats packet_stats;
	ChiakiAudioReceiver *audio_receiver;
	ChiakiVideoReceiver *video_receiver;
	ChiakiAudioReceiver *haptics_receiver;
	double packet_loss_max;
	uint8_t motion_counter[4];
	uint8_t led_state[3];
	uint8_t player_index;
	ChiakiDualSenseEffectIntensity haptic_intensity;
	ChiakiDualSenseEffectIntensity trigger_intensity;
	// P5M: campos do pad info que o chiaki ignorava (app oficial 9.5.0)
	bool pad_extras_valid;
	uint8_t led_brightness;   // 0 = 100%, 1 = 50%, 2 = 25%
	uint8_t vibration_mode;   // 1..5
	uint8_t native_haptics;
	uint8_t tilt_correction;
	uint8_t gyro_deadband;
	ChiakiFeedbackSender feedback_sender;
	ChiakiCongestionControl congestion_control;
	/**
	 * whether feedback_sender is initialized
	 * only if this is true, feedback_sender may be accessed!
	 */
	bool feedback_sender_active;
	/**
	 * protects feedback_sender and feedback_sender_active
	 */
	ChiakiMutex feedback_sender_mutex;
	// P5M experiment: the sender of a second controller (session->pad2_mode), under the same mutex
	ChiakiFeedbackSender feedback_sender2;
	bool feedback_sender2_active;
	// P5M: the takion is being closed or is closed: nothing is sent through it any more
	bool takion_gone;
	uint8_t rumble_byte0;
	// P5M experiment: the second controller was announced to the console (controller id 1)
	bool pad2_announced;

	/**
	 * signaled on change of state_finished or should_stop
	 */
	ChiakiCond state_cond;

	/**
	 * protects state, state_finished, state_failed and should_stop
	 */
	ChiakiMutex state_mutex;

	int state;
	bool state_finished;
	bool state_failed;
	bool should_stop;
	bool remote_disconnected;
	char *remote_disconnect_reason;

	double measured_bitrate;
	// The console's latest connection quality report (stats overlay):
	// the bitrate its encoder aims for, in bit/s, and the round trip in ms.
	int32_t quality_target_bitrate;
	double quality_rtt_ms;
	// P5M: the console's target stuck low after a loss (see p5m_bitrate_nudge)
	uint64_t p5m_low_since_ms;
	uint64_t p5m_loss_at_ms;
	uint64_t p5m_nudge_at_ms;
	int p5m_nudge_step;
	int32_t p5m_nudge_target;
} ChiakiStreamConnection;

CHIAKI_EXPORT ChiakiErrorCode chiaki_stream_connection_init(ChiakiStreamConnection *stream_connection, ChiakiSession *session, double packet_loss_max);
CHIAKI_EXPORT void chiaki_stream_connection_fini(ChiakiStreamConnection *stream_connection);

/**
 * Run stream_connection synchronously
 */
CHIAKI_EXPORT ChiakiErrorCode chiaki_stream_connection_run(ChiakiStreamConnection *stream_connection, chiaki_socket_t *socket);

CHIAKI_EXPORT ChiakiErrorCode stream_connection_send_toggle_mute_direct_message(ChiakiStreamConnection *stream_connection, bool muted);
/**
 * To be called from a thread other than the one chiaki_stream_connection_run() is running on to stop stream_connection
 */
CHIAKI_EXPORT ChiakiErrorCode chiaki_stream_connection_stop(ChiakiStreamConnection *stream_connection);

CHIAKI_EXPORT ChiakiErrorCode stream_connection_send_corrupt_frame(ChiakiStreamConnection *stream_connection, ChiakiSeqNum16 start, ChiakiSeqNum16 end);
CHIAKI_EXPORT ChiakiErrorCode stream_connection_send_idr_request(ChiakiStreamConnection *stream_connection);
/** P5M experiment: how many forms of the second controller there are (streamconnection.c) */
#define STREAM_CONNECTION_PAD2_MODES 10
/** P5M experiment: how the second controller is sent from now on (0 off .. 10); needs ps5_pad2_enable before the session */
CHIAKI_EXPORT ChiakiErrorCode stream_connection_set_pad2_mode(ChiakiStreamConnection *stream_connection, uint8_t mode);
/* P5M: the first two steps of the PS4-era pad join: pad 1 announced, its presence on */
CHIAKI_EXPORT ChiakiErrorCode stream_connection_ps4_join_prepare(ChiakiStreamConnection *stream_connection);
CHIAKI_EXPORT ChiakiErrorCode stream_connection_send_xmb_command(ChiakiStreamConnection *stream_connection, int player_id);
CHIAKI_EXPORT ChiakiErrorCode stream_connection_send_debug_bitrate(ChiakiStreamConnection *stream_connection, bool send_toggle, bool send_change, float change);

#ifdef __cplusplus
}
#endif

#endif //CHIAKI_STREAMCONNECTION_H
