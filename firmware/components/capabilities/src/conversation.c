#include "iterate/kit/capabilities/conversation.h"

#include "iterate/kit/capabilities/arguments.h"

#include <string.h>

static const char *const start_path[] = {"conversation", "start"};
static const char *const join_path[] = {"conversation", "join"};
static const char *const ring_path[] = {"conversation", "ring"};
static const char *const cancel_ring_path[] = {"conversation", "cancelRing"};
static const char *const stream_path[] = {"conversation", "stream"};
static const char *const end_path[] = {"conversation", "end"};

static bool is_valid_context_path(const char *path, size_t length) {
  if (path == NULL || length == 0U || path[0] != '/') return false;
  if (strstr(path, "..") != NULL) return false;
  for (size_t i = 0U; i < length; ++i) {
    unsigned char ch = (unsigned char)path[i];
    if (ch <= 0x20U || ch == '"' || ch == '\\') return false;
  }
  return true;
}

static bool parse_options(
    const struct capnweb_call *call,
    struct capnweb_reply *reply,
    bool require_context,
    bool default_invite_ai,
    struct iterate_kit_conversation_control *out,
    enum capnweb_status *reply_status) {
  char context[ITERATE_KIT_CONVERSATION_CONTEXT_CAPACITY];
  char say[ITERATE_KIT_CONVERSATION_SAY_CAPACITY];
  size_t context_len = 0U;
  size_t say_len = 0U;
  bool invite_ai = default_invite_ai;
  bool has_invite_ai = false;

  context[0] = '\0';
  say[0] = '\0';

  if (call != NULL && call->has_arguments &&
      capnweb_value_array_size(&call->arguments) > 0U) {
    struct capnweb_value object = {0};
    struct capnweb_value field = {0};
    if (!iterate_kit_read_object_argument(call, &object)) {
      *reply_status = capnweb_reply_set_error(
          reply, "TypeError", "conversation options must be an object");
      return false;
    }
    if (capnweb_value_object_get(&object, "context", &field)) {
      if (!iterate_kit_read_string_field(
              &object, "context", context, sizeof(context), &context_len) ||
          !is_valid_context_path(context, context_len)) {
        *reply_status = capnweb_reply_set_error(
            reply,
            "TypeError",
            "conversation context must be an absolute path starting with '/'");
        return false;
      }
    }
    if (capnweb_value_object_get(&object, "inviteAi", &field)) {
      if (!capnweb_value_get_boolean(&field, &invite_ai)) {
        *reply_status = capnweb_reply_set_error(
            reply, "TypeError", "conversation inviteAi must be a boolean");
        return false;
      }
      has_invite_ai = true;
    }
    if (capnweb_value_object_get(&object, "say", &field)) {
      if (!iterate_kit_read_string_field(
              &object, "say", say, sizeof(say), &say_len)) {
        *reply_status = capnweb_reply_set_error(
            reply, "TypeError", "conversation say must be a string");
        return false;
      }
    }
  }

  if (require_context && context_len == 0U) {
    *reply_status = capnweb_reply_set_error(
        reply, "TypeError", "conversation.join needs {context}");
    return false;
  }

  memcpy(out->context, context, context_len + 1U);
  memcpy(out->say, say, say_len + 1U);
  out->invite_ai = invite_ai;
  out->has_invite_ai = has_invite_ai;
  *reply_status = CAPNWEB_OK;
  return true;
}

static enum capnweb_status start(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_conversation_control *conversation = context;
  enum capnweb_status status = CAPNWEB_OK;
  if (!parse_options(call, reply, false, true, conversation, &status)) {
    return status;
  }
  conversation->start_call = true;
  return capnweb_reply_set_boolean(reply, true);
}

static enum capnweb_status join(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_conversation_control *conversation = context;
  enum capnweb_status status = CAPNWEB_OK;
  if (!parse_options(call, reply, true, false, conversation, &status)) {
    return status;
  }
  conversation->join_call = true;
  return capnweb_reply_set_boolean(reply, true);
}

static enum capnweb_status ring(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_conversation_control *conversation = context;
  enum capnweb_status status = CAPNWEB_OK;
  if (!parse_options(call, reply, false, true, conversation, &status)) {
    return status;
  }
  conversation->caller[0] = '\0';
  conversation->ring_timeout_ms = 30000U;
  if (call != NULL && call->has_arguments &&
      capnweb_value_array_size(&call->arguments) > 0U) {
    struct capnweb_value object = {0};
    struct capnweb_value field = {0};
    if (iterate_kit_read_object_argument(call, &object)) {
      if (capnweb_value_object_get(&object, "caller", &field)) {
        size_t caller_len = 0U;
        if (!iterate_kit_read_string_field(
                &object, "caller", conversation->caller, sizeof(conversation->caller), &caller_len)) {
          return capnweb_reply_set_error(reply, "TypeError", "conversation caller must be a string");
        }
      }
      if (capnweb_value_object_get(&object, "timeoutMs", &field)) {
        int64_t timeout = 0;
        if (!iterate_kit_read_int_field(&object, "timeoutMs", &timeout) ||
            timeout < 1000 || timeout > 120000) {
          return capnweb_reply_set_error(
              reply, "RangeError", "conversation timeoutMs must be 1000..120000");
        }
        conversation->ring_timeout_ms = (uint32_t)timeout;
      }
    }
  }
  conversation->ring_call = true;
  return capnweb_reply_set_boolean(reply, true);
}

static enum capnweb_status cancel_ring(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_conversation_control *conversation = context;
  (void)call;
  conversation->cancel_ring = true;
  return capnweb_reply_set_boolean(reply, true);
}

static enum capnweb_status stream(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_conversation_control *conversation = context;
  enum capnweb_status status = CAPNWEB_OK;
  if (!parse_options(call, reply, false, false, conversation, &status)) {
    return status;
  }
  conversation->start_stream = true;
  return capnweb_reply_set_boolean(reply, true);
}

static enum capnweb_status end(
    void *context,
    const struct capnweb_call *call,
    struct capnweb_reply *reply) {
  struct iterate_kit_conversation_control *conversation = context;
  (void)call;
  conversation->end_call = true;
  return capnweb_reply_set_boolean(reply, true);
}

struct iterate_kit_module iterate_kit_conversation_control_module(
    struct iterate_kit_conversation_control *conversation) {
  static const struct iterate_kit_method methods[] = {
    {start_path, 2U, start},
    {join_path, 2U, join},
    {ring_path, 2U, ring},
    {cancel_ring_path, 2U, cancel_ring},
    {stream_path, 2U, stream},
    {end_path, 2U, end},
  };
  const struct iterate_kit_module module = {
    .methods = methods,
    .method_count = sizeof(methods) / sizeof(methods[0]),
    .context = conversation,
    .close = NULL,
    .session_ended = NULL,
  };
  return module;
}
