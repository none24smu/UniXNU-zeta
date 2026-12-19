/*
 * GLINK with the audio DSP, and the battery manager on the channel PMIC_RTR_ADSP_APPS.
 * Included by zeta_adsp.c (shared static state: step, smem, glink, etc.).
 */

#define ITEM_GLINK_DESCRIPTOR   478
#define ITEM_GLINK_OUR_QUEUE    479
#define ITEM_GLINK_THEIR_QUEUE  480
#define GLINK_OUR_TAIL          0
#define GLINK_OUR_HEAD          4
#define GLINK_THEIR_TAIL        8
#define GLINK_THEIR_HEAD        12
#define GLINK_RESERVE           16

enum {
	GLINK_VERSION = 0, GLINK_VERSION_ACK = 1, GLINK_OPEN = 2, GLINK_CLOSE = 3, GLINK_OPEN_ACK = 4, GLINK_INTENT = 5,
	GLINK_DONE = 6, GLINK_INTENT_REQUEST = 7, GLINK_INTENT_REQUEST_ACK = 8, GLINK_DATA = 9, GLINK_CLOSE_ACK = 11,
	GLINK_DATA_MORE = 12, GLINK_READ_NOTIFY = 13, GLINK_DONE_REUSE = 14, GLINK_SIGNALS = 15,
};
#define GLINK_VERSION_1         1
#define GLINK_INTENT_REUSE      1u

struct glink_message {
	uint16_t command, param1;
	uint32_t param2;
};
struct glink_packet {
	struct glink_packet *next;
	uint32_t length;
	uint8_t data[];
};

enum { CHANNEL_QRTR, CHANNEL_APR, CHANNEL_PMIC, CHANNELS };

struct glink_channel {
	const char *name;
	uint32_t ours;
	struct {
		uint32_t size, count;
	} intents[3];
	uint32_t theirs;
	bool asked, acknowledged, open;
	bool request_answered, request_granted;
	struct {
		uint32_t id, size;
		bool there, in_use;
	} their_intents[64];
	struct {
		uint32_t size, fill;
		uint8_t *data;
	} our_intents[24];
	uint32_t our_intent_count;
	struct glink_packet *first, *last;
};

static LCK_MTX_DECLARE(glink_lock, &adsp_lock_group);
static struct {
	uint32_t descriptor, ours, ours_size, theirs, theirs_size;
	bool up, broken;
	uint32_t features;
	bool agreed;
	struct glink_channel channel[CHANNELS];
	uint32_t said, heard, trace;
	char others[4][33];
} glink = {
	.channel = {
		[CHANNEL_QRTR] = { .name = "IPCRTR", .ours = 1, .intents = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } } },
		[CHANNEL_APR] = { .name = "apr_audio_svc", .ours = 2, .intents = { { 0x200, 8 }, { 0x1000, 4 }, { 0x2000, 2 } } },
		/* the battery manager's (battmgr below): answers of a few dozen bytes, a name of 128 */
		[CHANNEL_PMIC] = { .name = "PMIC_RTR_ADSP_APPS", .ours = 3, .intents = { { 0x200, 6 }, { 0x1000, 2 }, { 0, 0 } } },
	},
};

static struct glink_channel *
glink_theirs(uint32_t theirs)
{
	for (unsigned c = 0; c < CHANNELS; c++) {
		if (glink.channel[c].theirs != 0 && glink.channel[c].theirs == theirs) {
			return &glink.channel[c];
		}
	}
	return NULL;
}

static bool
glink_find(void)
{
	uint32_t size = 0;

	glink.descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);
	if (glink.descriptor == 0 || size != 32 || (uint64_t)glink.descriptor + size > SMEM_SIZE) {
		return false;
	}
	glink.ours = smem_item(ITEM_GLINK_OUR_QUEUE, &glink.ours_size);
	glink.theirs = smem_item(ITEM_GLINK_THEIR_QUEUE, &glink.theirs_size);
	return glink.ours != 0 && glink.theirs != 0 && glink.ours_size >= 1024 && glink.theirs_size >= 1024 &&
	       !(glink.ours_size & 7) && !(glink.theirs_size & 7) &&
	       (uint64_t)glink.ours + glink.ours_size <= SMEM_SIZE && (uint64_t)glink.theirs + glink.theirs_size <= SMEM_SIZE;
}

static void
glink_reset(void)
{
	uint32_t size = 0, descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);

	if (descriptor == 0 || size != 32 || (uint64_t)descriptor + size > SMEM_SIZE) {
		printf("adsp: %u: GLINK's descriptor (item %u) is not there: nothing to reset\n", step, ITEM_GLINK_DESCRIPTOR);
		return;
	}
	printf("adsp: %u: GLINK's descriptor at %#lx: our queue read to %#x and written to %#x, the DSP's read to %#x and written "
	    "to %#x\n", step, SMEM_PHYS + descriptor, smem_word(descriptor + GLINK_OUR_TAIL), smem_word(descriptor + GLINK_OUR_HEAD),
	    smem_word(descriptor + GLINK_THEIR_TAIL), smem_word(descriptor + GLINK_THEIR_HEAD));
	if (smem_word(descriptor + GLINK_OUR_HEAD) != 0 || smem_word(descriptor + GLINK_THEIR_TAIL) != 0) {
		printf("adsp: %u: about to write our two marks there (+4, +8): 0\n", step);
		smem_poke(descriptor + GLINK_OUR_HEAD, 0);
		smem_poke(descriptor + GLINK_THEIR_TAIL, 0);
		settle();
	}
}

static uint32_t
glink_waiting(void)
{
	uint32_t head = smem_word(glink.descriptor + GLINK_THEIR_HEAD), tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);

	if (head >= glink.theirs_size || tail >= glink.theirs_size) {
		return 0;
	}
	return head >= tail ? head - tail : glink.theirs_size - tail + head;
}

