#include "iterate/kit/call_signal.h"

#include <stdio.h>
#include <string.h>

static const char *const call_consumed_events[] = {
  "media/track-changed",
  "media/source-started",
  "media/source-ended",
  "call/ended",
};

static const char *const facets_get_path[] = {"facets", "get"};
static const char *const ice_servers_path[] = {"iceServers"};
static const char *const publish_path[] = {"publish"};
static const char *const confirm_path[] = {"confirm"};
static const char *const pull_path[] = {"pull"};
static const char *const renegotiate_path[] = {"renegotiate"};
static const char *const unpublish_path[] = {"unpublish"};
static const char *const snapshot_path[] = {"snapshot"};

static struct capnweb_expression expr_str(const char *s) {
  struct capnweb_expression e;
  e.kind = CAPNWEB_EXPRESSION_STRING;
  e.value.string.data = s;
  e.value.string.length = strlen(s);
  return e;
}

static void fail_signal(struct iterate_kit_call_signal *cs, const char *reason) {
  cs->state = ITERATE_KIT_CALL_SIGNAL_FAILED;
  snprintf(cs->last_error, sizeof(cs->last_error), "%s", reason ? reason : "unknown");
  if (cs->cb.on_failed) {
    cs->cb.on_failed(cs->cb.context, reason);
  }
}

static void maybe_pull(struct iterate_kit_call_signal *cs);

static void request_snapshot_if_idle(struct iterate_kit_call_signal *cs);

static void on_subscription_update(
    void *owner,
    uint32_t owner_epoch,
    const struct capnweb_value *update,
    const struct capnweb_value *range) {
  struct iterate_kit_call_signal *cs = (struct iterate_kit_call_signal *)owner;
  (void)range;
  if (!cs || owner_epoch != cs->epoch || !update) return;

  struct capnweb_value events;
  if (!capnweb_value_get_expression_array(update, &events)) {
    events = *update;
  }
  size_t count = capnweb_value_array_size(&events);
  size_t i;
  for (i = 0U; i < count; ++i) {
    struct capnweb_value ev, type_val, payload;
    if (!capnweb_value_array_at(&events, i, &ev)) continue;
    if (!capnweb_value_object_get(&ev, "type", &type_val)) continue;
    if (capnweb_value_string_equals(&type_val, "call/ended")) {
      fail_signal(cs, "call ended");
      return;
    }
    if (!capnweb_value_string_equals(&type_val, "media/track-changed")) continue;
    if (!capnweb_value_object_get(&ev, "payload", &payload)) continue;

    struct capnweb_value src_val, trk_val, kind_val, on_val, ctx_val;
    bool is_on = false;
    char src[ITERATE_KIT_CALL_SOURCE_CAPACITY];
    char trk[64];
    char ctx[128];
    size_t slen = 0U, tlen = 0U, clen = 0U;

    if (!capnweb_value_object_get(&payload, "on", &on_val) ||
        !capnweb_value_get_boolean(&on_val, &is_on)) {
      continue;
    }
    if (!capnweb_value_object_get(&payload, "source", &src_val) ||
        capnweb_value_copy_string(&src_val, src, sizeof(src), &slen) != CAPNWEB_OK) {
      continue;
    }
    if (strcmp(src, cs->source) == 0) continue; /* never pull our own mic */
    if (!capnweb_value_object_get(&payload, "track", &trk_val) ||
        capnweb_value_copy_string(&trk_val, trk, sizeof(trk), &tlen) != CAPNWEB_OK) {
      continue;
    }
    if (capnweb_value_object_get(&payload, "context", &ctx_val) &&
        capnweb_value_copy_string(&ctx_val, ctx, sizeof(ctx), &clen) == CAPNWEB_OK &&
        clen > 0U) {
      /* parsed ctx */
    } else {
      snprintf(ctx, sizeof(ctx), "%s", cs->call_context);
    }
    if (!is_on) {
      char key[ITERATE_KIT_CALL_TRACK_CAPACITY];
      snprintf(key, sizeof(key), "%s#%s:%s", ctx, src, trk);
      if (strcmp(cs->pending_src, src) == 0 && strcmp(cs->pending_trk, trk) == 0) {
        cs->pending_src[0] = '\0';
        cs->pending_trk[0] = '\0';
      }
      if (strcmp(key, cs->subscribed_track) == 0) {
        cs->subscribed_track[0] = '\0';
        cs->sub_session_id[0] = '\0';
        request_snapshot_if_idle(cs);
      }
      continue;
    }
    if (!capnweb_value_object_get(&payload, "kind", &kind_val) ||
        !capnweb_value_string_equals(&kind_val, "audio")) {
      continue;
    }
    snprintf(cs->pending_ctx, sizeof(cs->pending_ctx), "%s", ctx);
    snprintf(cs->pending_src, sizeof(cs->pending_src), "%s", src);
    snprintf(cs->pending_trk, sizeof(cs->pending_trk), "%s", trk);
    maybe_pull(cs);
  }
}

