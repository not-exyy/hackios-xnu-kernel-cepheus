/* SPDX-License-Identifier: APSL-2.0 */
/* Xiaomi Mi 9 bottom speaker. The sound worker owns this interface. */
#ifndef HAKIOS_CS35L41_CEPHEUS_H
#define HAKIOS_CS35L41_CEPHEUS_H

#include <stdbool.h>
#include <stdint.h>

/* Preserve the donor's 3 dB of headroom even at the loudest volume. */
#define HAKIOS_CS35L41_MIN_BELOW 24u   /* eighths of a dB */

void hakios_cs35l41_init(void);        /* speaker_probe=1 pins only, 2 temporary reset and ID */
bool hakios_cs35l41_prepare(void);     /* identify B0, apply trims, leave powered down and muted */
bool hakios_cs35l41_start(void);       /* only with the QUAT MI2S clock running */
bool hakios_cs35l41_volume(uint32_t below, uint32_t step_ms);
bool hakios_cs35l41_healthy(void);
void hakios_cs35l41_tone_status(void); /* one read-only snapshot during sound=3 */
uint32_t hakios_cs35l41_monitor(bool tell);
bool hakios_cs35l41_muted(void);
void hakios_cs35l41_stop(void);        /* before stopping MI2S */
void hakios_cs35l41_quiesce(void);     /* final shutdown, no sleeping */

#endif /* HAKIOS_CS35L41_CEPHEUS_H */
