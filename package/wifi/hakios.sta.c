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
 * No network is remembered here: which one is joined, and when, is iOS's to say (its known networks,
 * its private addresses, "Forget This Network").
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
#include <sys/vnode.h>
#include <sys/vnode_internal.h>

extern int hakios_log(const char *format, ...) __printflike(1, 2);
#undef printf
#define printf hakios_log

extern void thread_set_thread_name(thread_t thread, const char *name);

#define HEARD_MOST      128

extern const struct hakios_sta_ops *zeta_bench_wrap(const struct hakios_sta_ops *ops) __attribute__((weak_import));  /* zeta_wifi_bench.c, tests only */

static LCK_GRP_DECLARE(sta_lock_group, "hakios-sta");
static LCK_MTX_DECLARE(sta_lock, &sta_lock_group);

static const struct hakios_sta_ops *sta_ops;   /* the station side, while there is one */
static bool sta_thread_made;
static bool sta_calls;                          /* the thread is in a call of the station side's */
static unsigned sta_reads;                      /* ... and so many others are in its state(), channels() or powersave() */
static bool sta_on;                             /* the radio's power, as last asked for */

/* what has been asked for and not begun */
static bool asked_power, asked_power_on, asked_join, asked_leave;
static int pending_loss;
static unsigned asked_awdl;

/* Wi-Fi Aware's messages for the firmware (hakios.nan.c), sent in the order they came. */
#define ASKED_NAN_MOST 16
static struct {
	void *message;
	unsigned length;
} asked_nan[ASKED_NAN_MOST];
static unsigned asked_nan_head, asked_nan_count;

/* Coalesce a burst of IPv6 output into one request. Scans, a join and
 * power changes still take priority over this use of the scan engine.
 * awdl_start() calls this for every packet queued on awdl0. With no
 * service registered AWDL is off here (the nodes are cleared and the
 * scheduled dwells stop), and lx_awdl_listen() ends after one round: a
 * wake would cost a 56 ms off-channel dwell. Those packets stay queued;
 * the next lx_os_awdl_dequeue() drops the ones older than 2 s. */
void
hakios_sta_awdl_wake(void)
{
	/* net_tx_lock is taken and released before sta_lock; the two never nest. */
	if (!HakiosAWDLRequested()) {
		return;
	}
	lck_mtx_lock(&sta_lock);
	if (sta_on && sta_ops && sta_ops->awdl_listen && !asked_awdl &&
	    !pending_loss && !asked_power && !asked_join && !asked_leave) {
		asked_awdl = 2437;
		thread_wakeup((event_t)&sta_ops);
	}
	lck_mtx_unlock(&sta_lock);
}

#define ASKED_SCANS_MOST 8
static struct hakios_sta_scan asked_scans[ASKED_SCANS_MOST];
static unsigned asked_scans_head, asked_scans_count;
static unsigned cancelled_scans;                /* accepted scans aborted by power-off; still owe SCAN_DONE */
static unsigned cancelled_joins;                /* queued user joins aborted before dequeue; still owe JOIN_DONE */
static bool asked_join_user;                    /* true when asked_join came from hakios_sta_ask_join*() */
static bool scan_current;                       /* only dequeuing a new scan can undo an intervening power-off */
static volatile bool scan_aborted;              /* lockless mirror for lx_os_scan_cancelled() under lx_lock */
static bool join_current;                       /* revoked by power-off, leave or a newer join until the next dequeue */
static struct hakios_sta_join asked_join_what;

static struct hakios_sta_bss *heard;           /* by the last scan that came to an end */
static unsigned heard_count;

bool
lx_os_awdl_yield(void)
{
	lck_mtx_lock(&sta_lock);
	bool yield = !sta_ops || !sta_on || cancelled_scans || cancelled_joins || pending_loss || asked_power ||
	    asked_leave || asked_join || asked_scans_count;
	lck_mtx_unlock(&sta_lock);
	return yield || !HakiosAWDLRequested();
}

