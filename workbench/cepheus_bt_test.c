/* SPDX-License-Identifier: MIT
 * Adapted from iPadOS-nabu d625f98 workbench/bt_uart_test.c. See devices/cepheus/nabu/MIT. */
/* Run the actual driver against GENI/H4, GCC, RPMh, TLMM and SPMI models; one scenario per process.
 * These are register-traffic checks, not evidence that a physical controller has answered. */
#include <unistd.h>
#include "fakekernel.h"
#include "board/board.h"
#include "spmi_model.h"
#include "rsc_model.h"
#include "tlmm_model.h"
#include "cmd_db_image.h"

static const struct hakios_board *b;
static struct spmi_peripheral en;
static struct spmi_peripheral cepheus_s4a = { .id = 0x11d };
static struct spmi_peripheral cepheus_ldo[] = { { .id = 0x140 }, { .id = 0x146 }, { .id = 0x541 }, { .id = 0x54a } };
static const unsigned cepheus_mv[] = { 752, 1800, 1304, 3312 };
static const uint32_t cepheus_initial_pins[] = { 1, 1, 3, 1 };
static uint32_t engine[0x1000], clocks[0x60000 / 4];
static unsigned touches, mappings, unexpected, pmic_reads, tx_commands, read_starts, rpmh_count;
static unsigned loopbacks, rx_cancels, enable_assertions, power_pulses;
static unsigned rpmh_locks, spmi_locks, lock_at_return, power_steps;
static bool in_return, silent, wrong_protocol, stuck_clock, stuck_tx, bad_reset, short_version, cc_version, garbled;
static bool stuck_enable_pad;
static bool cepheus_rf_missing, cepheus_rf_timeout, cepheus_bad_mux, cepheus_rx_cancel_timeout;
static bool cepheus_wcn3998, cepheus_tx_stuck_high, cepheus_s4a_missing, tx_pad_low;
static bool cepheus_live_rom, cepheus_baud_silent;
static unsigned baud_commands, baud_probes, ibs_acks;
static const uint8_t loader_mac[6] = { 0xee, 0x0b, 0xaa, 0xe6, 0xad, 0x87 };
static const char board_serial[] = "NABU-BT6";
/* the engine's clocks off until the driver votes for them, and its registers read meanwhile (none is to be: such a read
 * can hang the bus); the engine's command cancelled or aborted, and started */
static bool clocks_off_until_voted;
static unsigned se_reads_off, m_cancels, tx_starts;
static bool rcg_stuck, rx_error, coalesced, sw_low, not_an_event, darwins_turn;
static bool shortest_version, short_complete, other_first, last_word_four;
static vm_offset_t unmapped;
static bool invalid_db;

/*
 * The controller's firmware, as the RAM disks have it (hakios_image_file below) and as the model takes it: the files
 * in the order they are to come, each a TLV file of its type and download mode; what came of each; the segment the
 * model refuses (-1: none).
 */
static struct { const char *name; uint8_t type, mode; uint32_t size; uint8_t file[1200], came[1200]; uint32_t got; bool there; } fw[2] = {
	{ "msbtfw11.tlv", 1, 3, 1000, { 0 }, { 0 }, 0, true }, { "msnv11.bin", 2, 0, 500, { 0 }, { 0 }, 0, true },
};

/* each file: its TLV header word, a patch's download mode where its header has it, and bytes of its own */
static void
firmware_files(void)
{
	for (unsigned i = 0; i < 2; i++) {
		uint32_t length = fw[i].size - 4;

		for (uint32_t k = 0; k < fw[i].size; k++) {
			fw[i].file[k] = (uint8_t)(k * 7 + i * 3 + 1);
		}
		fw[i].file[0] = fw[i].type;
		fw[i].file[1] = (uint8_t)length;
		fw[i].file[2] = (uint8_t)(length >> 8);
		fw[i].file[3] = 0;
		if (fw[i].type == 1) {
			fw[i].file[4 + 10] = fw[i].mode;
		}
	}
}
static unsigned fw_now, segments_seen, answers_given;
static int refuse_segment = -1;
static bool firmware_done, reset_unanswered;

static uint8_t tx[1100], rx[2048];
static unsigned tx_size, rx_size, rx_pos, fifo_words, done_after;
static struct { uint32_t address, value; } votes[128];
static int failures;
extern char log_text[];
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

void hakios_rpmh_lock(void) { rpmh_locks++; lock_at_return += in_return; }
void hakios_rpmh_unlock(void) { CHECK(rpmh_locks > 0, "RPMh lock balanced"); rpmh_locks--; }
void hakios_spmi_lock(void) { spmi_locks++; lock_at_return += in_return; }
void hakios_spmi_unlock(void) { CHECK(spmi_locks > 0, "SPMI lock balanced"); spmi_locks--; }

static void
pmic_looked(struct spmi_peripheral *p __unused, uint8_t reg)
{
	static const uint8_t regs[] = { 5, 0x40, 0x41, 0x42, 0x44, 0x45, 0x46 };
	for (unsigned i = 0; i < sizeof(regs); i++) {
		if (reg == regs[i]) {
			pmic_reads |= 1u << i;
		}
	}
}

static void
pmic_written(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	CHECK(pmic_reads == 0x7f, "all seven GPIO registers inspected before writes");
	CHECK(in_return || spmi_locks == 1, "SPMI write serialized");
	CHECK(reg == 0x44 || reg == 0x40 || reg == 0x46, "only GPIO output/mode/enable written: %#x", reg);
	CHECK(reg != 0x44 || value == 0 || value == 0x80, "valid output source");
	CHECK(power_steps == 7, "six supplies then RF clock before enable (%u)", power_steps);
	p->reg[reg] = value;
}

