/*
 * The iPhone Duo's own radio chip, Centauri, as iOS 27 sees it: its Bluetooth half for bluetoothd, and the chip itself for
 * centaurid (the end of this file).
 *
 * On an iPhone Duo Bluetooth is a function of Apple's Centauri chip behind PCI Express. bluetoothd (transport-encoding 9,
 * "APPLE PCIE") does not see the bus: CentauriController.framework opens the service "CentauriBeta" to hear of errors and to ask
 * for a reset, and AirshipCentauriHelper.framework opens the IOUserService whose properties are IOUserClass AirshipDriverDK,
 * Vendor Centauri, Role CentauriBeta, once for each channel and once for the radio's clock. Both are made here, with the
 * phone's own radio behind them. The calls and the layout of the memory were read from those two frameworks of 24A94425.
 *
 * A channel. The program opens it (call 0: its number, the ring sizes it wants or 0), is told the ring sizes and where in the
 * shared memory each part is (fourteen numbers, by notification), allocates that memory itself and passes its addresses (call 4),
 * then leaves a notification for what comes (5) and for room (6). Each direction has
 *   an index, 12 bytes: at 4 a count of those at work on it, at 6 the next slot to be filled, at 8 the next to be emptied;
 *   a length for each slot, 32 bits;  and the slots.
 * After it moved an index the program rings (7 it emptied, 8 it filled) while fewer than the number it was told are waiting.
 */
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSDebug.h>
#include <libkern/c++/OSSerialize.h>
#include "centauri.h"

namespace {
enum { kInterface = 1, kTimesync = 3 };                 /* what the helper opens: a channel, the radio's clock */
enum { kIndexArea = 4096, kRxIndex = 0, kTxIndex = 64, kLengths = 128 };

struct Kind {
	uint32_t number;
	const char *name;
	uint16_t count;                                 /* slots each way */
	uint32_t size;                                  /* bytes of one */
	uint8_t type;                                   /* H4 type of what it carries; 0: the packet begins with its own */
	bool carried;                                   /* the phone's radio has it */
	bool here;                                      /* answered in this file */
};
const Kind kinds[] = {
	{ 0x01, "cchi", 8, 1024, 0, false, true },      /* CentauriControl: questions to the chip as a whole */
	{ 0x40, "hci", 64, 1024, 1, true },
	{ 0x41, "acl", 64, 2048, 2, true },
	{ 0x42, "sco", 64, 512, 3, true },
	{ 0x43, "le", 64, 2048, 2, true },
	{ 0x44, "lea", 64, 2048, 0, true },
	{ 0x45, "lla", 16, 1024, 0, false },            /* Apple's own links between two such chips: opened, silent */
	{ 0x46, "beta 6", 16, 1024, 0, false },
	{ 0x47, "lmp", 16, 1024, 0, false },
	{ 0x48, "beta 8", 16, 1024, 0, false },
	{ 0x49, "beta 9", 16, 1024, 0, false },
	{ 0x4a, "beta 10", 16, 1024, 0, false },
};
enum { kKinds = sizeof(kinds) / sizeof(kinds[0]), kFirstRadio = 1 };

struct Index {
	uint32_t word;
	volatile uint8_t working;
	uint8_t pad;
	volatile uint16_t head, tail;
	uint16_t pad2;
};
static_assert(sizeof(Index) == 12, "the program reads twelve bytes");

struct Channel {
	IOMemoryDescriptor *memory[2];
	IOMemoryMap *map[2];
	uint8_t *data, *index;                          /* set while both are mapped */
	OSAsyncReference64 filled, room;
	bool wants_filled, wants_room, open;
	uint32_t in, out;
	uint8_t count;                                  /* of the answers given here */
};
Channel channels[kKinds];
IOLock *guard;
void (*wake_thread)(void), (*reset_radio)(void);
uint8_t low_energy[4096 / 8];                           /* connection handles that are LE's: their data has its own channel */
unsigned next_channel;
}

class AirshipCentauriHelperUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AirshipCentauriHelperUserClient)
public:
	static void tell(OSAsyncReference64 whom) { (void)sendAsyncResult64(whom, kIOReturnSuccess, NULL, 0); }
	bool initWithTask(task_t owner, void *security, UInt32 type, OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE;
private:
	/* the end of a call that is told once; the port it is told on was given to us */
	static IOReturn finish(io_user_reference_t *whom, io_user_reference_t *numbers, UInt32 count)
	{
		OSAsyncReference64 reference;
		bcopy(whom, reference, sizeof(reference));
		const IOReturn status = sendAsyncResult64(reference, kIOReturnSuccess, numbers, count);
		if (status == kIOReturnSuccess) {
			releaseAsyncReference64(reference);
		}
		return status;
	}
	/* a notification that stays: its port is ours until the client goes */
	IOReturn keep(unsigned which, io_user_reference_t *whom)
	{
		if (!whom) {
			return kIOReturnBadArgument;
		}
		if (has_waiting[which]) {
			releaseAsyncReference64(waiting[which]);
		}
		bcopy(whom, waiting[which], sizeof(waiting[which]));
		has_waiting[which] = true;
		return kIOReturnSuccess;
	}
	IOReturn openChannel(IOExternalMethodArguments *a);
	IOReturn setMemory(const uint64_t *in);
	void closeChannel(void);
	IOReturn controller(uint32_t selector, IOExternalMethodArguments *a);
	task_t task;
	UInt32 kind;
	bool control;                                   /* of CentauriControl, Alpha or Beta, not of their channels' service */
	bool bluetooth;                                 /* of Beta */
	int channel;                                    /* -1: none */
	OSAsyncReference64 waiting[2];                  /* who is to hear of errors or of the driver going away; and of the clock */
	bool has_waiting[2];
};
OSDefineMetaClassAndStructors(AirshipCentauriHelperUserClient, IOUserClient)

bool
AirshipCentauriHelperUserClient::initWithTask(task_t owner, void *security, UInt32 type, OSDictionary *properties)
{
	if (!IOUserClient::initWithTask(owner, security, type, properties)) {
		return false;
	}
	task = owner;
	kind = type;
	channel = -1;
	return true;
}

bool
AirshipCentauriHelperUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	control = provider->getProperty("Role") == NULL;
	bluetooth = strcmp((control ? provider : provider->getProvider())->getName(), "CentauriBeta") == 0;
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue);
	return true;
}

/* under the lock */
void
AirshipCentauriHelperUserClient::closeChannel(void)
{
	if (channel < 0) {
		return;
	}
	Channel &c = channels[channel];
	c.data = c.index = NULL;
	for (unsigned i = 0; i < 2; i++) {
		OSSafeReleaseNULL(c.map[i]);
		if (c.memory[i]) {
			c.memory[i]->complete();
			OSSafeReleaseNULL(c.memory[i]);
		}
	}
	if (c.wants_filled) {
		releaseAsyncReference64(c.filled);
	}
	if (c.wants_room) {
		releaseAsyncReference64(c.room);
	}
	IOLog("centauri: channel %s closed after %u packets from the radio and %u to it\n", kinds[channel].name, c.in, c.out);
	bzero(&c, sizeof(c));
	channel = -1;
}

IOReturn
AirshipCentauriHelperUserClient::clientClose(void)
{
	IOLockLock(guard);
	closeChannel();
	IOLockUnlock(guard);
	terminate();
	return kIOReturnSuccess;
}

void
AirshipCentauriHelperUserClient::stop(IOService *provider)
{
	IOLockLock(guard);
	closeChannel();
	IOLockUnlock(guard);
	for (unsigned i = 0; i < 2; i++) {
		if (has_waiting[i]) {
			releaseAsyncReference64(waiting[i]);
			has_waiting[i] = false;
		}
	}
	IOUserClient::stop(provider);
}

