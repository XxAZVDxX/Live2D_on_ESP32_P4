/* Minimal stand-in for the application's SD card module.
 *
 * The renderer only uses four of the real module's many functions. It calls
 * storage_sd_acquire() before each multi-file read so the application can hand
 * the card over to a USB host between reads. This demo never does that, so
 * acquire() is a "is the card mounted?" check and release() is a no-op.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mount the SD card as FAT at /sdcard. Returns true when mounted. */
bool storage_init(void);

bool storage_is_mounted(void);

/* Non-blocking reservation around a multi-file read. Returns false when the
 * card is unavailable, in which case the caller must do nothing at all. */
bool storage_sd_acquire(void);

void storage_sd_release(void);

#ifdef __cplusplus
}
#endif