static void
glink_peek(void *to, uint32_t offset, uint32_t count)
{
	uint32_t at = (smem_word(glink.descriptor + GLINK_THEIR_TAIL) + offset) % glink.theirs_size;

	for (uint32_t i = 0; i < count; i++) {
		((uint8_t *)to)[i] = smem[glink.theirs + (at + i) % glink.theirs_size];
	}
}

static void
glink_advance(uint32_t count)
{
	smem_poke(glink.descriptor + GLINK_THEIR_TAIL, (smem_word(glink.descriptor + GLINK_THEIR_TAIL) + count) % glink.theirs_size);
}

static uint32_t
glink_room(void)
{
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), tail = smem_word(glink.descriptor + GLINK_OUR_TAIL), room;

	if (head >= glink.ours_size || tail >= glink.ours_size) {
		return 0;
	}
	room = tail <= head ? glink.ours_size - head + tail : tail - head;
	return room < GLINK_RESERVE ? 0 : room - GLINK_RESERVE;
}

static bool
glink_put(const void *first, uint32_t first_length, const void *second, uint32_t second_length)
{
	volatile uint8_t *queue = (volatile uint8_t *)(uintptr_t)smem + glink.ours;
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), length = first_length + second_length;
	uint32_t padded = (length + 7) & ~7u;

	if (!glink.up || glink_room() < padded) {
		return false;
	}
	for (uint32_t i = 0; i < padded; i++) {
		queue[(head + i) % glink.ours_size] = i < first_length ? ((const uint8_t *)first)[i] :
		    i < length ? ((const uint8_t *)second)[i - first_length] : 0;
	}
	settle();
	smem_poke(glink.descriptor + GLINK_OUR_HEAD, (head + padded) % glink.ours_size);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_GLINK);
	glink.said++;
	return true;
}

static const char *
glink_name(unsigned command)
{
	static const char *const names[] = {
		"version", "version-ack", "open", "close", "open-ack", "intent", "done", "intent-request", "intent-request-ack",
		"data", "10", "close-ack", "data-more", "read-notify", "done-reuse", "signals"
	};

	return command < sizeof(names) / sizeof(names[0]) ? names[command] : "?";
}

static void
glink_say(unsigned command, uint32_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { .command = (uint16_t)command, .param1 = (uint16_t)param1, .param2 = param2 };
	bool sent = glink_put(&message, sizeof(message), more, more_length);

	if (glink.trace > 0 || !sent) {
		glink.trace -= glink.trace > 0;
		printf("adsp: glink: > %s %u %#x%s\n", glink_name(command), param1, param2, sent ? "" : ": NO ROOM IN OUR QUEUE, not sent");
	}
}

static bool
glink_offer(struct glink_channel *channel, uint32_t size)
{
	uint32_t words[2] = { size, channel->our_intent_count + 1 }, i = channel->our_intent_count;

	if (i >= sizeof(channel->our_intents) / sizeof(channel->our_intents[0]) || size == 0 || size > 0x10000) {
		return false;
	}
	if (channel->our_intents[i].data == NULL || channel->our_intents[i].size != size) {
		if (channel->our_intents[i].data != NULL) {
			kfree_data(channel->our_intents[i].data, channel->our_intents[i].size);
			channel->our_intents[i].data = NULL;
		}
		channel->our_intents[i].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
	}
	if (channel->our_intents[i].data == NULL) {
		return false;
	}
	channel->our_intents[i].size = size;
	channel->our_intents[i].fill = 0;
	channel->our_intent_count++;
	glink_say(GLINK_INTENT, channel->ours, 1, words, sizeof(words));
	return true;
}

