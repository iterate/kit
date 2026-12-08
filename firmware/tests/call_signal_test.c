#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "capnweb/capnweb.h"
#include "iterate/kit/call_signal.h"

enum {
  CAPTURE_CAPACITY = 32,
  MESSAGE_CAPACITY = 4096,
  TOKEN_CAPACITY = 256,
  EXPORT_CAPACITY = 16,
  IMPORT_CAPACITY = 16,
  CALL_CAPACITY = 16,
};

struct fixture {
  char captured[CAPTURE_CAPACITY][MESSAGE_CAPACITY];
  size_t captured_lengths[CAPTURE_CAPACITY];
  size_t captured_count;
  bool message_open;

  struct capnweb_json_token tokens[TOKEN_CAPACITY];
  struct capnweb_export exports[EXPORT_CAPACITY];
  struct capnweb_import imports[IMPORT_CAPACITY];
  struct capnweb_pending_call calls[CALL_CAPACITY];
  char output_buffer[256];
  struct capnweb_session session;

  int joined_calls;
  size_t ice_count;
  struct iterate_kit_call_ice_server ice[ITERATE_KIT_CALL_MAX_ICE_SERVERS];
  int remote_sdp_calls;
  bool last_is_sub_offer;
  char last_sdp[256];
  int failed_calls;
  char last_fail[96];
};

#include "capnweb_capture.h"

static void on_joined(
    void *ctx,
    const struct iterate_kit_call_ice_server *ice_servers,
    size_t ice_server_count) {
  struct fixture *f = (struct fixture *)ctx;
  f->joined_calls++;
  f->ice_count = ice_server_count;
  for (size_t i = 0; i < ice_server_count && i < ITERATE_KIT_CALL_MAX_ICE_SERVERS; ++i) {
    f->ice[i] = ice_servers[i];
  }
}

static void on_remote_sdp(void *ctx, const char *sdp, bool is_sub_offer) {
  struct fixture *f = (struct fixture *)ctx;
  f->remote_sdp_calls++;
  f->last_is_sub_offer = is_sub_offer;
  snprintf(f->last_sdp, sizeof(f->last_sdp), "%s", sdp ? sdp : "");
}

static void on_failed(void *ctx, const char *reason) {
  struct fixture *f = (struct fixture *)ctx;
  f->failed_calls++;
  snprintf(f->last_fail, sizeof(f->last_fail), "%s", reason ? reason : "");
}

