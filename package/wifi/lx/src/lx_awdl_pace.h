/*
 * How long the radio stays on the joined network's channel between two AWDL dwells. A dwell costs
 * the network about 60 ms, so while the network is busy the dwells are spread out as far as the
 * peers allow. Without station traffic nothing is held back. No driver or kernel call is made
 * here: tools/tests/test-lx-awdl-pace.py compiles this file for the host.
 */
#ifndef _LX_AWDL_PACE_H_
#define _LX_AWDL_PACE_H_

/*
 * Unicast frames of the station, both ways, in a second. A voice call has about 100 and must not
 * lose a dwell's 60 ms several times a second; keepalives of an idle phone stay below the second.
 */
#define LX_AWDL_BUSY_RATE	40u
#define LX_AWDL_STAY_RATE	10u
#define LX_AWDL_SAMPLE_MS	250u
#define LX_AWDL_BUSY_HOLD_MS	2000u

/*
 * An AWDL period is 16 slots of 65.5 ms. With a peer, a dwell's end plus this gap comes before the
 * slot half a period on, so two of the shared slots are kept in every period (one, if only one is
 * off the network's channel). Peers are told of all the shared slots and may try the others in vain.
 */
#define LX_AWDL_PEER_GAP_MS	400u
/* With nobody heard yet: about one dwell in a period, on the two social channels in turn. */
#define LX_AWDL_ALONE_GAP_MS	960u
/* Peers expire after NW_AWDL_PEER_EXPIRY_MS (5000): from here on every shared slot is used to hear them. */
#define LX_AWDL_UNHEARD_MS	2000u
/* After a unicast AWDL frame or a change of the local services; longer than a transport's retry. */
#define LX_AWDL_OPEN_MS		5000u

struct lx_awdl_pace {
	uint64_t sampled_ms, busy_until_ms, open_until_ms;
	uint32_t frames;
	bool sampled;
};

struct lx_awdl_peers {
	unsigned count;
	bool timed_by_us;		/* one of them takes its slot clock from our sync frames */
	bool sending;			/* frames for them are queued */
	uint64_t unheard_ms;		/* since the one longest not heard */
};

/* FRAMES counts up, and starts again from 0 with every join. */
static inline void
lx_awdl_pace_traffic(struct lx_awdl_pace *pace, uint64_t now_ms, uint32_t frames)
{
	uint64_t elapsed = now_ms - pace->sampled_ms;

	if (pace->sampled && frames >= pace->frames) {
		if (elapsed < LX_AWDL_SAMPLE_MS) {
			return;
		}
		uint64_t rate = (uint64_t)(frames - pace->frames) * 1000 / elapsed;
		if (rate >= (now_ms < pace->busy_until_ms ? LX_AWDL_STAY_RATE : LX_AWDL_BUSY_RATE)) {
			pace->busy_until_ms = now_ms + LX_AWDL_BUSY_HOLD_MS;
		}
	}
	pace->sampled = true;
	pace->sampled_ms = now_ms;
	pace->frames = frames;
}

static inline void
lx_awdl_pace_open(struct lx_awdl_pace *pace, uint64_t now_ms)
{
	pace->open_until_ms = now_ms + LX_AWDL_OPEN_MS;
}

/* The least time on the network's channel after a dwell, in ms; 0: go to the next shared slot. */
static inline unsigned
lx_awdl_pace_gap(const struct lx_awdl_pace *pace, uint64_t now_ms, const struct lx_awdl_peers *peers)
{
	if (now_ms >= pace->busy_until_ms || now_ms < pace->open_until_ms) {
		return 0;
	}
	if (!peers->count) {
		return LX_AWDL_ALONE_GAP_MS;
	}
	if (peers->sending || peers->timed_by_us || peers->unheard_ms >= LX_AWDL_UNHEARD_MS) {
		return 0;
	}
	return LX_AWDL_PEER_GAP_MS;
}

#endif
