/**
 * @file screenshot.h
 * @brief Capture the active LVGL screen and stream it over the console as base64
 *        (RGB888). A host-side decoder turns the dump into a PNG. Debug/tooling
 *        helper, mainly to produce screen captures for documentation.
 *
 * @copyright © 2026, SenseCAP Cistern Extension
 */
#ifndef SCREENSHOT_H
#define SCREENSHOT_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Snapshot the active LVGL screen (RGB888) and print it to the console
 *        framed as SHOT_BEGIN / SHOT:<base64> / SHOT_END, with width, height,
 *        byte count and a CRC32 so the host decoder can verify the transfer.
 *
 * Runs the snapshot itself under the LVGL lock, then releases the lock before
 * the (slow) base64 streaming so the GUI is not blocked during the dump.
 *
 * @param step  pixel decimation: 1 = full resolution, 2 = every 2nd pixel
 *              (quarter the data, faster over the console), etc. Values < 1
 *              are treated as 1.
 * @return 0 on success, negative on error (lock, snapshot or allocation).
 */
int screenshot_dump_console(int step);

#ifdef __cplusplus
}
#endif

#endif /* SCREENSHOT_H */