static void test_join_publish_and_snapshot_pull(void) {
  static struct fixture f;
  memset(&f, 0, sizeof(f));

  struct capnweb_session_options opts = {
    {inert_dispatch, &f, NULL},
    capture_fragment,
    &f,
    f.calls,
    CALL_CAPACITY,
    f.exports,
    EXPORT_CAPACITY,
    f.imports,
    IMPORT_CAPACITY,
    f.tokens,
    TOKEN_CAPACITY,
    f.output_buffer,
    sizeof(f.output_buffer),
  };
  assert(capnweb_session_init(&f.session, &opts) == CAPNWEB_OK);

  struct iterate_kit_stream stream;
  memset(&stream, 0, sizeof(stream));
  assert(iterate_kit_stream_get(
             &stream, &f.session, (struct capnweb_remote_capability){0}, "/agents/main") ==
         CAPNWEB_OK);
  const char *stream_ok = "[\"resolve\",1,[\"export\",-10]]";
  assert(capnweb_session_receive(&f.session, stream_ok, strlen(stream_ok)) == CAPNWEB_OK);
  assert(stream.state == ITERATE_KIT_STREAM_READY);

  struct iterate_kit_stream_subscription sub;
  memset(&sub, 0, sizeof(sub));

  struct iterate_kit_call_signal cs;
  memset(&cs, 0, sizeof(cs));

  struct iterate_kit_call_signal_callbacks cbs = {
      .context = &f,
      .on_joined = on_joined,
      .on_remote_sdp = on_remote_sdp,
      .on_failed = on_failed,
  };

  assert(iterate_kit_call_signal_start(
             &cs, &cbs, &f.session, &stream, &sub,
             "/agents/main", "satellite1-1", "satellite1", true) == CAPNWEB_OK);
  assert(cs.state == ITERATE_KIT_CALL_SIGNAL_OPENING);

  /* Resolve subscription open (import 2) and facets.get("media") (import 3). */
  const char *sub_ok = "[\"resolve\",2,[\"export\",-11]]";
  const char *facet_ok = "[\"resolve\",3,[\"export\",-20]]";
  assert(capnweb_session_receive(&f.session, sub_ok, strlen(sub_ok)) == CAPNWEB_OK);
  assert(capnweb_session_receive(&f.session, facet_ok, strlen(facet_ok)) == CAPNWEB_OK);
  iterate_kit_call_signal_update(&cs);
  assert(cs.joined_sent);
  assert(cs.has_media_facet);

  /* Resolve media.iceServers() (import 5: import 4 was stream.append) with mixed STUN + TCP/UDP TURN. */
  const char *ice_ok =
      "[\"resolve\",5,[[{\"urls\":[\"stun:stun.cloudflare.com:3478\",\"stun:stun2.example:3478\"]},"
      "{\"urls\":[\"turn:turn.cloudflare.com:3478?transport=udp\","
      "\"turn:turn.cloudflare.com:443?transport=tcp\","
      "\"turns:turn.cloudflare.com:5349?transport=tcp\","
      "\"turn:turn.cloudflare.com:443?transport=udp\"],"
      "\"username\":\"u1\",\"credential\":\"c1\"}]]]";
  assert(capnweb_session_receive(&f.session, ice_ok, strlen(ice_ok)) == CAPNWEB_OK);
  assert(cs.state == ITERATE_KIT_CALL_SIGNAL_JOINED);
  assert(f.joined_calls == 1);
  assert(f.ice_count == 2U);
  assert(strcmp(f.ice[0].url, "stun:stun.cloudflare.com:3478") == 0);
  assert(strcmp(f.ice[1].url, "turn:turn.cloudflare.com:3478?transport=udp") == 0);
  assert(strcmp(f.ice[1].username, "u1") == 0);

  /* Publish local offer (import 6) and resolve with answer SDP. */
  assert(iterate_kit_call_signal_publish(&cs, "0", "v=0\r\no=local\r\n") == CAPNWEB_OK);
  const char *pub_ok = "[\"resolve\",6,{\"sessionId\":\"sfu-pub-1\",\"sdp\":\"v=0\\r\\no=cf-ans\\r\\n\"}]";
  assert(capnweb_session_receive(&f.session, pub_ok, strlen(pub_ok)) == CAPNWEB_OK);
  assert(cs.state == ITERATE_KIT_CALL_SIGNAL_LIVE);
  assert(f.remote_sdp_calls == 1);
  assert(!f.last_is_sub_offer);
  assert(strcmp(f.last_sdp, "v=0\r\no=cf-ans\r\n") == 0);

  /* Resolve media.snapshot() (import 8: import 7 was call/attach-requested append) with an already-live remote audio track (mid-call join). */
  const char *snap_ok =
      "[\"resolve\",8,{\"state\":{\"sources\":{"
      "\"/agents/main#misha\":{\"live\":true,\"context\":\"/agents/main\",\"source\":\"misha\","
      "\"tracks\":{\"mic\":{\"track\":\"mic\",\"kind\":\"audio\"}}}}}}]";
  assert(capnweb_session_receive(&f.session, snap_ok, strlen(snap_ok)) == CAPNWEB_OK);
  assert(strcmp(cs.subscribed_track, "/agents/main#misha:mic") == 0);

  /* Resolve media.pull() (import 9) with subscriber SDP offer. */
  const char *pull_ok =
      "[\"resolve\",9,{\"subscriberSessionId\":\"sfu-sub-1\",\"sdp\":\"v=0\\r\\no=cf-sub\\r\\n\"}]";
  assert(capnweb_session_receive(&f.session, pull_ok, strlen(pull_ok)) == CAPNWEB_OK);
  assert(f.remote_sdp_calls == 2);
  assert(f.last_is_sub_offer);
  assert(strcmp(f.last_sdp, "v=0\r\no=cf-sub\r\n") == 0);

  /* Confirm + renegotiate + leave cleanly. */
  assert(iterate_kit_call_signal_confirm(&cs) == CAPNWEB_OK);
  assert(iterate_kit_call_signal_renegotiate(&cs, "v=0\r\no=local-ans\r\n") == CAPNWEB_OK);
  assert(iterate_kit_call_signal_leave(&cs) == CAPNWEB_OK);
  assert(cs.state == ITERATE_KIT_CALL_SIGNAL_CLOSED);
  assert(f.failed_calls == 0);

  capnweb_session_close(&f.session);
}

