/* SM8150 v2 Venus preflight. Include after board/cmd_db.h and say().
 * Only examine the existing AOP command DB mapping. The presence of a
 * resource says nothing about its current vote, accessibility or owner.
 * No IO mapping, MMIO, RPMh transactions, resets or clock changes here. */
#ifndef CEPHEUS_VENUS_POWER_H
#define CEPHEUS_VENUS_POWER_H

/* Order matches the DTB paths checked by venus-power.py. A bit in the
 * result means absent, ambiguous, or unusable metadata. */
static const struct cmd_db_entry *
venus_power_find(const struct cmd_db_header *db, uint32_t size, const char *name, unsigned kind, unsigned *index)
{
	const struct cmd_db_entry *result = NULL;
	char id[8] = { 0 };
	for (unsigned j = 0; j < sizeof(id) && name[j]; j++)
		id[j] = name[j];
	for (unsigned s = 0; s < CMD_DB_SLAVES; s++) {
		if (db->slave[s].id != kind)
			continue;
		for (unsigned i = 0; i < db->slave[s].count; i++) {
			const struct cmd_db_entry *e = darwin_cmd_db_entry(db, size, s, i);
			if (!e)
				return NULL;
			if (memcmp(id, e->id, sizeof(id)))
				continue;
			if (result)
				return NULL;
			result = e;
			*index = s;
		}
	}
	return result;
}

static uint32_t
venus_power_survey(const struct cmd_db_header *db, uint32_t size)
{
	static const char *const names[] = {
		"cx.lvl", "mx.lvl", "mmcx.lvl",
		"SH5", "SH2", "SN15", "SN3", "CN0", "MM3", "MM2", "SH0", "MC0", "ACV"
	};
	enum { N = sizeof(names) / sizeof(*names) };
	uint32_t address[N] = { 0 }, bad = (1u << N) - 1;

	if (!db || size < sizeof(*db) || (uintptr_t)db % __alignof__(*db) || !darwin_cmd_db_valid(db))
		goto report;
	for (unsigned s = 0; s < CMD_DB_SLAVES; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		if (slave->id != CMD_DB_ARC && slave->id != CMD_DB_BCM)
			continue;
		if (slave->header_offset % __alignof__(struct cmd_db_entry) ||
		    slave->count > CMD_DB_MOST_ENTRIES ||
		    slave->header_offset + slave->count * sizeof(struct cmd_db_entry) > size - sizeof(*db))
			goto report;
	}
	for (unsigned i = 0; i < N; i++) {
		unsigned kind = i < 3 ? CMD_DB_ARC : CMD_DB_BCM;
		unsigned s = 0, len = 0;
		const struct cmd_db_entry *e = venus_power_find(db, size, names[i], kind, &s);
		if (!e || e->address >> 16 != kind || (e->address & 3))
			continue;
		const uint8_t *aux = darwin_cmd_db_data(db, size, s, e, &len);
		if (!aux)
			continue;
		address[i] = e->address;
		if (kind == CMD_DB_ARC) {
			if ((e->address & 15) || (len & 1) || len > 32)
				continue;
			/* LOW_SVS is 64 in cmd-db, 65 in regulator DT bindings.
			 * An ARC index is local to this rail. Never reuse another
			 * rail's index or mistake this lookup for a live vote. */
			unsigned count = 0, previous = 0, low = 0;
			for (unsigned j = 0; j < len / 2; j++) {
				unsigned level = aux[j * 2] | ((unsigned)aux[j * 2 + 1] << 8);
				if (j && !level)
					continue; /* trailing zero fill */
				if (count != j || (!j && level) || (j && level <= previous)) {
					low = 0;
					break;
				}
				if (!low && level >= 64)
					low = j;
				previous = level;
				count++;
			}
			if (!low)
				continue;
			say("venus-power: arc=%s addr=%#x levels=%u ge64_index=%u\n",
			    names[i], address[i], count, low);
		} else {
			if (len < 7)
				continue;
			uint32_t unit = aux[0] | ((uint32_t)aux[1] << 8) | ((uint32_t)aux[2] << 16) |
			    ((uint32_t)aux[3] << 24);
			unsigned width = aux[4] | ((unsigned)aux[5] << 8);
			/* ACV uses an enable mask, not a byte rate. */
			if (strcmp(names[i], "ACV") && (!unit || !width))
				continue;
			say("venus-power: bcm=%s addr=%#x unit=%u width=%u vcd=%u\n",
			    names[i], address[i], unit, width, (unsigned)aux[6]);
		}
		bad &= ~(1u << i);
	}
	for (unsigned i = 0; i < N; i++)
		for (unsigned j = 0; j < i; j++)
			if (address[i] && address[i] == address[j])
				bad |= (1u << i) | (1u << j);
report:
	say("venus-power: cmd_db_bytes=%u invalid_mask=%#x mmio=0 votes=0 resets=0\n", size, bad);
	return bad;
}
#endif
