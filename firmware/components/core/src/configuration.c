#include "iterate/kit/configuration.h"

#include <stdbool.h>
#include <string.h>

/*
 * Kit's one encoder (src/firmware/config-image.ts) writes this small versioned
 * TLV image, from the flashing page and from its CLI. Firmware treats flash as
 * untrusted: interrupted writes, stale tools, and accidental
 * corruption must yield one classified boot error, never a partially usable
 * mixture of credentials. Decoding is allocation-free and transactional from
 * the caller's perspective: every failure clears the entire destination.
 *
 * CRC32 detects transfer/storage corruption; it is not a MAC and does not make
 * the key safe against someone who can read or rewrite flash. On the old
 * platform the key field carries a project-scoped personal access token minted
 * by `grants.mint` for the person who set the board up (itx_mount.h); on a
 * mind, a refresh token of that person's grant (configuration.h).
 */
enum {
  CONFIGURATION_FIELD_HEADER_SIZE = 3,
  CONFIGURATION_FIELD_WIFI_SSID = 1,
  CONFIGURATION_FIELD_WIFI_PASSWORD = 2,
  CONFIGURATION_FIELD_OS_BASE_URL = 3,
  CONFIGURATION_FIELD_PROJECT_ID = 4,
  CONFIGURATION_FIELD_PROJECT_API_KEY = 5,
  CONFIGURATION_FIELD_STATUS_VOICE = 6,
  CONFIGURATION_FIELD_OAUTH_CLIENT_ID = 7,
  CONFIGURATION_FIELD_OAUTH_REFRESH_TOKEN = 8,
  /* Repeatable fallback Wi-Fi network: u8 ssid_len | ssid | password. */
  CONFIGURATION_FIELD_WIFI_NETWORK = 9,
};

/* Indexed by enum iterate_kit_status_voice; Kit's encoder (src/firmware/config-image.ts) writes these. */
static const char *const status_voice_names[] = {
  "greensleeves", "daisy-bell", "auld-lang-syne", "lass-of-aughrim", "spoken", "off",
};

const char *iterate_kit_status_voice_name(enum iterate_kit_status_voice voice) {
  return (size_t)voice < sizeof(status_voice_names) / sizeof(status_voice_names[0])
             ? status_voice_names[voice]
             : "unknown";
}

/* A name this firmware does not know is the default, not an error (see the enum). */
static uint8_t decode_status_voice(const uint8_t *value, size_t length) {
  for (size_t i = 0; i < sizeof(status_voice_names) / sizeof(status_voice_names[0]); i++) {
    if (strlen(status_voice_names[i]) == length && memcmp(status_voice_names[i], value, length) == 0) {
      return (uint8_t)i;
    }
  }
  return ITERATE_KIT_STATUS_VOICE_GREENSLEEVES;
}

static const uint8_t configuration_magic_prefix[] = {
  'I', 'T', 'E', 'R', 'K', 'I', 'T',
};

static uint32_t read_u32_le(const uint8_t *bytes) {
  return (uint32_t)bytes[0] |
      ((uint32_t)bytes[1] << 8U) |
      ((uint32_t)bytes[2] << 16U) |
      ((uint32_t)bytes[3] << 24U);
}

static uint16_t read_u16_le(const uint8_t *bytes) {
  return (uint16_t)((uint16_t)bytes[0] |
      ((uint16_t)bytes[1] << 8U));
}

static uint32_t configuration_crc32(
    const uint8_t *bytes, size_t length) {
  /*
   * Use the standard reflected CRC-32 polynomial explicitly rather than
   * depending on a platform peripheral/library. This keeps the image format
   * byte-for-byte identical in browser/CLI host tests and on every ESP target;
   * configuration images are tiny enough that a table would waste flash.
   */
  uint32_t crc = UINT32_C(0xffffffff);
  size_t index;
  for (index = 0U; index < length; ++index) {
    unsigned int bit;
    crc ^= bytes[index];
    for (bit = 0U; bit < 8U; ++bit) {
      const uint32_t least_significant_bit = crc & UINT32_C(1);
      crc = (crc >> 1U) ^
          (least_significant_bit != 0U
              ? UINT32_C(0xedb88320)
              : UINT32_C(0));
    }
  }
  return crc ^ UINT32_C(0xffffffff);
}

