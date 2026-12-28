/*
 * en0: a network interface that is Ethernet as far as the rest of the kernel and iOS can tell.
 *
 * iOS expects its interfaces from IONetworkingFamily, which this kernel does not have; the BSD
 * half of the kernel does not need it. The interface is made with the kernel's own interface
 * KPI, the way bsd/net/if_fake.c makes its "feth": family Ethernet, the stock Ethernet framing
 * and demultiplexing, one function that is given a frame to send and one call to hand a frame
 * that has arrived to the stack. What iOS's user space makes of an interface that has no
 * IOKit object behind it is another matter: see userland/src/net_test.m.
 *
 * What carries the frames is a link driver's business; sys/hakios.net.h is all that the two
 * know of each other. The links here are QEMU's virtio network device (hakios_virtio_net.c) and
 * a wireless one with no radio behind it (net_wireless=1, at the end of this file); the phone's
 * own radio will be a third.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_private.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <netinet/in.h>
#include <pexpert/pexpert.h>
#include <sys/kern_event.h>
#include <sys/kernel.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/hakios.input.h>
#include <sys/hakios.lx.h>
#include <sys/hakios.net.h>
#include <sys/sockio.h>
#include <sys/systm.h>

extern void thread_set_thread_name(thread_t thread, const char *name);
extern int hakios_log(const char *format, ...) __printflike(1, 2);
#undef printf
#define printf hakios_log
#include "hakios_awdl_services.h"

extern void HakiosWLANStart(const char *interface, const uint8_t *address);  /* iokit/Kernel/HakiosWLAN.cpp */

extern bool zeta_bench_transmit(mbuf_t packet, size_t length) __attribute__((weak_import));   /* zeta_wifi_bench.c, tests only */

static LCK_GRP_DECLARE(net_lck_grp, "hakios-net");
static LCK_MTX_DECLARE(net_tx_lock, &net_lck_grp);
static const struct hakios_net_link *net_link;
static bool net_link_up;
static ifnet_t net_ifp;
static ifnet_t awdl_ifp;
static uint8_t awdl_address[ETHER_ADDR_LEN];

static mbuf_tag_id_t awdl_tag;
static uint64_t awdl_link_since;
static bool awdl_up;            /* the radio is on: AWDL needs no network joined */

/* Apple80211 request 120 describes one atomic update of local service TLVs.
 * Peer-specific queries and fragmented responses require separate handling. */
struct awdl_service_request {
	uint32_t version;
	uint8_t peer[6], remove, offset;
	uint32_t token;
	uint16_t length, fragmented;
};

struct awdl_services {
	unsigned length;
	uint8_t bytes[2048];
	uint16_t sui;
	unsigned wire_length;
	uint8_t wire[2048];
};
static struct awdl_services services;

/* A radio observation and wifip2pd's POST_PRESENCE_DONE are both required.
 * ND6ALT entries have no NUD timer, so withdraw them even if ROC stops. */
enum { AWDL_NODES = 16 };
static struct awdl_node {
	uint8_t mac[ETHER_ADDR_LEN];
	int rssi;
	uint64_t expires;
	bool confirmed, announced;
} nodes[AWDL_NODES];
static thread_call_t node_call;

static void
awdl_notify_nodes(__unused thread_call_param_t arg, __unused thread_call_param_t ignored)
{
	lck_mtx_lock(&net_tx_lock);
	for (unsigned i = 0; i < AWDL_NODES; i++) {
		struct awdl_node *node = &nodes[i];
		if (node->expires <= mach_absolute_time()) {
			node->confirmed = false;
		}
		if (node->announced != node->confirmed) {
			struct sockaddr_dl sdl = {
				.sdl_len = sizeof(sdl), .sdl_family = AF_LINK, .sdl_type = IFT_ETHER,
				.sdl_index = (uint16_t)ifnet_index(awdl_ifp), .sdl_alen = ETHER_ADDR_LEN,
			};
			memcpy(LLADDR(&sdl), node->mac, ETHER_ADDR_LEN);
			bool present = node->confirmed;
			int rssi = node->rssi;
			node->announced = present;
			/* ND6 may release queued packets back into the interface. */
			lck_mtx_unlock(&net_tx_lock);
			uint8_t info[48] = {};
			int error = present ? ifnet_notice_node_presence(awdl_ifp, (struct sockaddr *)&sdl,
			    rssi, IFNET_LQM_THRESH_UNKNOWN, IFNET_NPM_THRESH_UNKNOWN, info) :
			    ifnet_notice_node_absence(awdl_ifp, (struct sockaddr *)&sdl);
			printf("net: awdl0 node %s: %d\n", present ? "presence" : "absence", error);
			lck_mtx_lock(&net_tx_lock);
			if (error && present) {
				node->announced = node->confirmed = false;
			}
		}
	}
	/* A notification may have changed an earlier slot while unlocked. */
	uint64_t deadline = UINT64_MAX;
	for (unsigned i = 0; i < AWDL_NODES; i++) {
		if (nodes[i].announced != nodes[i].confirmed) {
			deadline = 0;
			break;
		}
		if (nodes[i].announced && nodes[i].expires < deadline) {
			deadline = nodes[i].expires;
		}
	}
	if (!deadline) {
		thread_call_enter(node_call);
	} else if (deadline != UINT64_MAX) {
		thread_call_enter_delayed(node_call, deadline);
	}
	lck_mtx_unlock(&net_tx_lock);
}