static void on_pull_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  struct iterate_kit_call_signal *cs = req->cs;
  req->pending = false;
  if (!cs || req->epoch != cs->epoch) return;
  if (!result || result->kind != CAPNWEB_RESULT_VALUE) {
    /* A pull can race with AI track SFU registration or a participant leaving;
     * keep our publish live and re-snapshot so the track is retried cleanly. */
    cs->subscribed_track[0] = '\0';
    snprintf(cs->last_error, sizeof(cs->last_error), "media.pull rejected");
    request_snapshot_if_idle(cs);
    return;
  }
  struct capnweb_value sid_val, sdp_val;
  size_t sid_len = 0U, sdp_len = 0U;
  if (capnweb_value_object_get(&result->value, "subscriberSessionId", &sid_val)) {
    (void)capnweb_value_copy_string(
        &sid_val, cs->sub_session_id, sizeof(cs->sub_session_id), &sid_len);
  }
  if (capnweb_value_object_get(&result->value, "sdp", &sdp_val) &&
      capnweb_value_copy_string(&sdp_val, cs->sdp_scratch, sizeof(cs->sdp_scratch), &sdp_len) == CAPNWEB_OK &&
      sdp_len > 0U) {
    if (cs->cb.on_remote_sdp) {
      cs->cb.on_remote_sdp(cs->cb.context, cs->sdp_scratch, true);
    }
  }
  /* If another track arrived while this pull was in flight, pull it now. */
  maybe_pull(cs);
}

static void maybe_pull(struct iterate_kit_call_signal *cs) {
  if (!cs->has_media_facet || cs->req_pull.pending) return;
  if (cs->pending_src[0] == '\0' || cs->pending_trk[0] == '\0') return;

  char key[ITERATE_KIT_CALL_TRACK_CAPACITY];
  snprintf(key, sizeof(key), "%s#%s:%s", cs->pending_ctx, cs->pending_src, cs->pending_trk);
  if (strcmp(key, cs->subscribed_track) == 0) return;

  struct capnweb_expression ctx_e = expr_str(cs->pending_ctx);
  struct capnweb_expression src_e = expr_str(cs->pending_src);
  struct capnweb_expression trk_e = expr_str(cs->pending_trk);

  struct capnweb_object_field addr_fields[3];
  addr_fields[0].key.data = "context";
  addr_fields[0].key.length = 7U;
  addr_fields[0].value = &ctx_e;
  addr_fields[1].key.data = "source";
  addr_fields[1].key.length = 6U;
  addr_fields[1].value = &src_e;
  addr_fields[2].key.data = "track";
  addr_fields[2].key.length = 5U;
  addr_fields[2].value = &trk_e;

  struct capnweb_expression addr_obj;
  addr_obj.kind = CAPNWEB_EXPRESSION_OBJECT;
  addr_obj.value.object.fields = addr_fields;
  addr_obj.value.object.count = 3U;

  struct capnweb_expression tracks_arr;
  tracks_arr.kind = CAPNWEB_EXPRESSION_ARRAY;
  tracks_arr.value.array.values = &addr_obj;
  tracks_arr.value.array.count = 1U;

  /* esp_peer handles one audio m-line per RECV_ONLY session, so always pull
   * into a fresh single-track subscriber session when switching tracks. */
  cs->sub_session_id[0] = '\0';
  struct capnweb_object_field input_fields[1];
  input_fields[0].key.data = "tracks";
  input_fields[0].key.length = 6U;
  input_fields[0].value = &tracks_arr;
  size_t field_count = 1U;

  struct capnweb_expression input_obj;
  input_obj.kind = CAPNWEB_EXPRESSION_OBJECT;
  input_obj.value.object.fields = input_fields;
  input_obj.value.object.count = field_count;

  cs->req_pull.pending = true;
  cs->req_pull.epoch = cs->epoch;
  cs->req_pull.cs = cs;
  snprintf(cs->subscribed_track, sizeof(cs->subscribed_track), "%s", key);

  if (capnweb_session_call_expressions(
          cs->session,
          cs->media_facet,
          pull_path,
          1U,
          &input_obj,
          1U,
          on_pull_complete,
          &cs->req_pull) != CAPNWEB_OK) {
    cs->req_pull.pending = false;
  }
}