static enum iterate_kit_configuration_error fail(
    struct iterate_kit_configuration *configuration,
    enum iterate_kit_configuration_error error) {
  if (configuration != NULL) {
    /*
     * Credentials are an all-or-nothing set. Leaving fields decoded before a
     * bad trailing TLV would invite callers to accidentally connect with a
     * stale/partial identity and makes postmortems depend on parser position.
     */
    memset(configuration, 0, sizeof(*configuration));
  }
  return error;
}

static enum iterate_kit_configuration_error copy_field(
    char *destination,
    size_t capacity,
    const uint8_t *value,
    size_t length,
    bool allow_empty) {
  if ((!allow_empty && length == 0U) ||
      memchr(value, '\0', length) != NULL) {
    /*
     * Embedded NULs would make validation and later C-string consumers see
     * different values. Open Wi-Fi is the sole deliberately empty known field;
     * every identity/endpoint must remain non-empty.
     */
    return ITERATE_KIT_CONFIGURATION_INVALID_VALUE;
  }
  if (length >= capacity) {
    return ITERATE_KIT_CONFIGURATION_FIELD_TOO_LONG;
  }
  memcpy(destination, value, length);
  destination[length] = '\0';
  return ITERATE_KIT_CONFIGURATION_OK;
}

static bool valid_base_url(const char *value) {
  const char *host;
  const char *cursor;
  if (strncmp(value, "https://", sizeof("https://") - 1U) == 0) {
    host = value + sizeof("https://") - 1U;
  } else if (strncmp(
                 value, "http://", sizeof("http://") - 1U) == 0) {
    host = value + sizeof("http://") - 1U;
  } else {
    return false;
  }
  if (*host == '\0') {
    return false;
  }
  for (cursor = host; *cursor != '\0'; ++cursor) {
    const unsigned char character = (unsigned char)*cursor;
    if (character <= 0x20U ||
        character >= 0x7fU ||
        *cursor == '/' ||
        *cursor == '\\' ||
        *cursor == '@' ||
        *cursor == '?' ||
        *cursor == '#') {
      /*
       * Store only an origin-like base. Allowing paths, userinfo, fragments, or
       * escaped control characters would make the fixed `/api` endpoint
       * construction ambiguous and could redirect credentials unexpectedly.
       */
      return false;
    }
  }
  return true;
}

/*
 * The field holds the project's id (`prj_<hex>`, as the Kit firmware page
 * writes it), and `projects.get` also accepts the project's slug, so this
 * mirrors the server's one-path-segment rule `/^[A-Za-z0-9_-]+$/` rather than
 * insisting on a `prj_` prefix: a board that refuses its own blob at boot
 * never dials and looks dead.
 */
static bool valid_project_id(const char *value) {
  const char *cursor;
  if (value[0] == '\0') {
    return false;
  }
  for (cursor = value; *cursor != '\0'; ++cursor) {
    const bool alpha_numeric =
        (*cursor >= 'a' && *cursor <= 'z') ||
        (*cursor >= 'A' && *cursor <= 'Z') ||
        (*cursor >= '0' && *cursor <= '9');
    if (!alpha_numeric && *cursor != '_' && *cursor != '-') {
      return false;
    }
  }
  return true;
}