static void
peer(void)
{
	static const uint8_t reset_cmd[] = { 1, 3, 0x0c, 0 };
	static const uint8_t ver_cmd[] = { 1, 0, 0xfc, 1, 0x19 };
	static const uint8_t reset_evt[] = { 4, 0x0e, 4, 1, 3, 0x0c, 0 };
	static const uint8_t version[] = { 4, 0xff, 14, 0, 2, 0x50, 0x77, 0, 0, 0x34, 0x12, 0x78, 0x56, 0x44, 0x33, 0x22, 0x11 };
	static const uint8_t complete[] = { 4, 0x0e, 16, 1, 0, 0xfc, 0, 0x50, 0x77, 0, 0, 0x34, 0x12, 0x78, 0x56, 0x44, 0x33, 0x22, 0x11 };
	static const uint8_t cherokee[] = { 4, 0xff, 14, 0, 0x19, 0x0a, 0, 0, 0, 0, 0, 0, 2, 0, 0x42, 1, 0x40 };
	static const uint8_t hastings[] = { 4, 0x0e, 18, 1, 0, 0xfc, 0, 0x19, 12, 0x10, 0, 0, 0, 0x34, 0x12, 0, 2, 0, 2, 0x0a, 0x40 };
	bool loopback = (engine[0x22c / 4] & 1) != 0;
	if (b->bluetooth.wcn3990 && !baud_probes && tx_size == 1) {
		CHECK(power_steps == (cepheus_rf_missing ? 4u : 5u) &&
		    (b->bluetooth.enable_gpio < 0 || model.input[b->bluetooth.enable_gpio]), "power ready before pulse");
		CHECK(model.cfg[43] == 4 && model.cfg[44] == 5 && model.cfg[45] == 7 && model.cfg[46] == 4,
		    "east TLMM active function 1 and vendor pulls before both pulses");
		CHECK(power_pulses < 2 && tx[0] == (power_pulses == 0 ? 0xc0 : 0xfc), "Cherokee power pulse order");
		CHECK(engine[0x25c / 4] == 2 && engine[0x48 / 4] == (power_pulses == 0 ? 0x601 : 0x21),
		    "pulse baud and CTS override");
		CHECK(engine[0x2ac / 4] == 0x80000002, "RTS deasserted during Cherokee power pulses");
		CHECK(engine[0x630 / 4] == (1u << 27), "RFR open is reserved for H4 traffic");
		CHECK(!engine[0x22c / 4] && loopbacks == 1, "internal loopback completed before touching controller");
		/* TX-only pulses between the internal loopback and H4. */
		CHECK(read_starts == 1 && rx_cancels == 1 && !(engine[0x40 / 4] & (1u << 12)),
		    "receiver stopped for both power pulses");
		power_pulses++;
		tx_pad_low = !cepheus_tx_stuck_high;
		engine[0x610 / 4] = 1;
		return;
	}
	if (tx_size >= 6 && tx[0] == 1 && tx[1] == 0x00 && tx[2] == 0xfc && tx[4] == 0x1e) {
		unsigned length = tx[5];

		CHECK(fw_now < 2 && tx[3] == 2 + length && tx_size == 6u + length && length <= 243, "a segment as the controller takes it");
		if (fw_now < 2) {
			bool last;

			CHECK(fw[fw_now].got + length <= fw[fw_now].size, "no more than the file");
			memcpy(fw[fw_now].came + fw[fw_now].got, tx + 6, length);
			fw[fw_now].got += length;
			last = fw[fw_now].got >= fw[fw_now].size;
			rx_size = 0;
			if ((int)segments_seen == refuse_segment) {
				static const uint8_t no[] = { 4, 0xff, 3, 0x00, 0x04, 0x05 };

				memcpy(rx, no, sizeof(no));
				rx_size = sizeof(no);
			} else if (last || fw[fw_now].mode == 0 || fw[fw_now].mode == 2) {
				static const uint8_t yes[] = { 4, 0xff, 3, 0x00, 0x04, 0x00 };
				static const uint8_t complete[] = { 4, 0x0e, 5, 1, 0, 0xfc, 0, 0x1e };

				rx_size = b->bluetooth.qca6390 ? sizeof(complete) : sizeof(yes);
				memcpy(rx, b->bluetooth.qca6390 ? complete : yes, rx_size);
				answers_given++;
			}
			rx_pos = 0;
			segments_seen++;
			fw_now += last;
			firmware_done = fw_now == 2 || (fw_now == 1 && !fw[1].there);
		}
		engine[0x610 / 4] = 1;
		return;
	}
	if (firmware_done && tx_size == sizeof(reset_cmd) && memcmp(tx, reset_cmd, sizeof(reset_cmd)) == 0) {
		memcpy(rx, reset_evt, sizeof(reset_evt));
		rx_size = reset_unanswered ? 0 : sizeof(reset_evt);
		rx_pos = 0;
		firmware_done = false;
		engine[0x610 / 4] = 1;
		return;
	}
	if (b->bluetooth.wcn3990 && tx_size == 5 && tx[0] == 1 && tx[1] == 0x48) {
		static const uint8_t expected[] = { 1, 0x48, 0xfc, 1, 0x0e };

		CHECK(!memcmp(tx, expected, sizeof(expected)) && engine[0x48 / 4] == 0x21 &&
		    engine[0x25c / 4] == 2 && engine[0x2ac / 4] == 0x80000002, "baud command at old rate with flow control bypassed");
		baud_commands++;
		engine[0x610 / 4] = 1;
		return;
	}
	if (baud_commands && tx_size == 4 && tx[0] == 1 && tx[1] == 1 && tx[2] == 0x10) {
		static const uint8_t replies[] = { 0xfe, 4, 0xff, 2, 0x92, 0,
		    4, 0x0e, 12, 1, 1, 0x10, 0, 9, 0, 0, 9, 0x1d, 0, 0, 0 };
		unsigned cmd = b->bluetooth.clock_source / 4;

		CHECK(engine[0x48 / 4] == 0x11 && engine[0x4c / 4] == 0x11 &&
		    !engine[0x2ac / 4] && engine[0x630 / 4] == (1u << 27 | 1u << 7) &&
		    clocks[cmd + 2] == 8 && clocks[cmd + 3] == 0xffee && clocks[cmd + 4] == 0xffe6,
		    "RX armed with hardware flow control at 96 MHz / 32");
		baud_probes++;
		memcpy(rx, replies, sizeof(replies));
		rx_size = cepheus_baud_silent ? 0 : sizeof(replies);
		rx_pos = 0;
		engine[0x610 / 4] = 1;
		return;
	}
	if (baud_probes && tx_size == 1 && tx[0] == 0xfc) {
		ibs_acks++;
		engine[0x610 / 4] = 1;
		return;
	}
	if (cepheus_live_rom && darwins_turn && tx_size == sizeof(reset_cmd) && !memcmp(tx, reset_cmd, sizeof(reset_cmd))) {
		CHECK(engine[0x48 / 4] == 0x11 && engine[0x25c / 4] == 0, "Darwin Reset sent at operating rate with CTS/RTS");
		rx[0] = 0xfd;
		memcpy(rx + 1, reset_evt, sizeof(reset_evt));
		rx_size = sizeof(reset_evt) + 1;
		rx_pos = 0;
		engine[0x610 / 4] = 1;
		return;
	}
	if (darwins_turn) {
		engine[0x610 / 4] = stuck_tx ? 0 : 1;
		done_after = tx_size;
		return;
	}
	if (loopback) {
		static const uint8_t probe[] = { 0x55, 0xa5, 0x0f, 0xf0, 0x3c };
		loopbacks++;
		CHECK(tx_size == sizeof(probe) && !memcmp(tx, probe, sizeof(probe)), "exact internal loopback probe");
		CHECK(engine[0x22c / 4] == (b->bluetooth.wcn3990 ? 1u : 3u), "expected loopback signals");
	}
	if (b->bluetooth.wcn3990) {
		if (loopback) {
			CHECK(!power_steps && !enable_assertions && model.cfg[45] == 3, "loopback before rails with TX pad isolated");
			CHECK(engine[0x25c / 4] == 2, "loopback bypasses CTS");
		} else {
			CHECK(power_pulses == 2 && read_starts == 2 && rx_cancels == 1, "power pulses before HCI");
			CHECK(engine[0x25c / 4] == 0 && engine[0x48 / 4] == 0x21, "115200 and CTS/RTS restored");
			CHECK(engine[0x2ac / 4] == 0, "automatic RTS restored before Cherokee GETVER");
			CHECK(engine[0x630 / 4] == ((1u << 27) | (1u << 7)), "RX armed with RFR open");
		}
	} else {
		CHECK(loopbacks >= 1 && loopbacks <= 4, "one probe per UART configuration");
		CHECK(read_starts == 2 * loopbacks - loopback, "RX setup and loopback restart before TX (%u)", read_starts);
		CHECK(rx_cancels == 2 * loopbacks - 1 - loopback, "RX cancelled after probe and between configurations (%u)", rx_cancels);
		CHECK(engine[0x25c / 4] == (loopbacks % 2 ? 0u : 2u) && engine[0x2ac / 4] == 0,
		    "CTS/RTS enabled in first/third configuration, CTS ignored in second/fourth");
		CHECK(engine[0x48 / 4] == (loopbacks <= 2 ? 0x41u : 0x21u) && engine[0x4c / 4] == engine[0x48 / 4],
		    "16x sampling first, then 32x");
	}
	CHECK(engine[0x268 / 4] == 8 && engine[0x28c / 4] == 8 && !engine[0x26c / 4] &&
	    !engine[0x280 / 4] && !engine[0x2a4 / 4] && !engine[0x2a8 / 4] &&
	    (loopback || !engine[0x22c / 4]) && engine[0x294 / 4] == 160, "UART 8N1, loopback disabled for HCI, stale count");
	CHECK(!(engine[0x258 / 4] & 1) && !engine[0xe18 / 4] && engine[0x810 / 4] == ((engine[0xe28 / 4] >> 16) & 0x3f) - 3 &&
	    engine[0x814 / 4] == ((engine[0xe28 / 4] >> 16) & 0x3f) - 2 && !engine[0x80c / 4], "FIFO mode/watermarks");
	for (unsigned i = 0; i < 4; i++) {
		unsigned pull = (b->bluetooth.qca6390 || b->bluetooth.wcn3990) ? (i == 1 ? 1 : i == 2 ? 3 : 0) : 0;

		if (!b->bluetooth.wcn3990 || !loopback) {
			CHECK(model.cfg[b->bluetooth.uart_pins[i]] == ((uint32_t)b->bluetooth.uart_function << 2 | pull), "board UART pin function");
		}
	}
	if (loopback) {
		memcpy(rx, tx, tx_size);
		rx[2] ^= garbled ? 0xff : 0;
		rx_size = tx_size;
		rx_pos = 0;
		engine[0x610 / 4] = stuck_tx ? 0 : 1;
		return;
	}
	if (++tx_commands == loopbacks && !b->bluetooth.qca6390 && !b->bluetooth.wcn3990) {
		CHECK(tx_size == sizeof(reset_cmd) && !memcmp(tx, reset_cmd, sizeof(reset_cmd)), "exact H4 reset");
		memcpy(rx, reset_evt, sizeof(reset_evt));
		rx_size = sizeof(reset_evt);
		if (bad_reset) {
			rx[6] = 1;
		}
		if (not_an_event) {
			rx[0] = 2;
		}
	} else {
		CHECK(tx_size == sizeof(ver_cmd) && !memcmp(tx, ver_cmd, sizeof(ver_cmd)), "exact H4 EDL_PATCH_GETVER");
		rx_size = b->bluetooth.qca6390 ? sizeof(hastings) : cc_version ? sizeof(complete) : sizeof(version);
		memcpy(rx, b->bluetooth.qca6390 ? hastings : cc_version ? complete : version, rx_size);
		if (b->bluetooth.wcn3990) {
			rx_size = sizeof(cherokee);
			memcpy(rx, cherokee, rx_size);
			if (cepheus_live_rom) {
				static const uint8_t reply[] = { 4, 0x0e, 0x12, 1, 0, 0xfc, 0, 0x19, 0x0c, 0x0a,
				    0, 0, 0, 0xe9, 0x0d, 2, 3, 0x20, 3, 1, 0x40 };

				rx_size = sizeof(reply);
				memcpy(rx, reply, sizeof(reply));
			} else if (cepheus_wcn3998) {
				static const uint8_t rom_and_soc[] = { 0x01, 0x10, 0x24, 0x02, 0x01, 0x40 };

				memcpy(rx + 11, rom_and_soc, sizeof(rom_and_soc));
			}
		}
		if (short_version) {
			rx_size = 7;
			rx[2] = 4;
		}
		if (shortest_version) {
			rx_size = 5;
			rx[2] = 2;
		}
		if (short_complete) {
			memcpy(rx, complete, 7);
			rx[2] = 4;
			rx_size = 7;
		}
		if (other_first) {
			static const uint8_t other[] = { 4, 0x0e, 4, 1, 0x05, 0x10, 0 };

			memmove(rx + sizeof(other), rx, rx_size);
			memcpy(rx, other, sizeof(other));
			rx_size += sizeof(other);
		}
		if (coalesced) {
			memmove(rx + sizeof(reset_evt), rx, rx_size);
			memcpy(rx, reset_evt, sizeof(reset_evt));
			rx_size += sizeof(reset_evt);
		}
	}
	rx_pos = 0;
	if (silent) {
		rx_size = 0;
	}
	engine[0x610 / 4] = stuck_tx ? 0 : 1;
}