static void parse_ice_servers(
    struct iterate_kit_call_signal *cs,
    const struct capnweb_value *raw_list) {
  cs->ice_server_count = 0U;
  struct capnweb_value list;
  if (!capnweb_value_get_expression_array(raw_list, &list)) {
    list = *raw_list;
  }

  size_t n = capnweb_value_array_size(&list);
  bool have_stun = false;
  bool have_turn = false;
  size_t i;
  for (i = 0U; i < n && cs->ice_server_count < ITERATE_KIT_CALL_MAX_ICE_SERVERS; ++i) {
    struct capnweb_value entry, urls_raw, urls, user_val, cred_val;
    if (!capnweb_value_array_at(&list, i, &entry)) continue;
    if (!capnweb_value_object_get(&entry, "urls", &urls_raw)) continue;

    char user[ITERATE_KIT_CALL_ICE_USER_CAPACITY];
    char cred[ITERATE_KIT_CALL_ICE_CRED_CAPACITY];
    size_t ulen = 0U, clen = 0U;
    user[0] = '\0';
    cred[0] = '\0';
    if (capnweb_value_object_get(&entry, "username", &user_val)) {
      (void)capnweb_value_copy_string(&user_val, user, sizeof(user), &ulen);
    }
    if (capnweb_value_object_get(&entry, "credential", &cred_val)) {
      (void)capnweb_value_copy_string(&cred_val, cred, sizeof(cred), &clen);
    }

    if (capnweb_value_get_expression_array(&urls_raw, &urls) ||
        capnweb_value_get_type(&urls_raw) == CAPNWEB_JSON_ARRAY) {
      if (capnweb_value_get_type(&urls_raw) == CAPNWEB_JSON_ARRAY &&
          !capnweb_value_get_expression_array(&urls_raw, &urls)) {
        urls = urls_raw;
      }
      size_t ucount = capnweb_value_array_size(&urls);
      size_t j;
      for (j = 0U; j < ucount && cs->ice_server_count < ITERATE_KIT_CALL_MAX_ICE_SERVERS; ++j) {
        struct capnweb_value u;
        size_t len = 0U;
        if (!capnweb_value_array_at(&urls, j, &u)) continue;
        struct iterate_kit_call_ice_server *dst = &cs->ice_servers[cs->ice_server_count];
        if (capnweb_value_copy_string(&u, dst->url, sizeof(dst->url), &len) == CAPNWEB_OK &&
            len > 0U && strstr(dst->url, "transport=tcp") == NULL &&
            strncmp(dst->url, "turns:", 6) != 0) {
          bool is_turn = (strncmp(dst->url, "turn:", 5) == 0);
          bool is_stun = (strncmp(dst->url, "stun:", 5) == 0);
          if ((is_turn && have_turn) || (is_stun && have_stun)) continue;
          if (is_turn) have_turn = true;
          if (is_stun) have_stun = true;
          snprintf(dst->username, sizeof(dst->username), "%s", user);
          snprintf(dst->credential, sizeof(dst->credential), "%s", cred);
          cs->ice_server_count++;
        }
      }
    } else {
      struct iterate_kit_call_ice_server *dst = &cs->ice_servers[cs->ice_server_count];
      size_t len = 0U;
      if (capnweb_value_copy_string(&urls_raw, dst->url, sizeof(dst->url), &len) == CAPNWEB_OK &&
          len > 0U && strstr(dst->url, "transport=tcp") == NULL &&
          strncmp(dst->url, "turns:", 6) != 0) {
        bool is_turn = (strncmp(dst->url, "turn:", 5) == 0);
        bool is_stun = (strncmp(dst->url, "stun:", 5) == 0);
        if ((is_turn && have_turn) || (is_stun && have_stun)) continue;
        if (is_turn) have_turn = true;
        if (is_stun) have_stun = true;
        snprintf(dst->username, sizeof(dst->username), "%s", user);
        snprintf(dst->credential, sizeof(dst->credential), "%s", cred);
        cs->ice_server_count++;
      }
    }
  }
}

static void on_ice_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  struct iterate_kit_call_signal *cs = req->cs;
  req->pending = false;
  if (!cs || req->epoch != cs->epoch) return;
  if (!result || result->kind != CAPNWEB_RESULT_VALUE) {
    fail_signal(cs, "media.iceServers rejected");
    return;
  }
  parse_ice_servers(cs, &result->value);
  cs->state = ITERATE_KIT_CALL_SIGNAL_JOINED;
  if (cs->cb.on_joined) {
    cs->cb.on_joined(cs->cb.context, cs->ice_servers, cs->ice_server_count);
  }
}

static void send_join_if_ready(struct iterate_kit_call_signal *cs) {
  if (cs->state != ITERATE_KIT_CALL_SIGNAL_OPENING || cs->req_ice.pending) return;
  if (!cs->has_media_facet) return;
  if (!cs->subscription || cs->subscription->state != ITERATE_KIT_SUBSCRIPTION_OPEN) return;

  /* Fetch TURN/STUN servers from MediaFacet (call/join-requested was already
   * appended at t=0 in start() so voice-openai boots in parallel). */
  cs->req_ice.pending = true;
  cs->req_ice.epoch = cs->epoch;
  cs->req_ice.cs = cs;
  if (capnweb_session_call_expressions(
          cs->session,
          cs->media_facet,
          ice_servers_path,
          1U,
          NULL,
          0U,
          on_ice_complete,
          &cs->req_ice) != CAPNWEB_OK) {
    cs->req_ice.pending = false;
    fail_signal(cs, "media.iceServers send failed");
  }
}

static void on_facet_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  struct iterate_kit_call_signal *cs = req->cs;
  req->pending = false;
  if (!cs || req->epoch != cs->epoch) return;
  if (!result || result->kind != CAPNWEB_RESULT_VALUE ||
      !capnweb_value_get_remote_capability(&result->value, &cs->media_facet)) {
    fail_signal(cs, "facets.get(media) failed");
    return;
  }
  cs->has_media_facet = true;
  send_join_if_ready(cs);
}

static bool object_value_at(
    const struct capnweb_value *obj,
    size_t target_index,
    struct capnweb_value *out_val) {
  if (!obj || !out_val || !obj->tokens || obj->token >= obj->token_count ||
      obj->tokens[obj->token].type != CAPNWEB_JSON_OBJECT ||
      target_index >= obj->tokens[obj->token].count) {
    return false;
  }
  size_t key_tok = obj->tokens[obj->token].child;
  for (size_t i = 0U; i < obj->tokens[obj->token].count; ++i) {
    if (key_tok >= obj->token_count) return false;
    size_t val_tok = obj->tokens[key_tok].next;
    if (val_tok >= obj->token_count) return false;
    if (i == target_index) {
      *out_val = *obj;
      out_val->token = val_tok;
      return true;
    }
    key_tok = obj->tokens[val_tok].next;
  }
  return false;
}

static size_t object_entry_count(const struct capnweb_value *obj) {
  if (!obj || !obj->tokens || obj->token >= obj->token_count ||
      obj->tokens[obj->token].type != CAPNWEB_JSON_OBJECT) {
    return 0U;
  }
  return obj->tokens[obj->token].count;
}