void
lx_os_awdl_seen(const unsigned char *mac, int rssi, unsigned long long until_ns)
{
	uint64_t expires;
	nanoseconds_to_absolutetime(until_ns, &expires);
	lck_mtx_lock(&net_tx_lock);
	struct awdl_node *slot = NULL;
	for (unsigned i = 0; i < AWDL_NODES; i++) {
		struct awdl_node *node = &nodes[i];
		if (!memcmp(node->mac, mac, ETHER_ADDR_LEN)) {
			slot = node;
			break;
		}
		if (!node->announced && !node->confirmed && (!slot || node->expires < slot->expires)) {
			slot = node;
		}
	}
	if (slot && awdl_up && services.length) {
		memcpy(slot->mac, mac, ETHER_ADDR_LEN);
		slot->rssi = rssi;
		slot->expires = expires;
	}
	lck_mtx_unlock(&net_tx_lock);
}

errno_t
hakios_awdl_presence(user_addr_t data, unsigned length)
{
	struct { uint32_t version; uint8_t mac[6], reserved[2]; } request;
	if (length != sizeof(request)) {
		return EINVAL;
	}
	int error = copyin(data, &request, sizeof(request));
	if (error) {
		return error;
	}
	if (request.version != 1 || (request.mac[0] & 1) || !memcmp(request.mac, awdl_address, 6)) {
		return EINVAL;
	}
	error = ENOENT;
	lck_mtx_lock(&net_tx_lock);
	for (unsigned i = 0; i < AWDL_NODES; i++) {
		if (nodes[i].expires > mach_absolute_time() && !memcmp(nodes[i].mac, request.mac, 6)) {
			nodes[i].confirmed = true;
			thread_call_enter(node_call);
			error = 0;
			break;
		}
	}
	lck_mtx_unlock(&net_tx_lock);
	return error;
}

static void
awdl_clear_nodes(void)
{
	for (unsigned i = 0; i < AWDL_NODES; i++) {
		nodes[i].expires = 0;
		nodes[i].confirmed = false;
	}
	thread_call_enter(node_call);
}

bool
HakiosAWDLRequested(void)
{
	lck_mtx_lock(&net_tx_lock);
	bool active = awdl_up && services.length;
	lck_mtx_unlock(&net_tx_lock);
	return active;
}

static unsigned
service_size(const uint8_t *data)
{
	return 3u + awdl_u16(data + 1);
}

static int
update_services(struct awdl_services *next, const uint8_t *data, unsigned length, bool remove)
{
	if (!length && remove) {
		next->length = 0;
	}
	while (length) {
		if (length < 3 || service_size(data) > length) {
			return EINVAL;
		}
		if (*data != 1 && *data != 2 && *data != 6) {
			return EOPNOTSUPP;
		}
		unsigned size = service_size(data), pos = 0;
		while (pos < next->length) {
			unsigned stored = service_size(next->bytes + pos);
			if (stored == size && !memcmp(next->bytes + pos, data, size)) {
				break;
			}
			pos += stored;
		}
		if (remove && pos < next->length) {
			next->length -= size;
			memmove(next->bytes + pos, next->bytes + pos + size, next->length - pos);
		} else if (!remove && pos == next->length) {
			if (size > sizeof(next->bytes) - pos) {
				return ENOSPC;
			}
			memcpy(next->bytes + pos, data, size);
			next->length += size;
		}
		length -= size;
		data += size;
	}
	return 0;
}

