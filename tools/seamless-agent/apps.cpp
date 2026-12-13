#include "apps.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>

#include "image.h"

using namespace remotewm::seamless;

namespace remotewm::agent {

namespace {
std::uint64_t steadyMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
}  // namespace

namespace {
constexpr std::size_t kMaxDesktopFileBytes = 128 * 1024;
constexpr std::size_t kMaxFilesScanned = 8192;
constexpr int kMaxDirDepth = 3;
constexpr std::size_t kIconBudgetBytes = 3u << 20;   // all catalogue icons together (raw bytes)
constexpr std::size_t kMaxIconFileBytes = 2u << 20;  // a single icon file we are willing to read
constexpr std::size_t kPageBytes = 160 * 1024;       // target size of one `apps` line
constexpr std::size_t kPageApps = 64;

std::string lower(std::string s) {
    for (char& c : s)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return s;
}
std::string trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return std::string(s);
}
std::vector<std::string> split(std::string_view s, char sep) {
    std::vector<std::string> out;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= s.size(); ++i)
        if (i == s.size() || s[i] == sep) {
            if (i > start)
                out.emplace_back(s.substr(start, i - start));
            start = i + 1;
        }
    return out;
}
bool readFile(const std::string& path, std::size_t maxBytes, std::string& out) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0)
        return false;
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<std::size_t>(st.st_size) > maxBytes) {
        ::close(fd);
        return false;
    }
    out.resize(static_cast<std::size_t>(st.st_size));
    std::size_t got = 0;
    while (got < out.size()) {
        const ssize_t n = ::read(fd, out.data() + got, out.size() - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += static_cast<std::size_t>(n);
    }
    ::close(fd);
    out.resize(got);
    return true;
}
bool executable(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(path.c_str(), X_OK) == 0;
}
// An absolute path, or a bare name searched in PATH. "" when it is not an installed program.
std::string findProgram(const std::string& name) {
    if (name.empty())
        return {};
    if (name.find('/') != std::string::npos)
        return executable(name) ? name : std::string();
    const char* path = std::getenv("PATH");
    for (const auto& dir : split(path && *path ? path : "/usr/local/bin:/usr/bin:/bin", ':'))
        if (executable(dir + "/" + name))
            return dir + "/" + name;
    return {};
}
std::string homeDir() {
    const char* h = std::getenv("HOME");
    return h && *h == '/' ? h : std::string();
}
// Application directories in precedence order.
std::vector<std::string> dataDirs() {
    std::vector<std::string> dirs;
    const char* dataHome = std::getenv("XDG_DATA_HOME");
    if (dataHome && *dataHome == '/')
        dirs.emplace_back(dataHome);
    else if (!homeDir().empty())
        dirs.push_back(homeDir() + "/.local/share");
    const char* dataDirsEnv = std::getenv("XDG_DATA_DIRS");
    for (auto& d : split(dataDirsEnv && *dataDirsEnv ? dataDirsEnv : "/usr/local/share:/usr/share", ':'))
        if (!d.empty() && d.front() == '/' && dirs.size() < 32)
            dirs.push_back(std::move(d));
    for (auto& d : dirs)
        while (d.size() > 1 && d.back() == '/')
            d.pop_back();
    return dirs;
}

struct Found {
    std::string id, path;
};
void listDesktopFiles(const std::string& dir, const std::string& prefix, int depth, std::vector<Found>& out,
                      std::string* sig) {
    DIR* d = ::opendir(dir.c_str());
    if (!d)
        return;
    struct stat st{};
    if (sig && ::stat(dir.c_str(), &st) == 0)
        *sig += dir + ":" + std::to_string(st.st_mtime) + "." + std::to_string(st.st_mtim.tv_nsec) + ";";
    std::vector<std::string> names;
    while (const dirent* e = ::readdir(d)) {
        if (e->d_name[0] == '.')
            continue;
        if (names.size() >= kMaxFilesScanned)
            break;
        names.emplace_back(e->d_name);
    }
    ::closedir(d);
    std::sort(names.begin(), names.end());
    for (const auto& name : names) {
        if (out.size() >= kMaxFilesScanned)
            return;
        const std::string path = dir + "/" + name;
        if (::stat(path.c_str(), &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < kMaxDirDepth)
                listDesktopFiles(path, prefix + name + "-", depth + 1, out, sig);
        } else if (S_ISREG(st.st_mode) && name.size() > 8 && name.ends_with(".desktop")) {
            if (sig)
                *sig += name + ":" + std::to_string(st.st_mtime) + ":" + std::to_string(st.st_size) + ";";
            out.push_back({prefix + name, path});
        }
    }
}