static void on_snapshot_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  struct iterate_kit_call_signal *cs = req->cs;
  req->pending = false;
  if (!cs || req->epoch != cs->epoch) return;
  if (!result || result->kind != CAPNWEB_RESULT_VALUE) return;
  if (cs->subscribed_track[0] != '\0' || cs->pending_src[0] != '\0') return;

  struct capnweb_value state_val, sources_val;
  if (!capnweb_value_object_get(&result->value, "state", &state_val)) return;
  if (!capnweb_value_object_get(&state_val, "sources", &sources_val)) return;

  size_t scount = object_entry_count(&sources_val);
  for (size_t i = 0U; i < scount; ++i) {
    struct capnweb_value s_val, live_val, src_val, ctx_val, tracks_val;
    bool live = false;
    if (!object_value_at(&sources_val, i, &s_val)) continue;
    if (!capnweb_value_object_get(&s_val, "live", &live_val) ||
        !capnweb_value_get_boolean(&live_val, &live) || !live) {
      continue;
    }
    char src[ITERATE_KIT_CALL_SOURCE_CAPACITY];
    char ctx[128];
    size_t slen = 0U, clen = 0U;
    if (!capnweb_value_object_get(&s_val, "source", &src_val) ||
        capnweb_value_copy_string(&src_val, src, sizeof(src), &slen) != CAPNWEB_OK) {
      continue;
    }
    if (strcmp(src, cs->source) == 0) continue;
    if (!capnweb_value_object_get(&s_val, "context", &ctx_val) ||
        capnweb_value_copy_string(&ctx_val, ctx, sizeof(ctx), &clen) != CAPNWEB_OK ||
        clen == 0U) {
      snprintf(ctx, sizeof(ctx), "%s", cs->call_context);
    }
    if (!capnweb_value_object_get(&s_val, "tracks", &tracks_val)) continue;
    size_t tcount = object_entry_count(&tracks_val);
    for (size_t j = 0U; j < tcount; ++j) {
      struct capnweb_value t_val, kind_val, trk_val, on_val;
      bool is_on = true;
      char trk[64];
      size_t tlen = 0U;
      if (!object_value_at(&tracks_val, j, &t_val)) continue;
      if (capnweb_value_object_get(&t_val, "on", &on_val) &&
          capnweb_value_get_boolean(&on_val, &is_on) && !is_on) {
        continue;
      }
      if (!capnweb_value_object_get(&t_val, "kind", &kind_val) ||
          !capnweb_value_string_equals(&kind_val, "audio")) {
        continue;
      }
      if (capnweb_value_object_get(&t_val, "track", &trk_val) &&
          capnweb_value_copy_string(&trk_val, trk, sizeof(trk), &tlen) == CAPNWEB_OK &&
          tlen > 0U) {
        snprintf(cs->pending_ctx, sizeof(cs->pending_ctx), "%s", ctx);
        snprintf(cs->pending_src, sizeof(cs->pending_src), "%s", src);
        snprintf(cs->pending_trk, sizeof(cs->pending_trk), "%s", trk);
        maybe_pull(cs);
        return;
      }
    }
  }
}

static void request_snapshot_if_idle(struct iterate_kit_call_signal *cs) {
  if (!cs || !cs->published || !cs->has_media_facet) return;
  if (cs->subscribed_track[0] != '\0' || cs->pending_src[0] != '\0' || cs->req_snapshot.pending) {
    return;
  }
  cs->req_snapshot.pending = true;
  cs->req_snapshot.epoch = cs->epoch;
  cs->req_snapshot.cs = cs;
  if (capnweb_session_call_expressions(
          cs->session,
          cs->media_facet,
          snapshot_path,
          1U,
          NULL,
          0U,
          on_snapshot_complete,
          &cs->req_snapshot) != CAPNWEB_OK) {
    cs->req_snapshot.pending = false;
  }
}

static void send_attach_requested(struct iterate_kit_call_signal *cs) {
  if (!cs || !cs->call_stream || cs->source[0] == '\0') return;
  char attach_json[512];
  int n = snprintf(
      attach_json,
      sizeof(attach_json),
      "[{\"type\":\"call/attach-requested\",\"payload\":{\"page\":\"%s\","
      "\"address\":{\"context\":\"%s\",\"source\":\"%s\"}}}]",
      cs->page,
      cs->call_context,
      cs->source);
  if (n > 0 && (size_t)n < sizeof(attach_json)) {
    (void)iterate_kit_stream_append(cs->call_stream, attach_json, (size_t)n);
  }
}

static void on_publish_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  struct iterate_kit_call_signal *cs = req->cs;
  req->pending = false;
  if (!cs || req->epoch != cs->epoch) return;
  if (!result || result->kind != CAPNWEB_RESULT_VALUE) {
    fail_signal(cs, "media.publish rejected");
    return;
  }

  struct capnweb_value sdp_val, sid_val;
  size_t sdp_len = 0U, sid_len = 0U;
  if (capnweb_value_object_get(&result->value, "sessionId", &sid_val)) {
    (void)capnweb_value_copy_string(
        &sid_val, cs->pub_session_id, sizeof(cs->pub_session_id), &sid_len);
  }
  if (!capnweb_value_object_get(&result->value, "sdp", &sdp_val) ||
      capnweb_value_copy_string(&sdp_val, cs->sdp_scratch, sizeof(cs->sdp_scratch), &sdp_len) != CAPNWEB_OK ||
      sdp_len == 0U) {
    fail_signal(cs, "media.publish missing sdp");
    return;
  }

  cs->published = true;
  cs->state = ITERATE_KIT_CALL_SIGNAL_LIVE;
  /* Attach our published mic source to our CallFacet participant so voice-openai
   * and other room participants receive our audio (matches call-engine.js). */
  send_attach_requested(cs);
  if (cs->cb.on_remote_sdp) {
    cs->cb.on_remote_sdp(cs->cb.context, cs->sdp_scratch, false);
  }
  maybe_pull(cs);
  request_snapshot_if_idle(cs);
}

