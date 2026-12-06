#include "remotewm/vault/credential_delivery.h"

#include <string>
#include <utility>

namespace remotewm::vault {

namespace {

void wipeString(std::string* s) {
    if (!s)
        return;
    s->resize(s->capacity());  // no reallocation; makes the slack beyond size() addressable too
    secureZero(s->data(), s->size());
    s->clear();
}

void wipeInline(v1::ProvideCredential& pc) {
    if (pc.secret_case() == v1::ProvideCredential::kInlineSecret)
        wipeString(pc.mutable_inline_secret());
}

}  // namespace

Status sendCredentialOneShot(ipc::Connection& connection, const google::protobuf::MessageLite& requestMessage,
                             SecureBuffer secret) {
    if (secret.size() > kMaxCredentialOneShotBytes)
        return fail(ErrorCode::ResourceExhausted, "secret too large");
    if (!connection.isOpen())
        return fail(ErrorCode::Unavailable, "ipc connection closed");
    auto channel = createOneShotChannel();
    if (!channel)
        return std::unexpected(channel.error());

    // 1. The message, with the read end attached to it. The connection duplicates the descriptor,
    //    so our copy can go right away: afterwards only the in-flight duplicate can read the secret.
    const int readEnd = channel->workerEnd.get();
    if (auto sent = connection.sendWithFds(requestMessage, std::span<const int>(&readEnd, 1)); !sent)
        return std::unexpected(sent.error());  // nothing queued; both ends close; no secret written
    channel->workerEnd.reset();

    // 2. The secret, exactly once. It fits the socket buffer (size capped above), so this does not
    //    wait for the worker; the timeout only bounds pathological cases. deliverSecret checks the
    //    channel's peer uid, half-closes and closes the broker end.
    return deliverSecret(std::move(channel->brokerEnd), secret, std::chrono::seconds(2));
    // `secret` (by value) is zeroised and freed by ~SecureBuffer on return.
}

Status sendCredentialOneShot(ipc::Connection& connection, v1::CoreToWorker& message, SecureBuffer secret) {
    if (!message.has_provide_credential())
        return fail(ErrorCode::InvalidArgument, "message is not a ProvideCredential");
    auto* pc = message.mutable_provide_credential();
    wipeInline(*pc);
    pc->set_credential_fd_passed(true);
    return sendCredentialOneShot(connection, static_cast<const google::protobuf::MessageLite&>(message),
                                 std::move(secret));
}

Status sendCredentialInlineForTests(ipc::Connection& connection, v1::CoreToWorker& message, SecureBuffer secret) {
    if (!message.has_provide_credential())
        return fail(ErrorCode::InvalidArgument, "message is not a ProvideCredential");
    auto* pc = message.mutable_provide_credential();
    wipeInline(*pc);
    pc->set_inline_secret(secret.data(), secret.size());
    const Status sent = connection.sendSensitive(message);
    wipeString(pc->mutable_inline_secret());
    pc->clear_secret();
    return sent;
}

Result<SecureBuffer> receiveCredential(v1::ProvideCredential& credential, ipc::ReceivedFds& fds,
                                       InlineSecretPolicy inlinePolicy, std::chrono::milliseconds timeout) {
    ipc::ReceivedFds owned = std::move(fds);  // whatever we do not take is closed on return
    switch (credential.secret_case()) {
        case v1::ProvideCredential::kCredentialFdPassed: {
            if (!credential.credential_fd_passed() || owned.size() != 1)
                return fail(ErrorCode::ProtocolError, "credential_fd_passed requires exactly one attached descriptor");
            return receiveCredentialOneShot(owned.take(0), timeout);
        }
        case v1::ProvideCredential::kInlineSecret: {
            std::string* bytes = credential.mutable_inline_secret();
            if (inlinePolicy != InlineSecretPolicy::AllowForTestsOnly) {
                wipeString(bytes);
                credential.clear_secret();
                return fail(ErrorCode::PermissionDenied, "inline credential delivery is disabled");
            }
            auto out = SecureBuffer::copyFrom(
                std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(bytes->data()), bytes->size()));
            wipeString(bytes);
            credential.clear_secret();
            return out;
        }
        case v1::ProvideCredential::kCancelled:
        case v1::ProvideCredential::SECRET_NOT_SET:
            break;
    }
    return fail(ErrorCode::Cancelled, "no credential provided");
}

}  // namespace remotewm::vault