static void
glink_pump(void)
{
	struct glink_message message;
	struct glink_channel *channel;
	uint32_t words[4];
	char name[33];

	while (glink.up && !glink.broken) {
		uint32_t waiting = glink_waiting();
		uint64_t wide = sizeof(message);

		if (waiting < sizeof(message)) {
			return;
		}
		glink_peek(&message, 0, sizeof(message));
		if (message.command == GLINK_OPEN) {
			wide += message.param2;
		} else if (message.command == GLINK_INTENT) {
			wide += 8ull * message.param2;
		} else if (message.command == GLINK_DATA || message.command == GLINK_DATA_MORE) {
			if (waiting < 16) {
				return;
			}
			glink_peek(words, 8, 8);
			wide = 16ull + words[0];
		}
		wide = (wide + 7) & ~7ull;
		if (wide > glink.theirs_size - 8) {
			printf("adsp: glink: A MESSAGE OF %llu BYTES (%s %u %#x): not believed, and nothing more is read\n", wide,
			    glink_name(message.command), message.param1, message.param2);
			glink.broken = true;
			return;
		}
		{
			uint32_t length = (uint32_t)wide;

			if (waiting < length) {
				return;
			}
			glink.heard++;
			if (glink.trace > 0 && message.command != GLINK_DATA && message.command != GLINK_DATA_MORE &&
			    message.command != GLINK_INTENT && message.command != GLINK_DONE_REUSE) {
				glink.trace--;
				printf("adsp: glink: < %s %u %#x\n", glink_name(message.command), message.param1, message.param2);
			}
			switch (message.command) {
			case GLINK_VERSION:
				if (message.param1 == GLINK_VERSION_1) {
					glink.features &= message.param2;
				}
				glink_advance(length);
				glink_say(GLINK_VERSION_ACK, GLINK_VERSION_1, glink.features, NULL, 0);
				break;
			case GLINK_VERSION_ACK:
				glink_advance(length);
				if (message.param1 == GLINK_VERSION_1 && message.param2 == glink.features) {
					glink.agreed = true;
				} else if (message.param1 != 0) {
					glink.features &= message.param2;
					glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
				}
				break;
			case GLINK_OPEN:
				bzero(name, sizeof(name));
				glink_peek(name, sizeof(message), message.param2 < sizeof(name) - 1 ? message.param2 : sizeof(name) - 1);
				glink_advance(length);
				channel = NULL;
				for (unsigned c = 0; c < CHANNELS; c++) {
					if (strcmp(name, glink.channel[c].name) == 0) {
						channel = &glink.channel[c];
					}
				}
				if (channel == NULL) {
					printf("adsp: glink: the DSP opens \"%s\" as its channel %u: left unanswered, nobody here speaks it\n", name,
					    message.param1);
					for (unsigned i = 0; i < 4; i++) {
						if (glink.others[i][0] == 0) {
							strlcpy(glink.others[i], name, sizeof(glink.others[i]));
							break;
						}
					}
					break;
				}
				printf("adsp: glink: the DSP opens \"%s\" as its channel %u: acknowledged, and opened from our side as channel %u\n",
				    name, message.param1, channel->ours);
				channel->theirs = message.param1;
				glink_say(GLINK_OPEN_ACK, channel->theirs, 0, NULL, 0);
				if (!channel->asked) {
					uint32_t size = (uint32_t)strlen(channel->name) + 1;

					bzero(name, sizeof(name));
					strlcpy(name, channel->name, sizeof(name));
					glink_say(GLINK_OPEN, channel->ours, size, name, (size + 7) & ~7u);
					channel->asked = true;
				}
				break;
			case GLINK_OPEN_ACK:
				glink_advance(length);
				for (unsigned c = 0; c < CHANNELS; c++) {
					if (message.param1 == glink.channel[c].ours) {
						glink.channel[c].acknowledged = true;
					}
				}
				break;
			case GLINK_INTENT:
				channel = glink_theirs(message.param1);
				for (uint32_t i = 0; channel != NULL && i < message.param2; i++) {
					glink_peek(words, 8 + 8 * i, 8);
					for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
						if (!channel->their_intents[n].there || channel->their_intents[n].id == words[1]) {
							channel->their_intents[n].there = true;
							channel->their_intents[n].in_use = false;
							channel->their_intents[n].size = words[0];
							channel->their_intents[n].id = words[1];
							break;
						}
					}
				}
				glink_advance(length);
				break;
			case GLINK_DONE:
			case GLINK_DONE_REUSE:
				channel = glink_theirs(message.param1);
				for (unsigned n = 0; channel != NULL && n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
					if (channel->their_intents[n].there && channel->their_intents[n].id == message.param2) {
						channel->their_intents[n].in_use = false;
						channel->their_intents[n].there = message.command == GLINK_DONE_REUSE;
					}
				}
				glink_advance(length);
				break;
			case GLINK_INTENT_REQUEST:
				glink_advance(length);
				if ((channel = glink_theirs(message.param1)) != NULL) {
					bool granted = glink_offer(channel, message.param2);

					glink_say(GLINK_INTENT_REQUEST_ACK, channel->ours, granted, NULL, 0);
				}
				break;
			case GLINK_INTENT_REQUEST_ACK:
				glink_advance(length);
				for (unsigned c = 0; c < CHANNELS; c++) {
					if (message.param1 == glink.channel[c].theirs || message.param1 == glink.channel[c].ours) {
						glink.channel[c].request_answered = true;
						glink.channel[c].request_granted = message.param2 != 0;
					}
				}
				break;
			case GLINK_DATA:
			case GLINK_DATA_MORE: {
				uint32_t intent = message.param2 - 1;

				channel = glink_theirs(message.param1);
				if (channel == NULL || intent >= channel->our_intent_count ||
				    words[0] > channel->our_intents[intent].size - channel->our_intents[intent].fill) {
					printf("adsp: glink: < data of %u bytes on channel %u for intent %u: NOT OURS OR TOO MUCH, dropped\n", words[0],
					    message.param1, message.param2);
					glink_advance(length);
					break;
				}
				glink_peek(channel->our_intents[intent].data + channel->our_intents[intent].fill, 16, words[0]);
				channel->our_intents[intent].fill += words[0];
				glink_advance(length);
				if (words[1] == 0) {
					struct glink_packet *packet = kalloc_data(sizeof(*packet) + channel->our_intents[intent].fill, Z_WAITOK);

					if (packet != NULL) {
						packet->next = NULL;
						packet->length = channel->our_intents[intent].fill;
						memcpy(packet->data, channel->our_intents[intent].data, packet->length);
						if (channel->last != NULL) {
							channel->last->next = packet;
						} else {
							channel->first = packet;
						}
						channel->last = packet;
					}
					channel->our_intents[intent].fill = 0;
					glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
				}
				break;
			}
			case GLINK_READ_NOTIFY:
				glink_advance(length);
				wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | IPCC_GLINK);
				break;
			case GLINK_CLOSE:
				glink_advance(length);
				glink_say(GLINK_CLOSE_ACK, message.param1, 0, NULL, 0);
				if ((channel = glink_theirs(message.param1)) != NULL) {
					printf("adsp: glink: THE DSP CLOSES \"%s\"\n", channel->name);
					channel->open = false;
					channel->theirs = 0;
				}
				break;
			case GLINK_CLOSE_ACK:
			case GLINK_SIGNALS:
				glink_advance(length);
				break;
			default:
				printf("adsp: glink: A MESSAGE THIS DOES NOT KNOW (%u, %u, %#x): nothing more is read\n", message.command,
				    message.param1, message.param2);
				glink.broken = true;
				return;
			}
		}
		for (unsigned c = 0; c < CHANNELS; c++) {
			channel = &glink.channel[c];
			if (channel->theirs != 0 && channel->acknowledged && !channel->open) {
				channel->open = true;
				printf("adsp: glink: THE CHANNEL \"%s\" IS OPEN both ways (ours %u, the DSP's %u); telling the DSP our intents\n",
				    channel->name, channel->ours, channel->theirs);
				for (unsigned i = 0; i < 3; i++) {
					for (unsigned n = 0; n < channel->intents[i].count; n++) {
						glink_offer(channel, channel->intents[i].size);
					}
				}
			}
		}
	}
}