static void on_confirm_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  (void)result;
  req->pending = false;
}

static void on_renegotiate_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  struct iterate_kit_call_signal *cs = req->cs;
  req->pending = false;
  if (!cs || req->epoch != cs->epoch) return;
  if (!result || result->kind != CAPNWEB_RESULT_VALUE) {
    fail_signal(cs, "media.renegotiate rejected");
  }
}

static void on_unpublish_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  (void)result;
  req->pending = false;
}

static const char *const open_device_socket_path[] = {"openDeviceSocket"};
static const char *const close_device_socket_path[] = {"closeDeviceSocket"};

static void on_device_socket_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  struct iterate_kit_call_signal *cs = req->cs;
  req->pending = false;
  if (!cs || req->epoch != cs->epoch) return;
  if (!result || result->kind != CAPNWEB_RESULT_VALUE) {
    fail_signal(cs, "call.openDeviceSocket failed");
    return;
  }
  struct capnweb_value url_val;
  size_t url_len = 0U;
  char url[512];
  if (!capnweb_value_object_get(&result->value, "url", &url_val) ||
      capnweb_value_copy_string(&url_val, url, sizeof(url), &url_len) != CAPNWEB_OK ||
      url_len == 0U) {
    fail_signal(cs, "call.openDeviceSocket missing url");
    return;
  }
  cs->state = ITERATE_KIT_CALL_SIGNAL_LIVE;
  if (cs->cb.on_device_socket) {
    cs->cb.on_device_socket(cs->cb.context, url);
  }
}

static void on_call_facet_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  struct iterate_kit_call_signal *cs = req->cs;
  req->pending = false;
  if (!cs || req->epoch != cs->epoch) return;
  if (!result || result->kind != CAPNWEB_RESULT_VALUE ||
      !capnweb_value_get_remote_capability(&result->value, &cs->call_facet)) {
    fail_signal(cs, "facets.get(call) failed");
    return;
  }
  cs->has_call_facet = true;

  struct capnweb_expression page_e = expr_str(cs->page);
  struct capnweb_expression name_e = expr_str(cs->device);
  struct capnweb_expression framed_e;
  framed_e.kind = CAPNWEB_EXPRESSION_BOOLEAN;
  framed_e.value.boolean = true;
  struct capnweb_expression standby_e;
  standby_e.kind = CAPNWEB_EXPRESSION_BOOLEAN;
  standby_e.value.boolean = cs->standby_only;
  struct capnweb_object_field fields[4];
  fields[0].key.data = "page";
  fields[0].key.length = 4U;
  fields[0].value = &page_e;
  fields[1].key.data = "name";
  fields[1].key.length = 4U;
  fields[1].value = &name_e;
  fields[2].key.data = "framed";
  fields[2].key.length = 6U;
  fields[2].value = &framed_e;
  fields[3].key.data = "standby";
  fields[3].key.length = 7U;
  fields[3].value = &standby_e;

  struct capnweb_expression input_obj;
  input_obj.kind = CAPNWEB_EXPRESSION_OBJECT;
  input_obj.value.object.fields = fields;
  input_obj.value.object.count = 4U;

  cs->req_device_socket.pending = true;
  cs->req_device_socket.epoch = cs->epoch;
  cs->req_device_socket.cs = cs;
  enum capnweb_status st = capnweb_session_call_expressions(
      cs->session,
      cs->call_facet,
      open_device_socket_path,
      1U,
      &input_obj,
      1U,
      on_device_socket_complete,
      &cs->req_device_socket);
  if (st != CAPNWEB_OK) {
    cs->req_device_socket.pending = false;
    fail_signal(cs, "call.openDeviceSocket send failed");
  }
}

static void on_close_device_socket_complete(
    void *context,
    const struct capnweb_result *result) {
  struct iterate_kit_call_signal_req *req = (struct iterate_kit_call_signal_req *)context;
  (void)result;
  if (req) req->pending = false;
}

