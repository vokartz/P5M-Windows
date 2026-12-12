// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/feedbacksender.h>
#include <chiaki/time.h>

#include <string.h>

#define FEEDBACK_STATE_TIMEOUT_MIN_MS 8 // minimum time to wait between sending 2 packets
// Maximum time to wait between sending 2 packets. These packets are not
// acknowledged: when the one that carried the last stick position is lost,
// the console keeps the older position until the next one. At 200 ms a lost
// packet meant up to 200 ms of a stale stick; at one frame it heals in 16 ms
// (about 60 small packets a second while nothing moves).
#define FEEDBACK_STATE_TIMEOUT_MAX_MS 16

#define FEEDBACK_HISTORY_BUFFER_SIZE 0x10
#define FEEDBACK_HISTORY_RESEND_EVENT_COUNT 0x4
// A button press or release is sent at once and then repeated, in case the
// first packet is lost: 4 repeats 10 ms apart (was 3 repeats 30 ms apart), so
// a lost press arrives 10 ms late instead of 30.
#define FEEDBACK_HISTORY_TAIL_RESENDS 4
#define FEEDBACK_HISTORY_TAIL_RESEND_MS 10
// P5M: buttons and triggers travel only in history packets, sent once and repeated 4 times
// within 40 ms. If the line dropped all five (a stall of 50 ms does), the console never
// learned of the press or the release until the next button event: a button stayed down,
// the pad seemed stuck. The last history packet is now sent again every 200 ms for as long
// as nothing new happens; it only repeats the state the console should already have.
#define FEEDBACK_HISTORY_KEEPALIVE_MS 200

static void *feedback_sender_thread_func(void *user);
static void feedback_sender_send_state(ChiakiFeedbackSender *feedback_sender, const ChiakiControllerState *state);
static void feedback_sender_send_history_packet(ChiakiFeedbackSender *feedback_sender, const uint8_t *buf, size_t buf_size);
static void feedback_sender_flush_history_locked(ChiakiFeedbackSender *feedback_sender);
static void feedback_sender_record_history(ChiakiFeedbackSender *feedback_sender, const ChiakiControllerState *state_prev, const ChiakiControllerState *state_now);

CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_init(ChiakiFeedbackSender *feedback_sender, ChiakiTakion *takion)
{
	return chiaki_feedback_sender_init_ex(feedback_sender, takion, 0, 0, NULL);
}