IOReturn
AirshipCentauriHelperUserClient::openChannel(IOExternalMethodArguments *a)
{
	const uint64_t *in = a->scalarInput;
	unsigned k = 0;

	if (a->scalarInputCount < 6 || !a->asyncReference) {
		return kIOReturnBadArgument;
	}
	while (k < kKinds && (kinds[k].number != in[0] || (k >= kFirstRadio) != bluetooth)) {
		k++;
	}
	if (k == kKinds) {
		return kIOReturnUnsupported;
	}
	const uint32_t count = kinds[k].count;
	/* the program may name its own sizes: the counts have to be its, the slots at least as long */
	const uint32_t rx = in[1] ? (uint32_t)in[1] : count, tx = in[3] ? (uint32_t)in[3] : count;
	const uint32_t rx_size = in[2] > kinds[k].size ? (uint32_t)in[2] : kinds[k].size;
	const uint32_t tx_size = in[4] > kinds[k].size ? (uint32_t)in[4] : kinds[k].size;
	if (rx != count || tx != count || rx_size != kinds[k].size || tx_size != kinds[k].size) {
		IOLog("centauri: channel %s asked with %llu x %llu and %llu x %llu\n", kinds[k].name, in[1], in[2], in[3], in[4]);
		return kIOReturnUnsupported;
	}
	IOLockLock(guard);
	if (channel >= 0 || channels[k].open) {
		IOLockUnlock(guard);
		return kIOReturnExclusiveAccess;
	}
	channels[k].open = true;
	channel = (int)k;
	IOLockUnlock(guard);
	io_user_reference_t answer[14] = {
		count, rx_size, count,                  /* what comes: slots, their size, ring below this many */
		count, tx_size, count,                  /* what goes: the same */
		(uint64_t)count * (rx_size + tx_size), kIndexArea,
		kRxIndex, kTxIndex, kLengths, kLengths + 4 * count,
		0, (uint64_t)count * rx_size,
	};
	IOReturn status = finish(a->asyncReference, answer, 14);
	if (status != kIOReturnSuccess) {
		IOLockLock(guard);
		closeChannel();
		IOLockUnlock(guard);
	}
	IOLog("centauri: channel %s opened: %#x\n", kinds[k].name, status);
	return status;
}

IOReturn
AirshipCentauriHelperUserClient::setMemory(const uint64_t *in)
{
	const Kind &k = kinds[channel];
	const uint64_t want[2] = { (uint64_t)k.count * k.size * 2, kIndexArea };
	Channel &c = channels[channel];
	IOReturn status = kIOReturnSuccess;

	if (c.index) {
		return kIOReturnBusy;
	}
	for (unsigned i = 0; i < 2 && status == kIOReturnSuccess; i++) {
		if (in[2 * i + 1] < want[i]) {
			return kIOReturnBadArgument;
		}
		c.memory[i] = IOMemoryDescriptor::withAddressRange(in[2 * i], want[i], kIODirectionInOut, task);
		if (!c.memory[i] || (status = c.memory[i]->prepare()) != kIOReturnSuccess) {
			OSSafeReleaseNULL(c.memory[i]);
			status = kIOReturnNoMemory;
		} else if (!(c.map[i] = c.memory[i]->map())) {
			status = kIOReturnVMError;
		}
	}
	if (status == kIOReturnSuccess) {
		c.data = (uint8_t *)c.map[0]->getVirtualAddress();
		OSSynchronizeIO();
		c.index = (uint8_t *)c.map[1]->getVirtualAddress();
	}
	return status;
}

/* CentauriController.framework's calls to CentauriControl, CentauriAlpha or CentauriBeta */
IOReturn
AirshipCentauriHelperUserClient::controller(uint32_t selector, IOExternalMethodArguments *a)
{
	io_user_reference_t *reference = a->asyncReference;

	switch (selector) {
	case 5:                                         /* the program's name */
	case 8:                                         /* no more errors to be told of */
	case 10:                                        /* its wish for a reset at the next start: there is one at each */
		return kIOReturnSuccess;
	case 1:                                         /* logs of the radio for a report: it keeps none. The reason is given */
		IOLog("centauri: a fault of %s is reported: \"%.*s\"\n", getProvider()->getName(), (int)min(a->structureInputSize, 120),
		    a->structureInput ? (const char *)a->structureInput : "");
		return reference ? finish(reference, NULL, 0) : kIOReturnBadArgument;
	case 2:                                         /* reset, and its end told */
		if (!reference) {
			return kIOReturnBadArgument;
		}
		IOLog("centauri: a reset of %s is asked for\n", getProvider()->getName());
		if (bluetooth) {
			reset_radio();
		}
		return finish(reference, NULL, 0);
	case 3:                                         /* errors are told by notification */
		return keep(0, reference);
	case 4: {                                       /* logs of crashes: none. A list, serialised */
		OSArray *none = OSArray::withCapacity(1);
		OSSerialize *s = OSSerialize::binaryWithCapacity(page_size);
		IOReturn status = kIOReturnNoMemory;
		if (none && s && none->serialize(s)) {
			OSData *data = OSData::withBytes(s->text(), s->getLength());
			if (data && a->structureVariableOutputData) {
				*a->structureVariableOutputData = data;
				status = kIOReturnSuccess;
			} else {
				OSSafeReleaseNULL(data);
				status = kIOReturnBadArgument;
			}
		}
		OSSafeReleaseNULL(s);
		OSSafeReleaseNULL(none);
		return status;
	}
	case 6:                                         /* what the chip runs: its own program */
	case 7:                                         /* errors since the start */
	case 11:                                        /* is a reset wanted before use: Bluetooth's yes */
		if (a->scalarOutputCount < 1) {
			return kIOReturnUnsupported;    /* 11 with regions of memory: only while the chip is loaded, which it is */
		}
		a->scalarOutput[0] = selector == 6 ? 3 : selector == 11 && bluetooth;
		return kIOReturnSuccess;
	case 12:                                        /* a crash's log being there is told by notification */
		return keep(1, reference);
	default:
		return kIOReturnUnsupported;
	}
}

