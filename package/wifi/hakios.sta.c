/*
 * Darwin-on-hakios: what stands between the two sides of the station boundary
 * (sys/hakios.sta.h).
 *
 * Whoever wants a network asks from wherever it happens to be: an ioctl of wifid's, the thread
 * that brings the radio up. The station side wants to be called by one thread, one call at a
 * time, and a scan or a join takes seconds. So what is asked for is noted here and done by a
 * thread of this file's; the asker returns at once and hears the outcome as an event. A join
 * or a power change can wait alone, a second one replacing the first; scans wait in a small
 * queue, because each asker's scan is to run -- wifid learns which of its clients' scans came
 * to an end from their order, so none may be dropped.
 *
 * What the last scan heard is kept here, so that it can be read without entering the station
 * side, and so is the list of channels.
 *
 * The network the kernel was given in a file is a standing request: joined at the start, and
 * again whenever the radio is turned back on (Settings' switch), until somebody asks for
 * another network -- as iOS itself rejoins the networks it knows. If that other network cannot
 * be joined (a wrong passphrase), the standing one is joined again.
 */
#include <kern/kalloc.h>
#include <pexpert/pexpert.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/hakios.input.h>
#include <sys/hakios.lx.h>
#include <sys/hakios.net.h>
#include <sys/hakios.sta.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern int hakios_log(const char *format, ...) __printflike(1, 2);
#undef printf
#define printf hakios_log
#include <sys/vnode.h>
#include <sys/vnode_internal.h>

extern void thread_set_thread_name(thread_t thread, const char *name);

#define HEARD_MOST      128
#define CHANNELS_MOST   96
#define STANDING_PATH   "/private/var/db/wifi.standing"

static LCK_GRP_DECLARE(sta_lock_group, "hakios-sta");
static LCK_MTX_DECLARE(sta_lock, &sta_lock_group);

static const struct hakios_sta_ops *sta_ops;   /* the station side, while there is one */
static bool sta_thread_made;
static bool sta_calls;                          /* the thread is in a call of the station side's */
static unsigned sta_reads;                      /* ... and so many others are in its state() */
static bool sta_on;                             /* the radio's power, as last asked for */

/* what has been asked for and not begun */
static bool asked_power, asked_power_on, asked_join, asked_leave;
static unsigned asked_awdl;

/* Coalesce a burst of IPv6 output into one request. Scans, a join and
 * power changes still take priority over this use of the scan engine. */
void
hakios_sta_awdl_wake(void)
{
	lck_mtx_lock(&sta_lock);
	if (sta_on && sta_ops && sta_ops->awdl_listen && !asked_awdl &&
	    !asked_power && !asked_join && !asked_leave) {
		asked_awdl = 2437;
		thread_wakeup((event_t)&sta_ops);
	}
	lck_mtx_unlock(&sta_lock);
}

#define ASKED_SCANS_MOST 8
static struct hakios_sta_scan asked_scans[ASKED_SCANS_MOST];
static unsigned asked_scans_head, asked_scans_count;
static struct hakios_sta_join asked_join_what;
static bool power_report_pending;                /* the "radio on" event, held until the join it asked for is done */
static struct hakios_sta_join standing;        /* the network joined whenever the radio comes on (ssid_length 0: none) */
static struct hakios_sta_join fallback;        /* ... as it was before a join that has not come through yet */

static struct hakios_sta_bss *heard;           /* by the last scan that came to an end */
static unsigned heard_count;
static struct hakios_sta_channel channels[CHANNELS_MOST];
static unsigned channel_count;

bool
lx_os_awdl_yield(void)
{
	lck_mtx_lock(&sta_lock);
	bool yield = !sta_ops || !sta_on || asked_power || asked_leave || asked_join || asked_scans_count;
	lck_mtx_unlock(&sta_lock);
	return yield || !HakiosAWDLRequested();
}

/* A diagnostic dwell uses the same firmware scan engine as a Wi-Fi scan.
 * Queue it behind normal station requests and never evict a pending scan. */
static int
awdl_listen_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int frequency = 0, changed = 0;
	int error = sysctl_io_number(req, 0, sizeof(frequency), &frequency, &changed);

	if (error || !changed) {
		return error;
	}
	if (frequency != 2437 && frequency != 5220 && frequency != 5745) {
		return EINVAL;
	}
	lck_mtx_lock(&sta_lock);
	if (!sta_on || sta_ops == NULL || sta_ops->awdl_listen == NULL) {
		error = ENXIO;
	} else if (asked_awdl || sta_calls || asked_power || asked_join || asked_leave || asked_scans_count) {
		error = EBUSY;
	} else {
		asked_awdl = (unsigned)frequency;
	}
	lck_mtx_unlock(&sta_lock);
	if (!error) {
		thread_wakeup((event_t)&sta_ops);
	}
	return error;
}