bool truthy(const std::string& v) {
    return v == "true" || v == "1";
}

// The keys of the [Desktop Entry] group (unlocalised only).
std::map<std::string, std::string> parseDesktopEntry(const std::string& text) {
    std::map<std::string, std::string> kv;
    bool inGroup = false;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos)
            nl = text.size();
        const std::string line = trim(std::string_view(text).substr(pos, nl - pos));
        pos = nl + 1;
        if (line.empty() || line[0] == '#')
            continue;
        if (line[0] == '[') {
            if (inGroup)
                break;  // only the main group matters (no actions)
            inGroup = line == "[Desktop Entry]";
            continue;
        }
        if (!inGroup)
            continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0)
            continue;
        const std::string key = trim(std::string_view(line).substr(0, eq));
        if (key.find('[') != std::string::npos || kv.size() >= 64)
            continue;
        kv.emplace(key, trim(std::string_view(line).substr(eq + 1)));
    }
    return kv;
}

bool currentDesktopMatches(const std::string& list) {
    const char* cur = std::getenv("XDG_CURRENT_DESKTOP");
    const auto mine = split(cur ? cur : "", ':');
    for (const auto& d : split(list, ';'))
        if (std::find(mine.begin(), mine.end(), d) != mine.end())
            return true;
    return false;
}

std::string terminalEmulator() {
    for (const char* t : {"x-terminal-emulator", "xterm"})
        if (auto p = findProgram(t); !p.empty())
            return p;
    return {};
}

std::vector<std::string> iconSearchRoots() {
    std::vector<std::string> roots;
    if (!homeDir().empty())
        roots.push_back(homeDir() + "/.icons");
    for (const auto& d : dataDirs())
        roots.push_back(d + "/icons");
    return roots;
}

// Finds the best PNG for an icon name / path: nearest to 48 px, preferring sizes that need no scaling.
std::string findIconFile(const std::string& icon) {
    if (icon.empty() || icon.size() > 512 || icon.find('\0') != std::string::npos)
        return {};
    auto isFile = [](const std::string& p) {
        struct stat st{};
        return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
    };
    if (icon.front() == '/')
        return icon.ends_with(".png") && isFile(icon) ? icon : std::string();
    if (icon.find('/') != std::string::npos || icon.front() == '.')
        return {};  // a name, never a relative path
    std::string name = icon;
    if (name.ends_with(".png") || name.ends_with(".svg") || name.ends_with(".xpm"))
        name.resize(name.size() - 4);
    static const char* const themes[] = {"hicolor", "Adwaita", "breeze",     "gnome",
                                         "oxygen",  "Papirus", "elementary", "Humanity"};
    static const int sizes[] = {48, 64, 32, 40, 36, 24, 22, 16, 72, 96, 128, 192, 256, 512};
    static const char* const contexts[] = {"apps", "legacy", "categories", "devices", "places", "mimetypes", "actions"};
    for (int size : sizes)
        for (const auto& root : iconSearchRoots())
            for (const char* theme : themes) {
                const std::string base =
                    root + "/" + theme + "/" + std::to_string(size) + "x" + std::to_string(size) + "/";
                for (const char* ctx : contexts)
                    if (const std::string p = base + ctx + "/" + name + ".png"; isFile(p))
                        return p;
            }
    for (const auto& d : dataDirs())
        if (const std::string p = d + "/pixmaps/" + name + ".png"; isFile(p))
            return p;
    return {};
}
}  // namespace

std::string unescapeDesktopValue(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != '\\' || i + 1 >= raw.size()) {
            out.push_back(raw[i]);
            continue;
        }
        switch (raw[++i]) {
            case 's':
                out.push_back(' ');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 't':
                out.push_back('\t');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case '\\':
                out.push_back('\\');
                break;
            default:
                out.push_back('\\');
                out.push_back(raw[i]);
                break;  // unknown escape: kept as written
        }
    }
    return out;
}

