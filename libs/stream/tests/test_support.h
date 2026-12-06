#pragma once
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <functional>
#include <string>
#include <vector>

#include "remotewm/stream/packetizer.h"
#include "remotewm/stream/transport.h"

namespace remotewm::stream::test {

// Self-signed Ed25519 certificate + 0600 key in `dir`.
inline void makeCert(const std::string& dir, const std::string& name) {
    ::mkdir(dir.c_str(), 0700);
    EVP_PKEY* k = EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519");
    X509* x = X509_new();
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
    X509_gmtime_adj(X509_getm_notBefore(x), 0);
    X509_gmtime_adj(X509_getm_notAfter(x), 3600);
    X509_set_pubkey(x, k);
    X509_NAME_add_entry_by_txt(X509_get_subject_name(x), "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>(name.c_str()), -1, -1, 0);
    X509_set_issuer_name(x, X509_get_subject_name(x));
    X509_sign(x, k, nullptr);
    const std::string kp = dir + "/" + name + ".key", cp = dir + "/" + name + ".crt";
    ::umask(077);
    FILE* f = fopen(kp.c_str(), "w");
    PEM_write_PrivateKey(f, k, nullptr, nullptr, 0, nullptr, nullptr);
    fclose(f);
    ::chmod(kp.c_str(), 0600);
    f = fopen(cp.c_str(), "w");
    PEM_write_X509(f, x);
    fclose(f);
    X509_free(x);
    EVP_PKEY_free(k);
}

// Runs both transports' loops until `done` or timeout.
inline bool pump(std::vector<Transport*> ts, const std::function<bool()>& done, int timeoutMs = 3000,
                 const std::function<void()>& each = {}) {
    const std::uint64_t end = nowNs() + std::uint64_t(timeoutMs) * 1'000'000;
    while (nowNs() < end) {
        if (done())
            return true;
        std::vector<pollfd> p;
        for (auto* t : ts)
            p.push_back({t->fd(), POLLIN, 0});
        std::uint64_t next = nowNs() + 2'000'000;
        for (auto* t : ts)
            next = std::min(next, t->nextTimeoutNs());
        const std::uint64_t now = nowNs();
        ::poll(p.data(), p.size(), next > now ? int((next - now) / 1'000'000) : 0);
        for (std::size_t i = 0; i < ts.size(); ++i) {
            if (p[i].revents & POLLIN)
                ts[i]->onReadable();
            if (ts[i]->nextTimeoutNs() <= nowNs())
                ts[i]->onTimeout();
            ts[i]->flush();
        }
        if (each)
            each();
    }
    return done();
}

}  // namespace remotewm::stream::test
