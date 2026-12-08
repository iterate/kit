#ifndef ITERATE_KIT_CAPABILITIES_CONVERSATION_H
#define ITERATE_KIT_CAPABILITIES_CONVERSATION_H

#include "iterate/kit/peer.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  ITERATE_KIT_CONVERSATION_CONTEXT_CAPACITY = 128,
  ITERATE_KIT_CONVERSATION_SAY_CAPACITY = 256,
};

/**
 * `conversation.start()`, `conversation.join()`, `conversation.stream()`, and
 * `conversation.end()`: the remote press and arbitrary-context call pull.
 *
 * Each call latches an edge and optional target parameters (`context`,
 * `inviteAi`, `say`); the voice loop consumes them on its next pass. Dispatch
 * and the loop both run on the app task, so the latches need no atomics. A
 * `true` answer means the edge was latched, not that a call exists: call state
 * is the loop's, and `health()` reports it.
 */
struct iterate_kit_conversation_control {
  bool start_call;
  bool join_call;
  bool start_stream;
  bool end_call;
  bool invite_ai;
  bool has_invite_ai;
  char context[ITERATE_KIT_CONVERSATION_CONTEXT_CAPACITY];
  char say[ITERATE_KIT_CONVERSATION_SAY_CAPACITY];
};

struct iterate_kit_module iterate_kit_conversation_control_module(
    struct iterate_kit_conversation_control *conversation);

#ifdef __cplusplus
}
#endif

#endif
