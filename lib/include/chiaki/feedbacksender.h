// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef CHIAKI_FEEDBACKSENDER_H
#define CHIAKI_FEEDBACKSENDER_H

#include "controller.h"
#include "takion.h"
#include "thread.h"
#include "common.h"

#define CHIAKI_FEEDBACK_HISTORY_PACKET_BUF_SIZE 0x300
#define CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE 0x40

#ifdef __cplusplus
extern "C" {
#endif

typedef struct chiaki_feedback_sender_t
{
	ChiakiLog *log;
	ChiakiTakion *takion;
	ChiakiThread thread;

	ChiakiSeqNum16 state_seq_num;

	ChiakiSeqNum16 history_seq_num;
	ChiakiFeedbackHistoryBuffer history_buf;
	uint8_t history_packets[CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE][CHIAKI_FEEDBACK_HISTORY_PACKET_BUF_SIZE];
	size_t history_packet_sizes[CHIAKI_FEEDBACK_HISTORY_PACKET_QUEUE_SIZE];
	size_t history_packet_begin;
	size_t history_packet_len;
	// The last history packet goes out again a couple of times: nothing
	// follows a release until the next button change, so one lost packet
	// would leave the button held on the console.
	uint8_t history_last[CHIAKI_FEEDBACK_HISTORY_PACKET_BUF_SIZE];
	size_t history_last_size;
	int history_tail_resends;
	uint64_t history_last_ms;

	// P5M experiment: a sender for a second controller. pad_index 0 is the usual one and
	// sends exactly what it always sent. Where the index goes is a guess (pad_index_mode):
	// 1, 6, 7, 8 the state header's unknown byte, 2 state byte 0x19, 3 state byte 0x1a,
	// 5 the state's first byte (0xa0 | index); 9, 10 a seated player: as 5, and each history
	// event's first byte | index; 0 and 4: a second sender sends nothing.
	// History packets keep 0 in their header byte (it may be the event count minus one).
	// The mode may change while the stream runs. Sequence numbers come from seq_owner, so
	// they only ever rise on the connection whatever the console keys them by.
	uint8_t pad_index;
	volatile uint8_t pad_index_mode;
	struct chiaki_feedback_sender_t *seq_owner;
	ChiakiMutex seq_mutex;

	bool should_stop;
	ChiakiControllerState controller_state_prev;
	ChiakiControllerState controller_state_history_prev;
	ChiakiControllerState controller_state;
	bool controller_state_changed;
	bool history_dirty;
	ChiakiMutex state_mutex;
	ChiakiCond state_cond;
} ChiakiFeedbackSender;

CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_init(ChiakiFeedbackSender *feedback_sender, ChiakiTakion *takion);
/** seq_owner must outlive this sender (NULL: its own sequence numbers) */
CHIAKI_EXPORT void chiaki_feedback_sender_set_pad_mode(ChiakiFeedbackSender *feedback_sender, uint8_t mode);
/* P5M: the PS4-era presence event of this sender's pad, {0x80 | pad, 0xbf on / 0x9f off}, sent at once */
CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_send_presence(ChiakiFeedbackSender *feedback_sender, bool present);
CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_init_ex(ChiakiFeedbackSender *feedback_sender, ChiakiTakion *takion, uint8_t pad_index, uint8_t pad_index_mode, ChiakiFeedbackSender *seq_owner);
CHIAKI_EXPORT void chiaki_feedback_sender_fini(ChiakiFeedbackSender *feedback_sender);
CHIAKI_EXPORT ChiakiErrorCode chiaki_feedback_sender_set_controller_state(ChiakiFeedbackSender *feedback_sender, ChiakiControllerState *state);

#ifdef __cplusplus
}
#endif

#endif // CHIAKI_FEEDBACKSENDER_H
