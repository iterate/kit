#include "iterate/kit/capabilities/conversation.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum {
  TOKEN_CAPACITY = 128,
  CALL_CAPACITY = 8,
  OUTPUT_CAPACITY = 128,
  CAPTURE_CAPACITY = 16,
  MESSAGE_CAPACITY = 1024,
};

struct fixture {
  struct capnweb_session session;
  struct capnweb_pending_call pending_calls[CALL_CAPACITY];
  struct capnweb_export exports[CALL_CAPACITY];
  struct capnweb_import imports[CALL_CAPACITY];
  struct capnweb_json_token tokens[TOKEN_CAPACITY];
  char output_buffer[OUTPUT_CAPACITY];
  char captured[CAPTURE_CAPACITY][MESSAGE_CAPACITY];
  size_t captured_lengths[CAPTURE_CAPACITY];
  size_t captured_count;
  bool message_open;
  struct iterate_kit_conversation_control ctrl;
  struct iterate_kit_module mod;
  struct iterate_kit_peer peer;
  int next_import;
};

#include "capnweb_capture.h"

static void fixture_init(struct fixture *f) {
  memset(f, 0, sizeof(*f));
  f->next_import = 1;
  f->mod = iterate_kit_conversation_control_module(&f->ctrl);
  static const char desc[] = "{}";
  const struct iterate_kit_peer_options peer_opts = {
    .description_expression = desc,
    .description_expression_length = sizeof(desc) - 1U,
    .modules = &f->mod,
    .module_count = 1U,
  };
  assert(iterate_kit_peer_init(&f->peer, &peer_opts) == CAPNWEB_OK);

  struct capnweb_session_options opts = {
    iterate_kit_peer_capability(&f->peer),
    capture_fragment,
    f,
    f->pending_calls,
    CALL_CAPACITY,
    f->exports,
    CALL_CAPACITY,
    f->imports,
    CALL_CAPACITY,
    f->tokens,
    TOKEN_CAPACITY,
    f->output_buffer,
    sizeof(f->output_buffer),
  };
  assert(capnweb_session_init(&f->session, &opts) == CAPNWEB_OK);
}

static const char *call_method(
    struct fixture *f, const char *method, const char *args_json) {
  char msg[512];
  f->captured_count = 0U;
  int n = snprintf(
      msg,
      sizeof(msg),
      "[\"push\",[\"pipeline\",0,[\"conversation\",\"%s\"],%s]]",
      method,
      args_json);
  assert(n > 0 && (size_t)n < sizeof(msg));
  assert(capnweb_session_receive(&f->session, msg, (size_t)n) == CAPNWEB_OK);

  int pull_id = f->next_import++;
  n = snprintf(msg, sizeof(msg), "[\"pull\",%d]", pull_id);
  assert(n > 0 && (size_t)n < sizeof(msg));
  assert(capnweb_session_receive(&f->session, msg, (size_t)n) == CAPNWEB_OK);
  assert(f->captured_count >= 1U);
  return f->captured[f->captured_count - 1U];
}

static void test_start_default_and_with_options(void) {
  static struct fixture f;
  fixture_init(&f);

  const char *reply = call_method(&f, "start", "[]");
  assert(strstr(reply, "[\"resolve\",1,true]") != NULL);
  assert(f.ctrl.start_call);
  assert(f.ctrl.invite_ai);
  assert(!f.ctrl.has_invite_ai);
  assert(f.ctrl.context[0] == '\0');
  assert(f.ctrl.say[0] == '\0');

  memset(&f.ctrl, 0, sizeof(f.ctrl));
  reply = call_method(
      &f,
      "start",
      "[{\"context\":\"/agents/meet/standup\",\"inviteAi\":false,\"say\":\"Hello room\"}]");
  assert(strstr(reply, "[\"resolve\",2,true]") != NULL);
  assert(f.ctrl.start_call);
  assert(!f.ctrl.invite_ai);
  assert(f.ctrl.has_invite_ai);
  assert(strcmp(f.ctrl.context, "/agents/meet/standup") == 0);
  assert(strcmp(f.ctrl.say, "Hello room") == 0);

  capnweb_session_close(&f.session);
}

