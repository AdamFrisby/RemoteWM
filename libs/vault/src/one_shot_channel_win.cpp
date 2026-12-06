// Windows one-shot channel (ADR 0016): an anonymous pipe. The broker (core) keeps the write end, the read end is
// duplicated into exactly one worker. The pipe buffer holds the whole frame, so the broker's single write never waits
// for the worker. The SO_PEERCRED check of the POSIX version is replaced by the handle-transfer rule: only core can
// place a handle into a worker (ipc::Connection broker mode), and only core holds the write end.
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <thread>

#include "remotewm/vault/one_shot_channel.h"

namespace remotewm::vault {
namespace {
constexpr std::uint8_t kFrameMagic[4] = {'R', 'W', 'M', '1'};
using Clock = std::chrono::steady_clock;

HANDLE H(int fd) {
    return LongToHandle(fd);
}

Status writeAll(HANDLE h, const std::uint8_t* p, std::size_t n) {
    while (n) {
        DWORD wrote = 0;
        if (!::WriteFile(h, p, static_cast<DWORD>(n), &wrote, nullptr))
            return fail(ErrorCode::Unavailable, "one-shot channel peer closed");
        p += wrote;
        n -= wrote;
    }
    return {};
}

// Reads exactly n bytes; Ok(false) means clean EOF before the first byte. Anonymous pipes have no overlapped I/O:
// wait with PeekNamedPipe so the deadline holds.
Result<bool> readExact(HANDLE h, std::uint8_t* p, std::size_t n, Clock::time_point deadline) {
    std::size_t got = 0;
    while (got < n) {
        DWORD avail = 0;
        if (!::PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) {
            if (::GetLastError() == ERROR_BROKEN_PIPE) {
                if (got == 0)
                    return false;
                return fail(ErrorCode::ProtocolError, "one-shot channel truncated");
            }
            return fail(ErrorCode::IoError, "one-shot channel read failed");
        }
        if (avail == 0) {
            if (Clock::now() >= deadline)
                return fail(ErrorCode::Timeout, "one-shot channel timed out");
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        DWORD r = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(n - got, avail));
        if (!::ReadFile(h, p + got, want, &r, nullptr))
            return fail(ErrorCode::IoError, "one-shot channel read failed");
        got += r;
    }
    return true;
}
}  // namespace

void UniqueFd::reset(int fd) noexcept {
    if (fd_ >= 0)
        ::CloseHandle(H(fd_));
    fd_ = fd;
}

Result<OneShotChannel> createOneShotChannel() {
    HANDLE readEnd = nullptr, writeEnd = nullptr;
    if (!::CreatePipe(&readEnd, &writeEnd, nullptr, static_cast<DWORD>(kMaxOneShotSecretBytes + 64)))
        return fail(ErrorCode::IoError, "CreatePipe failed");
    OneShotChannel ch;
    ch.brokerEnd.reset(HandleToLong(writeEnd));
    ch.workerEnd.reset(HandleToLong(readEnd));
    return ch;
}

Status allowInherit(const UniqueFd& fd) {
    if (!::SetHandleInformation(H(fd.get()), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
        return fail(ErrorCode::IoError, "SetHandleInformation failed");
    return {};
}

Status deliverSecret(UniqueFd brokerEnd, const SecureBuffer& secret, std::chrono::milliseconds /*timeout*/) {
    if (!brokerEnd.valid())
        return fail(ErrorCode::InvalidArgument, "channel already consumed");
    if (secret.size() > kMaxOneShotSecretBytes)
        return fail(ErrorCode::ResourceExhausted, "secret too large");
    std::uint8_t header[8];
    std::memcpy(header, kFrameMagic, 4);
    const auto n = static_cast<std::uint32_t>(secret.size());
    for (int i = 0; i < 4; ++i)
        header[4 + i] = static_cast<std::uint8_t>(n >> (8 * i));
    if (auto st = writeAll(H(brokerEnd.get()), header, sizeof header); !st)
        return st;
    if (auto st = writeAll(H(brokerEnd.get()), secret.data(), secret.size()); !st)
        return st;
    brokerEnd.reset();  // EOF for the reader
    return {};
}

Result<SecureBuffer> receiveSecret(UniqueFd workerEnd, std::size_t maxBytes, std::chrono::milliseconds timeout) {
    if (!workerEnd.valid())
        return fail(ErrorCode::InvalidArgument, "channel already consumed");
    const auto deadline = Clock::now() + timeout;
    HANDLE h = H(workerEnd.get());
    std::uint8_t header[8];
    auto hd = readExact(h, header, sizeof header, deadline);
    if (!hd)
        return std::unexpected(hd.error());
    if (!*hd)
        return fail(ErrorCode::Unavailable, "one-shot channel closed without a secret (already consumed?)");
    if (std::memcmp(header, kFrameMagic, 4) != 0)
        return fail(ErrorCode::ProtocolError, "one-shot frame magic");
    std::uint32_t n = 0;
    for (int i = 0; i < 4; ++i)
        n |= static_cast<std::uint32_t>(header[4 + i]) << (8 * i);
    if (n > maxBytes || n > kMaxOneShotSecretBytes)
        return fail(ErrorCode::ResourceExhausted, "one-shot secret too large");
    auto buf = SecureBuffer::allocate(n);
    if (!buf)
        return buf;
    if (n) {
        auto r = readExact(h, buf->data(), n, deadline);
        if (!r)
            return std::unexpected(r.error());
        if (!*r)
            return fail(ErrorCode::ProtocolError, "one-shot channel truncated");
    }
    std::uint8_t extra = 0;
    auto tail = readExact(h, &extra, 1, deadline);
    if (!tail)
        return std::unexpected(tail.error());
    if (*tail)
        return fail(ErrorCode::ProtocolError, "one-shot channel carried more than one secret");
    workerEnd.reset();
    return buf;
}

Result<SecureBuffer> receiveCredentialOneShot(int fd, std::chrono::milliseconds timeout) {
    UniqueFd owned(fd);
    if (fd < 0)
        return fail(ErrorCode::InvalidArgument, "no credential descriptor");
    DWORD flags = 0;
    if (::GetFileType(H(fd)) != FILE_TYPE_PIPE || !::GetNamedPipeInfo(H(fd), &flags, nullptr, nullptr, nullptr))
        return fail(ErrorCode::ProtocolError, "credential descriptor is not a one-shot channel");
    ::SetHandleInformation(H(fd), HANDLE_FLAG_INHERIT, 0);
    return receiveSecret(std::move(owned), kMaxCredentialOneShotBytes, timeout);
}

}  // namespace remotewm::vault
