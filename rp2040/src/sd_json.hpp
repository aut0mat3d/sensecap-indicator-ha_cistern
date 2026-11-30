/**
 * @file sd_json.hpp
 * @brief Shared parse buffer size and usage report for the SD card JSON files (decoder / device).
 *
 * Decoder and device files are parsed into a temporary heap document of SD_JSON_PARSE_DOC bytes
 * that is freed right after loading (no static RAM while running). Two can be alive at the same
 * time (a device file loads its decoder), so the peak heap need is 2 x SD_JSON_PARSE_DOC.
 * The ArduinoJson pool holds the parsed tree, not the file text: indentation costs nothing,
 * keys and strings cost their length + overhead. The usage report shows the headroom per file.
 */

#ifndef SD_JSON_HPP
#define SD_JSON_HPP

#include <ArduinoJson.h>
#include "debug_log.hpp"

#define SD_JSON_PARSE_DOC        8192   /* temporary parse buffer per decoder / device file */
#define SD_JSON_USAGE_WARN_PCT   75     /* warn when a file fills this much of the buffer */

/* Logs how much of the parse buffer a file needed; warns when the headroom gets small */
static inline void sd_json_report_usage(const char *what, const char *name, const JsonDocument &doc) {
    size_t used = doc.memoryUsage();
    size_t cap = doc.capacity();
    unsigned pct = cap ? (unsigned)(used * 100U / cap) : 100U;
    if (pct >= SD_JSON_USAGE_WARN_PCT) {
        LogSerial.printf("RP2040 Warning: %s '%s' JSON uses %u of %u B (%u %%) - parse buffer nearly full\r\n",
                         what, name, (unsigned)used, (unsigned)cap, pct);
    } else {
        LogSerial.printf("RP2040: %s '%s' JSON uses %u of %u B (%u %%)\r\n",
                         what, name, (unsigned)used, (unsigned)cap, pct);
    }
}

#endif // SD_JSON_HPP
