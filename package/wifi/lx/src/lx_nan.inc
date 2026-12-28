/*
 * lx_nan.inc: Wi-Fi Aware (neighbor awareness networking), the way to the firmware.
 *
 * The firmware keeps the clusters, sends the beacons and matches the services itself. Its messages
 * (made and read in hakios.nan.c) pass here unchanged.
 */

extern int ath11k_zeta_nan_send(struct ieee80211_hw *hw, const void *message, u32 length);
extern void (*ath11k_zeta_nan_heard)(const void *message, u32 length);

/* On the radio's receiving thread. */
static void
nan_heard(const void *message, u32 length)
{
	lx_os_nan_heard(message, length);
}

static int
boundary_nan(const void *message, unsigned length)
{
	struct lx_radio *radio = the_radio;
	int error;

	if (radio == NULL || radio->vif == NULL) {
		return (ENXIO);
	}
	ath11k_zeta_nan_heard = nan_heard;
	error = ath11k_zeta_nan_send(&radio->hw, message, length);
	return (error < 0 ? -error : error);
}