std::vector<std::string> parseExec(std::string_view exec, std::string_view name, std::string_view desktopFilePath) {
    struct Token {
        std::string text;
        bool quoted = false;
    };
    std::vector<Token> tokens;
    Token cur;
    bool have = false, inQuote = false;
    for (std::size_t i = 0; i < exec.size(); ++i) {
        const char c = exec[i];
        if (inQuote) {
            if (c == '"') {
                inQuote = false;
                continue;
            }
            if (c == '\\' && i + 1 < exec.size() &&
                (exec[i + 1] == '"' || exec[i + 1] == '`' || exec[i + 1] == '$' || exec[i + 1] == '\\')) {
                cur.text.push_back(exec[++i]);
                continue;
            }
            cur.text.push_back(c);
            continue;
        }
        if (c == '"') {
            inQuote = true;
            have = true;
            cur.quoted = true;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n') {
            if (have)
                tokens.push_back(std::move(cur));
            cur = {};
            have = false;
            continue;
        }
        cur.text.push_back(c);
        have = true;
    }
    if (inQuote)
        return {};
    if (have)
        tokens.push_back(std::move(cur));

    std::vector<std::string> argv;
    for (const Token& t : tokens) {
        if (t.quoted) {
            argv.push_back(t.text);
            continue;
        }  // field codes are not expanded inside quotes
        std::string arg;
        bool hadCode = false;
        for (std::size_t i = 0; i < t.text.size(); ++i) {
            if (t.text[i] != '%' || i + 1 >= t.text.size()) {
                arg.push_back(t.text[i]);
                continue;
            }
            const char code = t.text[++i];
            if (code == '%')
                arg.push_back('%');
            else if (code == 'c') {
                arg.append(name);
                hadCode = true;
            } else if (code == 'k') {
                arg.append(desktopFilePath);
                hadCode = true;
            } else
                hadCode = true;  // file / URL / icon / deprecated codes: nothing to put there
        }
        if (arg.empty() && hadCode)
            continue;
        argv.push_back(std::move(arg));
    }
    if (argv.empty() || argv.front().empty() || argv.size() > 256)
        return {};
    for (const auto& a : argv)
        if (a.find('\0') != std::string::npos)
            return {};
    return argv;
}

std::string AppCatalogue::signature() const {
    std::string sig;
    std::vector<Found> ignored;
    for (const auto& d : dataDirs())
        listDesktopFiles(d + "/applications", {}, 0, ignored, &sig);
    return sig;
}

void AppCatalogue::refresh() {
    const std::uint64_t now = steadyMs();
    if (scanned_ && now < lastCheck_ + 1000)
        return;
    lastCheck_ = now;
    std::string sig = signature();
    if (scanned_ && sig == signature_)
        return;
    signature_ = std::move(sig);
    scan();
}

void AppCatalogue::scan() {
    scanned_ = true;
    apps_.clear();
    pages_.clear();
    pagesBuilt_ = false;
    classCache_.clear();
    const Limits lim;
    const std::string terminal = terminalEmulator();
    std::set<std::string> seen;  // ids already decided by an earlier (higher-precedence) directory
    for (const auto& dir : dataDirs()) {
        std::vector<Found> files;
        listDesktopFiles(dir + "/applications", {}, 0, files, nullptr);
        for (const Found& f : files) {
            if (!validDesktopId(f.id, lim) || !seen.insert(f.id).second)
                continue;  // also masks later copies when hidden
            std::string text;
            if (!readFile(f.path, kMaxDesktopFileBytes, text))
                continue;
            const auto kv = parseDesktopEntry(text);
            auto get = [&](const char* k) {
                auto it = kv.find(k);
                return it == kv.end() ? std::string() : unescapeDesktopValue(it->second);
            };
            if (get("Type") != "Application" || truthy(get("NoDisplay")) || truthy(get("Hidden")))
                continue;
            if (const auto only = get("OnlyShowIn"); !only.empty() && !currentDesktopMatches(only))
                continue;
            if (const auto never = get("NotShowIn"); !never.empty() && currentDesktopMatches(never))
                continue;
            DesktopApp app;
            app.path = f.path;
            app.exec = get("Exec");
            app.tryExec = get("TryExec");
            app.terminal = truthy(get("Terminal"));
            app.iconName = get("Icon");
            app.startupWmClass = get("StartupWMClass");
            app.workDir = get("Path");
            app.entry.id = f.id;
            app.entry.name = get("Name");
            if (app.entry.name.empty())
                continue;
            app.entry.genericName = get("GenericName");
            app.entry.comment = get("Comment");
            for (auto& c : split(get("Categories"), ';'))
                if (app.entry.categories.size() < lim.maxAppCategories && c.size() <= lim.maxAppCategoryBytes)
                    app.entry.categories.push_back(std::move(c));
            if (!app.tryExec.empty() && findProgram(app.tryExec).empty())
                continue;
            const auto argv = parseExec(app.exec, app.entry.name, app.path);
            if (argv.empty() || findProgram(argv.front()).empty())
                continue;
            if (app.terminal && terminal.empty())
                continue;
            apps_.push_back(std::move(app));
            if (apps_.size() >= lim.maxApps)
                break;
        }
        if (apps_.size() >= lim.maxApps)
            break;
    }
    std::stable_sort(apps_.begin(), apps_.end(), [](const DesktopApp& a, const DesktopApp& b) {
        const std::string x = lower(a.entry.name), y = lower(b.entry.name);
        return x != y ? x < y : a.entry.id < b.entry.id;
    });
    std::fprintf(stderr, "remotewm-seamless-agent: app catalogue: %zu launchable desktop entries\n", apps_.size());
}