static enum capnweb_status call_signal_start_internal(
    struct iterate_kit_call_signal *cs,
    const struct iterate_kit_call_signal_callbacks *callbacks,
    struct capnweb_session *session,
    struct iterate_kit_stream *call_stream,
    struct iterate_kit_stream_subscription *subscription,
    const char *call_context,
    const char *page,
    const char *device,
    bool invite_ai,
    bool standby_only,
    bool reuse_device_socket) {
  if (!cs || !callbacks || !session || !call_stream || (!standby_only && !subscription) ||
      !call_context || !*call_context || !page || !*page || !device || !*device) {
    return CAPNWEB_E_INVALID_ARGUMENT;
  }

  /* Preserve existing req_* epochs so late callbacks from a prior call that
   * are still in flight inside Cap'n Web never match the new call's epoch. */
  uint32_t next_epoch = cs->epoch + 1U;
  if (next_epoch == 0U) next_epoch = 1U;
  struct iterate_kit_call_signal_req saved_facet = cs->req_facet;
  struct iterate_kit_call_signal_req saved_ice = cs->req_ice;
  struct iterate_kit_call_signal_req saved_publish = cs->req_publish;
  struct iterate_kit_call_signal_req saved_snapshot = cs->req_snapshot;
  struct iterate_kit_call_signal_req saved_confirm = cs->req_confirm;
  struct iterate_kit_call_signal_req saved_pull = cs->req_pull;
  struct iterate_kit_call_signal_req saved_renegotiate = cs->req_renegotiate;
  struct iterate_kit_call_signal_req saved_unpublish = cs->req_unpublish;
  struct iterate_kit_call_signal_req saved_call_facet = cs->req_call_facet;
  struct iterate_kit_call_signal_req saved_device_socket = cs->req_device_socket;
  struct capnweb_remote_capability saved_call_cap = cs->call_facet;
  const bool had_call_cap = cs->has_call_facet;
  memset(cs, 0, sizeof(*cs));
  cs->req_facet = saved_facet;
  cs->req_ice = saved_ice;
  cs->req_publish = saved_publish;
  cs->req_snapshot = saved_snapshot;
  cs->req_confirm = saved_confirm;
  cs->req_pull = saved_pull;
  cs->req_renegotiate = saved_renegotiate;
  cs->req_unpublish = saved_unpublish;
  cs->req_call_facet = saved_call_facet;
  cs->req_device_socket = saved_device_socket;
  if (reuse_device_socket && had_call_cap) {
    cs->call_facet = saved_call_cap;
    cs->has_call_facet = true;
  }
  cs->epoch = next_epoch;
  cs->cb = *callbacks;
  cs->session = session;
  cs->call_stream = call_stream;
  cs->subscription = subscription;
  cs->invite_ai = invite_ai;
  cs->standby_only = standby_only;
  cs->reuse_device_socket = reuse_device_socket;
  snprintf(cs->call_context, sizeof(cs->call_context), "%s", call_context);
  snprintf(cs->page, sizeof(cs->page), "%s", page);
  snprintf(cs->device, sizeof(cs->device), "%s", device);
  snprintf(cs->source, sizeof(cs->source), "device-%s", page);
  cs->state = reuse_device_socket ? ITERATE_KIT_CALL_SIGNAL_LIVE : ITERATE_KIT_CALL_SIGNAL_OPENING;

  if (reuse_device_socket) {
    /* Standby PCM WebSocket is already connected: only append call/join-requested! */
  } else if (cs->cb.on_device_socket != NULL) {
    /* Fast binary PCM WebSocket path: mint a signed DeviceLeg socket directly on
     * CallFacet in parallel with call/join-requested (zero SFU / DTLS / ICE). */
    struct capnweb_expression arg = expr_str("call");
    cs->req_call_facet.pending = true;
    cs->req_call_facet.epoch = cs->epoch;
    cs->req_call_facet.cs = cs;
    enum capnweb_status st = capnweb_session_call_expressions(
        session,
        call_stream->capability,
        facets_get_path,
        2U,
        &arg,
        1U,
        on_call_facet_complete,
        &cs->req_call_facet);
    if (st != CAPNWEB_OK) {
      cs->req_call_facet.pending = false;
      fail_signal(cs, "facets.get(call) send failed");
      return st;
    }
    if (standby_only) {
      return CAPNWEB_OK;
    }
  } else {
    enum capnweb_status st = iterate_kit_stream_subscription_open(
        subscription,
        call_stream,
        cs->page,
        call_consumed_events,
        sizeof(call_consumed_events) / sizeof(call_consumed_events[0]),
        on_subscription_update,
        cs,
        cs->epoch);
    if (st != CAPNWEB_OK) {
      fail_signal(cs, "subscription open failed");
      return st;
    }

    struct capnweb_expression arg = expr_str("media");
    cs->req_facet.pending = true;
    cs->req_facet.epoch = cs->epoch;
    cs->req_facet.cs = cs;
    st = capnweb_session_call_expressions(
        session,
        call_stream->capability,
        facets_get_path,
        2U,
        &arg,
        1U,
        on_facet_complete,
        &cs->req_facet);
    if (st != CAPNWEB_OK) {
      cs->req_facet.pending = false;
      fail_signal(cs, "facets.get(media) send failed");
      return st;
    }
  }

  /* Append call/join-requested (and voice/session-requested) immediately at t=0
   * so CallFacet & voice-openai boot in parallel with subscription + media facet. */
  cs->joined_sent = true;
  {
    char events_json[512];
    int n;
    if (cs->invite_ai) {
      n = snprintf(
          events_json,
          sizeof(events_json),
          "[{\"type\":\"call/join-requested\",\"payload\":{\"page\":\"%s\",\"name\":\"%s\"}},"
          "{\"type\":\"voice/session-requested\",\"payload\":{\"facet\":\"voice-openai\"}}]",
          cs->page,
          cs->device);
    } else {
      n = snprintf(
          events_json,
          sizeof(events_json),
          "[{\"type\":\"call/join-requested\",\"payload\":{\"page\":\"%s\",\"name\":\"%s\"}}]",
          cs->page,
          cs->device);
    }
    if (n > 0 && (size_t)n < sizeof(events_json)) {
      (void)iterate_kit_stream_append(cs->call_stream, events_json, (size_t)n);
    }
  }
  return CAPNWEB_OK;
}

void iterate_kit_call_signal_update(struct iterate_kit_call_signal *cs) {
  if (!cs) return;
  if (cs->state == ITERATE_KIT_CALL_SIGNAL_OPENING) {
    if (cs->subscription && cs->subscription->state == ITERATE_KIT_SUBSCRIPTION_FAILED) {
      fail_signal(cs, "call subscription failed");
      return;
    }
    send_join_if_ready(cs);
  }
}