SYSCTL_DECL(_kern_annibale);
SYSCTL_PROC(_kern_annibale, OID_AUTO, wifi_awdl_listen, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED,
    NULL, 0, awdl_listen_sysctl, "I", "Listen once for AWDL sync frames on a social frequency (MHz)");

static void
heard_one(const struct hakios_sta_bss *bss, __unused void *context)
{
	/* (only the thread writes the list, and it reads the count without the lock) */
	if (heard_count < HEARD_MOST) {
		lck_mtx_lock(&sta_lock);
		heard[heard_count++] = *bss;
		lck_mtx_unlock(&sta_lock);
	}
}

static void
sta_save_standing(const struct hakios_sta_join *what)
{
	if (what == NULL || what->ssid_length == 0 || what->ssid_length > sizeof(what->ssid)) {
		return;
	}
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_open(STANDING_PATH, FWRITE | O_CREAT | O_TRUNC, 0600, 0, &vp, ctx) != 0) {
		return;
	}
	int resid = 0;
	(void)vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)what, (int)sizeof(*what), 0,
	    UIO_SYSSPACE, IO_SYNC, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	(void)vnode_close(vp, FWASWRITTEN, ctx);
}

/* PROBE (A7): boot-arg wifi_rejoin=0 leaves every join to wifid, at the start and after power-on */
static int
sta_rejoin(void)
{
	static int rejoin = -1;
	if (rejoin < 0 && !PE_parse_boot_argn("wifi_rejoin", &rejoin, sizeof(rejoin)))
		rejoin = 1;
	return rejoin;
}

static bool
sta_load_standing(struct hakios_sta_join *out)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_open(STANDING_PATH, FREAD, 0, 0, &vp, ctx) != 0) {
		return false;
	}
	int resid = 0;
	int err = vn_rdwr(UIO_READ, vp, (caddr_t)out, (int)sizeof(*out), 0,
	    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	(void)vnode_close(vp, 0, ctx);
	return err == 0 && resid == 0 && out->ssid_length > 0 && out->ssid_length <= sizeof(out->ssid);
}

static bool
sta_wait_for_join_retry(const struct hakios_sta_ops *ops)
{
	uint64_t deadline;
	clock_interval_to_deadline(350, NSEC_PER_MSEC, &deadline);
	lck_mtx_lock(&sta_lock);
	bool retry = false;
	while (sta_ops == ops && !asked_leave && !asked_power) {
		if (mach_absolute_time() >= deadline) {
			retry = true;
			break;
		}
		(void)lck_mtx_sleep_deadline(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_ops, THREAD_UNINT, deadline);
	}
	lck_mtx_unlock(&sta_lock);
	return retry;
}