const DesktopApp* AppCatalogue::find(std::string_view id) const {
    for (const auto& a : apps_)
        if (a.entry.id == id)
            return &a;
    return nullptr;
}

void AppCatalogue::resolveIcon(DesktopApp& app, std::size_t& budget) {
    if (app.iconResolved)
        return;
    app.iconResolved = true;
    const Limits lim;
    const std::string file = findIconFile(app.iconName);
    std::string data;
    if (file.empty() || !readFile(file, kMaxIconFileBytes, data))
        return;
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
    const auto dim = pngDimensions(bytes);
    if (!dim)
        return;
    if (dim->w <= lim.maxIconExtent && dim->h <= lim.maxIconExtent && data.size() <= lim.maxPngIconBytes) {
        if (data.size() > budget)
            return;
        budget -= data.size();
        app.entry.iconFormat = IconFormat::Png;  // small enough: the file itself
        app.entry.iconWidth = dim->w;
        app.entry.iconHeight = dim->h;
        app.entry.icon.assign(bytes.begin(), bytes.end());
        return;
    }
    const auto decoded = decodePng(bytes);
    if (!decoded)
        return;
    Image small = fitWithin(*decoded, lim.maxIconExtent);
    if (small.bgra.empty() || small.bgra.size() > budget)
        return;
    budget -= small.bgra.size();
    app.entry.iconFormat = IconFormat::Argb32;
    app.entry.iconWidth = small.width;
    app.entry.iconHeight = small.height;
    app.entry.icon = std::move(small.bgra);
}

const std::vector<AppList>& AppCatalogue::pages() {
    if (pagesBuilt_)
        return pages_;
    pagesBuilt_ = true;
    pages_.clear();
    std::size_t budget = kIconBudgetBytes;
    AppList page;
    std::size_t pageBytes = 0;
    for (auto& app : apps_) {
        resolveIcon(app, budget);
        const std::size_t est = 256 + app.entry.name.size() + app.entry.comment.size() + app.entry.icon.size() * 4 / 3;
        if (!page.apps.empty() && (pageBytes + est > kPageBytes || page.apps.size() >= kPageApps)) {
            page.more = true;
            pages_.push_back(std::move(page));
            page = {};
            pageBytes = 0;
        }
        page.apps.push_back(app.entry);
        pageBytes += est;
    }
    pages_.push_back(std::move(page));
    return pages_;
}

std::string AppCatalogue::desktopFileFor(const std::string& wmClass, const std::string& wmInstance) {
    if (wmClass.empty() && wmInstance.empty())
        return {};
    const auto key = std::make_pair(wmClass, wmInstance);
    if (auto it = classCache_.find(key); it != classCache_.end())
        return it->second;
    const std::string cls = lower(wmClass), inst = lower(wmInstance);
    auto matches = [&](const std::string& v) { return !v.empty() && (v == cls || v == inst); };
    std::string found;
    for (const auto& a : apps_)  // 1. the entry says which windows are its own
        if (matches(lower(a.startupWmClass))) {
            found = a.entry.id;
            break;
        }
    if (found.empty())
        for (const auto& a : apps_) {  // 2. the id (or its last dotted component) is the class / instance
            const std::string stem = lower(a.entry.id.substr(0, a.entry.id.size() - 8));
            const std::size_t dot = stem.rfind('.');
            if (matches(stem) || (dot != std::string::npos && matches(stem.substr(dot + 1)))) {
                found = a.entry.id;
                break;
            }
        }
    if (found.empty())
        for (const auto& a : apps_) {  // 3. the program name is the instance (xterm, xclock, ...)
            if (a.terminal)
                continue;
            const auto argv = parseExec(a.exec, a.entry.name, a.path);
            if (argv.empty())
                continue;
            const std::size_t slash = argv.front().rfind('/');
            if (matches(lower(slash == std::string::npos ? argv.front() : argv.front().substr(slash + 1)))) {
                found = a.entry.id;
                break;
            }
        }
    if (classCache_.size() < 1024)
        classCache_[key] = found;
    return found;
}

