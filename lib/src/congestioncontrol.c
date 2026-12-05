// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/congestioncontrol.h>
#include <chiaki/time.h>

// P5M: loss over the clamp for this long is the line, not a burst: report it as it is
#define CONGESTION_CONTROL_HEAVY_MS 2000

#define CONGESTION_CONTROL_INTERVAL_MS 200

static void *congestion_control_thread_func(void *user)
{
	ChiakiCongestionControl *control = user;
	chiaki_thread_set_affinity(CHIAKI_THREAD_NAME_CONGESTION);

	ChiakiErrorCode err = chiaki_bool_pred_cond_lock(&control->stop_cond);
	if(err != CHIAKI_ERR_SUCCESS)
		return NULL;

	while(true)
	{
		uint32_t interval_ms = control->interval_ms;
		if(!interval_ms)
			interval_ms = CONGESTION_CONTROL_INTERVAL_MS;
		err = chiaki_bool_pred_cond_timedwait(&control->stop_cond, interval_ms);
		if(err != CHIAKI_ERR_TIMEOUT)
			break;

		uint64_t received;
		uint64_t lost;
		chiaki_packet_stats_get(control->stats, true, &received, &lost);
		ChiakiTakionCongestionPacket packet = { 0 };
		uint64_t total = received + lost;
		control->total_received += received;
		control->total_lost += lost;
		control->packet_loss = total > 0 ? (double)lost / total : 0;
		const uint64_t now = chiaki_time_now_monotonic_ms();
		bool heavy_now = total > 0 && control->packet_loss > control->packet_loss_max;
		if(!heavy_now)
			control->heavy_since_ms = 0;
		else if(!control->heavy_since_ms)
			control->heavy_since_ms = now;
		bool sustained = heavy_now && now - control->heavy_since_ms >= CONGESTION_CONTROL_HEAVY_MS;
		if(sustained)
		{
			// the line cannot carry this bitrate: let the console see it and lower it,
			// or it keeps sending what gets lost and the picture falls apart
			static uint64_t logged_ms = 0;
			if(now - logged_ms > 5000)
			{
				logged_ms = now;
				CHIAKI_LOGW(control->takion->log, "Congestion: %.1f%% loss for %llu ms, reporting it unclamped",
					control->packet_loss * 100.0, (unsigned long long)(now - control->heavy_since_ms));
			}
		}
		else if(control->packet_loss > control->packet_loss_max)
		{
			CHIAKI_LOGD(control->takion->log, "Clamping reported packet loss: measured=%.1f%% reported_max=%.1f%%",
				control->packet_loss * 100.0, control->packet_loss_max * 100.0);
			lost = total * control->packet_loss_max;
			received = total - lost;
		}
		packet.received = (uint16_t)received;
		packet.lost = (uint16_t)lost;
		CHIAKI_LOGV(control->takion->log, "Sending Congestion Control Packet, received: %u, lost: %u",
			(unsigned int)packet.received, (unsigned int)packet.lost);
		chiaki_takion_send_congestion(control->takion, &packet);
	}

	chiaki_bool_pred_cond_unlock(&control->stop_cond);
	return NULL;
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_congestion_control_start(ChiakiCongestionControl *control, ChiakiTakion *takion, ChiakiPacketStats *stats, double packet_loss_max)
{
	control->takion = takion;
	control->stats = stats;
	control->packet_loss_max = packet_loss_max;
	control->packet_loss = 0;
	control->total_received = 0;
	control->total_lost = 0;
	control->interval_ms = CONGESTION_CONTROL_INTERVAL_MS;
	control->heavy_since_ms = 0;

	ChiakiErrorCode err = chiaki_bool_pred_cond_init(&control->stop_cond);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;

	err = chiaki_thread_create(&control->thread, congestion_control_thread_func, control);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		chiaki_bool_pred_cond_fini(&control->stop_cond);
		return err;
	}

	chiaki_thread_set_name(&control->thread, "Chiaki Congestion Control");

	return CHIAKI_ERR_SUCCESS;
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_congestion_control_stop(ChiakiCongestionControl *control)
{
	ChiakiErrorCode err = chiaki_bool_pred_cond_signal(&control->stop_cond);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;

	err = chiaki_thread_join(&control->thread, NULL);
	if(err != CHIAKI_ERR_SUCCESS)
		return err;
	control->thread.thread = 0;

	return chiaki_bool_pred_cond_fini(&control->stop_cond);
}