/* the driver's votes for the engine's clocks are all in the GCC's vote register */
static bool
voted(void)
{
	uint32_t mask = 0;

	for (unsigned i = 0; i < 5; i++) {
		if (b->bluetooth.votes[i] < 32) {
			mask |= 1u << b->bluetooth.votes[i];
		}
	}
	return (clocks[b->bluetooth.vote_register / 4] & mask) == mask;
}

/* Translate tiled SM8150 GPIO registers into the model's linear addresses. */
static vm_offset_t
tlmm_address(vm_offset_t address)
{
	if (!b->pins.offsets) {
		return address >= model.base && address < model.base + 0x100000 ? address : 0;
	}
	for (unsigned pin = 0; pin < PINS; pin++) {
		vm_offset_t cfg = model.base + b->pins.offsets[pin];

		if (b->pins.offsets[pin] && (address == cfg || address == cfg + 4)) {
			return model.base + pin * 0x1000 + address - cfg;
		}
	}
	return 0;
}

/* Decode the GENI FIFO packing vectors for the 8N1, LSB-first UART path. */
static unsigned
fifo_byte_start(unsigned config, unsigned slot)
{
	uint32_t vectors = engine[config / 4 + slot / 2];
	unsigned vector = (vectors >> (10 * (slot % 2))) & 0x3ff;

	CHECK((vector & 0x1f) == (slot == 3 ? 0xfu : 0xeu), "8-bit LSB-first packing vector %u", slot);
	return vector >> 5;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	if (address == 0x0c3f000c) return b->rpmh.cmd_db + 0x4000;
	if (address == 0x0c3f0010) return invalid_db ? b->rpmh.cmd_db_size : SIZE;
	touches++;
	if (clocks_off_until_voted && !voted() && ((address >= b->bluetooth.serial_engine &&
	    address < b->bluetooth.serial_engine + 0x4000) || address == b->bluetooth.wrapper + 4)) {
		se_reads_off++;
	}
	if (address >= b->bluetooth.serial_engine && address < b->bluetooth.serial_engine + 0x4000) {
		unsigned reg = (unsigned)(address - b->bluetooth.serial_engine);
		if (reg == 0x68) {
			return wrong_protocol ? 0x100 : 0x200;
		}
		if (reg == 0x804) {
			unsigned left = rx_size - rx_pos;
			unsigned valid = left % 4 != 0 ? left % 4 : last_word_four ? 4 : 0;

			return left ? (left + 3) / 4 | (1u << 31) | (valid << 28) : 0;
		}
		if (reg == 0x780) {
			uint32_t word = 0;
			for (unsigned j = 0; j < 4 && rx_pos < rx_size; j++) {
				word |= (uint32_t)rx[rx_pos++] << fifo_byte_start(0x284, j);
			}
			return word;
		}
		if (reg == 0x640 && rx_error) {
			return 1u << 24;
		}
		if (reg == 0x800) {
			static unsigned looks;
			unsigned words = fifo_words;

			fifo_words -= fifo_words > 0 && ++looks % 4 == 0;
			return words;
		}
		if (reg == 0x610 && done_after > 0) {
			done_after--;
			return 0;
		}
		return engine[reg / 4];
	}
	if (address == b->bluetooth.wrapper + 4) {
		return b->bluetooth.wcn3990 ? 0x10030000 : sw_low ? 0x20040000 : 0x20050000;
	}
	if (address >= b->clocks.gcc && address < b->clocks.gcc + 0x60000) {
		unsigned reg = (unsigned)(address - b->clocks.gcc);
		if (stuck_clock && reg == b->bluetooth.clocks[2]) {
			return 1u << 31;
		}
		if (clocks_off_until_voted && !voted() &&
		    (reg == b->bluetooth.clocks[0] || reg == b->bluetooth.clocks[1] || reg == b->bluetooth.clocks[2])) {
			return 1u << 31;
		}
		return clocks[reg / 4];
	}
	vm_offset_t pin = tlmm_address(address);
	if (pin) {
		if (b->bluetooth.wcn3990 && pin == model.base + 45 * 0x1000 + 4 && tx_pad_low) {
			tx_pad_low = false;
			return 0;
		}
		return tlmm_model_rd(pin);
	}
	if (address == b->rpmh.rsc) {
		return 0x00020000;
	}
	if (address >= rsc.base && address < rsc.base + 0x2a0) {
		return rsc_model_rd(address);
	}
	return spmi_model_rd(address);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	touches++;
	if (address >= b->bluetooth.serial_engine && address < b->bluetooth.serial_engine + 0x4000) {
		unsigned reg = (unsigned)(address - b->bluetooth.serial_engine);
		static const unsigned allowed[] = { 0x20, 0x24, 0x28, 0x48, 0x4c, 0x7c, 0x22c, 0x254, 0x258,
		    0x25c, 0x260, 0x264, 0x268, 0x26c, 0x270, 0x280, 0x284, 0x288, 0x28c, 0x294,
		    0x2a4, 0x2a8, 0x2ac, 0x600, 0x604, 0x614, 0x618, 0x630, 0x634, 0x644, 0x648,
		    0x700, 0x80c, 0x810, 0x814, 0xc44, 0xd44, 0xe18, 0xe1c, 0xe30 };
		bool known = false;
		for (unsigned i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
			known |= allowed[i] == reg;
		}
		CHECK(known, "write to defined GENI register %#x", reg);
		if (reg == 0x618) {
			engine[0x610 / 4] &= ~value;
		} else if (reg == 0x648) {
			engine[0x640 / 4] &= ~value;
		} else if (reg == 0x600) {
			CHECK(value == 1u << 27, "UART TX opcode");
			tx_size = 0;
			tx_starts++;
		} else if (reg == 0x604) {
			CHECK(value == 1u << 2 || value == 1u << 1, "TX cancel or abort");
			m_cancels += value == 1u << 2;
			engine[0x610 / 4] |= value == 1u << 2 ? 1u << 4 : 1u << 5;
			fifo_words = 0;
		} else if (reg == 0x630) {
			CHECK(value == ((1u << 27) | (b->bluetooth.wcn3990 && power_pulses == 2 ? 1u << 7 : 0)),
			    "UART RX opcode and RFR parameter");
			if (baud_commands) {
				CHECK(engine[0x2ac / 4] == 0x80000002, "RTS held inactive while arming RX at the new rate");
			}
			engine[reg / 4] = value;
			CHECK(!(engine[0x40 / 4] & (1u << 12)), "previous RX sequencer stopped before starting the next command");
			engine[0x40 / 4] |= 1u << 12;
			read_starts++;
		} else if (reg == 0x634) {
			CHECK(value == 1u << 2 || value == 2, "RX cancel or cleanup abort");
			rx_cancels += value == 1u << 2;
			if (!cepheus_rx_cancel_timeout || value == 2) {
				engine[0x40 / 4] &= ~(1u << 12);
			}
			engine[reg / 4] = value;
		} else if (reg == 0x700) {
			CHECK(fifo_words < 16, "a word written to a full TX FIFO");
			fifo_words++;
			for (unsigned i = 0; i < 4 && tx_size < engine[0x270 / 4]; i++) {
				CHECK(tx_size < sizeof(tx), "TX buffer bounds");
				if (tx_size < sizeof(tx)) {
				tx[tx_size++] = (uint8_t)(value >> fifo_byte_start(0x260, i));
				}
			}
			if (tx_size == engine[0x270 / 4]) {
				peer();
			}
		} else {
			engine[reg / 4] = value;
		}
		return;
	}
	if (address >= b->clocks.gcc && address < b->clocks.gcc + 0x60000) {
		unsigned reg = (unsigned)(address - b->clocks.gcc);
		if (reg == b->bluetooth.vote_register || (reg >= b->bluetooth.clock_source && reg <= b->bluetooth.clock_source + 16)) {
			clocks[reg / 4] = reg == b->bluetooth.clock_source && !rcg_stuck ? value & ~1u : value;
		} else {
			unexpected++;
		}
		return;
	}
	vm_offset_t pin = tlmm_address(address);
	if (pin) {
		if (b->bluetooth.enable_gpio >= 0 && pin == model.base + (unsigned)b->bluetooth.enable_gpio * 0x1000 + 4 && value == 2) {
			CHECK(power_steps == (cepheus_rf_missing ? 4u : 5u), "all supplies and available RF clock voted before BT_EN");
			CHECK(model.cfg[b->bluetooth.enable_gpio] == 0x201, "GPIO output, pull-down, 2 mA");
			if (b->bluetooth.wcn3990) {
				CHECK(model.cfg[45] == 7 && model.input[45] && engine[0x48 / 4] == 0x601,
				    "TX at idle with 2400 baud and the active mux before BT_EN");
			}
			enable_assertions++;
		}
		if (cepheus_bad_mux && pin == model.base + 43 * 0x1000 && value == 4) {
			return;
		}
		tlmm_model_wr(pin, value);
		if (b->bluetooth.wcn3990 && pin == model.base + (unsigned)b->bluetooth.enable_gpio * 0x1000 + 4) {
			model.input[b->bluetooth.enable_gpio] = value == 2 && !stuck_enable_pad;
		}
		return;
	}
	if (address >= rsc.base && address < rsc.base + 0x2a0) {
		CHECK(in_return || rpmh_locks == 1, "RPMh serialized");
		if (address == rsc.base + 0x14 && (value & 1u << 24)) {
			for (unsigned i = 0; i < 16; i++) {
				if (!(rsc.enabled & 1u << i)) {
					continue;
				}
				CHECK(rpmh_count < 128, "vote trace fits");
				if (rpmh_count < 128) {
					votes[rpmh_count].address = rsc.address[i];
					votes[rpmh_count++].value = rsc.data[i];
				}
			}
			unsigned supply_count = b->bluetooth.wcn3990 ? 4 : b->bluetooth.supply_count;
			bool has_rf = b->bluetooth.wcn3990 ? !cepheus_rf_missing : b->bluetooth.rf_clock != NULL;
			if (power_steps < supply_count + has_rf) {
				unsigned i = power_steps++;
				uint32_t base = 0x40000 + i * 0x100;
				unsigned expected = i == supply_count ? 1 : b->bluetooth.wcn3990 ? cepheus_mv[i] : b->bluetooth.supply_mv[i];
				CHECK(rsc.address[0] == base + (i == supply_count ? 4 : 0), "supply/RF order %u", i);
				CHECK(rsc.data[0] == expected, "supply/RF value %u", i);
				rsc.deaf = cepheus_rf_timeout && i == supply_count;
				if (i != supply_count) {
					CHECK(rsc.address[1] == base + 4 && rsc.data[1] == 1, "supply enable");
					CHECK(rsc.enabled == ((b->bluetooth.qca6390 || b->bluetooth.wcn3990 || b->bluetooth.supplies[i][0] == 'L') ? 7u : 3u), "LDO HPM only");
					if (rsc.enabled == 7) {
						CHECK(rsc.address[2] == base + 8 && rsc.data[2] == 7, "HPM mode");
					}
				}
			} else if (cepheus_rf_timeout) {
				rsc.deaf = false;
			}
		}
		rsc_model_wr(address, value);
		return;
	}
	spmi_model_wr(address, value);
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { mappings++; return phys == unmapped ? 0 : phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys __unused, vm_size_t size __unused) { mappings++; return (vm_offset_t)DB - 0x4000; }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
/* Avoid collisions with the model headers' rsc/model variables. */
static int bt_test_dt_entry(DTEntry search, const char *path, DTEntry *entry);
static int bt_test_dt_property(DTEntry entry, const char *name, const void **value, unsigned *size);
#define SecureDTLookupEntry bt_test_dt_entry
#define SecureDTGetProperty bt_test_dt_property
#define CONFIG_BT_CEPHEUS 1
#include "board/bt_uart.c"
#undef SecureDTLookupEntry
#undef SecureDTGetProperty

static int
bt_test_dt_entry(DTEntry search, const char *path, DTEntry *entry)
{
	if (!strcmp(path, "/")) {
		*entry = (DTEntry)&board_serial;
		return kSuccess;
	}
	return SecureDTLookupEntry(search, path, entry);
}

static int
bt_test_dt_property(DTEntry entry, const char *name, const void **value, unsigned *size)
{
	if (entry == (DTEntry)&board_serial && !strcmp(name, "serial-number")) {
		*value = board_serial;
		*size = sizeof(board_serial);
		return kSuccess;
	}
	if (cepheus_live_rom && !cepheus_baud_silent && !strcmp(name, "mac-address-bluetooth0")) {
		*value = loader_mac;
		*size = sizeof(loader_mac);
		return kSuccess;
	}
	return SecureDTGetProperty(entry, name, value, size);
}

/* the RAM disks' files (board/image.c in the kernel): the model's firmware, in the directory the board names */
const uint8_t *
hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out)
{
	(void)disk_out;
	for (unsigned i = 0; i < 2; i++) {
		if (fw[i].there && strcmp(dir, b->bluetooth.firmware) == 0 && strcmp(name, fw[i].name) == 0) {
			*size = fw[i].size;
			return fw[i].file;
		}
	}
	return NULL;
}