static ChiakiSeqNum16 feedback_sender_next_seq(ChiakiFeedbackSender *feedback_sender, bool history)
{
	ChiakiFeedbackSender *o = feedback_sender->seq_owner ? feedback_sender->seq_owner : feedback_sender;
	chiaki_mutex_lock(&o->seq_mutex);
	ChiakiSeqNum16 v = history ? o->history_seq_num++ : o->state_seq_num++;
	chiaki_mutex_unlock(&o->seq_mutex);
	return v;
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_init_ex(ChiakiFeedbackSender *feedback_sender, ChiakiTakion *takion, uint8_t pad_index, uint8_t pad_index_mode, ChiakiFeedbackSender *seq_owner)
{
	feedback_sender->log = takion->log;
	feedback_sender->takion = takion;
	feedback_sender->pad_index = pad_index;
	feedback_sender->pad_index_mode = pad_index_mode;
	feedback_sender->seq_owner = seq_owner;

	chiaki_controller_state_set_idle(&feedback_sender->controller_state_prev);
	chiaki_controller_state_set_idle(&feedback_sender->controller_state_history_prev);
	chiaki_controller_state_set_idle(&feedback_sender->controller_state);

	feedback_sender->state_seq_num = 0;

	feedback_sender->history_seq_num = 0;
	feedback_sender->history_packet_begin = 0;
	feedback_sender->history_packet_len = 0;
	feedback_sender->history_last_size = 0;
	feedback_sender->history_tail_resends = 0;
	feedback_sender->history_last_ms = 0;
	feedback_sender->should_stop = false;
	feedback_sender->controller_state_changed = false;
	feedback_sender->history_dirty = false;
	ChiakiErrorCode err = chiaki_feedback_history_buffer_init(&feedback_sender->history_buf, FEEDBACK_HISTORY_BUFFER_SIZE);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;

	err = chiaki_mutex_init(&feedback_sender->seq_mutex, false);
	if(err != CHIAKI_ERR_SUCCESS)
		goto error_history_buffer;

	err = chiaki_mutex_init(&feedback_sender->state_mutex, false);
	if(err != CHIAKI_ERR_SUCCESS)
		goto error_seq_mutex;

	err = chiaki_cond_init(&feedback_sender->state_cond);
	if(err != CHIAKI_ERR_SUCCESS)
		goto error_mutex;

	err = chiaki_thread_create(&feedback_sender->thread, feedback_sender_thread_func, feedback_sender);
	if(err != CHIAKI_ERR_SUCCESS)
		goto error_cond;

	chiaki_thread_set_name(&feedback_sender->thread, "Chiaki Feedback Sender");

	return CHIAKI_ERR_SUCCESS;
error_cond:
	chiaki_cond_fini(&feedback_sender->state_cond);
error_mutex:
	chiaki_mutex_fini(&feedback_sender->state_mutex);
error_seq_mutex:
	chiaki_mutex_fini(&feedback_sender->seq_mutex);
error_history_buffer:
	chiaki_feedback_history_buffer_fini(&feedback_sender->history_buf);
	return err;
}

CHIAKI_EXPORT void chiaki_feedback_sender_fini(ChiakiFeedbackSender *feedback_sender)
{
	chiaki_mutex_lock(&feedback_sender->state_mutex);
	feedback_sender->should_stop = true;
	chiaki_mutex_unlock(&feedback_sender->state_mutex);
	chiaki_cond_signal(&feedback_sender->state_cond);
	chiaki_thread_join(&feedback_sender->thread, NULL);
	chiaki_cond_fini(&feedback_sender->state_cond);
	chiaki_mutex_fini(&feedback_sender->state_mutex);
	chiaki_mutex_fini(&feedback_sender->seq_mutex);
	chiaki_feedback_history_buffer_fini(&feedback_sender->history_buf);
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_set_controller_state(ChiakiFeedbackSender *feedback_sender, ChiakiControllerState *state)
{
	ChiakiErrorCode err = chiaki_mutex_lock(&feedback_sender->state_mutex);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;

	if(chiaki_controller_state_equals(&feedback_sender->controller_state, state))
	{
		chiaki_mutex_unlock(&feedback_sender->state_mutex);
		return CHIAKI_ERR_SUCCESS;
	}

	feedback_sender->controller_state = *state;
	feedback_sender_record_history(feedback_sender, &feedback_sender->controller_state_history_prev, &feedback_sender->controller_state);
	feedback_sender_flush_history_locked(feedback_sender);
	feedback_sender->controller_state_history_prev = feedback_sender->controller_state;
	feedback_sender->controller_state_changed = true;

	chiaki_mutex_unlock(&feedback_sender->state_mutex);
	chiaki_cond_signal(&feedback_sender->state_cond);

	return CHIAKI_ERR_SUCCESS;
}

static bool controller_state_equals_for_feedback_state(ChiakiControllerState *a, ChiakiControllerState *b)
{
	if(!(a->left_x == b->left_x
		&& a->left_y == b->left_y
		&& a->right_x == b->right_x
		&& a->right_y == b->right_y))
		return false;
#define CHECKF(n) if(a->n < b->n - 0.0000001f || a->n > b->n + 0.0000001f) return false
	CHECKF(gyro_x);
	CHECKF(gyro_y);
	CHECKF(gyro_z);
	CHECKF(accel_x);
	CHECKF(accel_y);
	CHECKF(accel_z);
	CHECKF(orient_x);
	CHECKF(orient_y);
	CHECKF(orient_z);
	CHECKF(orient_w);
#undef CHECKF
	return true;
}

/* a second controller's sender in a mode that sends nothing */
static bool feedback_sender_muted(ChiakiFeedbackSender *feedback_sender, uint8_t mode)
{
	return feedback_sender->pad_index && (mode == 0 || mode == 4 || mode > 10);
}

/* P5M: as xlanor/chiaki-ng (branch libnx) chiaki_session_couch_send_presence does it: one
 * history packet with one event, the event count in the header byte */
CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_send_presence(ChiakiFeedbackSender *feedback_sender, bool present)
{
	uint8_t buf[2] = { (uint8_t)(0x80 | (feedback_sender->pad_index & 3)), present ? 0xbf : 0x9f };
	return chiaki_takion_send_feedback_history_ex(feedback_sender->takion, feedback_sender_next_seq(feedback_sender, true), buf, sizeof(buf), 1);
}

CHIAKI_EXPORT void chiaki_feedback_sender_set_pad_mode(ChiakiFeedbackSender *feedback_sender, uint8_t mode)
{
	chiaki_mutex_lock(&feedback_sender->state_mutex);
	feedback_sender->pad_index_mode = mode;
	chiaki_mutex_unlock(&feedback_sender->state_mutex);
}

static void feedback_sender_send_state(ChiakiFeedbackSender *feedback_sender, const ChiakiControllerState *state)
{
	uint8_t mode = feedback_sender->pad_index_mode;
	if(feedback_sender_muted(feedback_sender, mode))
		return;
	ChiakiFeedbackState feedback_state;
	feedback_state.left_x = state->left_x;
	feedback_state.left_y = state->left_y;
	feedback_state.right_x = state->right_x;
	feedback_state.right_y = state->right_y;
	feedback_state.gyro_x = state->gyro_x;
	feedback_state.gyro_y = state->gyro_y;
	feedback_state.gyro_z = state->gyro_z;
	feedback_state.accel_x = state->accel_x;
	feedback_state.accel_y = state->accel_y;
	feedback_state.accel_z = state->accel_z;

	feedback_state.orient_x = state->orient_x;
	feedback_state.orient_y = state->orient_y;
	feedback_state.orient_z = state->orient_z;
	feedback_state.orient_w = state->orient_w;

	uint8_t header_byte = 0;
	int patch_offset = -1;
	uint8_t patch_value = feedback_sender->pad_index;
	if(feedback_sender->pad_index)
	{
		switch(mode)
		{
			case 2: patch_offset = 0x19; break;
			case 3: patch_offset = 0x1a; break;
			case 5:
			case 9:
			case 10: patch_offset = 0; patch_value = 0xa0 | (feedback_sender->pad_index & 3); break;
			default: header_byte = feedback_sender->pad_index; break;
		}
	}
	ChiakiErrorCode err = chiaki_takion_send_feedback_state_ex(feedback_sender->takion, feedback_sender_next_seq(feedback_sender, false),
			&feedback_state, header_byte, patch_offset, patch_value);
	if(err != CHIAKI_ERR_SUCCESS)
		CHIAKI_LOGE(feedback_sender->log, "FeedbackSender failed to send Feedback State");
}

static void feedback_sender_send_history_packet(ChiakiFeedbackSender *feedback_sender, const uint8_t *buf, size_t buf_size)
{
	//CHIAKI_LOGD(feedback_sender->log, "Feedback History:");
	//chiaki_log_hexdump(feedback_sender->log, CHIAKI_LOG_DEBUG, buf, buf_size);
	if(feedback_sender_muted(feedback_sender, feedback_sender->pad_index_mode))
		return;
	chiaki_takion_send_feedback_history_ex(feedback_sender->takion, feedback_sender_next_seq(feedback_sender, true), (uint8_t *)buf, buf_size, 0);
}

static void feedback_sender_flush_history_locked(ChiakiFeedbackSender *feedback_sender)
{
	if(!feedback_sender->history_dirty)
		return;

	size_t packet_index = (feedback_sender->history_packet_begin + feedback_sender->history_packet_len)
		% CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE;
	size_t packet_size = CHIAKI_FEEDBACK_HISTORY_PACKET_BUF_SIZE;
	ChiakiErrorCode err = chiaki_feedback_history_buffer_format(
			&feedback_sender->history_buf,
			feedback_sender->history_packets[packet_index],
			&packet_size);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		CHIAKI_LOGE(feedback_sender->log, "Feedback Sender failed to format history buffer");
		return;
	}

	if(feedback_sender->history_packet_len < CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE)
	{
		feedback_sender->history_packet_sizes[packet_index] = packet_size;
		feedback_sender->history_packet_len++;
	}
	else
	{
		feedback_sender->history_packet_sizes[feedback_sender->history_packet_begin] = packet_size;
		memcpy(
			feedback_sender->history_packets[feedback_sender->history_packet_begin],
			feedback_sender->history_packets[packet_index],
			packet_size);
		feedback_sender->history_packet_begin = (feedback_sender->history_packet_begin + 1)
			% CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE;
		CHIAKI_LOGW(feedback_sender->log, "Feedback Sender history packet queue overflow");
	}

	if(feedback_sender->history_buf.len > FEEDBACK_HISTORY_RESEND_EVENT_COUNT)
		feedback_sender->history_buf.len = FEEDBACK_HISTORY_RESEND_EVENT_COUNT;
	feedback_sender->history_dirty = false;
}

/* a seated player's events carry its pad number in the low bits of their first byte */
static void feedback_sender_push(ChiakiFeedbackSender *feedback_sender, ChiakiFeedbackHistoryEvent *event)
{
	uint8_t mode = feedback_sender->pad_index_mode;
	if(feedback_sender->pad_index && (mode == 9 || mode == 10))
		event->buf[0] |= feedback_sender->pad_index & 3;
	chiaki_feedback_history_buffer_push(&feedback_sender->history_buf, event);
}

static void feedback_sender_record_history(ChiakiFeedbackSender *feedback_sender, const ChiakiControllerState *state_prev, const ChiakiControllerState *state_now)
{
	for(size_t i=0; i<CHIAKI_CONTROLLER_TOUCHES_MAX; i++)
	{
		if(state_prev->touches[i].id != state_now->touches[i].id && state_prev->touches[i].id >= 0)
		{
			ChiakiFeedbackHistoryEvent event;
			chiaki_feedback_history_event_set_touchpad(&event, false, (uint8_t)state_prev->touches[i].id,
					state_prev->touches[i].x, state_prev->touches[i].y);
			feedback_sender_push(feedback_sender, &event);
			feedback_sender->history_dirty = true;
			feedback_sender_flush_history_locked(feedback_sender);
		}
		else if(state_now->touches[i].id >= 0
				&& (state_prev->touches[i].id != state_now->touches[i].id
					|| state_prev->touches[i].x != state_now->touches[i].x
					|| state_prev->touches[i].y != state_now->touches[i].y))
		{
			ChiakiFeedbackHistoryEvent event;
			chiaki_feedback_history_event_set_touchpad(&event, true, (uint8_t)state_now->touches[i].id,
					state_now->touches[i].x, state_now->touches[i].y);
			feedback_sender_push(feedback_sender, &event);
			feedback_sender->history_dirty = true;
			feedback_sender_flush_history_locked(feedback_sender);
		}
	}

	uint64_t buttons_prev = state_prev->buttons;
	uint64_t buttons_now = state_now->buttons;
	for(uint8_t i=0; i<CHIAKI_CONTROLLER_BUTTONS_COUNT; i++)
	{
		uint64_t button_id = 1 << i;
		bool prev = buttons_prev & button_id;
		bool now = buttons_now & button_id;
		if(prev != now)
		{
			ChiakiFeedbackHistoryEvent event;
			ChiakiErrorCode err = chiaki_feedback_history_event_set_button(&event, button_id, now ? 0xff : 0);
			if(err != CHIAKI_ERR_SUCCESS)
			{
				CHIAKI_LOGE(feedback_sender->log, "Feedback Sender failed to format button history event for button id %llu", (unsigned long long)button_id);
				continue;
			}
			feedback_sender_push(feedback_sender, &event);
			feedback_sender->history_dirty = true;
			feedback_sender_flush_history_locked(feedback_sender);
		}
	}

	if(state_prev->l2_state != state_now->l2_state)
	{
		ChiakiFeedbackHistoryEvent event;
		ChiakiErrorCode err = chiaki_feedback_history_event_set_button(&event, CHIAKI_CONTROLLER_ANALOG_BUTTON_L2, state_now->l2_state);
		if(err == CHIAKI_ERR_SUCCESS)
		{
			feedback_sender_push(feedback_sender, &event);
			feedback_sender->history_dirty = true;
			feedback_sender_flush_history_locked(feedback_sender);
		}
		else
			CHIAKI_LOGE(feedback_sender->log, "Feedback Sender failed to format button history event for L2");
	}

	if(state_prev->r2_state != state_now->r2_state)
	{
		ChiakiFeedbackHistoryEvent event;
		ChiakiErrorCode err = chiaki_feedback_history_event_set_button(&event, CHIAKI_CONTROLLER_ANALOG_BUTTON_R2, state_now->r2_state);
		if(err == CHIAKI_ERR_SUCCESS)
		{
			feedback_sender_push(feedback_sender, &event);
			feedback_sender->history_dirty = true;
			feedback_sender_flush_history_locked(feedback_sender);
		}
		else
			CHIAKI_LOGE(feedback_sender->log, "Feedback Sender failed to format button history event for R2");
	}
}

static bool state_cond_check(void *user)
{
	ChiakiFeedbackSender *feedback_sender = user;
	return feedback_sender->should_stop
		|| feedback_sender->controller_state_changed;
}

static void *feedback_sender_thread_func(void *user)
{
	ChiakiFeedbackSender *feedback_sender = user;
	chiaki_thread_set_affinity(CHIAKI_THREAD_NAME_FEEDBACK);

	ChiakiErrorCode err = chiaki_mutex_lock(&feedback_sender->state_mutex);
	if(err != CHIAKI_ERR_SUCCESS)
		return NULL;

	uint64_t last_feedback_state_ms = chiaki_time_now_monotonic_ms();
	while(true)
	{
		if(feedback_sender->history_packet_len == 0)
		{
			uint64_t now_ms = chiaki_time_now_monotonic_ms();
			uint64_t next_timeout = FEEDBACK_STATE_TIMEOUT_MAX_MS;
			if(now_ms - last_feedback_state_ms < FEEDBACK_STATE_TIMEOUT_MAX_MS)
				next_timeout = FEEDBACK_STATE_TIMEOUT_MAX_MS - (now_ms - last_feedback_state_ms);
			if(feedback_sender->history_tail_resends > 0)
			{
				uint64_t since = now_ms - feedback_sender->history_last_ms;
				uint64_t tail = since < FEEDBACK_HISTORY_TAIL_RESEND_MS ? FEEDBACK_HISTORY_TAIL_RESEND_MS - since : 0;
				if(tail < next_timeout)
					next_timeout = tail;
			}
			else if(feedback_sender->history_last_size > 0)
			{
				uint64_t since = now_ms - feedback_sender->history_last_ms;
				uint64_t keep = since < FEEDBACK_HISTORY_KEEPALIVE_MS ? FEEDBACK_HISTORY_KEEPALIVE_MS - since : 0;
				if(keep < next_timeout)
					next_timeout = keep;
			}

			err = chiaki_cond_timedwait_pred(&feedback_sender->state_cond, &feedback_sender->state_mutex, next_timeout, state_cond_check, feedback_sender);
			if(err != CHIAKI_ERR_SUCCESS && err != CHIAKI_ERR_TIMEOUT)
				break;
		}
		else
		{
			err = CHIAKI_ERR_SUCCESS;
		}

		if(feedback_sender->should_stop)
			break;

		uint64_t now_ms = chiaki_time_now_monotonic_ms();
		bool send_feedback_state = now_ms - last_feedback_state_ms >= FEEDBACK_STATE_TIMEOUT_MAX_MS;
		ChiakiControllerState state_now = feedback_sender->controller_state;
		bool send_feedback_history = false;
		uint8_t history_buf[CHIAKI_FEEDBACK_HISTORY_PACKET_BUF_SIZE];
		size_t history_buf_size = 0;

		if(feedback_sender->controller_state_changed)
		{
			// TODO: FEEDBACK_STATE_TIMEOUT_MIN_MS
			feedback_sender->controller_state_changed = false;
			send_feedback_state = true;

			// don't need to send feedback state if nothing relevant changed
			if(controller_state_equals_for_feedback_state(&state_now, &feedback_sender->controller_state_prev))
				send_feedback_state = false;
		} // else: timeout

		if(feedback_sender->history_packet_len > 0)
		{
			size_t packet_index = feedback_sender->history_packet_begin;
			history_buf_size = feedback_sender->history_packet_sizes[packet_index];
			memcpy(history_buf, feedback_sender->history_packets[packet_index], history_buf_size);
			feedback_sender->history_packet_begin = (feedback_sender->history_packet_begin + 1)
				% CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE;
			feedback_sender->history_packet_len--;
			send_feedback_history = true;
			memcpy(feedback_sender->history_last, history_buf, history_buf_size);
			feedback_sender->history_last_size = history_buf_size;
			feedback_sender->history_tail_resends = FEEDBACK_HISTORY_TAIL_RESENDS;
			feedback_sender->history_last_ms = now_ms;
		}
		else if(feedback_sender->history_tail_resends > 0
				&& now_ms - feedback_sender->history_last_ms >= FEEDBACK_HISTORY_TAIL_RESEND_MS)
		{
			history_buf_size = feedback_sender->history_last_size;
			memcpy(history_buf, feedback_sender->history_last, history_buf_size);
			feedback_sender->history_tail_resends--;
			feedback_sender->history_last_ms = now_ms;
			send_feedback_history = true;
		}
		else if(feedback_sender->history_tail_resends == 0 && feedback_sender->history_last_size > 0
				&& now_ms - feedback_sender->history_last_ms >= FEEDBACK_HISTORY_KEEPALIVE_MS)
		{
			history_buf_size = feedback_sender->history_last_size;
			memcpy(history_buf, feedback_sender->history_last, history_buf_size);
			feedback_sender->history_last_ms = now_ms;
			send_feedback_history = true;
		}
		chiaki_mutex_unlock(&feedback_sender->state_mutex);

		if(send_feedback_state)
			feedback_sender_send_state(feedback_sender, &state_now);

		if(send_feedback_history)
			feedback_sender_send_history_packet(feedback_sender, history_buf, history_buf_size);

		err = chiaki_mutex_lock(&feedback_sender->state_mutex);
		if(err != CHIAKI_ERR_SUCCESS)
			return NULL;
		if(send_feedback_state)
		{
			feedback_sender->controller_state_prev = state_now;
			last_feedback_state_ms = chiaki_time_now_monotonic_ms();
		}
	}

	chiaki_mutex_unlock(&feedback_sender->state_mutex);

	return NULL;
}