/*
 * The chip's answers to CentauriControl's questions. A message: its length with this header (16 bits), group, command, a number that
 * counts up on each side, status (0: well), two bytes; then what it says.
 */
static unsigned
answer_control(const uint8_t *in, unsigned length, uint8_t *out, uint8_t *count)
{
	static const char name[] = "centauri", vendor[] = "Qualcomm";
	unsigned n = 0;
	uint8_t status = 0;

	if (length < 8) {
		return 0;
	}
	if (in[2] == 0 && in[3] == 0) {                 /* hello */
		n = sizeof(name) - 1;
		bcopy(name, out + 8, n);
	} else if (in[2] == 0 && in[3] == 3) {          /* faults of its power supply, a bit each */
		out[8] = 0;
		n = 1;
	} else if (in[2] == 0 && in[3] == 4) {
		/* power statistics: 33 numbers, then from 0x3e8 a bit for each that is measured. None is measured yet; iOS then notes that there
		 * are none, while no answer at all counts as a fault of the chip. */
		n = 0x3f8;
		bzero(out + 8, n);
	} else if (in[2] == 0 && in[3] == 9) {          /* who built the module */
		n = sizeof(vendor) - 1;
		bcopy(vendor, out + 8, n);
	} else {
		static uint32_t told;
		if (told++ < 20) {
			IOLog("centauri: question %u.%u (%u bytes) has no answer\n", in[2], in[3], length - 8);
		}
		status = 1;
	}
	out[0] = (uint8_t)(n + 8);
	out[1] = (uint8_t)((n + 8) >> 8);
	out[2] = in[2];
	out[3] = in[3];
	out[4] = (*count)++;
	out[5] = status;
	out[6] = out[7] = 0;
	return n + 8;
}

/* under the lock: the questions that wait on a channel of this file */
static void
serve_control(Channel &c, const Kind &kind)
{
	Index *in = (Index *)(c.index + kTxIndex), *out = (Index *)(c.index + kRxIndex);

	for (unsigned turn = 0; turn < kind.count; turn++) {
		const uint16_t tail = in->tail, head = __atomic_load_n(&in->head, __ATOMIC_ACQUIRE);
		const uint16_t to = out->head, next = (uint16_t)((to + 1) % kind.count);
		if (tail == head || tail >= kind.count || head >= kind.count || to >= kind.count ||
		    next == __atomic_load_n(&out->tail, __ATOMIC_ACQUIRE)) {
			break;
		}
		uint8_t question[64] = {};
		const uint32_t n = ((volatile uint32_t *)(c.index + kLengths + 4 * kind.count))[tail];
		if (n <= kind.size) {
			bcopy(c.data + (size_t)kind.count * kind.size + (size_t)tail * kind.size, question, min(n, (uint32_t)sizeof(question)));
			const unsigned m = answer_control(question, n, c.data + (size_t)to * kind.size, &c.count);
			if (m) {
				((volatile uint32_t *)(c.index + kLengths))[to] = m;
				__atomic_store_n(&out->head, next, __ATOMIC_RELEASE);
				c.in++;
			}
		}
		c.out++;
		__atomic_store_n(&in->tail, (uint16_t)((tail + 1) % kind.count), __ATOMIC_RELEASE);
		if (c.wants_room) {
			AirshipCentauriHelperUserClient::tell(c.room);
		}
		if (c.wants_filled) {
			AirshipCentauriHelperUserClient::tell(c.filled);
		}
	}
}

