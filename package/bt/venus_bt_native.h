/* The controller for iOS, once its firmware runs: whole packets out of and into the UART, for the packet thread (bt_front.c).
 * Included by venus_bluetooth.c, whose registers and state these are; one thread uses them. */
#include <sys/errno.h>
#include "bt_front.h"
extern bool VenusBluetoothIdentity(const uint8_t *address, bool ready);
static struct bt_identification *radio;
static struct venus_bt_parser from;
static uint8_t packets[8][300];         /* several short packets can end in one look at the FIFO: 64 words */
static unsigned packet_size[8], packets_in, packets_out;
static uint8_t large[1100];
static unsigned large_size, lost;

/* The UART's interrupt (lahaina-qupv3.dtsi: qupv3_se13_4uart, GIC_SPI 358, level): the receive FIFO reached its mark, or the line fell
 * silent after a few bytes (qcom-geni-se.h: S_RX_FIFO_WATERMARK_EN, S_RX_FIFO_LAST_EN; SE_IRQ_EN's GENI_S_IRQ_EN). */
enum { NATIVE_INTERRUPT = 32 + 358, NATIVE_RECEIVED = 1u << 26 | 1u << 27, NATIVE_SLOWEST_MS = 1000 };
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
static volatile uint32_t native_came, native_kicked;
static bool native_wakes;
static unsigned native_missed;

static void native_interrupt(__unused void *context, __unused uint32_t intid) {
    write_register(radio->se, 0x644, 0);        /* quiet until the FIFO has been read */
    native_came = native_came + 1;
    thread_wakeup((event_t)&native_came);
}
static void native_kick(void) {                 /* bluetoothd wrote something */
    native_kicked = 1;
    thread_wakeup((event_t)&native_came);
}
static unsigned native_words(void) { return read_register(radio->se, 0x804) & 0x1ffffff; }
static void native_pause(uint64_t end) {
    if (!native_wakes) { IOSleep(1); return; }
    const uint32_t before = native_came;
    assert_wait_deadline((event_t)&native_came, THREAD_UNINT, end);
    write_register(radio->se, 0x644, NATIVE_RECEIVED);
    if (native_kicked || native_words()) clear_wait(current_thread(), THREAD_AWAKENED);
    thread_block(THREAD_CONTINUE_NULL);
    write_register(radio->se, 0x644, 0);
    if (native_came == before && !native_kicked && mach_absolute_time() >= end && native_words() && ++native_missed == 3) {
        native_wakes = false;
        redwood_tl("bt: bytes came WITHOUT the UART's interrupt: looking every ms again\n");
    }
}

static int native_send(const uint8_t *bytes, unsigned count) {
    const unsigned depth = read_register(radio->se, 0xe24) >> 16 & 0x3f;
    unsigned out = 0, polls = 0;
    if (!count || !depth || read_register(radio->se, 0x40) & 1) return EIO;
    write_register(radio->se, 0x618, 0xffffffff);
    write_register(radio->se, 0x270, count);
    write_register(radio->se, 0x600, 1u << 27);
    for (; polls < 200000 && out < count; polls++) {
        const unsigned used = read_register(radio->se, 0x800) & 0xfffffff;
        if (used > depth) break;
        for (unsigned room = depth - used; room && out < count; room--) write_register(radio->se, 0x700, bytes[out++]);
        if (out < count) delay_for_interval(10, NSEC_PER_USEC);
    }
    for (polls = 0; out == count && polls < 100000 && !(read_register(radio->se, 0x610) & 1); polls++) delay_for_interval(10, NSEC_PER_USEC);
    const bool done = out == count && read_register(radio->se, 0x610) & 1;
    write_register(radio->se, 0x618, 0xffffffff);
    if (!done) redwood_tl("bt: a packet of %u bytes did not go out (%u)\n", count, out);
    return done ? 0 : EIO;
}

static int native_packet(void *context, const uint8_t *p, size_t n) {
    (void)context;
    if (n <= sizeof packets[0] && packets_in - packets_out < 8) {
        memcpy(packets[packets_in % 8], p, n);
        packet_size[packets_in++ % 8] = (unsigned)n;
    } else if (n <= sizeof large && !large_size) {
        memcpy(large, p, n);
        large_size = (unsigned)n;
    } else lost++;
    return 0;
}

static int native_ibs(void *context, uint8_t byte) {
    (void)context;
    const uint8_t ack = VENUS_BT_IBS_ACK;
    return byte == VENUS_BT_IBS_WAKE ? native_send(&ack, 1) : 0;
}

static int native_take(uint8_t *h4, unsigned room, unsigned wait_ms) {
    uint64_t end;
    clock_interval_to_deadline(wait_ms < NATIVE_SLOWEST_MS ? wait_ms : NATIVE_SLOWEST_MS, NSEC_PER_MSEC, &end);
    for (;;) {
        unsigned n;
        if (packets_out != packets_in) {
            n = packet_size[packets_out % 8];
            if (n <= room) memcpy(h4, packets[packets_out % 8], n);
            packets_out++;
            return n <= room ? (int)n : -1;
        }
        if (large_size) {
            n = large_size;
            large_size = 0;
            if (n > room) return -1;
            memcpy(h4, large, n);
            return (int)n;
        }
        for (unsigned words = read_register(radio->se, 0x804) & 0x1ffffff; words && words <= 64 && packets_in - packets_out < 7 && !large_size; words--) {
            const uint8_t byte = (uint8_t)read_register(radio->se, 0x780);
            if (venus_bt_parse(&from, &byte, 1, native_packet, native_ibs, NULL) || from.error) {
                static unsigned bad;
                if (bad++ < 5) redwood_tl("bt: the controller's bytes are out of step at %#x\n", byte);
                venus_bt_parser_init(&from, VENUS_BT_FROM_CONTROLLER, 1);
            }
        }
        write_register(radio->se, 0x648, read_register(radio->se, 0x640));
        if (packets_out != packets_in || large_size) continue;
        if (native_kicked) { native_kicked = 0; return 0; }
        if (!wait_ms || mach_absolute_time() >= end) return 0;
        native_pause(end);
    }
}

static bool native_run(struct bt_identification *state, struct venus_bt_parser *parser) {
    static const struct board_bt_controller ours = { "the Duo 2's WCN6851", native_send, native_take, native_kick };
    (void)parser;
    radio = state;
    state->native = true;
    venus_bt_parser_init(&from, VENUS_BT_FROM_CONTROLLER, 1);
    write_register(state->se, 0x644, 0);
    native_wakes = gic_v3_spi_attach(NATIVE_INTERRUPT, false, native_interrupt, NULL) == KERN_SUCCESS;
    if (native_wakes) write_register(state->se, 0xe1c, 1u << 3);
    redwood_tl("bt: the UART's interrupt %s\n", native_wakes ? "is used" : "could NOT be attached: looking every ms");
    if (!VenusBluetoothIdentity(state->address, true) || board_bt_start(&ours)) return false;
    for (;;) IOSleep(60000);
}
