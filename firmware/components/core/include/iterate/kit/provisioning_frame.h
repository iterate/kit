#ifndef ITERATE_KIT_PROVISIONING_FRAME_H
#define ITERATE_KIT_PROVISIONING_FRAME_H

#include "iterate/kit/configuration.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Fixed-64-byte framed provisioning transport (used over acoustic ggwave, and
 * usable over any other small-MTU channel).
 *
 * Wire layout of one 64-byte frame:
 *   byte 0:    0xA2 (magic + version)
 *   byte 1:    session_id (random u8 per transmit attempt; drops stale chunks)
 *   byte 2:    (seq << 4) | total_chunks  (seq: 0..7, total: 1..8)
 *   byte 3:    data_len (1..58)
 *   bytes 4-5: CRC-16/CCITT (u16 LE) over bytes 0..3 + data[0..data_len]
 *   bytes 6..: data[0..data_len], zero-padded to 64 bytes
 *
 * Reassembled compact payload layout (length-prefixed UTF-8 strings):
 *   u8 ssid_len | ssid | u8 pass_len | pass | u8 mind_len | mind_host |
 *   u8 token_len | oauth_refresh_token | u8 client_id_len | oauth_client_id
 */
enum {
  ITERATE_KIT_PROVISIONING_FRAME_MAGIC = 0xA2,
  /** Compact 1-chunk Add-Wi-Fi command: `u8 ssid_len | ssid | u8 pass_len | pass`. */
  ITERATE_KIT_PROVISIONING_WIFI_ADD_MAGIC = 0xA3,
  ITERATE_KIT_PROVISIONING_WIFI_LRU_SLOTS = 5,
  ITERATE_KIT_PROVISIONING_FRAME_BYTES = 64,
  ITERATE_KIT_PROVISIONING_FRAME_HEADER_BYTES = 6,
  ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA =
      ITERATE_KIT_PROVISIONING_FRAME_BYTES - ITERATE_KIT_PROVISIONING_FRAME_HEADER_BYTES,
  ITERATE_KIT_PROVISIONING_FRAME_MAX_CHUNKS = 8,
  ITERATE_KIT_PROVISIONING_FRAME_MAX_PAYLOAD =
      ITERATE_KIT_PROVISIONING_FRAME_MAX_CHUNKS * ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA,
};

enum iterate_kit_provisioning_frame_status {
  ITERATE_KIT_PROVISIONING_FRAME_IGNORED = 0,
  ITERATE_KIT_PROVISIONING_FRAME_CHUNK_ACCEPTED,
  ITERATE_KIT_PROVISIONING_FRAME_COMPLETE,
};

struct iterate_kit_provisioning_assembler {
  uint8_t magic;
  uint8_t session;
  uint8_t total;
  uint8_t mask;
  uint8_t last_seq;
  uint8_t chunks[ITERATE_KIT_PROVISIONING_FRAME_MAX_CHUNKS]
                [ITERATE_KIT_PROVISIONING_FRAME_MAX_DATA];
  uint8_t lens[ITERATE_KIT_PROVISIONING_FRAME_MAX_CHUNKS];
};

void iterate_kit_provisioning_assembler_reset(
    struct iterate_kit_provisioning_assembler *assembler);

/**
 * Feeds one decoded 64-byte frame.
 * - IGNORED: wrong magic, bad CRC-16, or duplicate chunk in the current session.
 * - CHUNK_ACCEPTED: valid new chunk stored; more chunks needed.
 * - COMPLETE: all chunks received, unpacked into `configuration` (zeroed on error).
 */
enum iterate_kit_provisioning_frame_status iterate_kit_provisioning_assembler_feed(
    struct iterate_kit_provisioning_assembler *assembler,
    const uint8_t frame[ITERATE_KIT_PROVISIONING_FRAME_BYTES],
    struct iterate_kit_configuration *configuration);

/** Encodes one 64-byte full-setup (0xA2) framed chunk. */
bool iterate_kit_provisioning_frame_build(
    uint8_t session,
    uint8_t seq,
    uint8_t total,
    const uint8_t *data,
    size_t data_len,
    uint8_t out_frame[ITERATE_KIT_PROVISIONING_FRAME_BYTES]);

/** Encodes one 64-byte Add-Wi-Fi (0xA3) framed chunk. */
bool iterate_kit_provisioning_wifi_add_frame_build(
    uint8_t session,
    uint8_t seq,
    uint8_t total,
    const uint8_t *data,
    size_t data_len,
    uint8_t out_frame[ITERATE_KIT_PROVISIONING_FRAME_BYTES]);

/**
 * Inserts `(ssid, password)` at Wi-Fi slot 0 (most recently used), deduplicates
 * any prior occurrence of `ssid`, shifts remaining entries down, and ages out
 * the least-recently-used slot beyond `max_slots` (clamped to 1..MAX_NETWORKS).
 * Preserves Mind OAuth credentials and all other fields untouched.
 */
bool iterate_kit_configuration_add_wifi_lru(
    struct iterate_kit_configuration *configuration,
    const char *ssid,
    const char *password,
    uint8_t max_slots);

#ifdef __cplusplus
}
#endif

#endif