static enum iterate_kit_configuration_error build_websocket_url(
    const char *os_base_url,
    const char *suffix,
    char *destination,
    size_t destination_capacity) {
  static const char secure_http_prefix[] = "https://";
  static const char insecure_http_prefix[] = "http://";
  static const char secure_websocket_prefix[] = "wss://";
  static const char insecure_websocket_prefix[] = "ws://";
  const char *host;
  const char *websocket_prefix;
  size_t websocket_prefix_size;
  size_t host_size;
  size_t suffix_size;
  size_t required_size;

  if (destination != NULL && destination_capacity > 0U) {
    /*
     * Clearing first is a deliberate failure contract: callers can log/use the
     * error without also remembering whether a previous successful URL remains
     * in this reusable boot buffer.
     */
    destination[0] = '\0';
  }
  if (os_base_url == NULL ||
      suffix == NULL ||
      destination == NULL ||
      destination_capacity == 0U ||
      os_base_url == destination) {
    return ITERATE_KIT_CONFIGURATION_INVALID_ARGUMENT;
  }
  if (!valid_base_url(os_base_url)) {
    return ITERATE_KIT_CONFIGURATION_INVALID_VALUE;
  }
  if (strncmp(
          os_base_url,
          secure_http_prefix,
          sizeof(secure_http_prefix) - 1U) == 0) {
    host = os_base_url + sizeof(secure_http_prefix) - 1U;
    websocket_prefix = secure_websocket_prefix;
    websocket_prefix_size =
        sizeof(secure_websocket_prefix) - 1U;
  } else {
    host = os_base_url + sizeof(insecure_http_prefix) - 1U;
    websocket_prefix = insecure_websocket_prefix;
    websocket_prefix_size =
        sizeof(insecure_websocket_prefix) - 1U;
  }
  host_size = strlen(host);
  suffix_size = strlen(suffix);
  if (host_size >
      SIZE_MAX - websocket_prefix_size - suffix_size - 1U) {
    /* Preserve the bound even on hosts where size_t is narrower/unusual. */
    return ITERATE_KIT_CONFIGURATION_FIELD_TOO_LONG;
  }
  required_size =
      websocket_prefix_size + host_size + suffix_size + 1U;
  if (required_size > destination_capacity) {
    return ITERATE_KIT_CONFIGURATION_FIELD_TOO_LONG;
  }

  memcpy(
      destination, websocket_prefix, websocket_prefix_size);
  memcpy(
      destination + websocket_prefix_size, host, host_size);
  memcpy(
      destination + websocket_prefix_size + host_size,
      suffix,
      suffix_size + 1U);
  return ITERATE_KIT_CONFIGURATION_OK;
}

enum iterate_kit_configuration_error
iterate_kit_configuration_build_itx_websocket_url(
    const char *os_base_url,
    char *destination,
    size_t destination_capacity) {
  return build_websocket_url(os_base_url, "/api", destination, destination_capacity);
}

