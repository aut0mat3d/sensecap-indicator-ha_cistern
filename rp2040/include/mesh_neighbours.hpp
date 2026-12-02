/**
 * @file mesh_neighbours.hpp
 * @brief Bounded mesh NEIGHBOUR archive on the RP2040.
 *
 * The ESP32 forwards NEIGHBOUR observations (PKT_TYPE_NEIGHBOUR_OBS, 0x48): at what RSSI/SNR a
 * given mesh node hears a given sensor. This module keeps a small in-RAM table keyed by
 * (src_node, dev_addr) and persists a capped text snapshot to LittleFS Partition 2 so the mesh
 * topology survives a reboot. Writes are infrequent (dirty flag + min interval) and done from
 * loop1 under g_comm_mutex, never from the packet handler, so the UART link is never blocked.
 *
 * @copyright © 2026, SenseCAP Cistern Extension
 */

#ifndef MESH_NEIGHBOURS_HPP
#define MESH_NEIGHBOURS_HPP

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Max (src_node, sensor) pairs tracked; a handful of nodes × a handful of sensors. */
#define MESH_NEIGH_MAX 24

/** Load the persisted snapshot into RAM (call once at boot, after LittleFS is mounted). */
void mesh_neighbours_load(void);

/**
 * @brief Fold one observation into the table (cheap, no I/O; safe from the packet handler).
 * @param src_node Relaying node id the observation came from.
 * @param dev_addr Sensor the node hears.
 * @param rssi     dBm (int8 as carried in the beacon).
 * @param snr      dB.
 * @param utc      Observation time (0 if unknown).
 */
void mesh_neighbours_record(uint16_t src_node, uint32_t dev_addr, int8_t rssi, int8_t snr, uint32_t utc);

/**
 * @brief Persist the snapshot if it changed and the min interval has elapsed. Call from loop1
 *        with g_comm_mutex held (LittleFS access). Non-blocking: one small rewrite at most.
 * @param now_ms Monotonic millisecond tick.
 */
void mesh_neighbours_tick(uint32_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* MESH_NEIGHBOURS_HPP */