errno_t
hakios_awdl_services(user_addr_t data, unsigned length)
{
	struct awdl_service_request header;
	if (length < sizeof(header)) {
		return EINVAL;
	}
	int error = copyin(data, &header, sizeof(header));
	if (error) {
		return error;
	}
	if (header.length > length - sizeof(header) || header.length > sizeof(services.bytes)) {
		return EINVAL;
	}
	static const uint8_t local[6] = {};
	if (memcmp(header.peer, local, sizeof(local)) || header.fragmented) {
		return EOPNOTSUPP;
	}
	size_t size = sizeof(services) + header.length;
	struct awdl_services *next = kalloc_data(size, Z_WAITOK);
	if (!next) {
		return ENOMEM;
	}
	uint8_t *tlvs = (uint8_t *)(next + 1);
	bool purge_queue = false;
	if (header.length) {
		error = copyin(data + sizeof(header), tlvs, header.length);
	}
	if (!error) {
		lck_mtx_lock(&net_tx_lock);
		*next = services;
		error = update_services(next, tlvs, header.length, header.remove != 0);
		if (!error && (next->length != services.length || memcmp(next->bytes, services.bytes, next->length))) {
			/* Keep original records for exact removals. Never publish a partial update. */
			error = awdl_encode_services(next->bytes, next->length, ++next->sui,
			    next->wire, sizeof(next->wire), &next->wire_length);
		}
		if (!error) {
			bool was_active = services.length != 0, now_active;

			services = *next;
			now_active = services.length != 0;
			purge_queue = was_active != now_active;
			if (!was_active && now_active) {
				__atomic_store_n(&awdl_link_since, lx_os_nanoseconds(), __ATOMIC_RELEASE);
			}
			if (!now_active) {
				awdl_clear_nodes();
			}
		}
		lck_mtx_unlock(&net_tx_lock);
	}
	kfree_data(next, size);
	if (purge_queue && awdl_ifp) {
		ifnet_purge(awdl_ifp);
	}
	if (!error && !header.remove && header.length) {
		hakios_sta_awdl_wake();
	} else if (!error && header.remove) {
		lx_os_awdl_sync(0);
	}
	return error;
}

unsigned
lx_os_awdl_services(unsigned char *buffer, unsigned capacity)
{
	lck_mtx_lock(&net_tx_lock);
	unsigned length = services.wire_length;
	if (length <= capacity) {
		memcpy(buffer, services.wire, length);
	}
	lck_mtx_unlock(&net_tx_lock);
	return length <= capacity ? length : 0;
}

void
lx_os_awdl_hostname(char *label, unsigned capacity)
{
	if (!capacity) {
		return;
	}
	/* configd publishes the local DNS label as the first hostname component. */
	lck_mtx_lock(&hostname_lock);
	unsigned n = 0;
	while (n < sizeof(hostname) && hostname[n] && hostname[n] != '.') {
		n++;
	}
	if (n >= capacity || n == sizeof(hostname)) {
		n = 0;
	}
	memcpy(label, hostname, n);
	label[n] = '\0';
	lck_mtx_unlock(&hostname_lock);
}

const unsigned char *
lx_os_awdl_address(void)
{
	return awdl_ifp ? awdl_address : NULL;
}

static errno_t
awdl_enqueue(ifnet_t ifp, mbuf_t packet)
{
	/* FQ-CoDel clears pkt_timestamp on dequeue. Preserve the dwell deadline
	 * separately so a discovery packet cannot survive a long radio pause. */
	void *tag;
	uint64_t now = lx_os_nanoseconds();
	errno_t error = ENETDOWN;
	if (__atomic_load_n(&awdl_up, __ATOMIC_ACQUIRE)) {
		error = mbuf_tag_allocate(packet, awdl_tag, 1, sizeof(uint64_t), MBUF_DONTWAIT, &tag);
		if (!error) {
			memcpy(tag, &now, sizeof(now));
			return ifnet_enqueue(ifp, packet);
		}
	}
	ifnet_stat_increment_out(ifp, 0, 0, 1);
	mbuf_freem(packet);
	return error;
}

/* Leave packets in XNU's scheduler until the radio can actually send them.
 * Only the station thread consumes the queue, never the starter thread. */
static void
awdl_start(__unused ifnet_t ifp)
{
	hakios_sta_awdl_wake();
}