enum iterate_kit_configuration_error iterate_kit_configuration_decode(
    struct iterate_kit_configuration *configuration,
    const uint8_t *image,
    size_t image_size) {
  uint32_t expected_crc;
  uint32_t payload_size_u32;
  const uint8_t *payload;
  size_t payload_size;
  size_t offset = 0U;
  uint32_t seen_fields = 0U;
  size_t extra_wifi_count = 0U;
  const uint32_t required_fields =
      (UINT32_C(1) << CONFIGURATION_FIELD_WIFI_SSID) |
      (UINT32_C(1) << CONFIGURATION_FIELD_WIFI_PASSWORD) |
      (UINT32_C(1) << CONFIGURATION_FIELD_OS_BASE_URL);
  const uint32_t project_fields =
      (UINT32_C(1) << CONFIGURATION_FIELD_PROJECT_ID) |
      (UINT32_C(1) << CONFIGURATION_FIELD_PROJECT_API_KEY);
  const uint32_t mind_fields =
      (UINT32_C(1) << CONFIGURATION_FIELD_OAUTH_CLIENT_ID) |
      (UINT32_C(1) << CONFIGURATION_FIELD_OAUTH_REFRESH_TOKEN);

  if (configuration == NULL || image == NULL) {
    return fail(
        configuration,
        ITERATE_KIT_CONFIGURATION_INVALID_ARGUMENT);
  }
  memset(configuration, 0, sizeof(*configuration));
  if (image_size < ITERATE_KIT_CONFIGURATION_HEADER_SIZE) {
    return fail(
        configuration, ITERATE_KIT_CONFIGURATION_TRUNCATED);
  }
  if (memcmp(
          image,
          configuration_magic_prefix,
          sizeof(configuration_magic_prefix)) != 0) {
    return fail(
        configuration, ITERATE_KIT_CONFIGURATION_INVALID_MAGIC);
  }
  if (image[sizeof(configuration_magic_prefix)] != '1') {
    return fail(
        configuration,
        ITERATE_KIT_CONFIGURATION_UNSUPPORTED_VERSION);
  }

  payload_size_u32 = read_u32_le(image + 8U);
  payload_size = (size_t)payload_size_u32;
  if (payload_size >
      image_size - ITERATE_KIT_CONFIGURATION_HEADER_SIZE) {
    return fail(
        configuration, ITERATE_KIT_CONFIGURATION_TRUNCATED);
  }
  payload = image + ITERATE_KIT_CONFIGURATION_HEADER_SIZE;
  /*
   * Verify the declared payload before interpreting a single field. That
   * ordering ensures random corruption cannot steer parser branches or leave
   * briefly accepted credentials, and permits erased partition padding after
   * the payload without including it in integrity checks.
   */
  expected_crc = read_u32_le(image + 12U);
  if (configuration_crc32(payload, payload_size) != expected_crc) {
    return fail(
        configuration,
        ITERATE_KIT_CONFIGURATION_CHECKSUM_MISMATCH);
  }

  while (offset < payload_size) {
    uint8_t field;
    uint16_t field_size_u16;
    size_t field_size;
    const uint8_t *value;
    char *destination = NULL;
    size_t capacity = 0U;
    bool allow_empty = false;
    enum iterate_kit_configuration_error copy_error;

    if (payload_size - offset < CONFIGURATION_FIELD_HEADER_SIZE) {
      return fail(
          configuration,
          ITERATE_KIT_CONFIGURATION_MALFORMED_FIELD);
    }
    field = payload[offset];
    field_size_u16 = read_u16_le(payload + offset + 1U);
    field_size = (size_t)field_size_u16;
    offset += CONFIGURATION_FIELD_HEADER_SIZE;
    if (field_size > payload_size - offset) {
      return fail(
          configuration,
          ITERATE_KIT_CONFIGURATION_MALFORMED_FIELD);
    }
    value = payload + offset;
    offset += field_size;

    switch (field) {
      case CONFIGURATION_FIELD_WIFI_SSID:
        destination = configuration->wifi_ssid;
        capacity = sizeof(configuration->wifi_ssid);
        break;
      case CONFIGURATION_FIELD_WIFI_PASSWORD:
        destination = configuration->wifi_password;
        capacity = sizeof(configuration->wifi_password);
        allow_empty = true;
        break;
      case CONFIGURATION_FIELD_OS_BASE_URL:
        destination = configuration->os_base_url;
        capacity = sizeof(configuration->os_base_url);
        break;
      case CONFIGURATION_FIELD_PROJECT_ID:
        destination = configuration->project_id;
        capacity = sizeof(configuration->project_id);
        break;
      case CONFIGURATION_FIELD_PROJECT_API_KEY:
        destination = configuration->project_api_key;
        capacity = sizeof(configuration->project_api_key);
        break;
      case CONFIGURATION_FIELD_OAUTH_CLIENT_ID:
        destination = configuration->oauth_client_id;
        capacity = sizeof(configuration->oauth_client_id);
        break;
      case CONFIGURATION_FIELD_OAUTH_REFRESH_TOKEN:
        destination = configuration->oauth_refresh_token;
        capacity = sizeof(configuration->oauth_refresh_token);
        break;
      case CONFIGURATION_FIELD_STATUS_VOICE:
        break;
      case CONFIGURATION_FIELD_WIFI_NETWORK: {
        if (extra_wifi_count >= (size_t)(ITERATE_KIT_WIFI_MAX_NETWORKS - 1)) {
          return fail(configuration, ITERATE_KIT_CONFIGURATION_INVALID_VALUE);
        }
        if (field_size < 1U) {
          return fail(configuration, ITERATE_KIT_CONFIGURATION_MALFORMED_FIELD);
        }
        const size_t ssid_len = (size_t)value[0];
        if (ssid_len == 0U || 1U + ssid_len > field_size) {
          return fail(configuration, ITERATE_KIT_CONFIGURATION_MALFORMED_FIELD);
        }
        const size_t pass_len = field_size - 1U - ssid_len;
        struct iterate_kit_wifi_network *slot =
            &configuration->wifi_networks[1U + extra_wifi_count];
        copy_error = copy_field(
            slot->ssid, sizeof(slot->ssid), value + 1U, ssid_len, false);
        if (copy_error != ITERATE_KIT_CONFIGURATION_OK) {
          return fail(configuration, copy_error);
        }
        copy_error = copy_field(
            slot->password,
            sizeof(slot->password),
            value + 1U + ssid_len,
            pass_len,
            true);
        if (copy_error != ITERATE_KIT_CONFIGURATION_OK) {
          return fail(configuration, copy_error);
        }
        extra_wifi_count += 1U;
        continue;
      }
      default:
        /*
         * Unknown tags are length-delimited and integrity-protected, so older
         * firmware can safely ignore fields introduced by newer flash tools.
         * Known duplicates remain errors because "first wins" versus "last
         * wins" would create inconsistent credential interpretation.
         */
        continue;
    }

    if ((seen_fields & (UINT32_C(1) << field)) != 0U) {
      return fail(
          configuration,
          ITERATE_KIT_CONFIGURATION_DUPLICATE_FIELD);
    }
    seen_fields |= UINT32_C(1) << field;
    if (field == CONFIGURATION_FIELD_STATUS_VOICE) {
      configuration->status_voice = decode_status_voice(value, field_size);
      continue;
    }
    copy_error = copy_field(
        destination, capacity, value, field_size, allow_empty);
    if (copy_error != ITERATE_KIT_CONFIGURATION_OK) {
      return fail(configuration, copy_error);
    }
  }

  if ((seen_fields & required_fields) != required_fields) {
    return fail(
        configuration,
        ITERATE_KIT_CONFIGURATION_MISSING_FIELD);
  }
  memcpy(
      configuration->wifi_networks[0].ssid,
      configuration->wifi_ssid,
      sizeof(configuration->wifi_networks[0].ssid));
  memcpy(
      configuration->wifi_networks[0].password,
      configuration->wifi_password,
      sizeof(configuration->wifi_networks[0].password));
  configuration->wifi_network_count = (uint8_t)(1U + extra_wifi_count);
  /*
   * ONE PLATFORM, WHOLE. A half set is a missing field; both sets would leave
   * the board to guess which credential the image meant, so that is refused.
   */
  if ((seen_fields & project_fields) != 0U &&
      (seen_fields & mind_fields) != 0U) {
    return fail(
        configuration,
        ITERATE_KIT_CONFIGURATION_INVALID_VALUE);
  }
  if ((seen_fields & mind_fields) == mind_fields) {
    configuration->platform = ITERATE_KIT_CONFIGURATION_PLATFORM_MIND;
  } else if ((seen_fields & project_fields) == project_fields) {
    configuration->platform = ITERATE_KIT_CONFIGURATION_PLATFORM_PROJECT;
  } else {
    return fail(
        configuration,
        ITERATE_KIT_CONFIGURATION_MISSING_FIELD);
  }
  if (!valid_base_url(configuration->os_base_url) ||
      (configuration->platform ==
           ITERATE_KIT_CONFIGURATION_PLATFORM_PROJECT &&
       !valid_project_id(configuration->project_id))) {
    return fail(
        configuration,
        ITERATE_KIT_CONFIGURATION_INVALID_VALUE);
  }
  return ITERATE_KIT_CONFIGURATION_OK;
}