IOReturn
AirshipCentauriHelperUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *)
{
	static uint32_t told;
	io_user_reference_t *reference = a->asyncReference;
	IOReturn status = kIOReturnUnsupported;

	if (control) {
		status = controller(selector, a);
		if (status != kIOReturnUnsupported) {
			return status;
		}
	} else if (selector == 3) {                     /* the driver going away is told by notification */
		return keep(0, reference);
	} else if (kind == kTimesync) {
		switch (selector) {
		case 0:
			return reference ? finish(reference, NULL, 0) : kIOReturnBadArgument;
		case 1: case 2:
			return kIOReturnSuccess;
		case 4:
			return keep(1, reference);
		default:
			break;
		}
	} else if (kind == kInterface) {
		if (selector == 0) {
			return openChannel(a);
		}
		if (selector == 1) {
			return kIOReturnSuccess;
		}
		IOLockLock(guard);
		if (selector == 2) {
			closeChannel();
			status = kIOReturnSuccess;
		} else if (channel < 0) {
			status = kIOReturnNotOpen;
		} else if (selector == 4) {
			status = a->scalarInputCount == 4 ? setMemory(a->scalarInput) : kIOReturnBadArgument;
		} else if ((selector == 5 || selector == 6) && reference) {
			Channel &c = channels[channel];
			bool &wants = selector == 5 ? c.wants_filled : c.wants_room;
			OSAsyncReference64 &kept = selector == 5 ? c.filled : c.room;
			if (wants) {
				releaseAsyncReference64(kept);
			}
			bcopy(reference, kept, sizeof(kept));
			wants = true;
			status = kIOReturnSuccess;
		} else if (selector == 7 || selector == 8) {
			status = kIOReturnSuccess;
			if (kinds[channel].here && channels[channel].index) {
				serve_control(channels[channel], kinds[channel]);
			}
		}
		IOLockUnlock(guard);
		if (selector == 8 && bluetooth) {
			wake_thread();
		}
		if (status != kIOReturnUnsupported) {
			return status;
		}
	}
	if (told++ < 40) {
		IOLog("centauri: %s call %u of a client of kind %u is not known (%u numbers, %u bytes in; %u, %u out)\n", control ? "controller" : "channel",
		    selector, (unsigned)kind, a->scalarInputCount, a->structureInputSize, a->scalarOutputCount, a->structureOutputSize);
	}
	return kIOReturnUnsupported;
}

/* ---- the packet thread's side ---- */

bool
centauri_ready(void)
{
	return channels[kFirstRadio].index != NULL;
}

unsigned
centauri_take(uint8_t *h4, unsigned room)
{
	unsigned length = 0;

	IOLockLock(guard);
	for (unsigned i = 0; i < kKinds && !length; i++) {
		const unsigned k = (next_channel + i) % kKinds;
		Channel &c = channels[k];
		const Kind &kind = kinds[k];
		if (!c.index || kind.here) {
			continue;
		}
		Index *x = (Index *)(c.index + kTxIndex);
		const uint16_t tail = x->tail, head = __atomic_load_n(&x->head, __ATOMIC_ACQUIRE);
		if (tail == head || tail >= kind.count || head >= kind.count) {
			continue;
		}
		const uint32_t n = ((volatile uint32_t *)(c.index + kLengths + 4 * kind.count))[tail];
		const unsigned type = kind.type ? 1 : 0;
		if (n && n <= kind.size && n + type <= room && kind.carried) {
			h4[0] = kind.type;
			bcopy(c.data + (size_t)kind.count * kind.size + (size_t)tail * kind.size, h4 + type, n);
			length = n + type;
			c.out++;
			next_channel = k + 1;
		} else {
			IOLog("bluetooth: %u bytes on channel %s are not sent\n", n, kind.name);
		}
		__atomic_store_n(&x->tail, (uint16_t)((tail + 1) % kind.count), __ATOMIC_RELEASE);
		if (c.wants_room) {
			AirshipCentauriHelperUserClient::tell(c.room);
		}
	}
	IOLockUnlock(guard);
	return length;
}