/* the side Darwin talks to (board/bt_host.c): what it was handed, and an error to give back when asked to */
static const struct board_bt_controller *handed;
static int start_error;

int
board_bt_start(const struct board_bt_controller *controller)
{
	handed = controller;
	return start_error;
}

/* a scenario's resources in the command database: one of them not a regulator's (VRM), or not there at all */
static int odd_resource = -1;
static uint32_t odd_address;
static const char *odd_name;

static void
setup(const char *name)
{
	board = name;
	b = hakios_board();
	spmi.core = b->spmi.core;
	spmi.cnfg = b->spmi.cnfg;
	spmi.channels = b->spmi.channels;
	spmi.ee = b->spmi.ee;
	spmi.observer = b->spmi.observer + 0x10000 * spmi.ee;
	en.id = b->bluetooth.enable_ppid;
	en.reg[5] = 0x10;
	en.looked_at = pmic_looked;
	en.written = pmic_written;
	spmi_channel(3, &en, 3);
	spmi_channel(7, &en, spmi.ee);
	rsc.base = b->rpmh.rsc + b->rpmh.tcs_offset;
	tlmm_model_at(b->pins.tlmm);
	if (b->bluetooth.sw_ctrl >= 0) {
		model.input[b->bluetooth.sw_ctrl] = true;
	}
	static const unsigned dirty[] = { 0x22c, 0x254, 0x25c, 0x26c, 0x280, 0x2a4, 0x2a8, 0x2ac, 0x7c, 0xe18, 0x258 };
	for (unsigned i = 0; i < sizeof(dirty) / sizeof(dirty[0]); i++) {
		engine[dirty[i] / 4] = 1;
	}
	engine[0xe24 / 4] = (32u << 24) | (16u << 16);
	engine[0xe28 / 4] = (32u << 24) | (16u << 16);
	clocks[b->bluetooth.vote_register / 4] = (1u << b->bluetooth.votes[2]) | (1u << 30);
	empty();
	struct resource list[9];
	unsigned count = b->bluetooth.supply_count + (b->bluetooth.rf_clock ? 1u : 0u);
	for (unsigned i = 0; i < count; i++) {
		list[i] = (struct resource){ i == b->bluetooth.supply_count ? b->bluetooth.rf_clock : b->bluetooth.supplies[i],
		    0x40000 + 0x100 * i, NULL, 0 };
	}
	if (odd_resource >= 0) {
		list[odd_resource].address = odd_address != 0 ? odd_address : list[odd_resource].address;
		list[odd_resource].name = odd_name != NULL ? odd_name : list[odd_resource].name;
	}
	slave(0, 4, list, count);
}