static int
glink_send(struct glink_channel *channel, const void *data, uint32_t length)
{
	struct {
		struct glink_message message;
		uint32_t size, left;
	} header = { { GLINK_DATA, (uint16_t)channel->ours, 0 }, length, 0 };
	bool asked = false, fits;
	int found = -1;

	lck_mtx_lock(&glink_lock);
	if (glink.up && length + sizeof(header) + 8 > glink.ours_size - GLINK_RESERVE) {
		lck_mtx_unlock(&glink_lock);
		return EMSGSIZE;
	}
	for (unsigned waited = 0;; waited++) {
		glink_pump();
		if (!glink.up || !channel->open || glink.broken) {
			lck_mtx_unlock(&glink_lock);
			return ENOTCONN;
		}
		found = -1;
		fits = false;
		for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
			if (!channel->their_intents[n].there || channel->their_intents[n].size < length) {
				continue;
			}
			fits = true;
			if (!channel->their_intents[n].in_use &&
			    (found < 0 || channel->their_intents[n].size < channel->their_intents[found].size)) {
				found = (int)n;
			}
		}
		if (found >= 0 && glink_room() >= ((length + sizeof(header) + 7) & ~7u)) {
			break;
		}
		if (!fits && !asked) {
			channel->request_answered = false;
			glink_say(GLINK_INTENT_REQUEST, channel->ours, length, NULL, 0);
			asked = true;
		}
		if (waited >= 5000 || (!fits && asked && channel->request_answered && !channel->request_granted)) {
			lck_mtx_unlock(&glink_lock);
			return found < 0 ? ENOBUFS : EAGAIN;
		}
		lck_mtx_unlock(&glink_lock);
		sleep_ms(1);
		lck_mtx_lock(&glink_lock);
	}
	channel->their_intents[found].in_use = true;
	header.message.param2 = channel->their_intents[found].id;
	glink_put(&header, sizeof(header), data, length);
	lck_mtx_unlock(&glink_lock);
	return 0;
}

/* ---- the battery manager, on the channel PMIC_RTR_ADSP_APPS ------------------------------------------ */

/*
 * Owner 32778, request/response type 1; opcode 0x30 battery get, 0x31 battery set, 0x32 USB get,
 * 0x33 USB set (Android's qti_battery_charger.c). A property request is battery 0, property, value
 * (0 for a get); the answer is property, value, result (0 good). Units: capacity in hundredths of
 * a percent, voltage in uV, current in uA (the battery's is negative while it takes charge, as
 * Android's /sys/class/power_supply/battery/current_now shows), temperature in hundredths of a
 * degree, charges in uAh. The property numbers are this phone's firmware's: they match the
 * downstream qti_battery_charger.h enums (one more than Linux's before the temperature, so the
 * temperature is 13, charge counter 15, cycles 16, design 17, learnt full 18).
 */
#define BATTMGR_OWNER           32778
#define BATTMGR_REQUEST         1
#define BATTMGR_NOTICE          2
#define BATTMGR_BATTERY_GET     0x30
#define BATTMGR_BATTERY_SET     0x31
#define BATTMGR_USB_GET         0x32
#define BATTMGR_USB_SET         0x33
#define BATTMGR_XM_GET          0x50
#define BATTMGR_XM_SET          0x51
#define XM_PROP_INPUT_SUSPEND   44
#define XM_PROP_MTBF_CURRENT    69              /* mA; also sets FCC; 0 restores the defaults */
#define BATT_STATUS             0               /* 1 charging, 2 discharging, 3 not charging, 4 full */
#define BATT_HEALTH             1
#define BATT_PRESENT            2
#define BATT_CAPACITY           4
#define BATT_VOLT_NOW           7
#define BATT_CURR_NOW           9
#define BATT_CONSTANT_CURRENT   12              /* constant charge current (FCC), uA */
#define BATT_TEMP               13              /* hundredths of a degree */
#define BATT_CHG_COUNTER        15
#define BATT_CYCLE_COUNT        16
#define BATT_CHG_FULL_DESIGN    17
#define BATT_CHG_FULL           18
#define USB_ONLINE              0
#define USB_VOLT_NOW            1               /* uV */
#define USB_CURR_NOW            3               /* uA */
#define USB_INPUT_CURR_LIMIT    5               /* uA */
#define USB_TYPE                6
#define USB_ADAP_TYPE           7               /* Linux POWER_SUPPLY_USB_TYPE_*: 1 SDP, 2 DCP, 3 CDP, 6 PD */
#define USB_REAL_TYPE           11

struct battmgr_message {
	uint32_t owner, type, opcode;
	uint32_t words[3];
};

static struct {
	volatile uint32_t answers, notices;
	uint32_t opcode, property, value, result, length;
	bool wanted;
	volatile bool runs;
} battmgr;

static uint32_t battmgr_period_ms = 1000, battmgr_plug_ms = 250;
static uint32_t battmgr_sdp_icl, battmgr_usb_type, battmgr_fcc, battmgr_sdp_ma = 0;   /* zeta: no charger writes unless batt_sdp_ma= asks (mars: 900) */
static uint32_t battmgr_usb_prop = 0xffffffffu, battmgr_usb_val;
static uint32_t battmgr_bat_prop = 0xffffffffu, battmgr_bat_val;
static uint32_t battmgr_xm_prop = 0xffffffffu, battmgr_xm_val, battmgr_toggle_suspend;

static void
battmgr_input(const uint8_t *data, uint32_t length)
{
	struct battmgr_message m;

	bzero(&m, sizeof(m));
	memcpy(&m, data, length < sizeof(m) ? length : sizeof(m));
	if (m.owner != BATTMGR_OWNER || length < 12) {
		if (battmgr.notices < 8) {
			printf("adsp: battmgr: < %u bytes of owner %u, type %u, opcode %#x: not the battery manager's\n", length, m.owner,
			    m.type, m.opcode);
		}
		return;
	}
	if (m.type == BATTMGR_NOTICE) {
		if (battmgr.notices++ < 8) {
			printf("adsp: battmgr: < a notice, opcode %#x, %u bytes (%#x %#x %#x)\n", m.opcode, length, m.words[0], m.words[1],
			    m.words[2]);
		}
		return;
	}
	battmgr.opcode = m.opcode;
	battmgr.property = m.words[0];
	battmgr.value = m.words[1];
	battmgr.result = m.words[2];
	battmgr.length = length;
	os_atomic_inc(&battmgr.answers, release);
}

