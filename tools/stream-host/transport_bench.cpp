// remotewm-stream-transport-bench: CPU cost and burst behaviour of the two transports, in one process over loopback.
//   remotewm-stream-transport-bench [--mbytes 2000] [--burst-kb 600] [--keys DIR]
// Sender thread pushes Video messages (1176-byte fragments) as fast as the transport accepts them; the receiver
// thread counts. Reports throughput and CPU-seconds per GB on each side (CLOCK_THREAD_CPUTIME_ID), and the time to
// deliver an isolated burst (a keyframe after idle) under the transport's pacing / congestion control.
#include <poll.h>
#include <time.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>

#include "remotewm/stream/packetizer.h"
#include "remotewm/stream/session.h"
#include "remotewm/stream/transport_factory.h"

using namespace remotewm::stream;

namespace {
double threadCpu() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) / 1e9;
}
void step(Transport& t) {
    pollfd p{t.fd(), POLLIN, 0};
    const std::uint64_t now = nowNs(), next = std::min(t.nextTimeoutNs(), now + 1'000'000);
    const std::uint64_t w = next > now ? next - now : 0;
    const timespec ts{0, static_cast<long>(w)};
    ::ppoll(&p, 1, &ts, nullptr);
    if (p.revents & POLLIN)
        t.onReadable();
    if (t.nextTimeoutNs() <= nowNs())
        t.onTimeout();
    t.flush();
}

void run(const std::string& label, TransportSpec srv, TransportSpec cli, std::uint64_t mbytes, std::uint64_t burstKb) {
    auto s = makeServerTransport(srv);
    auto c = makeClientTransport(cli);
    if (!s || !c) {
        std::printf("%-22s setup failed: %s\n", label.c_str(), (s ? c.error() : s.error()).message.c_str());
        return;
    }
    std::atomic<std::uint64_t> rxBytes{0}, rxMsgs{0};
    std::atomic<bool> stop{false};
    std::atomic<double> rxCpu{0};
    (*c)->setHandler([&](std::span<const std::uint8_t> m) {
        rxBytes += m.size();
        ++rxMsgs;
    });
    (*s)->setHandler([](std::span<const std::uint8_t>) {});
    // client must speak first (bespoke: hello; QUIC: Initial)
    std::thread rx([&] {
        const double c0 = threadCpu();
        while (!stop)
            step(**c);
        rxCpu = threadCpu() - c0;
    });
    while (!(*s)->established())
        step(**s);
    std::vector<std::uint8_t> frag(kVideoHeaderBytes + kShardBytes, 0x5A);
    frag[0] = static_cast<std::uint8_t>(MsgType::Video);
    // 1) bulk throughput, sender-limited by the transport (pacing/cwnd)
    const std::uint64_t total = mbytes << 20;
    const double s0 = threadCpu();
    const std::uint64_t t0 = nowNs();
    std::uint64_t sent = 0;
    std::uint32_t frame = 1;
    while (sent < total) {
        if ((*s)->stats().queuedVideo < 256) {
            for (int i = 0; i < 64; ++i) {
                (void)(*s)->send(Channel::Video, frag, frame);
                sent += frag.size();
            }
            if (sent % (600 * 1024) < 64 * frag.size())
                ++frame;
        }
        step(**s);
    }
    while ((*s)->stats().queuedVideo)
        step(**s);
    const double secs = static_cast<double>(nowNs() - t0) / 1e9, sCpu = threadCpu() - s0;
    const std::uint64_t got = rxBytes;
    // 2) isolated burst after 200 ms idle
    const std::uint64_t idleEnd = nowNs() + 200'000'000;
    while (nowNs() < idleEnd)
        step(**s);
    const std::uint64_t base = rxBytes, want = burstKb * 1024;
    const std::uint64_t b0 = nowNs();
    ++frame;  // one frame: QUIC drops datagrams of frames two behind the newest
    for (std::uint64_t b = 0; b < want; b += frag.size())
        (void)(*s)->send(Channel::Video, frag, frame);
    while (rxBytes - base < want * 99 / 100 && nowNs() - b0 < 2'000'000'000ull)
        step(**s);
    const double burstMs = static_cast<double>(nowNs() - b0) / 1e6;
    stop = true;
    rx.join();
    const double gb = static_cast<double>(got) / 1e9;
    std::printf(
        "%-22s %8.0f Mbit/s  delivered %5.1f%%  sender %5.2f cpu-s/GB  receiver %5.2f cpu-s/GB  burst %4llu KB in "
        "%6.2f ms\n",
        label.c_str(), static_cast<double>(got) * 8 / secs / 1e6,
        100.0 * static_cast<double>(got) / static_cast<double>(sent), sCpu / gb, rxCpu / gb,
        static_cast<unsigned long long>(burstKb), burstMs);
}
}  // namespace

int main(int argc, char** argv) {
    std::uint64_t mbytes = 1000, burst = 600;
    std::string keys = "/mnt/data/RemoteWM/stream/keys";
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--mbytes")
            mbytes = std::stoull(argv[i + 1]);
        else if (a == "--burst-kb")
            burst = std::stoull(argv[i + 1]);
        else if (a == "--keys")
            keys = argv[i + 1];
    }
    auto psk = readKeyFile(keys + "/psk");
    if (!psk) {
        std::printf("psk: %s\n", psk.error().message.c_str());
        return 1;
    }
    auto fp = [&](const std::string& n) {
        auto f = certificateFingerprint(keys + "/" + n + ".crt");
        return f ? *f : std::string();
    };
    std::uint16_t port = 48100;
    for (std::uint64_t pace : {0ull, 900ull, 4000ull}) {
        TransportSpec s, c;
        s.kind = c.kind = "udp";
        s.host = "127.0.0.1";
        c.host = "127.0.0.1";
        s.port = c.port = port++;
        s.psk = c.psk = *psk;
        s.udp.pacing.rateBitsPerSec = pace * 1'000'000ull;
        run("udp aead pace " + std::to_string(pace), s, c, mbytes, burst);
    }
    for (std::string cc : {"cubic", "bbr", "reno"}) {
        TransportSpec s, c;
        s.kind = c.kind = "quic";
        s.host = "127.0.0.1";
        c.host = "127.0.0.1";
        s.port = c.port = port++;
        s.quic.certFile = keys + "/host.crt";
        s.quic.keyFile = keys + "/host.key";
        s.quic.peerFingerprintSha256 = fp("client");
        c.quic.certFile = keys + "/client.crt";
        c.quic.keyFile = keys + "/client.key";
        c.quic.peerFingerprintSha256 = fp("host");
        s.quic.cc = c.quic.cc = cc;
        run("quic dgram " + cc, s, c, mbytes, burst);
    }
    return 0;
}