static void
sta_runs(__unused void *parameter, __unused wait_result_t result)
{
	static struct hakios_sta_scan scan;
	static struct hakios_sta_join join;
	bool standing_checked = false;
	unsigned standing_tries = 0;
	uint64_t next_dwell = 0;
	unsigned social = 2437;

	for (;;) {
		const struct hakios_sta_ops *ops;
		bool power = false, power_on = false, leave = false, do_join = false, do_scan = false;
		unsigned awdl = 0;
		bool scheduled = false;
		int error = 0;

		lck_mtx_lock(&sta_lock);
		while (sta_ops == NULL || !(asked_power || asked_leave || asked_join || asked_scans_count || asked_awdl)) {
			if (sta_ops != NULL && !standing_checked && standing.ssid_length == 0 && !asked_join) {
				bool loaded = false;
				struct hakios_sta_join saved;

				lck_mtx_unlock(&sta_lock);
				vfs_context_t ctx = vfs_context_kernel();
				vnode_t dvp = NULLVP;
				bzero(&saved, sizeof(saved));
				/* the radio can attach before launchd mounts /private/var (disk1s2):
				 * keep looking for the standing network until the data volume is there */
				if (vnode_lookup("/private/var/db", 0, &dvp, ctx) == 0) {
					vnode_put(dvp);
					if (sta_load_standing(&saved)) {
						loaded = true;
					}
				}
				if (loaded) {
					standing_checked = true;
					lck_mtx_lock(&sta_lock);
					if (standing.ssid_length == 0) {
						standing = saved;
						if (!asked_join && sta_rejoin()) {
							asked_join_what = standing;
							asked_join = true;
						}
					}
					lck_mtx_unlock(&sta_lock);
					hakios_wifi_tell("wifi: loaded standing network \"%.*s\" from " STANDING_PATH "\n",
					    (int)saved.ssid_length, (const char *)saved.ssid);
				} else if (++standing_tries < 120) {
					delay_for_interval(500, NSEC_PER_MSEC);
				} else {
					standing_checked = true;
				}
				lck_mtx_lock(&sta_lock);
				continue;
			}
			if (next_dwell && sta_on && sta_ops && sta_ops->awdl_listen) {
				if (mach_absolute_time() >= next_dwell) {
					asked_awdl = social;
					scheduled = true;
					break;
				}
				lck_mtx_sleep_deadline(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_ops,
				    THREAD_UNINT, next_dwell);
			} else {
				lck_mtx_sleep(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_ops, THREAD_UNINT);
			}
		}
		ops = sta_ops;
		/* one thing at a time, in the order that makes sense when several wait */
		if (asked_power || asked_leave || asked_join) {
			asked_awdl = 0;
			next_dwell = 0;
		}
		if (asked_power) {
			power = true;
			power_on = asked_power_on;
			asked_power = false;
		} else if (asked_leave) {
			leave = true;
			asked_leave = false;
		} else if (asked_join) {
			do_join = true;
			join = asked_join_what;
			bzero(&asked_join_what, sizeof(asked_join_what));
			asked_join = false;
		} else if (asked_scans_count) {
			do_scan = true;
			scan = asked_scans[asked_scans_head];
			asked_scans_head = (asked_scans_head + 1) % ASKED_SCANS_MOST;
			asked_scans_count--;
		} else {
			awdl = asked_awdl;
			asked_awdl = 0;
		}
		sta_calls = true;
		lck_mtx_unlock(&sta_lock);

		if (power) {
			struct hakios_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);
			bool was_joined = false;

			if (state != NULL) {
				ops->state(state);
				was_joined = state->phase == HAKIOS_STA_JOINED;
				kfree_data(state, sizeof(*state));
			}
			if (!power_on && was_joined) {          /* PROBE A7: the link goes before the radio */
				hakios_apple80211_event(HAKIOS_STA_LINK, 0);
			}
			error = ops->power(power_on);
			lck_mtx_lock(&sta_lock);
			bool defer = sta_rejoin() && error == 0 && power_on && !was_joined &&
			    standing.ssid_length != 0 && !asked_join;
			if (defer) {
				/* wifid enumerates the device the moment "power on" arrives: hold it until the
				 * standing join it triggers is done, so the enumeration finds the network (the
				 * same way a wifid that starts after the join marks itself associated) */
				asked_join_what = standing;
				asked_join = true;
				power_report_pending = true;
			}
			lck_mtx_unlock(&sta_lock);
			if (!defer) {
				hakios_apple80211_event(HAKIOS_STA_POWER, error == 0 ? power_on : !power_on);
			}
			if (error == 0 && power_on && was_joined) {
				hakios_apple80211_event(HAKIOS_STA_LINK, 1);
			}
		} else if (leave) {
			ops->leave();
			hakios_apple80211_event(HAKIOS_STA_LINK, 0);
		} else if (do_join) {
			error = ops->join(&join);
			for (unsigned r = 0; r < 2 && error != 0 && sta_wait_for_join_retry(ops); r++) {
				error = ops->join(&join);
			}
			lck_mtx_lock(&sta_lock);
			if (error == 0) {
				standing = join;
			}
			lck_mtx_unlock(&sta_lock);
			if (error == 0) {
				sta_save_standing(&join);
			}
			bzero(&join, sizeof(join));
			lck_mtx_lock(&sta_lock);
			bool report_power = power_report_pending && sta_on;
			power_report_pending = false;
			lck_mtx_unlock(&sta_lock);
			if (report_power) {
				hakios_apple80211_event(HAKIOS_STA_POWER, 1);
			}
			hakios_apple80211_event(HAKIOS_STA_JOIN_DONE, error);
			if (error == 0) {
				hakios_apple80211_event(HAKIOS_STA_LINK, 1);
			}
			/* a join that did not come through (a wrong passphrase) leaves things as they were: the standing network again */
			lck_mtx_lock(&sta_lock);
			if (error != 0 && fallback.ssid_length != 0 && !asked_join && !asked_leave && !asked_power) {
				standing = asked_join_what = fallback;
				asked_join = true;
			}
			bzero(&fallback, sizeof(fallback));
			lck_mtx_unlock(&sta_lock);
		} else if (do_scan) {
			/*
			 * Only the scan's end is told, not the link: wifid starts a network session and asks for
			 * the next scan on every link-up, so a link event after each scan kept the radio scanning
			 * back to back (kernel-12377-lens-hv1: 815 scans in 1,278 s). A wifid that starts later
			 * learns the link from its event filter (ioctl 564).
			 */
			error = ops->scan(&scan);
			lck_mtx_lock(&sta_lock);
			heard_count = 0;
			lck_mtx_unlock(&sta_lock);
			ops->heard(heard_one, NULL);
			hakios_apple80211_event(HAKIOS_STA_SCAN_DONE, error);
		} else if (awdl) {
			next_dwell = 0;
			if (!scheduled || HakiosAWDLRequested()) {
				error = ops->awdl_listen(awdl);
				if (error && !(scheduled && error == EBUSY)) {
					hakios_wifi_tell("wifi: AWDL listen %u MHz failed: %d\n", awdl, error);
				}
				/* A service registration outlives the initial mDNS burst.
				 * Return to en0 between discovery windows, even without TX. */
				if ((!error || error == EBUSY) && HakiosAWDLRequested()) {
					social = awdl == 2437 ? 5745 : 2437;
					clock_interval_to_deadline(192, NSEC_PER_MSEC, &next_dwell);
				}
			}
		}

		lck_mtx_lock(&sta_lock);
		sta_calls = false;
		lck_mtx_unlock(&sta_lock);
		thread_wakeup((event_t)&sta_calls);
	}
}