/* One property request and its answer waited for (a second at most); one thread asks at a time. */
static bool
battmgr_request(uint32_t opcode, uint32_t property, uint32_t value, uint32_t *out, uint32_t *result_out)
{
	struct battmgr_message q = { BATTMGR_OWNER, BATTMGR_REQUEST, opcode, { 0, property, value } };
	uint32_t before = os_atomic_load(&battmgr.answers, acquire);

	if (glink_send(&glink.channel[CHANNEL_PMIC], &q, sizeof(q)) != 0) {
		return false;
	}
	for (unsigned ms = 0; ms < 1000; ms++) {
		if (os_atomic_load(&battmgr.answers, acquire) != before) {
			if (battmgr.opcode != opcode || battmgr.property != property || battmgr.length < sizeof(struct battmgr_message)) {
				before = battmgr.answers;
				continue;
			}
			if (result_out != NULL) {
				*result_out = battmgr.result;
			}
			if (battmgr.result != 0) {
				return false;
			}
			if (out != NULL) {
				*out = battmgr.value;
			}
			return true;
		}
		sleep_ms(1);
	}
	return false;
}

static bool
battmgr_get(uint32_t opcode, uint32_t property, uint32_t *value)
{
	return battmgr_request(opcode, property, 0, value, NULL);
}

static bool
battmgr_set(uint32_t opcode, uint32_t property, uint32_t value, uint32_t *result_out)
{
	return battmgr_request(opcode, property, value, NULL, result_out);
}

/* What the charger is told for a computer's port (SDP): the firmware caps SDP's input current at
 * 500 mA, less than iOS draws. The DSP's Xiaomi property XM_PROP_MTBF_CURRENT (69, milliamps,
 * accepted 0..2000) raises both the USB input current limit and the battery constant current to
 * the value given (900 mA on a USB 3 SDP port); 0 puts both back to the firmware's defaults.
 * batt_usb_type and batt_sdp_icl are older diagnostics for the standard USB properties. */
static struct {
	bool was_online, extra_done;
	unsigned spoof_tries, icl_tries, fcc_tries;
	bool spoof_dead, icl_dead, fcc_dead;
	uint32_t icl_type, seen_type, seen_icl, seen_fcc;
	uint32_t mtbf_sent;             /* the SDP limit last given to the DSP */
	unsigned mtbf_tries;
	bool mtbf_dead;
} control;

static void
battmgr_control(uint32_t usb, uint32_t type, uint32_t icl, uint32_t fcc)
{
	uint32_t result = 0;
	bool ok;

	if (!usb) {
		if (control.mtbf_sent != 0 && control.mtbf_sent != ~0u) {
			ok = battmgr_set(BATTMGR_XM_SET, XM_PROP_MTBF_CURRENT, 0, &result);
			tell("adsp: battmgr: SDP input current limit cleared: %s, result %u\n", ok ? "accepted" : "REFUSED", result);
			control.mtbf_sent = 0;
		}
		control.was_online = false;
		control.extra_done = false;
		control.spoof_tries = control.icl_tries = control.fcc_tries = control.mtbf_tries = 0;
		control.spoof_dead = control.icl_dead = control.fcc_dead = control.mtbf_dead = false;
		control.icl_type = control.seen_type = control.seen_icl = control.seen_fcc = ~0u;
		return;
	}
	control.was_online = true;
	{
		uint32_t want = type == 1 ? battmgr_sdp_ma : 0;

		if (!control.mtbf_dead && control.mtbf_sent != want) {
			ok = battmgr_set(BATTMGR_XM_SET, XM_PROP_MTBF_CURRENT, want, &result);
			tell("adsp: battmgr: SDP input current limit %u mA (type %u): %s, result %u\n", want, type,
			    ok ? "accepted" : "REFUSED", result);
			if (ok) {
				control.mtbf_sent = want;
				control.mtbf_tries = 0;
			} else if (++control.mtbf_tries >= 3) {
				control.mtbf_dead = true;
			}
		}
	}
	if (type != control.icl_type) {
		control.icl_type = type;
		control.icl_tries = 0;
		control.icl_dead = false;
	}
	if (battmgr_usb_type != 0 && type != battmgr_usb_type && !control.spoof_dead && control.spoof_tries < 3) {
		control.spoof_tries++;
		ok = battmgr_set(BATTMGR_USB_SET, USB_ADAP_TYPE, battmgr_usb_type, &result);
		tell("adsp: battmgr: asked the DSP for adapter type %u (was %u): %s, result %u\n", battmgr_usb_type, type,
		    ok ? "accepted" : "REFUSED", result);
		if (!ok) {
			control.spoof_dead = true;
		}
	}
	if (battmgr_sdp_icl != 0 && (type == 1 || (battmgr_usb_type != 0 && type == battmgr_usb_type)) &&
	    icl != 0 && icl < battmgr_sdp_icl && !control.icl_dead && control.icl_tries < 3) {
		control.icl_tries++;
		ok = battmgr_set(BATTMGR_USB_SET, USB_INPUT_CURR_LIMIT, battmgr_sdp_icl, &result);
		tell("adsp: battmgr: asked the DSP for input current limit %u uA (was %u, type %u): %s, result %u\n", battmgr_sdp_icl, icl,
		    type, ok ? "accepted" : "REFUSED", result);
		if (!ok && control.icl_tries >= 3) {
			control.icl_dead = true;
		}
	}
	if (battmgr_fcc != 0 && fcc != 0 && fcc < battmgr_fcc && !control.fcc_dead && control.fcc_tries < 3) {
		control.fcc_tries++;
		ok = battmgr_set(BATTMGR_BATTERY_SET, BATT_CONSTANT_CURRENT, battmgr_fcc, &result);
		tell("adsp: battmgr: asked the DSP for charge current limit %u uA (was %u): %s, result %u\n", battmgr_fcc, fcc,
		    ok ? "accepted" : "REFUSED", result);
		if (!ok) {
			control.fcc_dead = true;
		}
	}
	if (!control.extra_done) {
		control.extra_done = true;
		if (battmgr_toggle_suspend) {
			ok = battmgr_set(BATTMGR_XM_SET, XM_PROP_INPUT_SUSPEND, 1, &result);
			tell("adsp: battmgr: XM input suspend = 1: %s, result %u\n", ok ? "accepted" : "REFUSED", result);
			sleep_ms(100);
			ok = battmgr_set(BATTMGR_XM_SET, XM_PROP_INPUT_SUSPEND, 0, &result);
			tell("adsp: battmgr: XM input suspend = 0: %s, result %u\n", ok ? "accepted" : "REFUSED", result);
		}
		if (battmgr_usb_prop != 0xffffffffu) {
			ok = battmgr_set(BATTMGR_USB_SET, battmgr_usb_prop, battmgr_usb_val, &result);
			tell("adsp: battmgr: asked the DSP to set USB property %u = %u: %s, result %u\n", battmgr_usb_prop,
			    battmgr_usb_val, ok ? "accepted" : "REFUSED", result);
		}
		if (battmgr_bat_prop != 0xffffffffu) {
			ok = battmgr_set(BATTMGR_BATTERY_SET, battmgr_bat_prop, battmgr_bat_val, &result);
			tell("adsp: battmgr: asked the DSP to set battery property %u = %u: %s, result %u\n", battmgr_bat_prop,
			    battmgr_bat_val, ok ? "accepted" : "REFUSED", result);
		}
		if (battmgr_xm_prop != 0xffffffffu) {
			ok = battmgr_set(BATTMGR_XM_SET, battmgr_xm_prop, battmgr_xm_val, &result);
			tell("adsp: battmgr: asked the DSP to set XM property %u = %u: %s, result %u\n", battmgr_xm_prop,
			    battmgr_xm_val, ok ? "accepted" : "REFUSED", result);
		}
	}
}