std::string AppCatalogue::launch(std::string_view id, int* reportFd, seamless::LaunchAppearance appearance) {
    if (!reportFd)
        return "exec_failed";
    *reportFd = -1;
    const DesktopApp* app = find(id);
    if (!app)
        return "unknown_app";
    std::vector<std::string> argv = parseExec(app->exec, app->entry.name, app->path);
    if (argv.empty())
        return "exec_failed";
    if (app->terminal) {
        const std::string term = terminalEmulator();
        if (term.empty())
            return "exec_failed";
        argv.insert(argv.begin(), {term, "-e"});
    }
    const std::string program = findProgram(argv.front());
    if (program.empty())
        return "exec_failed";
    std::vector<char*> args;
    for (auto& a : argv)
        args.push_back(a.data());
    args.push_back(nullptr);
    const std::string cwd = !app->workDir.empty() && app->workDir.front() == '/' ? app->workDir : homeDir();

    // Construct the child environment before fork. No changes to the agent or desktop session, and the
    // controller can select only one of two fixed GTK theme variants. Other toolkits may ignore the hint.
    std::vector<char*> childEnv;
    char dark[] = "GTK_THEME=Adwaita:dark";
    char light[] = "GTK_THEME=Adwaita:light";
    if (appearance != seamless::LaunchAppearance::Default) {
        for (char** entry = environ; *entry; ++entry)
            if (!std::string_view(*entry).starts_with("GTK_THEME="))
                childEnv.push_back(*entry);
        childEnv.push_back(appearance == seamless::LaunchAppearance::Dark ? dark : light);
        childEnv.push_back(nullptr);
    }
    char** env = childEnv.empty() ? environ : childEnv.data();

    // Double fork: the program becomes a child of init in its own session; we never have a zombie to reap and
    // it does not die with the agent. A close-on-exec pipe reports an exec failure back.
    int report[2];
    if (::pipe2(report, O_CLOEXEC) != 0)
        return "exec_failed";
    const pid_t child = ::fork();
    if (child < 0) {
        ::close(report[0]);
        ::close(report[1]);
        return "exec_failed";
    }
    if (child == 0) {
        ::setsid();
        const pid_t grandchild = ::fork();
        if (grandchild != 0)
            ::_exit(grandchild < 0 ? 1 : 0);
        // stdio must not be the controller's stream (stdio transport) or the agent's log.
        const int nul = ::open("/dev/null", O_RDWR);
        if (nul >= 0) {
            ::dup2(nul, 0);
            ::dup2(nul, 1);
            ::dup2(nul, 2);
        }
        for (int fd = 3; fd < 1024; ++fd)
            if (fd != report[1])
                ::close(fd);
        if (cwd.empty() || ::chdir(cwd.c_str()) != 0)
            (void)!::chdir("/");
        ::signal(SIGPIPE, SIG_DFL);
        ::execve(program.c_str(), args.data(), env);
        const int err = errno;
        (void)!::write(report[1], &err, sizeof err);
        ::_exit(127);
    }
    ::close(report[1]);
    // Only the intermediate child is waited for (it forks once and exits); the program's exec is reported through
    // the pipe, which the caller watches from its event loop, so a slow start never stalls the agent.
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        ::close(report[0]);
        return "exec_failed";
    }
    (void)::fcntl(report[0], F_SETFL, ::fcntl(report[0], F_GETFL) | O_NONBLOCK);
    *reportFd = report[0];
    return "";
}

int AppCatalogue::launchOutcome(int reportFd) {
    int err = 0;
    const ssize_t n = ::read(reportFd, &err, sizeof err);
    if (n == 0)
        return 1;  // end of file: close-on-exec closed it, the program runs
    if (n > 0)
        return 0;  // the child reported why exec failed
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -1 : 0;
}

}  // namespace remotewm::agent
