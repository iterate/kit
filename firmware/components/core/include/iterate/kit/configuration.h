#ifndef ITERATE_KIT_CONFIGURATION_H
#define ITERATE_KIT_CONFIGURATION_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  /*
   * Capacities include the trailing NUL. Wi-Fi fields mirror protocol limits;
   * the remaining fields are explicit firmware policy bounds, so decoding
   * never allocates. URL endpoint capacities account for replacing "https"
   * with "wss" and adding the fixed path, not arbitrary URL rewriting.
   */
  ITERATE_KIT_CONFIGURATION_HEADER_SIZE = 16,
  ITERATE_KIT_WIFI_SSID_CAPACITY = 33,
  ITERATE_KIT_WIFI_PASSWORD_CAPACITY = 65,
  ITERATE_KIT_WIFI_MAX_NETWORKS = 8,
  ITERATE_KIT_OS_BASE_URL_CAPACITY = 129,
  ITERATE_KIT_PROJECT_ID_CAPACITY = 65,
  ITERATE_KIT_PROJECT_API_KEY_CAPACITY = 129,
  /* A mind board's OAuth client: Kit's client metadata document URL. */
  ITERATE_KIT_OAUTH_CLIENT_ID_CAPACITY = 193,
  /* An OAuth token of a mind's issuer, `<user id>:<grant id>:<secret>`. */
  ITERATE_KIT_OAUTH_TOKEN_CAPACITY = 161,
  /* "https://" (8) becomes "wss://" (6) and "/api" (4) is appended: two
   * bytes more than the base URL. */
  ITERATE_KIT_ITX_WEBSOCKET_URL_CAPACITY =
      ITERATE_KIT_OS_BASE_URL_CAPACITY + 2,
};

/**
 * How the board voices its connection status (iterate/kit/announcer.h): the
 * image's optional status-voice field, a short name Kit Flasher's "Status
 * voice" writes. An image without the field (every image written before it
 * existed) or with a name this firmware does not know sings Greensleeves, so a
 * newer flash tool can never leave an older board unprovisioned.
 */
enum iterate_kit_status_voice {
  ITERATE_KIT_STATUS_VOICE_GREENSLEEVES = 0,
  ITERATE_KIT_STATUS_VOICE_DAISY_BELL,
  ITERATE_KIT_STATUS_VOICE_AULD_LANG_SYNE,
  ITERATE_KIT_STATUS_VOICE_LASS_OF_AUGHRIM,
  ITERATE_KIT_STATUS_VOICE_SPOKEN,
  ITERATE_KIT_STATUS_VOICE_OFF,
};

/**
 * WHICH PLATFORM THE BOARD BELONGS TO. An image names one of two:
 *
 *   PROJECT  the old platform (os.iterate.com): a project id and a personal
 *            access token with no expiry, presented as it is.
 *   MIND     a mind (iterate/core): the mind's platform origin
 *            (`https://iterate.<domain>`) in `os_base_url`, an OAuth client id
 *            and a refresh token of the person who set the board up. The board
 *            trades the refresh token for an access token at the mind's
 *            issuer (iterate/kit/token_refresh.h) before each upgrade.
 *
 * An image with both sets, or with neither set whole, is refused.
 */
enum iterate_kit_configuration_platform {
  ITERATE_KIT_CONFIGURATION_PLATFORM_PROJECT = 0,
  ITERATE_KIT_CONFIGURATION_PLATFORM_MIND,
};

struct iterate_kit_wifi_network {
  char ssid[ITERATE_KIT_WIFI_SSID_CAPACITY];
  char password[ITERATE_KIT_WIFI_PASSWORD_CAPACITY];
};

/**
 * Fixed-capacity, NUL-terminated boot configuration. The decoder allocates no
 * memory and clears every field on every error, so callers never observe a
 * partially decoded credential set. Treat these fields as secrets: this type
 * provides integrity/shape validation, not encryption or authentication of the
 * flash image.
 */