bool
lx_os_scan_cancelled(void)
{
	return __atomic_load_n(&scan_aborted, __ATOMIC_ACQUIRE);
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
	} else if (asked_awdl || sta_calls || cancelled_scans || cancelled_joins || pending_loss || asked_power ||
	    asked_join || asked_leave || asked_scans_count) {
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
SYSCTL_PROC(_kern_annibale, OID_AUTO, wifi_awdl_listen, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_KERN | CTLFLAG_LOCKED,
    NULL, 0, awdl_listen_sysctl, "I", "Listen once for AWDL sync frames on a social frequency (MHz)");

static void
heard_one(const struct hakios_sta_bss *bss, __unused void *context)
{
	lck_mtx_lock(&sta_lock);
	if (scan_current && heard_count < HEARD_MOST) {
		heard[heard_count++] = *bss;
	}
	lck_mtx_unlock(&sta_lock);
}

static void
sta_cancel_join_locked(bool notify_user)
{
	if (notify_user && asked_join && asked_join_user) {
		cancelled_joins++;
	}
	join_current = false;
	asked_join = false;
	asked_join_user = false;
	bzero(&asked_join_what, sizeof(asked_join_what));
}

static bool
sta_wait_for_join_retry(const struct hakios_sta_ops *ops)
{
	uint64_t deadline;
	clock_interval_to_deadline(350, NSEC_PER_MSEC, &deadline);
	lck_mtx_lock(&sta_lock);
	bool retry = false;
	while (sta_ops == ops && join_current && !asked_leave && !asked_power) {
		if (mach_absolute_time() >= deadline) {
			retry = true;
			break;
		}
		(void)lck_mtx_sleep_deadline(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_ops, THREAD_UNINT, deadline);
	}
	lck_mtx_unlock(&sta_lock);
	return retry;
}

/* The link has come or gone: said to who listens, and from now on it is measured, or no longer. (On the station's thread.) */
#define MEASURE_FIRST_MS        1000
#define MEASURE_MS              5000            /* as often as Apple's driver does unless told otherwise */
static uint64_t next_measure;                   /* 0: there is no link */

static void
link_event(int status)
{
	if (status == 1) {
		clock_interval_to_deadline(MEASURE_FIRST_MS, NSEC_PER_MSEC, &next_measure);
	} else {
		next_measure = 0;
	}
	hakios_apple80211_event(HAKIOS_STA_LINK, status);
}

static void
sta_runs(__unused void *parameter, __unused wait_result_t result)
{
	static struct hakios_sta_scan scan;
	static struct hakios_sta_join join;
	uint64_t next_dwell = 0;
	unsigned social = 2437;

	for (;;) {
		const struct hakios_sta_ops *ops;
		bool power = false, power_on = false, leave = false, do_join = false, do_scan = false;
		unsigned drop_scans = 0, drop_joins = 0;
		int loss = 0;
		unsigned awdl = 0;
		bool scheduled = false, measure = false;
		void *nan = NULL;
		unsigned nan_length = 0;
		int error = 0;

		lck_mtx_lock(&sta_lock);
		while (sta_ops == NULL || !(cancelled_scans || cancelled_joins || pending_loss || asked_power || asked_leave ||
		    asked_join || asked_scans_count || asked_awdl || asked_nan_count)) {
			uint64_t dwell = next_dwell && sta_on && sta_ops && sta_ops->awdl_listen ? next_dwell : UINT64_MAX;
			uint64_t measuring = next_measure && sta_on && sta_ops && sta_ops->measure ? next_measure : UINT64_MAX;

			if (MIN(dwell, measuring) != UINT64_MAX) {
				uint64_t now = mach_absolute_time();

				if (now >= measuring) {
					measure = true;
					break;
				}
				if (now >= dwell) {
					asked_awdl = social;
					scheduled = true;
					break;
				}
				lck_mtx_sleep_deadline(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_ops,
				    THREAD_UNINT, MIN(dwell, measuring));
			} else {
				lck_mtx_sleep(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_ops, THREAD_UNINT);
			}
		}
		ops = sta_ops;
		/* one thing at a time, in the order that makes sense when several wait */
		if (cancelled_scans || cancelled_joins || pending_loss || asked_power || asked_leave || asked_join) {
			asked_awdl = 0;
			next_dwell = 0;
		}
		if (cancelled_scans || cancelled_joins) {
			drop_scans = cancelled_scans;
			cancelled_scans = 0;
			drop_joins = cancelled_joins;
			cancelled_joins = 0;
			if (drop_scans != 0 && !sta_on) {
				heard_count = 0;
			}
		} else if (pending_loss) {
			loss = pending_loss;
			pending_loss = 0;
		} else if (asked_power) {
			power = true;
			power_on = asked_power_on;
			asked_power = false;
		} else if (asked_leave) {
			leave = true;
			asked_leave = false;
		} else if (asked_join) {
			do_join = true;
			join_current = true;
			join = asked_join_what;
			bzero(&asked_join_what, sizeof(asked_join_what));
			asked_join = false;
			asked_join_user = false;
		} else if (asked_nan_count) {
			nan = asked_nan[asked_nan_head].message;
			nan_length = asked_nan[asked_nan_head].length;
			asked_nan_head = (asked_nan_head + 1) % ASKED_NAN_MOST;
			asked_nan_count--;
			measure = false;
		} else if (asked_scans_count) {
			do_scan = true;
			scan_current = true;
			__atomic_store_n(&scan_aborted, false, __ATOMIC_RELEASE);
			scan = asked_scans[asked_scans_head];
			asked_scans_head = (asked_scans_head + 1) % ASKED_SCANS_MOST;
			asked_scans_count--;
		} else {
			awdl = asked_awdl;
			asked_awdl = 0;
		}
		sta_calls = true;
		lck_mtx_unlock(&sta_lock);

		if (drop_scans != 0 || drop_joins != 0) {
			/* IO80211 clears scan_in_progress / pending assoc only on completion events. */
			for (unsigned i = 0; i < drop_scans; i++) {
				hakios_apple80211_event(HAKIOS_STA_SCAN_DONE, ECANCELED);
			}
			for (unsigned i = 0; i < drop_joins; i++) {
				hakios_apple80211_event(HAKIOS_STA_JOIN_DONE, ECANCELED);
			}
		} else if (loss) {
			if (ops->finish_loss == NULL || ops->finish_loss()) {
				link_event(loss);
			}
		} else if (power) {
			struct hakios_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);
			bool was_joined = false, failed_join = false;

			if (state != NULL) {
				ops->state(state);
				was_joined = state->phase == HAKIOS_STA_JOINED;
				kfree_data(state, sizeof(*state));
			}
			if (!power_on && was_joined) {          /* PROBE A7: the link goes before the radio */
				link_event(0);
			}
			if (!power_on) {
				hakios_net_awdl_power(false);
			}
			error = ops->power(power_on);
			if (power_on && error == 0) {
				hakios_net_awdl_power(true);
			}
			lck_mtx_lock(&sta_lock);
			/* A newer power request owns the next notification */
			bool current = sta_ops == ops && !asked_power;
			if (error != 0 && current) {
				sta_on = !power_on;
				if (!sta_on) {
					failed_join = asked_join;
					sta_cancel_join_locked(false);
					cancelled_scans += asked_scans_count;
					asked_scans_count = 0;
					heard_count = 0;
				}
			}
			lck_mtx_unlock(&sta_lock);
			if (current) {
				hakios_apple80211_event(HAKIOS_STA_POWER, error == 0 ? power_on : !power_on);
			}
			if (failed_join) {
				hakios_apple80211_event(HAKIOS_STA_JOIN_DONE, error);
			}
			if (current && error == 0 && power_on && was_joined) {
				link_event(1);
			}
		} else if (leave) {
			ops->leave();
			link_event(0);
		} else if (do_join) {
			static const uint8_t none[6];

			if (ops->readdress && !memcmp(join.own, none, 6)) {
				error = ops->readdress(ops->address);
			} else if (ops->readdress) {
				error = ops->readdress(join.own);
			}
			if (error) {
				printf("wifi: the address for this network was not taken: %d\n", error);
			}
			error = ops->join(&join);
			/* Terminal auth, unsupported-security, and invalid-argument errors will not clear on retry. */
			for (unsigned r = 0; r < 2 && error != 0 && error != EAUTH && error != ENOTSUP && error != EINVAL &&
			    sta_wait_for_join_retry(ops); r++) {
				error = ops->join(&join);
			}
			lck_mtx_lock(&sta_lock);
			bool undo_join = false;
			if (!join_current) {
				/* OFF followed by ON can coalesce before power(false) runs.
				 * The next power(true) must not publish this cancelled link. */
				undo_join = error == 0 && sta_ops == ops && asked_power && asked_power_on && !asked_leave;
				error = ECANCELED;
			}
			join_current = false;
			lck_mtx_unlock(&sta_lock);
			if (undo_join) {
				ops->leave();
			}
			hakios_apple80211_event(HAKIOS_STA_JOIN_DONE, error);
			if (error == 0) {
				link_event(1);
			}
			bzero(&join, sizeof(join));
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
			if (scan_current) {
				lck_mtx_unlock(&sta_lock);
				ops->heard(heard_one, NULL);
				lck_mtx_lock(&sta_lock);
			}
			if (!scan_current) {
				error = ECANCELED;
			}
			scan_current = false;
			lck_mtx_unlock(&sta_lock);
			hakios_apple80211_event(HAKIOS_STA_SCAN_DONE, error);
		} else if (nan) {
			error = ops->nan ? ops->nan(nan, nan_length) : EOPNOTSUPP;
			hakios_nan_sent(nan, nan_length, error);
			kfree_data(nan, nan_length);
		} else if (measure) {
			struct hakios_sta_link link = { 0 };

			if (ops->measure(&link) == 0) {
				hakios_apple80211_measured(&link);
			}
			if (next_measure) {
				clock_interval_to_deadline(MEASURE_MS, NSEC_PER_MSEC, &next_measure);
			}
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

int
hakios_sta_ask_nan(const void *message, unsigned length)
{
	void *copy = kalloc_data(length, Z_WAITOK);
	int error = 0;

	if (copy == NULL) {
		return ENOMEM;
	}
	memcpy(copy, message, length);
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL || !sta_on) {
		error = ENETDOWN;
	} else if (asked_nan_count == ASKED_NAN_MOST) {
		error = ENOBUFS;
	} else {
		unsigned slot = (asked_nan_head + asked_nan_count++) % ASKED_NAN_MOST;

		asked_nan[slot].message = copy;
		asked_nan[slot].length = length;
		thread_wakeup((event_t)&sta_ops);
	}
	lck_mtx_unlock(&sta_lock);
	if (error) {
		kfree_data(copy, length);
	}
	return error;
}

/* ---- the station side ---------------------------------------------------------------------------------- */

void
hakios_sta_attach(const struct hakios_sta_ops *ops)
{
	thread_t thread;

	if (zeta_bench_wrap) {
		ops = zeta_bench_wrap(ops);
	}

	if (ops == NULL) {
		hakios_net_awdl_power(false);
		lck_mtx_lock(&sta_lock);
		sta_ops = NULL;
		pending_loss = 0;
		asked_awdl = 0;
		sta_cancel_join_locked(false);
		asked_power = asked_leave = false;
		asked_scans_count = 0;
		cancelled_scans = 0;
		cancelled_joins = 0;
		scan_current = false;
		__atomic_store_n(&scan_aborted, true, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&sta_ops);
		while (sta_calls || sta_reads != 0) {
			lck_mtx_sleep(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_calls, THREAD_UNINT);
		}
		heard_count = 0;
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
	lck_mtx_lock(&sta_lock);
	sta_ops = ops;
	sta_on = true;
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	hakios_net_awdl_power(true);
	hakios_apple80211_event(HAKIOS_STA_POWER, 1);
}

void
hakios_sta_lost(int error)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops != NULL) {
		pending_loss = error != 0 ? error : ECONNRESET;
		thread_wakeup((event_t)&sta_ops);
	}
	lck_mtx_unlock(&sta_lock);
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
	busy = sta_ops != NULL && (sta_calls || cancelled_scans || cancelled_joins || pending_loss || asked_power ||
	    asked_leave || asked_join || asked_scans_count || asked_awdl);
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
		sta_cancel_join_locked(true);
		asked_leave = false;
		scan_current = false;
		__atomic_store_n(&scan_aborted, true, __ATOMIC_RELEASE);
		/* Keep a SCAN_DONE completion for every accepted scan so IO80211 does not wedge scan_in_progress. */
		cancelled_scans += asked_scans_count;
		asked_scans_count = 0;
		heard_count = 0;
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
hakios_sta_ask_join(const struct hakios_sta_join *what)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL || !sta_on) {
		lck_mtx_unlock(&sta_lock);
		return sta_ops == NULL ? ENXIO : ENETDOWN;
	}
	if (asked_join && asked_join_user) {
		cancelled_joins++;
	}
	join_current = false;
	asked_join_what = *what;
	/* sta_runs gives the join priority; wifid still expects each accepted scan to complete. */
	asked_join = true;
	asked_join_user = true;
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
	sta_cancel_join_locked(true);
	lck_mtx_unlock(&sta_lock);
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

static int
powersave_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int on = hakios_sta_is_powersave(), changed = 0;
	int error = sysctl_io_number(req, on, sizeof(on), &on, &changed);

	return error == 0 && changed ? hakios_sta_ask_powersave(on != 0) : error;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, wifi_powersave, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, powersave_sysctl, "I", "The Wi-Fi station sleeps between the access point's beacons");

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
hakios_sta_clear_heard(void)
{
	lck_mtx_lock(&sta_lock);
	heard_count = 0;
	lck_mtx_unlock(&sta_lock);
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

/* (asked anew each time: they change with the country) */
unsigned
hakios_sta_channels(struct hakios_sta_channel *out, unsigned most)
{
	const struct hakios_sta_ops *ops;
	unsigned count = 0;

	lck_mtx_lock(&sta_lock);
	if ((ops = sta_ops) != NULL) {
		sta_reads++;
	}
	lck_mtx_unlock(&sta_lock);
	if (ops != NULL) {
		count = ops->channels(out, most);
		lck_mtx_lock(&sta_lock);
		sta_reads--;
		lck_mtx_unlock(&sta_lock);
		thread_wakeup((event_t)&sta_calls);
	}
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

bool
hakios_sta_pmk(const uint8_t *password, unsigned length, const uint8_t *name, unsigned name_length, uint8_t *key)
{
	const struct hakios_sta_ops *ops = sta_ops;

	if (ops == NULL || ops->pmk == NULL) {
		return false;
	}
	ops->pmk(password, length, name, name_length, key);
	return true;
}

/* The country the radio is in: two letters and a 0; false if it does not know. */
bool
hakios_sta_country(char *country)
{
	const struct hakios_sta_ops *ops;

	country[0] = '\0';
	lck_mtx_lock(&sta_lock);
	if ((ops = sta_ops) != NULL) {
		sta_reads++;
	}
	lck_mtx_unlock(&sta_lock);
	if (ops != NULL) {
		if (ops->country != NULL) {
			ops->country(country);
		}
		lck_mtx_lock(&sta_lock);
		sta_reads--;
		lck_mtx_unlock(&sta_lock);
		thread_wakeup((event_t)&sta_calls);
	}
	return country[0] != '\0';
}