/* connections made and ended: which handles are LE's (h4 is an event) */
static void
note_connection(const uint8_t *h4, unsigned length)
{
	if (length >= 7 && h4[1] == 0x3e && h4[4] == 0 &&
	    (h4[3] == 0x01 || h4[3] == 0x0a || h4[3] == 0x29)) {
		const unsigned handle = (h4[5] | h4[6] << 8) & 0xfff;
		low_energy[handle / 8] |= 1u << handle % 8;
	} else if (length >= 6 && h4[1] == 0x05 && h4[3] == 0) {
		const unsigned handle = (h4[4] | h4[5] << 8) & 0xfff;
		low_energy[handle / 8] &= ~(1u << handle % 8);
	} else if (length >= 7 && h4[1] == 0x0e && h4[4] == 0x03 && h4[5] == 0x0c) {
		bzero(low_energy, sizeof(low_energy));  /* HCI_Reset is done */
	}
}

bool
centauri_give(const uint8_t *h4, unsigned length)
{
	unsigned number = 0x40, skip = 1;
	bool given = true;

	if (length < 2) {
		return true;
	}
	if (h4[0] == 4) {
		note_connection(h4, length);
	} else if (h4[0] == 2 && length >= 3) {
		const unsigned handle = (h4[1] | h4[2] << 8) & 0xfff;
		number = low_energy[handle / 8] >> handle % 8 & 1 ? 0x43 : 0x41;
	} else if (h4[0] == 3) {
		number = 0x42;
	} else {
		number = 0x44;
		skip = 0;
	}
	const unsigned k = number - 0x40 + kFirstRadio;
	const Kind &kind = kinds[k];
	Channel &c = channels[k];
	IOLockLock(guard);
	if (c.index && length - skip <= kind.size) {
		Index *x = (Index *)(c.index + kRxIndex);
		const uint16_t head = x->head, tail = __atomic_load_n(&x->tail, __ATOMIC_ACQUIRE);
		const uint16_t next = (uint16_t)((head + 1) % kind.count);
		if (head >= kind.count || next == tail) {
			given = false;
		} else {
			bcopy(h4 + skip, c.data + (size_t)head * kind.size, length - skip);
			((volatile uint32_t *)(c.index + kLengths))[head] = length - skip;
			__atomic_store_n(&x->head, next, __ATOMIC_RELEASE);
			c.in++;
		}
		if (c.wants_filled) {
			AirshipCentauriHelperUserClient::tell(c.filled);
		}
	}
	IOLockUnlock(guard);
	return given;
}

/*
 * A service of the kind Apple's DriverKit programs publish. AppleCentauriControl, Alpha and Beta would be started by IOKit for these
 * names; what those programs do is done here, so each of their drivers is shown as attached (IOKit then starts no second of its
 * category). The names are those of the personalities of 24A94425.
 */
static IOService *
make_service(const char *name, const char *user_class, const char *category, IOService *provider)
{
	OSObject *object = OSMetaClass::allocClassWithName("IOUserService");
	IOService *service = OSDynamicCast(IOService, object);

	if (!service || !service->init()) {
		OSSafeReleaseNULL(object);
		return NULL;
	}
	service->setName(name);
	service->setProperty("IOUserClass", user_class);
	if (category) {
		service->setProperty(kIOMatchCategoryKey, category);
	}
	if (!service->attach(provider)) {
		service->release();
		return NULL;
	}
	return service;
}

/*
 * AppleWLANDriver: Apple's Wi-Fi driver on the chip's Alpha part. The network interface and its user clients are hakios.wlan.cpp's; what
 * wifid wants of this service is to follow the driver's coming and going, and to be told when the radio's firmware dies (its
 * WiFiWatchdogMonitor: call 0, answered by notification, for as long as it listens). A notification: a kind, then for 1 (the driver's
 * watchdog has run out) nothing, for 2 (a processor of the chip has crashed) the crash's number and 16 letters of the processor's name.
 */
static IOService *wlan_driver;

class AppleWLANDriverUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleWLANDriverUserClient)
	OSAsyncReference64 listener;
	bool listening;
	static AppleWLANDriverUserClient *newest;
public:
	static IOReturn tell(io_user_reference_t *event, UInt32 count)          /* under the lock */
	{
		return newest ? sendAsyncResult64(newest->listener, kIOReturnSuccess, event, count) : kIOReturnNotAttached;
	}
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleWLANDriverUserClient, IOUserClient)
AppleWLANDriverUserClient *AppleWLANDriverUserClient::newest;