struct iterate_kit_configuration {
  char wifi_ssid[ITERATE_KIT_WIFI_SSID_CAPACITY];
  char wifi_password[ITERATE_KIT_WIFI_PASSWORD_CAPACITY];
  /** All configured Wi-Fi networks (slot 0 mirrors wifi_ssid/wifi_password). */
  struct iterate_kit_wifi_network wifi_networks[ITERATE_KIT_WIFI_MAX_NETWORKS];
  /** Number of populated entries in `wifi_networks` (1..ITERATE_KIT_WIFI_MAX_NETWORKS). */
  uint8_t wifi_network_count;
  char os_base_url[ITERATE_KIT_OS_BASE_URL_CAPACITY];
  char project_id[ITERATE_KIT_PROJECT_ID_CAPACITY];
  char project_api_key[ITERATE_KIT_PROJECT_API_KEY_CAPACITY];
  /** MIND only: the OAuth client the person authorized for this board. */
  char oauth_client_id[ITERATE_KIT_OAUTH_CLIENT_ID_CAPACITY];
  /** MIND only: the refresh token Kit wrote. The board keeps the newer one
   *  each refresh returns in its own storage (provisioning.h). */
  char oauth_refresh_token[ITERATE_KIT_OAUTH_TOKEN_CAPACITY];
  /** An `enum iterate_kit_configuration_platform`. */
  uint8_t platform;
  /** An `enum iterate_kit_status_voice`, one byte so the struct stays small. */
  uint8_t status_voice;
};

enum iterate_kit_configuration_error {
  ITERATE_KIT_CONFIGURATION_OK = 0,
  ITERATE_KIT_CONFIGURATION_INVALID_ARGUMENT,
  ITERATE_KIT_CONFIGURATION_TRUNCATED,
  ITERATE_KIT_CONFIGURATION_INVALID_MAGIC,
  ITERATE_KIT_CONFIGURATION_UNSUPPORTED_VERSION,
  ITERATE_KIT_CONFIGURATION_CHECKSUM_MISMATCH,
  ITERATE_KIT_CONFIGURATION_MALFORMED_FIELD,
  ITERATE_KIT_CONFIGURATION_DUPLICATE_FIELD,
  ITERATE_KIT_CONFIGURATION_FIELD_TOO_LONG,
  ITERATE_KIT_CONFIGURATION_MISSING_FIELD,
  ITERATE_KIT_CONFIGURATION_INVALID_VALUE,
};

/**
 * Decodes one complete ITERKIT1 image (declared payload plus optional erased
 * partition padding). Unknown TLV tags are skipped for forward compatibility;
 * duplicate known tags and every malformed/truncated field are rejected.
 *
 * `image` is borrowed only during the call. On success every value has been
 * copied into `configuration`; on any failure the whole destination is zeroed.
 */
enum iterate_kit_configuration_error iterate_kit_configuration_decode(
    struct iterate_kit_configuration *configuration,
    const uint8_t *image,
    size_t image_size);

/**
 * Encodes a validated configuration into one complete ITERKIT1 image (16-byte
 * header + TLV payload, padded with 0xff to `image_capacity`). Matches
 * `src/firmware/config-image.ts` byte-for-byte with zero heap allocations.
 *
 * All provisioning transports (USB flasher, acoustic provisioning, future
 * SoftAP/BLE) share this single encoder so flash images are always consistent.
 * On failure `image` is filled with 0xff and `*encoded_size` (if non-NULL) is 0.
 */
enum iterate_kit_configuration_error iterate_kit_configuration_encode(
    const struct iterate_kit_configuration *configuration,
    uint8_t *image,
    size_t image_capacity,
    size_t *encoded_size);

/** The status-voice field's name for `voice` ("greensleeves", "off", ...). */
const char *iterate_kit_status_voice_name(enum iterate_kit_status_voice voice);

/**
 * Converts a validated HTTP(S) OS base URL to the corresponding WS(S) `/api`
 * endpoint in caller-owned storage. That is the OS's public endpoint: its OAuth
 * gate resolves the blob's key, sent as `Authorization: Bearer` on the
 * upgrade, before the first Cap'n Web frame. The destination is cleared on
 * error.
 * Source and destination may not alias because an in-place prefix contraction
 * would make partial failure semantics ambiguous.
 */
enum iterate_kit_configuration_error
iterate_kit_configuration_build_itx_websocket_url(
    const char *os_base_url,
    char *destination,
    size_t destination_capacity);

#ifdef __cplusplus
}
#endif

#endif