/* ---- the station side ---------------------------------------------------------------------------------- */

void
hakios_sta_attach(const struct hakios_sta_ops *ops)
{
	thread_t thread;

	if (ops == NULL) {
		lck_mtx_lock(&sta_lock);
		sta_ops = NULL;
		asked_awdl = 0;
		asked_power = asked_join = asked_leave = false;
		asked_scans_count = 0;
		thread_wakeup((event_t)&sta_ops);
		while (sta_calls || sta_reads != 0) {
			lck_mtx_sleep(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_calls, THREAD_UNINT);
		}
		heard_count = channel_count = 0;
		lck_mtx_unlock(&sta_lock);
		return;
	}
	if (heard == NULL) {
		heard = kalloc_data(HEARD_MOST * sizeof(*heard), Z_WAITOK | Z_ZERO);
	}
	if (heard == NULL) {
		hakios_wifi_tell("wifi: no memory for what a scan hears: nobody can ask the radio for a network\n");
		return;
	}
	if (!sta_thread_made) {
		if (kernel_thread_start(sta_runs, NULL, &thread) != KERN_SUCCESS) {
			hakios_wifi_tell("wifi: no thread for the station: nobody can ask the radio for a network\n");
			return;
		}
		thread_set_thread_name(thread, "wifi-station");
		thread_deallocate(thread);
		sta_thread_made = true;
	}
	channel_count = ops->channels(channels, CHANNELS_MOST);
	lck_mtx_lock(&sta_lock);
	sta_ops = ops;
	sta_on = true;
	/* a driver that comes back attaches again: the standing network is joined then too, as on power-on */
	hakios_wifi_tell("wifi: attach: rejoin %d, standing %u, asked_join %d\n", sta_rejoin(), standing.ssid_length, asked_join);
	if (sta_rejoin() && standing.ssid_length != 0 && !asked_join) {
		asked_join_what = standing;
		asked_join = true;
	}
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	hakios_apple80211_event(HAKIOS_STA_POWER, 1);
}

void
hakios_sta_lost(int error)
{
	hakios_apple80211_event(HAKIOS_STA_LINK, error != 0 ? error : ECONNRESET);
}

/* ---- who wants a network ------------------------------------------------------------------------------- */

bool
hakios_sta_present(void)
{
	return sta_ops != NULL;
}

bool
hakios_sta_powered(void)
{
	return sta_ops != NULL && sta_on;
}

bool
hakios_sta_busy(void)
{
	bool busy;

	lck_mtx_lock(&sta_lock);
	busy = sta_ops != NULL && (sta_calls || asked_power || asked_leave || asked_join || asked_scans_count || asked_awdl);
	lck_mtx_unlock(&sta_lock);
	return busy;
}

int
hakios_sta_ask_power(bool on)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL) {
		lck_mtx_unlock(&sta_lock);
		return ENXIO;
	}
	sta_on = on;
	asked_power = true;
	asked_power_on = on;
	if (!on) {
		asked_join = asked_leave = false;
		asked_scans_count = 0;
		power_report_pending = false;              /* the join never runs; "power off" is said on its own */
	}
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

