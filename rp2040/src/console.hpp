/**
 * @file console.hpp
 * @brief Line commands on the RP2040 USB console (diagnostics / PC tools).
 *
 * Commands (one per line, answers as CSV lines, see data_storage.hpp):
 *   help
 *   arc_list                                      archive channels with first / last record
 *   arc_dump <key> [raw|hour|day] [hours] [dev]   last <hours> (default 24) of one level
 *   arc_range <key> <raw|hour|day> <from_ts> <to_ts> [dev]
 *   arc_stop                                      abort a running dump
 * dev = DevAddr hex or "*" (default: every device with this key).
 */
#ifndef CONSOLE_HPP
#define CONSOLE_HPP

/** Read pending console input (non-blocking, bounded) and run complete lines.
 *  Call from the core 1 loop with g_comm_mutex held (commands read LittleFS). */
void console_poll(void);

#endif // CONSOLE_HPP
