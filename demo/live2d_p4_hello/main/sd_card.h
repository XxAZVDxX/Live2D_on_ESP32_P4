#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mount the SD card at /sdcard. Safe to call more than once; returns false when
 * no card answered (the demo then runs with the background only). */
bool sd_card_mount(void);

/* True when the card is mounted and usable. */
bool sd_card_mounted(void);

#ifdef __cplusplus
}
#endif