IOReturn
AppleWLANDriverUserClient::clientClose(void)
{
	IOLockLock(guard);
	if (newest == this) {
		newest = NULL;
	}
	if (listening) {
		releaseAsyncReference64(listener);
		listening = false;
	}
	IOLockUnlock(guard);
	terminate();
	return kIOReturnSuccess;
}

IOReturn
AppleWLANDriverUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *)
{
	if (selector != 0) {
		return kIOReturnUnsupported;
	}
	if (!a->asyncReference || a->asyncReferenceCount == 0 || a->asyncReferenceCount > kOSAsyncRef64Count) {
		return kIOReturnBadArgument;
	}
	IOLockLock(guard);
	if (listening) {
		releaseAsyncReference64(listener);
	}
	bcopy(a->asyncReference, listener, a->asyncReferenceCount * sizeof(listener[0]));
	listening = true;
	newest = this;
	IOLockUnlock(guard);
	return kIOReturnSuccess;
}

/* from the Wi-Fi driver, when the firmware has crashed */
void
centauri_wlan_crashed(const char *processor, uint64_t number)
{
	io_user_reference_t event[4] = { 2, number, 0, 0 };

	if (!guard) {
		return;
	}
	strlcpy((char *)&event[2], processor, 16);
	IOLockLock(guard);
	IOLog("centauri: wifid is told that the Wi-Fi firmware crashed: %#x\n", AppleWLANDriverUserClient::tell(event, 4));
	IOLockUnlock(guard);
}

static bool
make_part(const char *part, IOService *provider)
{
	char name[32], channels_name[32], debug[32];

	snprintf(name, sizeof(name), "Centauri%s", part);
	snprintf(channels_name, sizeof(channels_name), "AirshipDriverDK%s", part);
	snprintf(debug, sizeof(debug), "CentauriDebug%s", part);
	IOService *service = make_service(name, name, NULL, provider);
	IOService *driver = service ? make_service(channels_name, "AirshipDriverDK", "AirshipDriverDK", service) : NULL;
	if (!driver) {
		IOLog("centauri: %s could not be made\n", name);
		return false;
	}
	service->setProperty(kIOUserClientClassKey, "AirshipCentauriHelperUserClient");
	driver->setProperty(kIOUserClientClassKey, "AirshipCentauriHelperUserClient");
	driver->setProperty("Vendor", "Centauri");
	driver->setProperty("Role", name);
	make_service("CentauriSubsystemPCI", "CentauriSubsystemPCI", "CentauriSubsystemPCI", service);
	make_service("CentauriDebug", "CentauriDebug", debug, driver);
	if (!strcmp(part, "Control")) {
		make_service("CentauriControlSystemEvents", "CentauriControlSystemEvents", "CentauriControlSystemEvents", driver);
		make_service("CoProcBinaryLogger", "CoProcBinaryLogger", "CoProcBinaryLoggerControl", driver);
	} else if (!strcmp(part, "Alpha")) {
		wlan_driver = make_service("AppleWLANDriver", "AppleWLANDriver", "AppleWLANDriver", driver);
		if (wlan_driver) {
			wlan_driver->setProperty(kIOUserClientClassKey, "AppleWLANDriverUserClient");
			wlan_driver->registerService();
		}
	}
	service->registerService();
	driver->registerService();
	return true;
}

/*
 * The chip. On an iPhone Duo AppleCentauriManager sits on the PCI bridge of the chip (its node has "centauri-builtin"), holds its
 * power and says on the node "centauri" that it is up; centaurid then finds CentauriControl, asks what the chip runs and speaks with
 * it. The calls, their numbers and the seven values a program may leave here are those of the driver in the kernel of 24A94425.
 */
class AppleCentauriManager : public IOService {
	OSDeclareDefaultStructors(AppleCentauriManager)
public:
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleCentauriManager, IOService)

IOReturn
AppleCentauriManager::setProperties(OSObject *properties)
{
	static const char *const allowed[] = { "BootTimestamps", "FirmwareBootArgs", "FirmwareBootDurations", "FirmwareBootTimestamps",
		"FusingConfig", "ModuleVendor", "PowerTableVersions" };
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	OSCollectionIterator *each = d ? OSCollectionIterator::withCollection(d) : NULL;
	IOReturn status = each ? kIOReturnSuccess : kIOReturnBadArgument;

	while (each) {
		const OSSymbol *key = OSDynamicCast(OSSymbol, each->getNextObject());
		if (!key) {
			break;
		}
		bool known = false;
		for (unsigned i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
			known |= key->isEqualTo(allowed[i]);
		}
		if (!known) {
			status = kIOReturnUnsupported;
			break;
		}
		setProperty(key, d->getObject(key));
	}
	OSSafeReleaseNULL(each);
	return status;
}

class AppleCentauriManagerUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleCentauriManagerUserClient)
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE { terminate(); return kIOReturnSuccess; }
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE { return getProvider()->setProperties(properties); }
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleCentauriManagerUserClient, IOUserClient)

bool
AppleCentauriManagerUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue);
	setProperty(kIOUserClientEntitlementsKey, "com.apple.private.applecentaurimanager.user-access");
	return true;
}

IOReturn
AppleCentauriManagerUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *)
{
	const uint64_t value = a->scalarInputCount ? a->scalarInput[0] : 0;

	if (selector > 7 || a->scalarInputCount != (selector == 2 || selector >= 5)) {
		return selector > 7 ? kIOReturnUnsupported : kIOReturnBadArgument;
	}
	switch (selector) {
	case 0:                                         /* power on: it is */
	case 3: case 4:                                 /* its port on the bus closes and opens around a reset: the radios have none here */
	case 5:                                         /* a mark for the next start */
		break;
	case 1:                                         /* off: Wi-Fi and Bluetooth are held by their own drivers, which stay */
		IOLog("centauri: power off is asked for: refused\n");
		return kIOReturnNotPermitted;
	case 2:                                         /* writing its fuses */
		return kIOReturnNotPermitted;
	case 6:
		getProvider()->setProperty("WiFiHardwareHealthy", value != 0);
		getProvider()->setProperty("BTHardwareHealthy", value != 0);
		break;
	case 7:
		getProvider()->setProperty("WakeOnROM", value != 0);
		break;
	}
	return kIOReturnSuccess;
}

static bool
chip_service(IOService *service, const char *name, IOService *provider)
{
	if (!service || !service->init()) {
		return false;
	}
	service->setName(name);
	return service->attach(provider);
}

static IOService *bridge_of_chip;

/* Called before launchd starts: on an iPhone the chip is in the hardware's tree from the beginning, and programs that once were told that
 * there is no such chip (MobileGestalt in bluetoothd, nearbyd, wifid) do not ask again. */
extern "C" void
centauri_chip(void)
{
	static IOService *node;
	static AppleCentauriManager *manager;
	IOService *bridge;
	IOService *platform = IOService::getPlatform();

	if (node || (!guard && !(guard = IOLockAlloc()))) {
		return;
	}
	node = OSTypeAlloc(IOService);
	bridge = OSTypeAlloc(IOService);
	manager = OSTypeAlloc(AppleCentauriManager);
	if (!chip_service(node, "centauri", platform) || !chip_service(bridge, "pci-bridge0", platform) ||
	    !chip_service(manager, "AppleCentauriManager", bridge)) {
		IOLog("centauri: the chip's services could not be made\n");
		return;
	}
	node->setProperty("device_type", (void *)"centauri", 9);
	node->setProperty("name", (void *)"centauri", 9);
	node->setProperty("ChipRevision", "B0");        /* MobileGestalt's WiFiChipsetRevision and WifiVendor */
	node->setProperty("ModuleVendor", "Qualcomm");
	/* the factory's record "WSKU", 16 bytes, the market from byte 8 on: the radio firmware knows NA, JP, R, WW and CN; NA goes with LL/A */
	node->setProperty("wifi-antenna-sku-info", (void *)"\0\0\0\0\0\0\0\0NA\0\0\0\0\0", 16);
	bridge->setProperty("centauri-builtin", kOSBooleanTrue);
	manager->setProperty(kIOUserClientClassKey, "AppleCentauriManagerUserClient");
	manager->setProperty("ChipPowerState", true);
	bridge->registerService();
	bridge_of_chip = bridge;
	make_part("Control", bridge);
	make_part("Alpha", bridge);
	manager->registerService();
	node->setProperty("ManagerStartResult", true);
	node->registerService();
}

bool
centauri_publish(void (*wake)(void), void (*reset)(void))
{
	static bool made;

	if (made) {
		return true;
	}
	centauri_chip();
	wake_thread = wake;
	reset_radio = reset;
	made = guard && make_part("Beta", bridge_of_chip ? bridge_of_chip : IOService::getPlatform());
	return made;
}