static void
battmgr_dump(uint32_t mode)
{
	uint32_t v = 0;

	for (uint32_t p = 0; p < 32; p++) {
		bool ok = battmgr_get(BATTMGR_BATTERY_GET, p, &v);

		tell("adsp: battmgr: battery property %u: %s %u (%d)\n", p, ok ? "" : "NO ANSWER", v, (int)v);
	}
	for (uint32_t p = 0; p < 16; p++) {
		bool ok = battmgr_get(BATTMGR_USB_GET, p, &v);

		tell("adsp: battmgr: USB property %u: %s %u (%d)\n", p, ok ? "" : "NO ANSWER", v, (int)v);
	}
	if (mode == 3) {
		for (uint32_t p = 0; p < 90; p++) {
			bool ok = battmgr_get(BATTMGR_XM_GET, p, &v);

			if (ok) {
				tell("adsp: battmgr: XM property %u: %u (%d)\n", p, v, (int)v);
			}
		}
	}
}

static void
battmgr_thread(__unused void *parameter, __unused wait_result_t result)
{
	battmgr.runs = true;
	for (unsigned ms = 0; ms < 15000 && battmgr.wanted && !glink.channel[CHANNEL_PMIC].open; ms += 10) {
		sleep_ms(10);
	}
	if (!glink.channel[CHANNEL_PMIC].open) {
		tell("adsp: battmgr: the DSP has not opened PMIC_RTR_ADSP_APPS: nothing is asked\n");
		battmgr.runs = false;
		thread_terminate(current_thread());
	}
	{
		uint32_t mode = 1;

		PE_parse_boot_argn("battmgr", &mode, sizeof(mode));
		if (mode == 2 || mode == 3) {
			battmgr_dump(mode);
		}
	}
	for (unsigned round = 0; battmgr.wanted && glink.up && glink.channel[CHANNEL_PMIC].open; round++) {
		struct zeta_battery_state b = { .size = sizeof(b) };
		uint32_t capacity = 0, status = 0, present = 0, volt = 0, curr = 0, temp = 0, usb = 0;
		uint32_t adap_type = 0, type6 = 0, usb_volt = 0, usb_curr = 0, usb_icl = 0, usb_real = 0, fcc = 0;
		uint32_t charge = 0;
		static uint32_t full, design, cycles;
		bool good = battmgr_get(BATTMGR_BATTERY_GET, BATT_CAPACITY, &capacity) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_STATUS, &status) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_PRESENT, &present) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_VOLT_NOW, &volt) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_CURR_NOW, &curr) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_TEMP, &temp) &&
		    battmgr_get(BATTMGR_USB_GET, USB_ONLINE, &usb);

		if (good) {
			if (usb) {
				(void)battmgr_get(BATTMGR_USB_GET, USB_ADAP_TYPE, &adap_type);
				(void)battmgr_get(BATTMGR_USB_GET, USB_TYPE, &type6);
				(void)battmgr_get(BATTMGR_USB_GET, USB_VOLT_NOW, &usb_volt);
				(void)battmgr_get(BATTMGR_USB_GET, USB_CURR_NOW, &usb_curr);
				(void)battmgr_get(BATTMGR_USB_GET, USB_INPUT_CURR_LIMIT, &usb_icl);
				(void)battmgr_get(BATTMGR_USB_GET, USB_REAL_TYPE, &usb_real);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CONSTANT_CURRENT, &fcc);
				battmgr_control(usb, adap_type, usb_icl, fcc);
			} else {
				battmgr_control(0, 0, 0, 0);
			}
			(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_COUNTER, &charge);
			if (round % 30 == 0 || full == 0) {
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_FULL, &full);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_FULL_DESIGN, &design);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CYCLE_COUNT, &cycles);
			}
			b.percent_hundredths = (int32_t)capacity;
			b.voltage_uv = (int32_t)volt;
			b.current_ua = (int32_t)curr;
			b.temperature_hundredths = (int32_t)temp;
			b.present = present != 0;
			b.external = usb != 0;
			b.status = (int32_t)status;
			b.charge_uah = (int32_t)charge;
			b.full_uah = (int32_t)full;
			b.design_uah = (int32_t)design;
			b.cycles = (int32_t)cycles;
			b.usb_type = (int32_t)(adap_type != 0 ? adap_type : type6);
			b.usb_voltage_uv = (int32_t)usb_volt;
			b.usb_current_ua = (int32_t)usb_curr;
			zeta_battery_report(&b);
		}
		if (round < 3 || round % 6 == 0 || !good) {
			tell("adsp: battmgr: %s capacity %u, status %u, present %u, %d uV, %d uA, temp %d, charge %u, USB online %u "
			    "(type %u/%u real %#x, %u uV, %u uA, ICL %u, FCC %u)\n", good ? "the DSP says:" : "NO ANSWER to all of",
			    capacity, status, present, (int)volt, (int)curr, (int)temp, charge, usb, adap_type, type6, usb_real, usb_volt,
			    usb_curr, usb_icl, fcc);
			if (round % 30 == 0 && good) {
				tell("adsp: battmgr: full charge %u uAh, as designed %u uAh, %u cycles\n", full, design, cycles);
			}
		}
		{
			uint32_t next_plug = battmgr_plug_ms;

			for (unsigned ms = 0; ms < battmgr_period_ms && battmgr.wanted && glink.up; ms += 50) {
				sleep_ms(50);
				if (battmgr_plug_ms != 0 && ms + 50 >= next_plug) {
					uint32_t online = 0, st = 0;
					bool o = battmgr_get(BATTMGR_USB_GET, USB_ONLINE, &online);
					bool s = battmgr_get(BATTMGR_BATTERY_GET, BATT_STATUS, &st);

					next_plug += battmgr_plug_ms;
					if (o && s && good && (online != (usb != 0) || st != status)) {
						tell("adsp: battmgr: the USB port or the charging state changed between rounds: asked again at once\n");
						break;
					}
				}
			}
		}
	}
	battmgr.runs = false;
	thread_terminate(current_thread());
}