static void test_join_requires_valid_context(void) {
  static struct fixture f;
  fixture_init(&f);

  /* Missing context -> TypeError */
  const char *reply = call_method(&f, "join", "[]");
  assert(strstr(reply, "[\"reject\",1,[\"error\",\"TypeError\"") != NULL);
  assert(!f.ctrl.join_call);

  /* Relative or traversal context -> TypeError */
  reply = call_method(&f, "join", "[{\"context\":\"calls/room\"}]");
  assert(strstr(reply, "[\"reject\",2,[\"error\",\"TypeError\"") != NULL);
  assert(!f.ctrl.join_call);

  reply = call_method(&f, "join", "[{\"context\":\"/calls/../secret\"}]");
  assert(strstr(reply, "[\"reject\",3,[\"error\",\"TypeError\"") != NULL);
  assert(!f.ctrl.join_call);

  /* Valid context defaults inviteAi to false. */
  reply = call_method(&f, "join", "[{\"context\":\"/calls/room\"}]");
  assert(strstr(reply, "[\"resolve\",4,true]") != NULL);
  assert(f.ctrl.join_call);
  assert(!f.ctrl.invite_ai);
  assert(strcmp(f.ctrl.context, "/calls/room") == 0);

  /* Valid context with inviteAi:true and say. */
  memset(&f.ctrl, 0, sizeof(f.ctrl));
  reply = call_method(
      &f,
      "join",
      "[{\"context\":\"/calls/kitchen\",\"inviteAi\":true,\"say\":\"Dinner is ready\"}]");
  assert(strstr(reply, "[\"resolve\",5,true]") != NULL);
  assert(f.ctrl.join_call);
  assert(f.ctrl.invite_ai);
  assert(strcmp(f.ctrl.context, "/calls/kitchen") == 0);
  assert(strcmp(f.ctrl.say, "Dinner is ready") == 0);

  capnweb_session_close(&f.session);
}

static void test_stream_and_end(void) {
  static struct fixture f;
  fixture_init(&f);

  const char *reply =
      call_method(&f, "stream", "[{\"context\":\"/devices/satellite1\"}]");
  assert(strstr(reply, "[\"resolve\",1,true]") != NULL);
  assert(f.ctrl.start_stream);
  assert(!f.ctrl.invite_ai);
  assert(strcmp(f.ctrl.context, "/devices/satellite1") == 0);

  reply = call_method(&f, "end", "[]");
  assert(strstr(reply, "[\"resolve\",2,true]") != NULL);
  assert(f.ctrl.end_call);

  capnweb_session_close(&f.session);
}

static void test_ring_and_cancel_ring(void) {
  static struct fixture f;
  fixture_init(&f);

  const char *reply = call_method(
      &f,
      "ring",
      "[{\"context\":\"/agents/main\",\"caller\":\"Jonas\",\"say\":\"Pick up\",\"timeoutMs\":15000}]");
  assert(strstr(reply, "[\"resolve\",1,true]") != NULL);
  assert(f.ctrl.ring_call);
  assert(f.ctrl.invite_ai);
  assert(strcmp(f.ctrl.context, "/agents/main") == 0);
  assert(strcmp(f.ctrl.caller, "Jonas") == 0);
  assert(strcmp(f.ctrl.say, "Pick up") == 0);
  assert(f.ctrl.ring_timeout_ms == 15000U);

  reply = call_method(&f, "cancelRing", "[]");
  assert(strstr(reply, "[\"resolve\",2,true]") != NULL);
  assert(f.ctrl.cancel_ring);

  reply = call_method(&f, "ring", "[{\"timeoutMs\":100}]");
  assert(strstr(reply, "[\"reject\",3,[\"error\",\"RangeError\"") != NULL);

  capnweb_session_close(&f.session);
}

int main(void) {
  test_start_default_and_with_options();
  test_join_requires_valid_context();
  test_stream_and_end();
  test_ring_and_cancel_ring();
  printf("conversation_capability_test: OK\n");
  return 0;
}