enum capnweb_status iterate_kit_call_signal_publish(
    struct iterate_kit_call_signal *cs,
    const char *mid,
    const char *sdp) {
  if (!cs || !cs->has_media_facet || !mid || !sdp) {
    return CAPNWEB_E_INVALID_ARGUMENT;
  }

  struct capnweb_expression trk_e = expr_str("mic");
  struct capnweb_expression kind_e = expr_str("audio");
  struct capnweb_expression mid_e = expr_str(mid);

  struct capnweb_object_field trk_fields[3];
  trk_fields[0].key.data = "track";
  trk_fields[0].key.length = 5U;
  trk_fields[0].value = &trk_e;
  trk_fields[1].key.data = "kind";
  trk_fields[1].key.length = 4U;
  trk_fields[1].value = &kind_e;
  trk_fields[2].key.data = "mid";
  trk_fields[2].key.length = 3U;
  trk_fields[2].value = &mid_e;

  struct capnweb_expression trk_obj;
  trk_obj.kind = CAPNWEB_EXPRESSION_OBJECT;
  trk_obj.value.object.fields = trk_fields;
  trk_obj.value.object.count = 3U;

  struct capnweb_expression tracks_arr;
  tracks_arr.kind = CAPNWEB_EXPRESSION_ARRAY;
  tracks_arr.value.array.values = &trk_obj;
  tracks_arr.value.array.count = 1U;

  struct capnweb_expression sdp_e = expr_str(sdp);
  struct capnweb_expression page_e = expr_str(cs->page);
  struct capnweb_expression label_e = expr_str(cs->device);

  struct capnweb_object_field input_fields[4];
  input_fields[0].key.data = "sdp";
  input_fields[0].key.length = 3U;
  input_fields[0].value = &sdp_e;
  input_fields[1].key.data = "tracks";
  input_fields[1].key.length = 6U;
  input_fields[1].value = &tracks_arr;
  input_fields[2].key.data = "page";
  input_fields[2].key.length = 4U;
  input_fields[2].value = &page_e;
  input_fields[3].key.data = "label";
  input_fields[3].key.length = 5U;
  input_fields[3].value = &label_e;

  struct capnweb_expression input_obj;
  input_obj.kind = CAPNWEB_EXPRESSION_OBJECT;
  input_obj.value.object.fields = input_fields;
  input_obj.value.object.count = 4U;

  struct capnweb_expression args[2];
  args[0] = expr_str(cs->source);
  args[1] = input_obj;

  cs->req_publish.pending = true;
  cs->req_publish.epoch = cs->epoch;
  cs->req_publish.cs = cs;

  enum capnweb_status st = capnweb_session_call_expressions(
      cs->session,
      cs->media_facet,
      publish_path,
      1U,
      args,
      2U,
      on_publish_complete,
      &cs->req_publish);
  if (st != CAPNWEB_OK) {
    cs->req_publish.pending = false;
  }
  return st;
}

enum capnweb_status iterate_kit_call_signal_confirm(
    struct iterate_kit_call_signal *cs) {
  if (!cs || !cs->has_media_facet || cs->confirmed || cs->pub_session_id[0] == '\0') {
    return CAPNWEB_OK;
  }
  cs->confirmed = true;
  /* Re-send call/attach-requested idempotently now that ICE+DTLS is connected,
   * guaranteeing it lands after call/joined even on a cold CallFacet DO. */
  send_attach_requested(cs);
  struct capnweb_expression args[2];
  args[0] = expr_str(cs->source);
  args[1] = expr_str(cs->pub_session_id);
  cs->req_confirm.pending = true;
  cs->req_confirm.epoch = cs->epoch;
  cs->req_confirm.cs = cs;
  enum capnweb_status st = capnweb_session_call_expressions(
      cs->session,
      cs->media_facet,
      confirm_path,
      1U,
      args,
      2U,
      on_confirm_complete,
      &cs->req_confirm);
  if (st != CAPNWEB_OK) {
    cs->req_confirm.pending = false;
  }
  return st;
}

enum capnweb_status iterate_kit_call_signal_renegotiate(
    struct iterate_kit_call_signal *cs,
    const char *sdp) {
  if (!cs || !cs->has_media_facet || !sdp || cs->sub_session_id[0] == '\0') {
    return CAPNWEB_E_INVALID_ARGUMENT;
  }

  struct capnweb_expression sid_e = expr_str(cs->sub_session_id);
  struct capnweb_expression sdp_e = expr_str(sdp);
  struct capnweb_object_field fields[2];
  fields[0].key.data = "subscriberSessionId";
  fields[0].key.length = 19U;
  fields[0].value = &sid_e;
  fields[1].key.data = "sdp";
  fields[1].key.length = 3U;
  fields[1].value = &sdp_e;

  struct capnweb_expression input_obj;
  input_obj.kind = CAPNWEB_EXPRESSION_OBJECT;
  input_obj.value.object.fields = fields;
  input_obj.value.object.count = 2U;

  cs->req_renegotiate.pending = true;
  cs->req_renegotiate.epoch = cs->epoch;
  cs->req_renegotiate.cs = cs;

  enum capnweb_status st = capnweb_session_call_expressions(
      cs->session,
      cs->media_facet,
      renegotiate_path,
      1U,
      &input_obj,
      1U,
      on_renegotiate_complete,
      &cs->req_renegotiate);
  if (st != CAPNWEB_OK) {
    cs->req_renegotiate.pending = false;
  }
  return st;
}