unsigned
lx_os_awdl_dequeue(unsigned char *frame, unsigned capacity)
{
	ifnet_t ifp = awdl_ifp;
	mbuf_t packet = NULL;
	if (!ifp || !__atomic_load_n(&awdl_up, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	/* Bound work on stale frames inside the availability window. */
	for (unsigned i = 0; i < 16 && ifnet_dequeue(ifp, &packet) == 0 && packet; i++) {
		void *tag;
		size_t size, length = mbuf_pkthdr_len(packet);
		uint64_t queued;
		if (length >= ETHER_HDR_LEN && length <= capacity && length <= HAKIOS_NET_FRAME_MAX &&
		    !mbuf_tag_find(packet, awdl_tag, 1, &size, &tag) && size == sizeof(queued)) {
			memcpy(&queued, tag, sizeof(queued));
			/* A concurrent enqueue can finish after the link-down purge. */
			if (__atomic_load_n(&awdl_up, __ATOMIC_ACQUIRE) &&
			    queued >= __atomic_load_n(&awdl_link_since, __ATOMIC_ACQUIRE) &&
			    lx_os_nanoseconds() - queued < 2 * NSEC_PER_SEC &&
			    !mbuf_copydata(packet, 0, length, frame) && frame[12] == 0x86 && frame[13] == 0xdd) {
				bpf_tap_out(ifp, DLT_EN10MB, packet, NULL, 0);
				ifnet_stat_increment_out(ifp, 1, (uint32_t)length, 0);
				mbuf_freem(packet);
				return (unsigned)length;
			}
		}
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		mbuf_freem(packet);
	}
	return 0;
}

/* The length without the queue's lock: it is asked for again before the next dwell. */
bool
lx_os_awdl_pending(void)
{
	return awdl_ifp && !IFCQ_IS_EMPTY(awdl_ifp->if_snd);
}

/* What has gone through: said once a minute while anything moves. */
static struct {
	uint64_t sent, received, sent_bytes, received_bytes, dropped_out, dropped_in;
} net_count;

/*
 * Boot-arg net_trace=N: a line in the log for each of the first N frames, either way.
 * Boot-arg net_names=1: a line for every name asked of a DNS server and for every TCP connection
 * begun from here -- which is how to see what a system that has just been given a network does
 * with it (up to NAMES_MAX lines).
 */
#define NAMES_MAX       3000
static uint32_t net_trace, net_names;

static void
trace_frame(const char *way, const uint8_t *frame, size_t length, size_t whole)
{
	static uint32_t said, names;
	const uint8_t *end = frame + length, *ip = frame + ETHER_HDR_LEN, *l4;
	uint16_t type;
	bool ports;

	if (length < ETHER_HDR_LEN + 28 || (said >= net_trace && (!net_names || names >= NAMES_MAX))) {
		return;
	}
	type = (uint16_t)(frame[12] << 8 | frame[13]);
	l4 = ip + 4 * (ip[0] & 0xf);
	ports = type == ETHERTYPE_IP && (ip[9] == IPPROTO_TCP || ip[9] == IPPROTO_UDP) && l4 + 4 <= end;
	if (net_names && names < NAMES_MAX && ports && way[0] == 'o') {
		if (ip[9] == IPPROTO_UDP && (l4[2] << 8 | l4[3]) == 53 && l4 + 8 + 12 < end) {
			char name[128];
			const uint8_t *label = l4 + 8 + 12;
			size_t n = 0;

			/* the question: lengths and labels, up to a zero */
			while (label < end && *label != 0 && *label < 64 && label + 1 + *label < end && n + *label + 2 < sizeof(name)) {
				memcpy(name + n, label + 1, *label);
				n += *label;
				name[n++] = '.';
				label += 1 + *label;
			}
			name[n ? n - 1 : 0] = 0;
			names++;
			printf("net: asks for the name %s (type %u)\n", name, label + 2 < end ? label[1] << 8 | label[2] : 0);
		} else if (ip[9] == IPPROTO_TCP && l4 + 14 <= end && (l4[13] & 0x12) == 0x02) {
			names++;
			printf("net: connects to %u.%u.%u.%u port %u\n", ip[16], ip[17], ip[18], ip[19], l4[2] << 8 | l4[3]);
		}
	}
	if (said >= net_trace) {
		return;
	}
	said++;
	if (type == ETHERTYPE_IP) {
		printf("net: %s %zu bytes: IPv4 %s %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u%s\n", way, whole, ip[9] == IPPROTO_TCP ? "TCP" :
		    ip[9] == IPPROTO_UDP ? "UDP" : ip[9] == IPPROTO_ICMP ? "ICMP" : "protocol?", ip[12], ip[13], ip[14], ip[15],
		    ports ? l4[0] << 8 | l4[1] : 0, ip[16], ip[17], ip[18], ip[19], ports ? l4[2] << 8 | l4[3] : 0,
		    ip[9] == IPPROTO_TCP && ports && l4 + 14 <= end ? (l4[13] & 2 ? " SYN" : l4[13] & 1 ? " FIN" : l4[13] & 4 ? " RST" : "") : "");
	} else {
		printf("net: %s %zu bytes: %s (type %#x) to %02x:%02x:%02x:%02x:%02x:%02x\n", way, whole, type == ETHERTYPE_ARP ? "ARP" :
		    type == ETHERTYPE_IPV6 ? "IPv6" : "?", type, frame[0], frame[1], frame[2], frame[3], frame[4], frame[5]);
	}
}

/* ... of a frame on its way out: the start of it is enough */
static void
trace_packet(mbuf_t packet, size_t length)
{
	uint8_t start[192];
	size_t have = length < sizeof(start) ? length : sizeof(start);

	if ((net_trace || net_names) && mbuf_copydata(packet, 0, have, start) == 0) {
		trace_frame("out", start, have, length);
	}
}

/* ---- the interface -------------------------------------------------------------------------------- */

/* The stack has a frame to send (a chain of mbufs that starts with the Ethernet header). */
static errno_t
net_output(ifnet_t ifp, mbuf_t packet)
{
	size_t length = mbuf_pkthdr_len(packet);
	bool sent = false;

	if (length <= HAKIOS_NET_FRAME_MAX && __atomic_load_n(&net_link_up, __ATOMIC_ACQUIRE)) {
		bpf_tap_out(ifp, DLT_EN10MB, packet, NULL, 0);
		trace_packet(packet, length);
		lck_mtx_lock(&net_tx_lock);
		if (net_link_up) {
			sent = (zeta_bench_transmit && zeta_bench_transmit(packet, length)) || net_link->transmit(packet, length);
		}
		lck_mtx_unlock(&net_tx_lock);
	}
	if (sent) {
		net_count.sent++;
		net_count.sent_bytes += length;
		ifnet_stat_increment_out(ifp, 1, (uint32_t)length, 0);
	} else {
		net_count.dropped_out++;
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	mbuf_freem(packet);
	return 0;
}

/* A frame has arrived. */
static bool
net_input(ifnet_t ifp, const uint8_t *frame, size_t length)
{
	struct ifnet_stat_increment_param stats = { .packets_in = 1, .bytes_in = (uint32_t)length };
	unsigned int chunks = 1;
	mbuf_t packet = NULL;
	char *header;

	if (ifp == NULL || length < ETHER_HDR_LEN || length > HAKIOS_NET_FRAME_MAX ||
	    mbuf_allocpacket(MBUF_DONTWAIT, length, &chunks, &packet) != 0) {
		return false;
	}
	if (mbuf_copyback(packet, 0, length, frame, MBUF_DONTWAIT) != 0) {
		mbuf_freem(packet);
		return false;
	}
	/* as every Ethernet driver hands a frame up: the header noted and stepped over */
	header = mbuf_data(packet);
	mbuf_pkthdr_setrcvif(packet, ifp);
	mbuf_pkthdr_setheader(packet, header);
	mbuf_pkthdr_adjustlen(packet, -ETHER_HDR_LEN);
	mbuf_setdata(packet, header + ETHER_HDR_LEN, length - ETHER_HDR_LEN);
	bpf_tap_in(ifp, DLT_EN10MB, packet, header, ETHER_HDR_LEN);
	return ifnet_input(ifp, packet, &stats) == 0;
}

void
lx_os_awdl_input(const unsigned char *frame, unsigned long length)
{
	if (awdl_ifp && (ifnet_flags(awdl_ifp) & IFF_RUNNING) && length >= ETHER_HDR_LEN &&
	    frame[12] == 0x86 && frame[13] == 0xdd &&
	    ((frame[0] & 1) || !memcmp(frame, awdl_address, ETHER_ADDR_LEN))) {
		net_input(awdl_ifp, frame, length);
	}
}

void
hakios_net_input(const uint8_t *frame, size_t length)
{
	trace_frame("in ", frame, length, length);
	if (!net_input(net_ifp, frame, length)) {
		net_count.dropped_in++;
		return;
	}
	net_count.received++;
	net_count.received_bytes += length;
}

static unsigned net_ioctls_said;

static errno_t
net_ioctl(ifnet_t ifp, u_long command, void *data)
{
	/* (a radio says it is one here too: IO80211.framework lists the interfaces whose media is 802.11) */
	const int media[] = { (net_link->wireless ? IFM_IEEE80211 : IFM_ETHER) | IFM_AUTO };
	struct ifreq *request = data;
	struct ifmediareq *media_request = data;
	user_addr_t list;
	errno_t error = 0;

	if (net_link->wireless && net_ioctls_said < 80) {
		char who[32] = "?";

		/* (while iOS's Wi-Fi side is being got to talk to this: who asks the interface what) */
		proc_selfname(who, sizeof(who));
		if (strcmp(who, "configd") != 0) {
			net_ioctls_said++;
			printf("net: %s0 is asked %#lx by %s\n", ifnet_name(ifp), command, who);
		}
	}
	switch (command) {
	case SIOCSIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		break;
	case SIOCSIFFLAGS:
		/* running whenever it is up: the link is there or it is not, nothing is switched on */
		ifnet_set_flags(ifp, (ifnet_flags(ifp) & IFF_UP) ? IFF_RUNNING : 0, IFF_RUNNING);
		break;
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64:
		/* what configd asks to learn whether the cable is in */
		list = command == SIOCGIFMEDIA64 ? ((struct ifmediareq64 *)media_request)->ifmu_ulist :
		    CAST_USER_ADDR_T(((struct ifmediareq32 *)media_request)->ifmu_ulist);
		media_request->ifm_active = media_request->ifm_current = media[0];
		media_request->ifm_mask = 0;
		media_request->ifm_status = IFM_AVALID | (net_link_up ? IFM_ACTIVE : 0);
		if (list != USER_ADDR_NULL && media_request->ifm_count > 0) {
			error = copyout(media, list, sizeof(media));
		}
		media_request->ifm_count = 1;
		break;
	case SIOCGIFDEVMTU:
		request->ifr_devmtu.ifdm_current = ifnet_mtu(ifp);
		request->ifr_devmtu.ifdm_max = ETHERMTU;
		request->ifr_devmtu.ifdm_min = IF_MINMTU;
		break;
	case SIOCSIFMTU:
		error = request->ifr_mtu > ETHERMTU || request->ifr_mtu < IF_MINMTU ? EINVAL : ifnet_set_mtu(ifp, request->ifr_mtu);
		break;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		break;                          /* the link hands us everything anyway */
	default:
		/* what iOS's Wi-Fi side asks of a radio's interface: bsd/dev/hakios_apple80211.c */
		error = !net_link->wireless ? EOPNOTSUPP : hakios_nan_is(ifp) ? hakios_nan_ioctl(command, data) :
		    hakios_apple80211_ioctl(command, data, ifp != net_ifp);
		break;
	}
	return error;
}

/* Tell whoever listens for kernel events (configd does) that the link is up, or down. */
static void
net_link_event(ifnet_t ifp, uint32_t code)
{
	_Alignas(struct kern_event_msg) char message[sizeof(struct kern_event_msg) + sizeof(struct net_event_data)] = { 0 };
	struct kern_event_msg *header = (struct kern_event_msg *)message;
	struct net_event_data *about = (struct net_event_data *)(header + 1);

	header->total_size = sizeof(message);
	header->vendor_code = KEV_VENDOR_APPLE;
	header->kev_class = KEV_NETWORK_CLASS;
	header->kev_subclass = KEV_DL_SUBCLASS;
	header->event_code = code;
	about->if_family = ifnet_family(ifp);
	about->if_unit = ifnet_unit(ifp);
	strlcpy(about->if_name, ifnet_name(ifp), IFNAMSIZ);
	ifnet_event(ifp, header);
}

void
hakios_net_address(const uint8_t *address)
{
	if (net_ifp != NULL) {
		ifnet_set_lladdr(net_ifp, address, ETHER_ADDR_LEN);
	}
}

void
hakios_net_link_state(bool up)
{
	bool changed;

	lck_mtx_lock(&net_tx_lock);
	if (net_ifp == NULL) {
		lck_mtx_unlock(&net_tx_lock);
		return;
	}
	changed = (up != net_link_up);
	__atomic_store_n(&net_link_up, up, __ATOMIC_RELEASE);
	lck_mtx_unlock(&net_tx_lock);
	if (!changed) {
		return;
	}
	printf("net: the link (%s) is %s\n", net_link->name, up ? "up" : "down");
	net_link_event(net_ifp, up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF);
}

/*
 * awdl0's link: there while the radio is on. Its frames go between devices, not through an access point, so it does not wait for
 * en0 to have joined a network (sharing with AirDrop works on an iPhone that is on none).
 */
void
hakios_net_awdl_power(bool on)
{
	bool changed;

	if (awdl_ifp == NULL) {
		return;
	}
	lck_mtx_lock(&net_tx_lock);
	changed = on != awdl_up;
	if (changed && on) {
		__atomic_store_n(&awdl_link_since, lx_os_nanoseconds(), __ATOMIC_RELEASE);
	}
	__atomic_store_n(&awdl_up, on, __ATOMIC_RELEASE);
	if (!on) {
		awdl_clear_nodes();
	}
	lck_mtx_unlock(&net_tx_lock);
	if (!changed) {
		return;
	}
	printf("net: awdl0 is %s\n", on ? "up" : "down");
	if (!on) {
		ifnet_purge(awdl_ifp);
		lx_os_awdl_sync(0);
	}
	net_link_event(awdl_ifp, on ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF);
	if (on) {
		hakios_sta_awdl_wake();
	}
}

/* The interface's own thread: for a link that wants to be asked, and for the minute's line in the log. */
static void
net_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t said = 0, total;
	unsigned quiet = 0;

	for (unsigned tick = 1;; tick++) {
		if (net_link == NULL || net_link->poll == NULL) {
			assert_wait_timeout((event_t)&net_count, THREAD_UNINT, 60000, NSEC_PER_MSEC);
			thread_block(THREAD_CONTINUE_NULL);
			total = net_count.sent + net_count.received + net_count.dropped_out + net_count.dropped_in;
			if (total != said) {
				said = total;
				printf("net: so far %llu frames sent (%llu bytes), %llu received (%llu bytes); dropped: %llu out, %llu in\n",
				    net_count.sent, net_count.sent_bytes, net_count.received, net_count.received_bytes,
				    net_count.dropped_out, net_count.dropped_in);
			}
			continue;
		}
		quiet = net_link->poll() ? 0 : quiet + 1;
		/* about once a minute, if anything has moved since */
		total = net_count.sent + net_count.received + net_count.dropped_out + net_count.dropped_in;
		if (tick % 8192 == 0 && total != said) {
			said = total;
			printf("net: so far %llu frames sent (%llu bytes), %llu received (%llu bytes); dropped: %llu out, %llu in\n",
			    net_count.sent, net_count.sent_bytes, net_count.received, net_count.received_bytes,
			    net_count.dropped_out, net_count.dropped_in);
		}
		delay_for_interval(quiet < 100 ? 2 : 10, NSEC_PER_MSEC);
	}
}

static void
awdl_attach(struct ifnet_init_eparams *init)
{
	ifnet_t ifp = NULL;
	const uint32_t flags = IFEF_AWDL_MASK | IFEF_NOACKPRI;
	init->name = "awdl";
	init->uniqueid = "hakios-awdl0";
	init->uniqueid_len = sizeof("hakios-awdl0") - 1;
	init->flags &= ~IFNET_INIT_LEGACY;
	init->output = NULL;
	init->pre_enqueue = awdl_enqueue;
	init->start = awdl_start;
	init->output_sched_model = IFNET_SCHED_MODEL_NORMAL;
	errno_t error = mbuf_tag_id_find("hakios.awdl", &awdl_tag);
	if (!error) {
		error = ifnet_allocate_extended(init, &ifp);
	}
	if (error) {
		printf("net: awdl0 allocation failed: %d\n", error);
		return;
	}
	lx_os_random(awdl_address, sizeof(awdl_address));
	awdl_address[0] = (awdl_address[0] & 0xfc) | 2;
	ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
	ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
	ifnet_set_mtu(ifp, ETHERMTU);
	ifnet_set_flags(ifp, IFF_BROADCAST | IFF_MULTICAST | IFF_SIMPLEX, 0xffff);
	error = ifnet_set_eflags(ifp, flags, flags);
	if (!error) {
		error = ifnet_attach(ifp, NULL);
	}
	if (error) {
		printf("net: awdl0 attachment failed: %d\n", error);
		ifnet_release(ifp);
		return;
	}
	error = ifnet_set_lladdr(ifp, awdl_address, sizeof(awdl_address));
	if (error) {
		printf("net: awdl0 address failed: %d\n", error);
		ifnet_detach(ifp);
		ifnet_release(ifp);
		return;
	}
	node_call = thread_call_allocate_with_options(awdl_notify_nodes, NULL,
	    THREAD_CALL_PRIORITY_LOW, THREAD_CALL_OPTIONS_ONCE);
	if (!node_call) {
		ifnet_detach(ifp);
		ifnet_release(ifp);
		return;
	}
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	awdl_ifp = ifp;
	HakiosWLANStart("awdl0", awdl_address);
	printf("net: awdl0 attached, parent en0\n");
}

bool
hakios_net_attach(const struct hakios_net_link *link)
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		/*
		 * The simple model: every frame straight to net_output(). And no Skywalk "nexus" made for
		 * the interface by itself: sockets are all that is asked of it so far.
		 */
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = "hakios-en0",
		.uniqueid_len = 11,
		.name = "en",
		.unit = 0,
		.family = IFNET_FAMILY_ETHERNET,
		.subfamily = link->wireless ? IFNET_SUBFAMILY_WIFI : IFNET_SUBFAMILY_ANY,
		.type = IFT_ETHER,
		.output = net_output,
		.demux = ether_demux,
		.add_proto = ether_add_proto,
		.del_proto = ether_del_proto,
		.check_multi = ether_check_multi,
		.framer_extended = ether_frameout_extended,
		.ioctl = net_ioctl,
		.broadcast_addr = etherbroadcastaddr,
		.broadcast_len = ETHER_ADDR_LEN,
	};
	const uint8_t *address = link->address;
	ifnet_t ifp = NULL;
	thread_t thread;
	errno_t error;

	if (net_link != NULL) {
		printf("net: en0 is on %s already; %s is not attached\n", net_link->name, link->name);
		return false;
	}
	net_link = link;
	net_link_up = link->up;
	error = ifnet_allocate_extended(&init, &ifp);
	if (error != 0) {
		printf("net: the interface cannot be made: error %d\n", error);
		net_link = NULL;
		return false;
	}
	ifnet_set_capabilities_enabled(ifp, 0, -1);
	ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
	ifnet_set_baudrate(ifp, link->wireless ? 1000ULL * 1000 * 1000 : 100ULL * 1000 * 1000);
	ifnet_set_mtu(ifp, ETHERMTU);
	ifnet_set_flags(ifp, IFF_BROADCAST | IFF_MULTICAST | IFF_SIMPLEX, 0xffff);
	ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
	ifnet_set_offload(ifp, 0);
	error = ifnet_attach(ifp, NULL);
	if (error != 0) {
		printf("net: the interface cannot be attached: error %d\n", error);
		ifnet_release(ifp);
		net_link = NULL;
		return false;
	}
	ifnet_set_lladdr(ifp, address, ETHER_ADDR_LEN);
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	net_ifp = ifp;
	if (net_link_up) {
		net_link_event(ifp, KEV_DL_LINK_ON);
	}
	if (link->wireless) {
		/* (a radio's address is the phone's own: not for the log; and iOS's Wi-Fi side finds the interface by a service) */
		printf("net: en0 attached on %s (a radio), link %s\n", link->name, net_link_up ? "up" : "down");
		HakiosWLANStart("en0", address);
		if (link->transmit) {
			/* (AirDrop's link is part of the phone, not something to switch on) */
			hakios_nan_net_init(&init);
			awdl_attach(&init);
		}
	} else {
		printf("net: en0 attached on %s, address %02x:%02x:%02x:%02x:%02x:%02x, link %s\n", link->name, address[0],
		    address[1], address[2], address[3], address[4], address[5], net_link_up ? "up" : "down");
	}
	if (kernel_thread_start(net_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "net-link");
		thread_deallocate(thread);
	}
	return true;
}