static void write_u16_le(uint8_t *bytes, uint16_t value) {
  bytes[0] = (uint8_t)(value & UINT16_C(0xff));
  bytes[1] = (uint8_t)((value >> 8U) & UINT16_C(0xff));
}

static void write_u32_le(uint8_t *bytes, uint32_t value) {
  bytes[0] = (uint8_t)(value & UINT32_C(0xff));
  bytes[1] = (uint8_t)((value >> 8U) & UINT32_C(0xff));
  bytes[2] = (uint8_t)((value >> 16U) & UINT32_C(0xff));
  bytes[3] = (uint8_t)((value >> 24U) & UINT32_C(0xff));
}

static enum iterate_kit_configuration_error encode_fail(
    uint8_t *image,
    size_t image_capacity,
    size_t *encoded_size,
    enum iterate_kit_configuration_error error) {
  if (image != NULL && image_capacity > 0U) {
    memset(image, 0xff, image_capacity);
  }
  if (encoded_size != NULL) {
    *encoded_size = 0U;
  }
  return error;
}

static bool append_tlv_bytes(
    uint8_t *payload,
    size_t payload_capacity,
    size_t *offset,
    uint8_t tag,
    const uint8_t *value,
    size_t length) {
  if (length > UINT16_MAX ||
      *offset > payload_capacity ||
      payload_capacity - *offset < CONFIGURATION_FIELD_HEADER_SIZE + length) {
    return false;
  }
  payload[*offset] = tag;
  write_u16_le(payload + *offset + 1U, (uint16_t)length);
  if (length > 0U) {
    memcpy(payload + *offset + CONFIGURATION_FIELD_HEADER_SIZE, value, length);
  }
  *offset += CONFIGURATION_FIELD_HEADER_SIZE + length;
  return true;
}