static void
battmgr_start(void)
{
	thread_t thread;
	uint32_t wanted = 1;

	PE_parse_boot_argn("battmgr", &wanted, sizeof(wanted));
	if (wanted == 0 || battmgr.runs) {
		return;
	}
	PE_parse_boot_argn("battmgr_ms", &battmgr_period_ms, sizeof(battmgr_period_ms));
	PE_parse_boot_argn("battmgr_plug", &battmgr_plug_ms, sizeof(battmgr_plug_ms));
	PE_parse_boot_argn("batt_sdp_icl", &battmgr_sdp_icl, sizeof(battmgr_sdp_icl));
	PE_parse_boot_argn("batt_usb_type", &battmgr_usb_type, sizeof(battmgr_usb_type));
	PE_parse_boot_argn("batt_fcc", &battmgr_fcc, sizeof(battmgr_fcc));
	PE_parse_boot_argn("batt_usb_prop", &battmgr_usb_prop, sizeof(battmgr_usb_prop));
	PE_parse_boot_argn("batt_usb_val", &battmgr_usb_val, sizeof(battmgr_usb_val));
	PE_parse_boot_argn("batt_bat_prop", &battmgr_bat_prop, sizeof(battmgr_bat_prop));
	PE_parse_boot_argn("batt_bat_val", &battmgr_bat_val, sizeof(battmgr_bat_val));
	PE_parse_boot_argn("batt_xm_prop", &battmgr_xm_prop, sizeof(battmgr_xm_prop));
	PE_parse_boot_argn("batt_xm_val", &battmgr_xm_val, sizeof(battmgr_xm_val));
	PE_parse_boot_argn("batt_toggle_suspend", &battmgr_toggle_suspend, sizeof(battmgr_toggle_suspend));
	PE_parse_boot_argn("batt_sdp_ma", &battmgr_sdp_ma, sizeof(battmgr_sdp_ma));
	if (battmgr_period_ms < 200) {
		battmgr_period_ms = 200;
	}
	if (battmgr_plug_ms > battmgr_period_ms) {
		battmgr_plug_ms = battmgr_period_ms;
	}
	battmgr.wanted = true;
	if (kernel_thread_start(battmgr_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static void
battmgr_stop(void)
{
	battmgr.wanted = false;
	for (unsigned ms = 0; ms < 2000 && battmgr.runs; ms++) {
		sleep_ms(1);
	}
}

/* ---- the link's thread ----------------------------------------------------------------------------- */

static volatile bool link_wanted, link_runs;

static void
link_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct smp2p words, last;
	struct glink_packet *packet;
	bool gave_up = false;

	bzero(&last, sizeof(last));
	dsp_words(&last);
	while (link_wanted) {
		sleep_ms(20);
		doorbells();
		if (dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {
			last = words;
			dsp_listen(&words);
			if ((dsp_state(&words) & DSP_FATAL) && !gave_up) {
				gave_up = true;
				printf("adsp: link: THE AUDIO DSP SAYS IT HAS GIVEN UP (\"slave-kernel\" = %#x)\n", dsp_state(&words));
				show_crash_reason();
			}
		}
		for (;;) {
			unsigned from = CHANNELS;

			lck_mtx_lock(&glink_lock);
			glink_pump();
			packet = NULL;
			for (unsigned c = 0; c < CHANNELS && packet == NULL; c++) {
				struct glink_channel *channel = &glink.channel[c];

				if ((packet = channel->first) != NULL) {
					channel->first = packet->next;
					channel->last = channel->first == NULL ? NULL : channel->last;
					from = c;
				}
			}
			lck_mtx_unlock(&glink_lock);
			if (packet == NULL) {
				break;
			}
			if (from == CHANNEL_PMIC) {
				battmgr_input(packet->data, packet->length);
			}
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
	}
	link_runs = false;
	thread_terminate(current_thread());
}

static void
link_stop(void)
{
	struct glink_packet *packet;

	if (link_runs) {
		link_wanted = false;
		for (unsigned ms = 0; ms < 2000 && link_runs; ms++) {
			sleep_ms(1);
		}
		printf("adsp: link: %s; GLINK said %u and heard %u messages; its doorbells heard: GLINK %u, SMP2P %u\n",
		    link_runs ? "THE THREAD DOES NOT END" : "down", glink.said, glink.heard, doorbell.glink, doorbell.smp2p);
	}
	lck_mtx_lock(&glink_lock);
	glink.up = false;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->open = false;
		while ((packet = channel->first) != NULL) {
			channel->first = packet->next;
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		channel->last = NULL;
		for (unsigned i = 0; i < sizeof(channel->our_intents) / sizeof(channel->our_intents[0]); i++) {
			if (channel->our_intents[i].data != NULL) {
				kfree_data(channel->our_intents[i].data, channel->our_intents[i].size);
				channel->our_intents[i].data = NULL;
			}
			channel->our_intents[i].size = channel->our_intents[i].fill = 0;
		}
		channel->our_intent_count = 0;
	}
	lck_mtx_unlock(&glink_lock);
}

/* ---- step 8: GLINK's queues, looked at -------------------------------------------------------------- */

static bool
step_queues(void)
{
	struct glink_message message;
	uint32_t head, tail;

	announce("find GLINK's descriptor and the two queues, and read what the audio DSP has put into its own");
	if (!glink_find()) {
		printf("adsp: %u: GLINK's items are not all there, or not of a shape this knows (descriptor %#x, ours %#x of %u bytes, "
		    "the DSP's %#x of %u)\n", step, glink.descriptor, glink.ours, glink.ours_size, glink.theirs, glink.theirs_size);
		return false;
	}
	head = smem_word(glink.descriptor + GLINK_THEIR_HEAD);
	tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);
	printf("adsp: %u: our queue: %u bytes at %#lx, written to %#x, read by the DSP to %#x; the DSP's: %u bytes at %#lx, written "
	    "to %#x, read by us to %#x\n", step, glink.ours_size, SMEM_PHYS + glink.ours, smem_word(glink.descriptor + GLINK_OUR_HEAD),
	    smem_word(glink.descriptor + GLINK_OUR_TAIL), glink.theirs_size, SMEM_PHYS + glink.theirs, head, tail);
	for (uint32_t at = 0, shown = 0; at + sizeof(message) <= head && head < glink.theirs_size && tail == 0 && shown < 8; shown++) {
		char name[33] = "";
		uint32_t length = sizeof(message);

		glink_peek(&message, at, sizeof(message));
		if (message.command == GLINK_OPEN) {
			glink_peek(name, at + 8, message.param2 < 32 ? message.param2 : 32);
			length += message.param2;
		}
		printf("adsp: %u:   in the DSP's queue at %#x: %s %u %#x %s\n", step, at, glink_name(message.command), message.param1,
		    message.param2, name);
		if (message.command != GLINK_VERSION && message.command != GLINK_OPEN) {
			break;
		}
		at += (length + 7) & ~7u;
	}
	return true;
}

/* ---- step 9: GLINK, spoken -------------------------------------------------------------------------- */

static bool
step_link(void)
{
	thread_t thread;
	uint64_t began;

	if (!dsp_started || glink.descriptor == 0) {
		return false;
	}
	announce("take up GLINK with the audio DSP: our version, then whatever its messages call for; a thread of ours listens "
	    "from here on, every millisecond");
	snprintf(last_write, sizeof(last_write), "step %u took up GLINK", step);
	lck_mtx_lock(&glink_lock);
	glink.features = GLINK_INTENT_REUSE;
	glink.agreed = glink.broken = false;
	glink.said = glink.heard = 0;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->asked = channel->acknowledged = channel->open = false;
		channel->theirs = channel->our_intent_count = 0;
		bzero(channel->their_intents, sizeof(channel->their_intents));
	}
	bzero(glink.others, sizeof(glink.others));
	glink.trace = 60;
	glink.up = true;
	doorbell.since = began = now_us();
	glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
	lck_mtx_unlock(&glink_lock);
	link_wanted = link_runs = true;
	if (kernel_thread_start(link_thread, NULL, &thread) != KERN_SUCCESS) {
		link_wanted = link_runs = false;
		printf("adsp: %u: no thread\n", step);
		return false;
	}
	thread_deallocate(thread);
	for (unsigned ms = 0; ms < 5000 && !glink.channel[CHANNEL_PMIC].open && !glink.broken; ms++) {
		sleep_ms(1);
	}
	sleep_ms(50);
	printf("adsp: %u: %llu ms after our version: versions %s (features %#x); \"PMIC_RTR_ADSP_APPS\" is %s, \"IPCRTR\" %s, "
	    "\"apr_audio_svc\" %s; the DSP also opened \"%s\" \"%s\" \"%s\" \"%s\"\n", step, (now_us() - began) / 1000, glink.agreed ?
	    "agreed" : "NOT AGREED", glink.features, glink.channel[CHANNEL_PMIC].open ? "OPEN" : "NOT OPEN",
	    glink.channel[CHANNEL_QRTR].open ? "OPEN" : "NOT OPEN", glink.channel[CHANNEL_APR].open ? "OPEN" : "NOT OPEN",
	    glink.others[0], glink.others[1], glink.others[2], glink.others[3]);
	return glink.channel[CHANNEL_PMIC].open;
}