static void
run(void)
{
	hakios_bt_uart_init();
	for (unsigned i = 0; i < 3000 && !logged("bt-uart: done"); i++) {
		usleep(1000);
	}
	CHECK(logged("bt-uart: done"), "worker finished: %s", log_text);
}

static void
quiesce(void)
{
	in_return = true;
	hakios_bt_uart_quiesce();
	in_return = false;
	CHECK(en.reg[0x44] == 0, "enable GPIO low");
	CHECK(clocks[b->bluetooth.vote_register / 4] == ((1u << b->bluetooth.votes[2]) | (1u << 30)), "preserved preexisting GCC votes");
	CHECK(!lock_at_return, "quiesce takes no locks");
	for (unsigned i = 0; i < 4; i++) {
		CHECK(model.cfg[b->bluetooth.uart_pins[i]] == (b->bluetooth.wcn3990 ? cepheus_initial_pins[i] : 0),
		    "UART pin restored");
	}
	if (b->bluetooth.sw_ctrl >= 0) {
		CHECK(!model.cfg[b->bluetooth.sw_ctrl], "sw-ctrl pin restored");
	}
	if (b->bluetooth.enable_gpio >= 0) {
		CHECK(!model.cfg[b->bluetooth.enable_gpio] && !model.io[b->bluetooth.enable_gpio], "BT_EN restored");
	}
	if (!rcg_stuck) {
		for (unsigned i = 0; i < 5; i++) {
			CHECK(!clocks[b->bluetooth.clock_source / 4 + i], "RCG restored");
		}
	}
	unsigned count = touches;
	hakios_bt_uart_quiesce();
	CHECK(count == touches, "quiesce is idempotent");
}