static bool append_tlv_string(
    uint8_t *payload,
    size_t payload_capacity,
    size_t *offset,
    uint8_t tag,
    const char *value,
    size_t max_capacity,
    bool allow_empty) {
  const size_t length = strnlen(value, max_capacity);
  if (length >= max_capacity || (!allow_empty && length == 0U)) {
    return false;
  }
  return append_tlv_bytes(
      payload, payload_capacity, offset, tag, (const uint8_t *)value, length);
}

enum iterate_kit_configuration_error iterate_kit_configuration_encode(
    const struct iterate_kit_configuration *configuration,
    uint8_t *image,
    size_t image_capacity,
    size_t *encoded_size) {
  uint8_t *payload;
  size_t payload_capacity;
  size_t payload_size = 0U;
  uint32_t crc;
  const char *voice_name;

  if (configuration == NULL || image == NULL) {
    return encode_fail(
        image, image_capacity, encoded_size, ITERATE_KIT_CONFIGURATION_INVALID_ARGUMENT);
  }
  if (image_capacity <= ITERATE_KIT_CONFIGURATION_HEADER_SIZE) {
    return encode_fail(
        image, image_capacity, encoded_size, ITERATE_KIT_CONFIGURATION_TRUNCATED);
  }
  if (!valid_base_url(configuration->os_base_url)) {
    return encode_fail(
        image, image_capacity, encoded_size, ITERATE_KIT_CONFIGURATION_INVALID_VALUE);
  }

  memset(image, 0xff, image_capacity);
  payload = image + ITERATE_KIT_CONFIGURATION_HEADER_SIZE;
  payload_capacity = image_capacity - ITERATE_KIT_CONFIGURATION_HEADER_SIZE;

  if (!append_tlv_string(
          payload, payload_capacity, &payload_size,
          CONFIGURATION_FIELD_WIFI_SSID,
          configuration->wifi_ssid, sizeof(configuration->wifi_ssid), false) ||
      !append_tlv_string(
          payload, payload_capacity, &payload_size,
          CONFIGURATION_FIELD_WIFI_PASSWORD,
          configuration->wifi_password, sizeof(configuration->wifi_password), true) ||
      !append_tlv_string(
          payload, payload_capacity, &payload_size,
          CONFIGURATION_FIELD_OS_BASE_URL,
          configuration->os_base_url, sizeof(configuration->os_base_url), false)) {
    return encode_fail(
        image, image_capacity, encoded_size, ITERATE_KIT_CONFIGURATION_INVALID_VALUE);
  }

  if (configuration->platform == ITERATE_KIT_CONFIGURATION_PLATFORM_MIND) {
    if (!append_tlv_string(
            payload, payload_capacity, &payload_size,
            CONFIGURATION_FIELD_OAUTH_CLIENT_ID,
            configuration->oauth_client_id, sizeof(configuration->oauth_client_id), false) ||
        !append_tlv_string(
            payload, payload_capacity, &payload_size,
            CONFIGURATION_FIELD_OAUTH_REFRESH_TOKEN,
            configuration->oauth_refresh_token, sizeof(configuration->oauth_refresh_token), false)) {
      return encode_fail(
          image, image_capacity, encoded_size, ITERATE_KIT_CONFIGURATION_INVALID_VALUE);
    }
  } else if (configuration->platform == ITERATE_KIT_CONFIGURATION_PLATFORM_PROJECT) {
    if (!valid_project_id(configuration->project_id) ||
        !append_tlv_string(
            payload, payload_capacity, &payload_size,
            CONFIGURATION_FIELD_PROJECT_ID,
            configuration->project_id, sizeof(configuration->project_id), false) ||
        !append_tlv_string(
            payload, payload_capacity, &payload_size,
            CONFIGURATION_FIELD_PROJECT_API_KEY,
            configuration->project_api_key, sizeof(configuration->project_api_key), false)) {
      return encode_fail(
          image, image_capacity, encoded_size, ITERATE_KIT_CONFIGURATION_INVALID_VALUE);
    }
  } else {
    return encode_fail(
        image, image_capacity, encoded_size, ITERATE_KIT_CONFIGURATION_INVALID_VALUE);
  }

  voice_name = iterate_kit_status_voice_name(
      (enum iterate_kit_status_voice)configuration->status_voice);
  if (strcmp(voice_name, "unknown") != 0) {
    if (!append_tlv_bytes(
            payload, payload_capacity, &payload_size,
            CONFIGURATION_FIELD_STATUS_VOICE,
            (const uint8_t *)voice_name, strlen(voice_name))) {
      return encode_fail(
          image, image_capacity, encoded_size, ITERATE_KIT_CONFIGURATION_TRUNCATED);
    }
  }

  if (configuration->wifi_network_count > 1U) {
    const size_t max_count = configuration->wifi_network_count > ITERATE_KIT_WIFI_MAX_NETWORKS
                                 ? (size_t)ITERATE_KIT_WIFI_MAX_NETWORKS
                                 : (size_t)configuration->wifi_network_count;
    for (size_t i = 1U; i < max_count; ++i) {
      const struct iterate_kit_wifi_network *net = &configuration->wifi_networks[i];
      const size_t ssid_len = strnlen(net->ssid, sizeof(net->ssid));
      const size_t pass_len = strnlen(net->password, sizeof(net->password));
      uint8_t packed[1U + ITERATE_KIT_WIFI_SSID_CAPACITY + ITERATE_KIT_WIFI_PASSWORD_CAPACITY];
      if (ssid_len == 0U || ssid_len >= sizeof(net->ssid) || pass_len >= sizeof(net->password)) {
        return encode_fail(
            image, image_capacity, encoded_size, ITERATE_KIT_CONFIGURATION_INVALID_VALUE);
      }
      packed[0] = (uint8_t)ssid_len;
      memcpy(packed + 1U, net->ssid, ssid_len);
      if (pass_len > 0U) {
        memcpy(packed + 1U + ssid_len, net->password, pass_len);
      }
      if (!append_tlv_bytes(
              payload, payload_capacity, &payload_size,
              CONFIGURATION_FIELD_WIFI_NETWORK, packed, 1U + ssid_len + pass_len)) {
        return encode_fail(
            image, image_capacity, encoded_size, ITERATE_KIT_CONFIGURATION_TRUNCATED);
      }
    }
  }

  memcpy(image, configuration_magic_prefix, sizeof(configuration_magic_prefix));
  image[sizeof(configuration_magic_prefix)] = (uint8_t)'1';
  write_u32_le(image + 8U, (uint32_t)payload_size);
  crc = configuration_crc32(payload, payload_size);
  write_u32_le(image + 12U, crc);
  if (encoded_size != NULL) {
    *encoded_size = ITERATE_KIT_CONFIGURATION_HEADER_SIZE + payload_size;
  }
  return ITERATE_KIT_CONFIGURATION_OK;
}