int
hakios_sta_ask_scan(const struct hakios_sta_scan *what)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL || !sta_on) {
		lck_mtx_unlock(&sta_lock);
		return sta_ops == NULL ? ENXIO : ENETDOWN;
	}
	/* a scan asked for while a join waits still stands: it is run when the join has had its turn */
	if (asked_scans_count == ASKED_SCANS_MOST) {
		lck_mtx_unlock(&sta_lock);
		return EBUSY;
	}
	asked_scans[(asked_scans_head + asked_scans_count) % ASKED_SCANS_MOST] = *what;
	asked_scans_count++;
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

int
hakios_sta_ask_join_standing(const struct hakios_sta_join *what)
{
	int error = hakios_sta_ask_join(what);

	lck_mtx_lock(&sta_lock);
	if (error == 0) {
		standing = *what;
	}
	lck_mtx_unlock(&sta_lock);
	return error;
}

int
hakios_sta_ask_join(const struct hakios_sta_join *what)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL || !sta_on) {
		lck_mtx_unlock(&sta_lock);
		return sta_ops == NULL ? ENXIO : ENETDOWN;
	}
	if (standing.ssid_length != 0) {
		fallback = standing;
	}
	bzero(&standing, sizeof(standing));     /* (whoever asks for a network now has the say) */
	asked_join_what = *what;
	/* sta_runs gives the join priority; wifid still expects each accepted scan to complete. */
	asked_join = true;
	asked_leave = false;
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

int
hakios_sta_ask_leave(void)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL) {
		lck_mtx_unlock(&sta_lock);
		return ENXIO;
	}
	asked_leave = true;
	asked_join = false;
	bzero(&asked_join_what, sizeof(asked_join_what));
	if (standing.ssid_length == 0 && fallback.ssid_length != 0) {
		standing = fallback;
	}
	bzero(&fallback, sizeof(fallback));
	bool flush_power = power_report_pending;
	power_report_pending = false;
	lck_mtx_unlock(&sta_lock);
	if (flush_power) {
		hakios_apple80211_event(HAKIOS_STA_POWER, 1);    /* the radio stays on; "power on" can no longer wait for a join */
	}
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

static bool sta_powersave_enabled;

int
hakios_sta_ask_powersave(bool on)
{
	const struct hakios_sta_ops *ops;
	int error = 0;

	lck_mtx_lock(&sta_lock);
	sta_powersave_enabled = on;
	if ((ops = sta_ops) != NULL && ops->powersave != NULL) {
		sta_reads++;
		lck_mtx_unlock(&sta_lock);
		error = ops->powersave(on);
		lck_mtx_lock(&sta_lock);
		sta_reads--;
		lck_mtx_unlock(&sta_lock);
		thread_wakeup((event_t)&sta_calls);
		return error;
	}
	lck_mtx_unlock(&sta_lock);
	return error;
}

bool
hakios_sta_is_powersave(void)
{
	return sta_powersave_enabled;
}

bool
hakios_sta_heard(unsigned index, struct hakios_sta_bss *bss)
{
	bool there;

	lck_mtx_lock(&sta_lock);
	if ((there = index < heard_count)) {
		*bss = heard[index];
	}
	lck_mtx_unlock(&sta_lock);
	return there;
}

void
hakios_sta_state(struct hakios_sta_state *state)
{
	const struct hakios_sta_ops *ops;

	bzero(state, sizeof(*state));
	lck_mtx_lock(&sta_lock);
	if ((ops = sta_ops) != NULL) {
		sta_reads++;
	}
	lck_mtx_unlock(&sta_lock);
	if (ops != NULL) {
		ops->state(state);
		lck_mtx_lock(&sta_lock);
		sta_reads--;
		lck_mtx_unlock(&sta_lock);
		thread_wakeup((event_t)&sta_calls);
	}
}

unsigned
hakios_sta_channels(struct hakios_sta_channel *out, unsigned most)
{
	unsigned count;

	lck_mtx_lock(&sta_lock);
	count = channel_count < most ? channel_count : most;
	memcpy(out, channels, count * sizeof(*out));
	lck_mtx_unlock(&sta_lock);
	return count;
}

bool
hakios_sta_address(uint8_t *address)
{
	const struct hakios_sta_ops *ops = sta_ops;

	if (ops != NULL) {
		memcpy(address, ops->address, 6);
	}
	return ops != NULL;
}
