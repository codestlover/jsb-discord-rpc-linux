#ifndef JSB_INPROC_SIDECAR_H_
#define JSB_INPROC_SIDECAR_H_

#include "jsb_rpc_ipc.h"

/* Start the in-process sidecar thread. Idempotent. */
void inproc_sidecar_ensure_started();

/* Stop the sidecar thread and block until it exits. Called at DLL detach. */
void inproc_sidecar_stop();

/* Push a STATE message. Returns false if not started. */
bool inproc_sidecar_push_state(const JsbRpcStatePayload& payload);

/* Push a CLEAR message. Returns false if not started. */
bool inproc_sidecar_push_clear(const JsbRpcClearPayload& payload);

/* Push a GOODBYE message (clear + session reset). */
void inproc_sidecar_push_goodbye(const JsbRpcGoodbyePayload& payload);

#endif /* JSB_INPROC_SIDECAR_H_ */