static enum capnweb_status call_signal_leave_internal(
    struct iterate_kit_call_signal *cs, bool keep_device_socket) {
  if (!cs) return CAPNWEB_E_INVALID_ARGUMENT;
  cs->epoch++;
  if (!keep_device_socket && cs->has_call_facet && cs->session) {
    struct capnweb_expression arg = expr_str(cs->page);
    cs->req_device_socket.pending = true;
    cs->req_device_socket.epoch = cs->epoch;
    cs->req_device_socket.cs = cs;
    (void)capnweb_session_call_expressions(
        cs->session,
        cs->call_facet,
        close_device_socket_path,
        1U,
        &arg,
        1U,
        on_close_device_socket_complete,
        &cs->req_device_socket);
    (void)capnweb_session_release_remote(cs->session, cs->call_facet);
    cs->has_call_facet = false;
  }
  if (cs->has_media_facet && cs->session) {
    if (cs->published) {
      struct capnweb_expression args[2];
      args[0] = expr_str(cs->source);
      args[1] = expr_str("hangup");
      cs->req_unpublish.pending = true;
      cs->req_unpublish.epoch = cs->epoch;
      cs->req_unpublish.cs = cs;
      (void)capnweb_session_call_expressions(
          cs->session,
          cs->media_facet,
          unpublish_path,
          1U,
          args,
          2U,
          on_unpublish_complete,
          &cs->req_unpublish);
    }
    (void)capnweb_session_release_remote(cs->session, cs->media_facet);
    cs->has_media_facet = false;
  }
  if (cs->call_stream && cs->joined_sent) {
    char ev[256];
    int n = snprintf(
        ev, sizeof(ev),
        "[{\"type\":\"call/leave-requested\",\"payload\":{\"page\":\"%s\"}}]",
        cs->page);
    if (n > 0 && (size_t)n < sizeof(ev)) {
      (void)iterate_kit_stream_append(cs->call_stream, ev, (size_t)n);
    }
  }
  if (cs->subscription) {
    (void)iterate_kit_stream_subscription_close(cs->subscription);
  }
  cs->published = false;
  cs->confirmed = false;
  cs->joined_sent = false;
  cs->pub_session_id[0] = '\0';
  cs->sub_session_id[0] = '\0';
  cs->pending_src[0] = '\0';
  cs->pending_trk[0] = '\0';
  cs->subscribed_track[0] = '\0';
  cs->state = ITERATE_KIT_CALL_SIGNAL_CLOSED;
  return CAPNWEB_OK;
}

enum capnweb_status iterate_kit_call_signal_start(
    struct iterate_kit_call_signal *cs,
    const struct iterate_kit_call_signal_callbacks *callbacks,
    struct capnweb_session *session,
    struct iterate_kit_stream *call_stream,
    struct iterate_kit_stream_subscription *subscription,
    const char *call_context,
    const char *page,
    const char *device,
    bool invite_ai) {
  return call_signal_start_internal(
      cs, callbacks, session, call_stream, subscription,
      call_context, page, device, invite_ai, false, false);
}

enum capnweb_status iterate_kit_call_signal_start_reuse_socket(
    struct iterate_kit_call_signal *cs,
    const struct iterate_kit_call_signal_callbacks *callbacks,
    struct capnweb_session *session,
    struct iterate_kit_stream *call_stream,
    struct iterate_kit_stream_subscription *subscription,
    const char *call_context,
    const char *page,
    const char *device,
    bool invite_ai) {
  return call_signal_start_internal(
      cs, callbacks, session, call_stream, subscription,
      call_context, page, device, invite_ai, false, true);
}

enum capnweb_status iterate_kit_call_signal_prewarm(
    struct iterate_kit_call_signal *cs,
    const struct iterate_kit_call_signal_callbacks *callbacks,
    struct capnweb_session *session,
    struct iterate_kit_stream *call_stream,
    const char *call_context,
    const char *page,
    const char *device) {
  return call_signal_start_internal(
      cs, callbacks, session, call_stream, NULL,
      call_context, page, device, false, true, false);
}

enum capnweb_status iterate_kit_call_signal_leave(
    struct iterate_kit_call_signal *cs) {
  return call_signal_leave_internal(cs, false);
}

enum capnweb_status iterate_kit_call_signal_leave_keep_socket(
    struct iterate_kit_call_signal *cs) {
  return call_signal_leave_internal(cs, true);
}

void iterate_kit_call_signal_session_ended(struct iterate_kit_call_signal *cs) {
  if (!cs) return;
  cs->epoch++;
  cs->req_facet.pending = false;
  cs->req_ice.pending = false;
  cs->req_publish.pending = false;
  cs->req_confirm.pending = false;
  cs->req_unpublish.pending = false;
  cs->req_pull.pending = false;
  cs->req_renegotiate.pending = false;
  cs->req_snapshot.pending = false;
  cs->req_call_facet.pending = false;
  cs->req_device_socket.pending = false;
  cs->has_media_facet = false;
  cs->has_call_facet = false;
  cs->published = false;
  cs->confirmed = false;
  cs->joined_sent = false;
  cs->pub_session_id[0] = '\0';
  cs->sub_session_id[0] = '\0';
  cs->pending_src[0] = '\0';
  cs->pending_trk[0] = '\0';
  cs->subscribed_track[0] = '\0';
  cs->state = ITERATE_KIT_CALL_SIGNAL_CLOSED;
}
