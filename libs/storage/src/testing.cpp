#include "remotewm/storage/testing.h"

#include <fstream>
#include <iterator>

namespace remotewm::storage {

namespace {
std::string hexOf(const std::string& s) {
    static const char* d = "0123456789abcdef";
    std::string out;
    for (unsigned char c : s) {
        out.push_back(d[c >> 4]);
        out.push_back(d[c & 15]);
    }
    return out;
}
std::string utf16Of(const std::string& s) {
    std::string out;
    for (char c : s) {
        out.push_back(c);
        out.push_back('\0');
    }
    return out;
}
}  // namespace

Result<std::vector<SecretHit>> scanForSecrets(const std::filesystem::path& dbPath,
                                              const std::vector<std::string>& needles) {
    std::error_code ec;
    if (!std::filesystem::exists(dbPath, ec))
        return fail(ErrorCode::NotFound, "database file does not exist");
    std::vector<std::filesystem::path> files = {dbPath, dbPath.string() + "-wal", dbPath.string() + "-journal"};
    const std::string backupPrefix = dbPath.filename().string() + ".bak-v";
    for (const auto& entry :
         std::filesystem::directory_iterator(dbPath.parent_path().empty() ? "." : dbPath.parent_path(), ec)) {
        if (entry.path().filename().string().starts_with(backupPrefix))
            files.push_back(entry.path());
    }
    std::vector<SecretHit> hits;
    for (const auto& file : files) {
        if (!std::filesystem::exists(file, ec))
            continue;
        std::ifstream in(file, std::ios::binary);
        if (!in)
            return fail(ErrorCode::IoError, "cannot read " + file.filename().string());
        const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        for (std::size_t i = 0; i < needles.size(); ++i) {
            if (needles[i].empty())
                continue;
            const std::pair<const char*, std::string> forms[] = {
                {"raw", needles[i]}, {"hex", hexOf(needles[i])}, {"utf16le", utf16Of(needles[i])}};
            for (const auto& [name, form] : forms) {
                for (auto pos = data.find(form); pos != std::string::npos; pos = data.find(form, pos + 1))
                    hits.push_back(SecretHit{i, file, pos, name});
            }
        }
    }
    return hits;
}

}  // namespace remotewm::storage
