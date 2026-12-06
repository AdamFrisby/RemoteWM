// Credential delivery over remotewm::ipc (security review 2026-12-05 finding 3; design §15.3, §24.2;
// AUTH-006/007). Target: remotewm::vault_ipc (the only part of libs/vault that depends on Qt / remotewm::ipc;
// remotewm::vault itself stays Qt-free).
//
// Production path ("one-shot fd"):
//   core:   sendCredentialOneShot(workerConnection, coreToWorker, std::move(secret))
//             - creates a vault one-shot channel (anonymous AF_UNIX socketpair, one direction),
//             - sends the ProvideCredential message with secret = credential_fd_passed and the
//               channel's read end attached to that very message (SCM_RIGHTS),
//             - writes the secret exactly once into the channel and closes its end.
//   worker: receiveCredential(provideCredential, fds)  ->  SecureBuffer
//             - takes the single attached descriptor and reads the secret into secure memory.
// The secret never appears in a protobuf message, a QByteArray, the IPC frame buffers or a log; the
// only user-space copies are the two SecureBuffers (sender's is destroyed before the call returns).
//
// Inline delivery (ProvideCredential.inline_secret) exists for tests and fake workers only. It is
// refused on the receiving side unless the caller passes InlineSecretPolicy::AllowForTestsOnly, and
// the sending side has to ask for it by name (sendCredentialInlineForTests).
#pragma once
#include <chrono>

#include "remotewm/base/result.h"
#include "remotewm/ipc/connection.h"
#include "remotewm/vault/one_shot_channel.h"
#include "remotewm/vault/secure_buffer.h"
#include "worker_control.pb.h"

namespace remotewm::vault {

// Generic form: `requestMessage` is any message that tells the peer "a one-shot credential
// descriptor accompanies this message" (for the worker protocol use the CoreToWorker overload,
// which sets that flag itself). Exactly one descriptor is attached. `secret` is consumed and
// zeroised before the function returns, on success and on failure.
// Errors: Unavailable (connection closed), ResourceExhausted (secret larger than
// kMaxCredentialOneShotBytes, message too large, out of descriptors), IoError.
// If the message was queued but writing the secret failed, the peer observes a channel that
// closes without a secret (receiveCredential -> Unavailable): fail closed, never a partial secret.
Status sendCredentialOneShot(ipc::Connection& connection, const google::protobuf::MessageLite& requestMessage,
                             SecureBuffer secret);

// Worker-protocol form: `message` must hold provide_credential with request_id/kind/username/
// domain filled in; its secret oneof is set to credential_fd_passed = true here (wiping any
// inline_secret a caller may have left in it). InvalidArgument if it is not a ProvideCredential.
Status sendCredentialOneShot(ipc::Connection& connection, v1::CoreToWorker& message, SecureBuffer secret);

// TEST-ONLY inline delivery: puts the secret into inline_secret, sends the message with
// Connection::sendSensitive (frame buffer wiped after the write) and wipes the protobuf field.
// Production workers reject it.
Status sendCredentialInlineForTests(ipc::Connection& connection, v1::CoreToWorker& message, SecureBuffer secret);

enum class InlineSecretPolicy {
    Forbid,             // production: inline_secret => PermissionDenied (and the bytes are wiped)
    AllowForTestsOnly,  // explicit opt-in (test harnesses, mock worker behind a test-only switch)
};

// Worker side. Consumes the descriptors in `fds` (everything not used is closed) and wipes any
// inline secret bytes held by `credential` before returning.
//   credential_fd_passed: exactly one descriptor must be attached (ProtocolError otherwise);
//                         returns the secret read from it.
//   inline_secret:        AllowForTestsOnly -> copied into a SecureBuffer; Forbid -> PermissionDenied.
//   cancelled / not set:  Cancelled.
Result<SecureBuffer> receiveCredential(v1::ProvideCredential& credential, ipc::ReceivedFds& fds,
                                       InlineSecretPolicy inlinePolicy = InlineSecretPolicy::Forbid,
                                       std::chrono::milliseconds timeout = std::chrono::seconds(5));

}  // namespace remotewm::vault