static void test_arbitrary_context_skips_muted_and_switches_track(void) {
  static struct fixture f;
  memset(&f, 0, sizeof(f));

  struct capnweb_session_options opts = {
    {inert_dispatch, &f, NULL},
    capture_fragment,
    &f,
    f.calls,
    CALL_CAPACITY,
    f.exports,
    EXPORT_CAPACITY,
    f.imports,
    IMPORT_CAPACITY,
    f.tokens,
    TOKEN_CAPACITY,
    f.output_buffer,
    sizeof(f.output_buffer),
  };
  assert(capnweb_session_init(&f.session, &opts) == CAPNWEB_OK);

  struct iterate_kit_stream stream;
  memset(&stream, 0, sizeof(stream));
  assert(iterate_kit_stream_get(
             &stream, &f.session, (struct capnweb_remote_capability){0}, "/calls/room") ==
         CAPNWEB_OK);
  const char *stream_ok = "[\"resolve\",1,[\"export\",-10]]";
  assert(capnweb_session_receive(&f.session, stream_ok, strlen(stream_ok)) == CAPNWEB_OK);

  struct iterate_kit_stream_subscription sub;
  memset(&sub, 0, sizeof(sub));
  struct iterate_kit_call_signal cs;
  memset(&cs, 0, sizeof(cs));
  struct iterate_kit_call_signal_callbacks cbs = {
      .context = &f,
      .on_joined = on_joined,
      .on_remote_sdp = on_remote_sdp,
      .on_failed = on_failed,
  };

  /* Join /calls/room with invite_ai=false (human-only Meet room). */
  assert(iterate_kit_call_signal_start(
             &cs, &cbs, &f.session, &stream, &sub,
             "/calls/room", "kit-satellite1-2", "satellite1", false) == CAPNWEB_OK);
  const char *sub_ok = "[\"resolve\",2,[\"export\",-11]]";
  const char *facet_ok = "[\"resolve\",3,[\"export\",-20]]";
  assert(capnweb_session_receive(&f.session, sub_ok, strlen(sub_ok)) == CAPNWEB_OK);
  assert(capnweb_session_receive(&f.session, facet_ok, strlen(facet_ok)) == CAPNWEB_OK);
  iterate_kit_call_signal_update(&cs);
  assert(cs.joined_sent);
  assert(!cs.invite_ai);

  const char *ice_ok = "[\"resolve\",5,[[{\"urls\":[\"stun:stun.cloudflare.com:3478\"]}]]]";
  assert(capnweb_session_receive(&f.session, ice_ok, strlen(ice_ok)) == CAPNWEB_OK);
  assert(iterate_kit_call_signal_publish(&cs, "0", "v=0\r\no=local\r\n") == CAPNWEB_OK);
  const char *pub_ok = "[\"resolve\",6,{\"sessionId\":\"sfu-pub-2\",\"sdp\":\"v=0\\r\\no=cf-ans\\r\\n\"}]";
  assert(capnweb_session_receive(&f.session, pub_ok, strlen(pub_ok)) == CAPNWEB_OK);

  /* Snapshot (import 8: import 7 was call/attach-requested) has one muted track (on:false) and one live human mic track (on:true). */
  const char *snap_ok =
      "[\"resolve\",8,{\"state\":{\"sources\":{"
      "\"/calls/room#muted-peer\":{\"live\":true,\"context\":\"/calls/room\",\"source\":\"muted-peer\","
      "\"tracks\":{\"mic\":{\"track\":\"mic\",\"kind\":\"audio\",\"on\":false}}},"
      "\"/calls/room#jonas\":{\"live\":true,\"context\":\"/calls/room\",\"source\":\"jonas\","
      "\"tracks\":{\"mic\":{\"track\":\"mic\",\"kind\":\"audio\",\"on\":true}}}}}}]";
  assert(capnweb_session_receive(&f.session, snap_ok, strlen(snap_ok)) == CAPNWEB_OK);
  assert(strcmp(cs.subscribed_track, "/calls/room#jonas:mic") == 0);

  /* If pull is rejected due to a leave race (import 9), the call stays live instead of failing. */
  const char *pull_err = "[\"reject\",9,[\"error\",\"Error\",\"Track jonas/mic is not live\"]]";
  assert(capnweb_session_receive(&f.session, pull_err, strlen(pull_err)) == CAPNWEB_OK);
  assert(cs.state == ITERATE_KIT_CALL_SIGNAL_LIVE);
  assert(f.failed_calls == 0);
  assert(cs.subscribed_track[0] == '\0');

  assert(iterate_kit_call_signal_leave(&cs) == CAPNWEB_OK);
  capnweb_session_close(&f.session);
}

int main(void) {
  test_join_publish_and_snapshot_pull();
  test_arbitrary_context_skips_muted_and_switches_track();
  printf("call_signal_test: OK\n");
  return 0;
}
