/*
 * tcalldash — boot diagnostics that survive a power cut.
 *
 * On this board the battery path is only alive for a few seconds until the
 * IP5306 boost is latched. A normal log dies with the power, so every start
 * bumps a counter in NVS and a watchdog task writes "alive" five seconds
 * later: boots > alive means the last starts died before the rail was stable.
 */
#pragma once

#include <stdint.h>

/* Call once, after nvs_boot(): increments the boot counter. */
void diag_init(void);

/* Written ~5 s after start by the power task. */
void diag_alive_mark(void);

uint32_t diag_boots(void);
uint32_t diag_alive(void);
/* How many boots ago the last "alive" mark was written (0 = this boot). */
uint32_t diag_boots_since_alive(void);
