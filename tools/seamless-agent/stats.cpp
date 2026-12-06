#include "stats.h"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace remotewm::agent {

namespace {
// Reads a small /proc file completely (bounded).
std::string slurp(const char* path) {
    std::string out;
    if (std::FILE* f = std::fopen(path, "re")) {
        char buf[4096];
        std::size_t n;
        while (out.size() < 64 * 1024 && (n = std::fread(buf, 1, sizeof buf, f)) > 0)
            out.append(buf, n);
        std::fclose(f);
    }
    return out;
}
// "Key:   12345 kB" -> bytes; 0 when the key is missing.
std::uint64_t meminfoBytes(const std::string& text, const char* key) {
    const std::string needle = std::string(key) + ":";
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos)
            nl = text.size();
        if (text.compare(pos, needle.size(), needle) == 0) {
            unsigned long long kb = 0;
            if (std::sscanf(text.c_str() + pos + needle.size(), "%llu", &kb) == 1)
                return std::min<unsigned long long>(kb, 1ull << 42) * 1024;
            return 0;
        }
        pos = nl + 1;
    }
    return 0;
}
}  // namespace

CpuSample readCpuSample() {
    CpuSample s;
    const std::string text = slurp("/proc/stat");
    unsigned long long v[8] = {};  // user nice system idle iowait irq softirq steal
    if (std::sscanf(text.c_str(), "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4],
                    &v[5], &v[6], &v[7]) < 4)
        return s;
    for (int i = 0; i < 8; ++i)
        s.total += v[i];
    s.busy = s.total - v[3] - v[4];  // everything but idle and iowait
    s.valid = true;
    return s;
}

double cpuPercent(const CpuSample& before, const CpuSample& now) {
    if (!before.valid || !now.valid || now.total <= before.total || now.busy < before.busy)
        return 0;
    const double pct =
        100.0 * static_cast<double>(now.busy - before.busy) / static_cast<double>(now.total - before.total);
    return std::clamp(pct, 0.0, 100.0);
}

seamless::HostStats readHostStats() {
    seamless::HostStats s;
    double l1 = 0, l5 = 0, l15 = 0;
    if (std::sscanf(slurp("/proc/loadavg").c_str(), "%lf %lf %lf", &l1, &l5, &l15) == 3) {
        s.load1 = std::clamp(l1, 0.0, 1e6);
        s.load5 = std::clamp(l5, 0.0, 1e6);
        s.load15 = std::clamp(l15, 0.0, 1e6);
    }
    const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    s.cpus = cpus > 0 ? static_cast<std::uint32_t>(std::min<long>(cpus, 65536)) : 0;
    const std::string mem = slurp("/proc/meminfo");
    s.memTotal = meminfoBytes(mem, "MemTotal");
    s.memAvailable = meminfoBytes(mem, "MemAvailable");
    s.swapTotal = meminfoBytes(mem, "SwapTotal");
    s.swapFree = meminfoBytes(mem, "SwapFree");
    double up = 0;
    if (std::sscanf(slurp("/proc/uptime").c_str(), "%lf", &up) == 1 && up > 0)
        s.uptimeSeconds = static_cast<std::uint64_t>(std::min(up, 1e12));
    char host[256] = {};
    if (gethostname(host, sizeof host - 1) == 0)
        s.hostname = host;
    return s;
}

}  // namespace remotewm::agent
