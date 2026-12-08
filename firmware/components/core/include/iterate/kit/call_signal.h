#ifndef ITERATE_KIT_CALL_SIGNAL_H
#define ITERATE_KIT_CALL_SIGNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capnweb/capnweb.h"
#include "iterate/kit/stream_subscription.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  ITERATE_KIT_CALL_MAX_ICE_SERVERS = 8,
  ITERATE_KIT_CALL_ICE_URL_CAPACITY = 160,
  ITERATE_KIT_CALL_ICE_USER_CAPACITY = 128,
  ITERATE_KIT_CALL_ICE_CRED_CAPACITY = 128,
  ITERATE_KIT_CALL_PAGE_CAPACITY = 96,
  ITERATE_KIT_CALL_SOURCE_CAPACITY = 96,
  ITERATE_KIT_CALL_SESSION_CAPACITY = 256,
  ITERATE_KIT_CALL_TRACK_CAPACITY = 300,
  ITERATE_KIT_CALL_SDP_CAPACITY = 8192,
};

enum iterate_kit_call_signal_state {
  ITERATE_KIT_CALL_SIGNAL_IDLE = 0,
  ITERATE_KIT_CALL_SIGNAL_OPENING,
  ITERATE_KIT_CALL_SIGNAL_JOINED,
  ITERATE_KIT_CALL_SIGNAL_LIVE,
  ITERATE_KIT_CALL_SIGNAL_FAILED,
  ITERATE_KIT_CALL_SIGNAL_CLOSED,
};

struct iterate_kit_call_ice_server {
  char url[ITERATE_KIT_CALL_ICE_URL_CAPACITY];
  char username[ITERATE_KIT_CALL_ICE_USER_CAPACITY];
  char credential[ITERATE_KIT_CALL_ICE_CRED_CAPACITY];
};

typedef void (*iterate_kit_call_joined_fn)(
    void *context,
    const struct iterate_kit_call_ice_server *ice_servers,
    size_t ice_server_count);

typedef void (*iterate_kit_call_remote_sdp_fn)(
    void *context,
    const char *sdp,
    bool is_sub_offer);

typedef void (*iterate_kit_call_device_socket_fn)(
    void *context,
    const char *url);

typedef void (*iterate_kit_call_failed_fn)(
    void *context,
    const char *reason);

struct iterate_kit_call_signal_callbacks {
  void *context;
  iterate_kit_call_joined_fn on_joined;
  iterate_kit_call_remote_sdp_fn on_remote_sdp;
  iterate_kit_call_device_socket_fn on_device_socket;
  iterate_kit_call_failed_fn on_failed;
};

struct iterate_kit_call_signal_req {
  bool pending;
  uint32_t epoch;
  struct iterate_kit_call_signal *cs;
};

struct iterate_kit_call_signal {
  struct iterate_kit_call_signal_callbacks cb;
  struct capnweb_session *session;
  struct iterate_kit_stream *call_stream;
  struct iterate_kit_stream_subscription *subscription;
  struct capnweb_remote_capability media_facet;
  bool has_media_facet;
  struct capnweb_remote_capability call_facet;
  bool has_call_facet;

  enum iterate_kit_call_signal_state state;
  uint32_t epoch;
  bool joined_sent;
  bool published;
  bool confirmed;
  bool invite_ai;
  bool standby_only;
  bool reuse_device_socket;

  char call_context[128];
  char page[ITERATE_KIT_CALL_PAGE_CAPACITY];
  char source[ITERATE_KIT_CALL_SOURCE_CAPACITY];
  char device[64];
  char pub_session_id[ITERATE_KIT_CALL_SESSION_CAPACITY];
  char sub_session_id[ITERATE_KIT_CALL_SESSION_CAPACITY];

  char pending_ctx[128];
  char pending_src[ITERATE_KIT_CALL_SOURCE_CAPACITY];
  char pending_trk[64];
  char subscribed_track[ITERATE_KIT_CALL_TRACK_CAPACITY];
  char last_error[96];

  struct iterate_kit_call_ice_server ice_servers[ITERATE_KIT_CALL_MAX_ICE_SERVERS];
  size_t ice_server_count;
  char sdp_scratch[ITERATE_KIT_CALL_SDP_CAPACITY];

  struct iterate_kit_call_signal_req req_facet;
  struct iterate_kit_call_signal_req req_ice;
  struct iterate_kit_call_signal_req req_publish;
  struct iterate_kit_call_signal_req req_snapshot;
  struct iterate_kit_call_signal_req req_confirm;
  struct iterate_kit_call_signal_req req_pull;
  struct iterate_kit_call_signal_req req_renegotiate;
  struct iterate_kit_call_signal_req req_unpublish;
  struct iterate_kit_call_signal_req req_call_facet;
  struct iterate_kit_call_signal_req req_device_socket;
};

enum capnweb_status iterate_kit_call_signal_start(
    struct iterate_kit_call_signal *cs,
    const struct iterate_kit_call_signal_callbacks *callbacks,
    struct capnweb_session *session,
    struct iterate_kit_stream *call_stream,
    struct iterate_kit_stream_subscription *subscription,
    const char *call_context,
    const char *page,
    const char *device,
    bool invite_ai);

void iterate_kit_call_signal_update(struct iterate_kit_call_signal *cs);

enum capnweb_status iterate_kit_call_signal_publish(
    struct iterate_kit_call_signal *cs,
    const char *mid,
    const char *sdp);

enum capnweb_status iterate_kit_call_signal_confirm(
    struct iterate_kit_call_signal *cs);

enum capnweb_status iterate_kit_call_signal_renegotiate(
    struct iterate_kit_call_signal *cs,
    const char *sdp);

enum capnweb_status iterate_kit_call_signal_start_reuse_socket(
    struct iterate_kit_call_signal *cs,
    const struct iterate_kit_call_signal_callbacks *callbacks,
    struct capnweb_session *session,
    struct iterate_kit_stream *call_stream,
    struct iterate_kit_stream_subscription *subscription,
    const char *call_context,
    const char *page,
    const char *device,
    bool invite_ai);

enum capnweb_status iterate_kit_call_signal_prewarm(
    struct iterate_kit_call_signal *cs,
    const struct iterate_kit_call_signal_callbacks *callbacks,
    struct capnweb_session *session,
    struct iterate_kit_stream *call_stream,
    const char *call_context,
    const char *page,
    const char *device);

enum capnweb_status iterate_kit_call_signal_leave(
    struct iterate_kit_call_signal *cs);

enum capnweb_status iterate_kit_call_signal_leave_keep_socket(
    struct iterate_kit_call_signal *cs);

void iterate_kit_call_signal_session_ended(struct iterate_kit_call_signal *cs);

#ifdef __cplusplus
}
#endif

#endif