/*
 * Boot-arg net_wireless=1: en0 with nothing behind it, told to be Wi-Fi all the same.
 *
 * What it is for is iOS's side of a radio. With such an interface in place, iOS's Wi-Fi stack
 * goes through everything it would do for a real one -- IO80211.framework finds the service
 * HakiosWLANStart() makes for it, falls back to the ioctl path, wifid takes the interface and
 * SystemConfiguration makes a network service for it -- and none of that needs a frame to pass.
 * Frames offered to the interface are dropped and counted like any other drop.
 *
 * Boot-arg net_wireless_up=1 brings the link up. It stays down by default: an interface that is
 * up makes configd start DHCP on it, which goes nowhere without a radio.
 */
static bool
stub_transmit(__unused mbuf_t packet, __unused size_t length)
{
	return false;
}

static struct hakios_net_link stub_link = {
	.name = "no radio (net_wireless=1)",
	.address = { 0x02, 'n', 'e', 't', 'w', 'l' },   /* locally administered, no device's own */
	.wireless = true,
	.up = false,
	.transmit = stub_transmit,
};

static void
hakios_net_stub_init(void)
{
	uint32_t on = 0, up = 0;

	if (!PE_parse_boot_argn("net_wireless", &on, sizeof(on)) || !on) {
		return;
	}
	PE_parse_boot_argn("net_wireless_up", &up, sizeof(up));
	stub_link.up = up != 0;
	hakios_net_attach(&stub_link);
}

void
hakios_net_init(void)
{
	PE_parse_boot_argn("net_trace", &net_trace, sizeof(net_trace));
	PE_parse_boot_argn("net_names", &net_names, sizeof(net_names));
	hakios_net_stub_init();
	hakios_virtio_net_init();
}