static void
cepheus_test(const char *scenario)
{
	setup("cepheus");
	CHECK(b->pins.tlmm == 0x03000000 && b->pins.offsets && b->pins.offsets[43] == 0x52b000 &&
	    b->pins.offsets[46] == 0x52e000, "SE13 is in the EAST tile");
	if (!strcmp(scenario, "cepheus_bad_db")) {
		invalid_db = true;
		boot_args = "bluetooth=1";
		run();
		CHECK(logged("mapping failed") && !power_pulses && !rpmh_count && !handed,
		    "bad AOP descriptor aborts before any vote");
		return;
	}
	if (!strcmp(scenario, "cepheus_inspect")) {
		boot_args = "bt=-1";
		hakios_bt_uart_init();
		for (unsigned i = 0; i < 1000 && !logged("bt-uart: done"); i++) usleep(1000);
		CHECK(logged("bt-uart: done") && mappings && touches && !rpmh_count && !power_pulses &&
		    !tx_commands && !handed && !spmi.writes, "inspection only");
		return;
	}
	CHECK(b->bluetooth.wcn3990 && b->bluetooth.enable_gpio < 0 && b->bluetooth.sw_ctrl == -1, "Mi 9 board table");
	CHECK(b->bluetooth.serial_engine == 0xc8c000 && b->bluetooth.wrapper == 0xcc0000 &&
	    b->bluetooth.uart_function == 1, "Mi 9 UART13 wiring");
	if (!strcmp(scenario, "cepheus_off")) {
		static const char *const off_args[] = { "", "bluetooth=0", "bt=1", "bt=2", "bluetooth=2" };

		for (unsigned i = 0; i < sizeof(off_args) / sizeof(off_args[0]); i++) {
			boot_args = off_args[i];
			hakios_bt_uart_init();
		}
		usleep(20000);
		CHECK(!touches && !mappings && !handed, "only bluetooth=1 powers Mi 9");
		return;
	}
	boot_args = "bluetooth=1 bt_fw=0";
	if (!strcmp(scenario, "cepheus_hwcg")) {
		clocks[b->bluetooth.clocks[1] / 4] = (1u << 31) | (1u << 1);
	}
	bool rail_off = !strcmp(scenario, "cepheus_rail_off");
	cepheus_rf_missing = !strcmp(scenario, "cepheus_rf_missing");
	cepheus_rf_timeout = !strcmp(scenario, "cepheus_rf_timeout");
	cepheus_bad_mux = !strcmp(scenario, "cepheus_bad_mux");
	cepheus_rx_cancel_timeout = !strcmp(scenario, "cepheus_rx_cancel_timeout");
	cepheus_wcn3998 = !strcmp(scenario, "cepheus_wcn3998");
	cepheus_baud_silent = !strcmp(scenario, "cepheus_baud_silent");
	cepheus_live_rom = cepheus_baud_silent || !strcmp(scenario, "cepheus_live_rom");
	cepheus_tx_stuck_high = !strcmp(scenario, "cepheus_tx_stuck_high");
	cepheus_s4a_missing = !strcmp(scenario, "cepheus_s4a_missing");
	garbled = !strcmp(scenario, "cepheus_loopback_garbled");
	silent = cepheus_tx_stuck_high;
	const struct resource resources[] = {
		{ "ldoa1", 0x40000, NULL, 0 }, { "ldoa7", 0x40100, NULL, 0 }, { "ldoc2", 0x40200, NULL, 0 },
		{ "ldoc11", 0x40300, NULL, 0 }, { "rfclka2", 0x40400, NULL, 0 },
	};
	empty();
	slave(0, 4, resources, cepheus_rf_missing ? 4 : 5);
	for (unsigned i = 0; i < 4; i++) {
		model.cfg[43 + i] = cepheus_initial_pins[i];
	}
	model.input[45] = true;
	stuck_enable_pad = false;
	if (!cepheus_s4a_missing) {
		cepheus_s4a.reg[4] = 3;
		cepheus_s4a.reg[5] = 0x0a;
		cepheus_s4a.reg[8] = 0x80;
		cepheus_s4a.reg[0x40] = (uint8_t)1800;
		cepheus_s4a.reg[0x41] = 1800 >> 8;
		cepheus_s4a.reg[0x46] = 0x80;
		spmi_channel(12, &cepheus_s4a, 0);
	}
	static const uint8_t ldo_subtypes[] = { 0x6b, 0x73, 0x6b, 0x7d };
	for (unsigned i = 0; i < sizeof(cepheus_ldo) / sizeof(cepheus_ldo[0]); i++) {
		cepheus_ldo[i].reg[4] = 4;
		cepheus_ldo[i].reg[5] = ldo_subtypes[i];
		cepheus_ldo[i].reg[8] = rail_off && i == 0 ? 0 : 0x80;
		cepheus_ldo[i].reg[0x40] = (uint8_t)cepheus_mv[i];
		cepheus_ldo[i].reg[0x41] = cepheus_mv[i] >> 8;
		cepheus_ldo[i].reg[0x46] = 0x80;
		spmi_channel(8 + i, &cepheus_ldo[i], 0);
	}
	cc_version = true;
	clocks_off_until_voted = true;
	fw[0].name = cepheus_live_rom ? "crbtfw32.tlv" : cepheus_wcn3998 ? "crbtfw21.tlv" : "crbtfw20.tlv";
	fw[1].name = cepheus_live_rom ? "crnv32.bin" : cepheus_wcn3998 ? "crnv21.bin" : "crnv20.bin";
	firmware_files();
	fw[0].file[16] = 0x0a;
	fw[0].file[17] = 0;
	fw[0].file[18] = cepheus_live_rom ? 2 : cepheus_wcn3998 ? 1 : 0;
	fw[0].file[19] = cepheus_live_rom ? 3 : 2;
	uint8_t *nvm = fw[1].file;
	const unsigned tag_set_size = 4 * 12 + 3 + 1 + 244 + 6;
	memset(nvm, 0, sizeof(fw[1].file));
	nvm[0] = 4;
	nvm[1] = (uint8_t)(tag_set_size + 4);
	nvm[2] = (tag_set_size + 4) >> 8;
	nvm[4] = 2;
	nvm[5] = (uint8_t)tag_set_size;
	nvm[6] = tag_set_size >> 8;
	nvm[8] = 17;
	nvm[10] = 3;
	nvm[20] = 0x82;
	nvm[21] = 0x55;
	nvm[22] = 0x11;
	nvm[23] = 27;
	nvm[25] = 1;
	nvm[35] = 1;
	nvm[36] = 0xff;
	nvm[38] = 244;
	nvm[292] = 2;
	nvm[294] = 6;
	fw[1].size = 8 + tag_set_size;
	fw[1].there = strcmp(scenario, "cepheus_missing_nvm") != 0;
	if (!strcmp(scenario, "cepheus_dfs")) {
		unsigned cmd = b->bluetooth.clock_source / 4;
		clocks[cmd + 0x14 / 4] = 1;
		clocks[cmd + 0x1c / 4] = 0x2601;
		clocks[cmd + 0x5c / 4] = 384;
		clocks[cmd + 0x9c / 4] = (~(15625u - 384)) & 0xffff;
	}
	run();
	CHECK(!en.writes && !pmic_reads && !se_reads_off && !model.elsewhere && !model.drove_wrong, "no SPMI GPIO traffic or unsafe MMIO");
	if (garbled || cepheus_bad_mux) {
		CHECK(loopbacks == 1 && !power_pulses && !enable_assertions && !handed && !rpmh_count && !spmi.transfers,
		    "isolated loopback or mux failure prevented controller power-up");
		CHECK(logged(garbled ? "GENI TX/RX loopback failed before BT_EN" : "gpio43 UART pin configuration failed"),
		    "early failure diagnosed");
		CHECK(!engine[0x22c / 4], "loopback disabled on failure");
		quiesce();
		return;
	}
	CHECK(!spmi.writes && (cepheus_rf_timeout ? !spmi.transfers : spmi.transfers >= 12), "PMIC LDO state checked through the observer");
	CHECK(logged("supply ldoa1 752 mV enable vote acknowledged"), "I/O rail acknowledgement logged");
	if (!cepheus_rf_timeout) {
		CHECK(logged(cepheus_s4a_missing ? "S4A fixed 1800 mV rail, PPID 0x11d readback unavailable" :
		    "S4A fixed 1800 mV rail, PPID 0x11d set 1800 mV status 0x80 enable 0x80 (in regulation)"),
		    "S4A observer outcome logged");
		CHECK(logged("supply ldoa7 PPID 0x146 1800 mV") && logged("supply ldoc11 PPID 0x54a 3312 mV"),
		    "both PMIC5 LDO subtypes recognized");
	}
	if (cepheus_rf_timeout) {
		CHECK(!enable_assertions && !power_pulses && !handed && logged("RF clock rfclka2 enable vote failed"),
		    "RF clock timeout prevents BT_EN and UART TX");
	} else if (rail_off) {
		CHECK(!enable_assertions && !power_pulses && !handed && logged("not ready"), "unregulated supply prevents BT_EN and UART TX");
	} else if (stuck_enable_pad) {
		CHECK(enable_assertions == 0 && !power_pulses && !handed,
		    "skipped without enable_gpio");
	} else if (cepheus_tx_stuck_high) {
		CHECK(power_pulses == 2 && !handed && logged("TX low sampled=0 idle after=1") &&
		    logged("no answer after Cherokee power pulses"), "pad stuck high distinguished from a GENI loopback failure");
	} else if (cepheus_baud_silent) {
		CHECK(baud_commands == 1 && baud_probes == 1 && !handed && !model.io[172] &&
		    logged("no successful HCI Read Local Version at 3000000 baud"), "unconfirmed baud change prevents handoff");
	} else if (fw[1].there) {
		static const uint8_t derived_mac[] = { 0xb6, 0xb9, 0x3b, 0x17, 0xf0, 0x0c };
		const uint8_t *mac = cepheus_live_rom ? loader_mac : derived_mac;
		bool dfs = !strcmp(scenario, "cepheus_dfs");

		CHECK(enable_assertions == 0 && handed != NULL && tx_commands == 1, "Cherokee ROM and Darwin handoff");
		CHECK(handed && handed->baud == (dfs ? 115200u : 3000000u) &&
		    !memcmp(handed->address, mac, 6), "handed off the selected MAC and verified host baud");
		CHECK(baud_commands == !dfs && baud_probes == !dfs, "rate command and verification for non-DFS clock");
		CHECK(handed && handed->firmware_loaded, "Mi 9 firmware handoff advertised after initialization");
		CHECK(nvm[20] == 0x82 && nvm[21] == 0x55 && nvm[22] == 0x11 && nvm[35] == 1, "source NVM left intact");
		nvm[20] = 2;
		nvm[cepheus_live_rom ? 21 : 22] = 0;
		nvm[35] = 0;
		for (unsigned i = 0; i < 6; i++) {
			nvm[304 + i] = mac[5 - i];
		}
		for (unsigned i = 0; i < 2; i++) {
			CHECK(fw[i].got == fw[i].size && !memcmp(fw[i].file, fw[i].came, fw[i].size), "firmware file %u sent in full", i);
		}
		CHECK(logged(fw[0].name) && logged(fw[1].name), "firmware downloads logged");
		if (cepheus_live_rom && handed != NULL) {
			static const uint8_t stream[] = { 0xfe, 0xfd, 0xfc, 4, 0xff, 1, 0xfe };
			static const uint8_t reset[] = { 1, 3, 0x0c, 0 };
			static const uint8_t complete[] = { 4, 0x0e, 4, 1, 3, 0x0c, 0 };
			static const uint8_t discovery[] = {
				4, 0x3e, 15, 2, 1, 4, 1, 0xfc, 0xfd, 0xfe, 4, 5, 6, 3, 2, 9, 'K', 0xc0,
				0xfd,
				4, 0x0f, 4, 0, 1, 1, 4,
				4, 0x01, 1, 0,
			};
			uint8_t packet[sizeof(discovery)];

			memcpy(rx, stream, sizeof(stream));
			rx_pos = 0;
			rx_size = sizeof(stream);
			CHECK(handed->receive(packet, sizeof(packet), 5) == 4 && !memcmp(packet, stream + 3, 4) &&
			    ibs_acks == 1 && !logged("out of step"), "IBS stripped at packet boundaries without losing the next H4 event");
			darwins_turn = true;
			CHECK(handed->send(reset, sizeof(reset)) == 0 && tx_size == sizeof(reset) && !memcmp(tx, reset, sizeof(reset)),
			    "Darwin Reset traverses GENI");
			CHECK(handed->receive(packet, sizeof(packet), 5) == sizeof(complete) &&
			    !memcmp(packet, complete, sizeof(complete)) && ibs_acks == 2, "peer Reset completion survives IBS wake");
			memcpy(rx, discovery, sizeof(discovery));
			rx_pos = 0;
			rx_size = sizeof(discovery);
			CHECK(handed->receive(packet, sizeof(packet), 5) == 18 && !memcmp(packet, discovery, 18),
			    "legacy scan response retains data, RSSI and embedded IBS byte values");
			CHECK(handed->receive(packet, sizeof(packet), 5) == 7 && !memcmp(packet, discovery + 19, 7) &&
			    ibs_acks == 3, "Inquiry Status survives a wake between coalesced events");
			CHECK(handed->receive(packet, sizeof(packet), 5) == 4 && !memcmp(packet, discovery + 26, 4),
			    "Inquiry Complete stays separate from preceding event");
			darwins_turn = false;
			CHECK(handed->chip_id == 0x40010320, "GETVER SoC ID available to Darwin");
		}
		CHECK(logged("active gpio43 CTS cfg 0x4 function 1") && logged("CTS_N=0 RFR_N=0 (0 = asserted)") &&
		    logged("Cherokee GETVER reply received"), "active mux, flow and ROM response logged");
		CHECK(logged("TX idle high during 5 ms guard") && logged("TX low sampled=1 idle after=1"), "TX pad behavior logged");
		if (cepheus_rx_cancel_timeout) {
			CHECK(logged("RX abort completed after cancel timeout"), "abort fallback logged");
		}
	} else {
		CHECK(!handed && !model.io[172] && logged("bring-up stopped; powering down"), "missing NVM prevents handoff");
	}
	if (cepheus_rf_missing) {
		CHECK(logged("RF clock rfclka2 absent from command database"), "missing clock logged");
	} else if (!cepheus_rf_timeout) {
		CHECK(logged("RF clock rfclka2 enable vote acknowledged"), "clock acknowledgement logged");
	}
	quiesce();
	CHECK(rpmh_count == (cepheus_rf_missing ? 16u : 18u), "four LDO and available RF clock votes on, then off");
	if (!cepheus_rf_missing) {
		CHECK(votes[12].address == 0x40404 && votes[12].value == 1 &&
		    votes[13].address == 0x40404 && !votes[13].value, "RF clock enabled and released at VRM +4");
	}
	for (unsigned i = 0; i < 4; i++) {
		unsigned vote = (cepheus_rf_missing ? 12 : 14) + i;
		CHECK(votes[vote].address == 0x40304 - i * 0x100 && !votes[vote].value, "rail disabled in reverse order");
	}
}

int
main(int argc, char **argv)
{
	static const char *const scenarios[] = { "cepheus_bad_db", "cepheus_inspect", "cepheus_full", "cepheus_off", "cepheus_missing_nvm", "cepheus_dfs",
	    "cepheus_rail_off", "cepheus_rf_missing", "cepheus_rf_timeout", "cepheus_bad_mux", "cepheus_rx_cancel_timeout",
	    "cepheus_loopback_garbled", "cepheus_tx_stuck_high", "cepheus_s4a_missing", "cepheus_wcn3998", "cepheus_live_rom",
	    "cepheus_baud_silent", "cepheus_hwcg" };
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			puts(scenarios[i]);
		}
		return 0;
	}
	const char *scenario = argv[1];
	if (!freopen("/dev/null", "w", stdout)) { return 2; }
	if (!strncmp(scenario, "cepheus_", 8)) {
		cepheus_test(scenario);
		fprintf(stderr, "%-20s %s\n", scenario, failures ? "FAILED" : "ok");
		return failures ? 1 : 0;
	}
	return 2;
}
