#include "lazy_fs.h"

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#ifdef REMOTEWM_AGENT_FUSE
#define FUSE_USE_VERSION FUSE_MAKE_VERSION(3, 12)
#include <fuse3/fuse_lowlevel.h>
#endif

namespace remotewm::agent {

namespace {
std::string findFusermount() {
    const char* path = std::getenv("PATH");
    std::string p = path ? path : "/usr/bin:/bin";
    std::size_t start = 0;
    while (start <= p.size()) {
        const std::size_t colon = p.find(':', start);
        const std::string dir = p.substr(start, colon == std::string::npos ? std::string::npos : colon - start);
        const std::string candidate = (dir.empty() ? "." : dir) + "/fusermount3";
        if (::access(candidate.c_str(), X_OK) == 0)
            return candidate;
        if (colon == std::string::npos)
            break;
        start = colon + 1;
    }
    return {};
}

// fusermount3 -u -z <mountpoint>, without a shell.
void lazyUnmount(const std::string& mountpoint) {
    const std::string fm = findFusermount();
    if (fm.empty())
        return;
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::execl(fm.c_str(), "fusermount3", "-u", "-z", "-q", mountpoint.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }
    if (pid > 0) {
        int status = 0;
        ::waitpid(pid, &status, 0);
    }
}
}  // namespace

#ifdef REMOTEWM_AGENT_FUSE

struct LazyMount::Impl {
    std::shared_ptr<transfer::LazyTree> tree;
    fuse_session* se = nullptr;
    std::thread thread;
    std::atomic<bool> done{false};
    uid_t uid = ::getuid();
    gid_t gid = ::getgid();

    void fill(const transfer::LazyTree::Node& n, struct stat& st) const {
        std::memset(&st, 0, sizeof st);
        st.st_ino = n.inode;
        st.st_mode = n.directory ? (S_IFDIR | kLazyDirMode) : (S_IFREG | kLazyFileMode);
        st.st_nlink = n.directory ? 2 : 1;
        st.st_size = static_cast<off_t>(n.size);
        st.st_uid = uid;
        st.st_gid = gid;
        st.st_blksize = 65536;
        st.st_blocks = static_cast<blkcnt_t>((n.size + 511) / 512);
        st.st_mtim.tv_sec = static_cast<time_t>(n.mtimeNs / 1000000000);
        st.st_mtim.tv_nsec = static_cast<long>(n.mtimeNs % 1000000000);
        st.st_atim = st.st_ctim = st.st_mtim;
    }
};

namespace {
LazyMount::Impl* self(fuse_req_t req) {
    return static_cast<LazyMount::Impl*>(fuse_req_userdata(req));
}

void opLookup(fuse_req_t req, fuse_ino_t parent, const char* name) {
    auto* s = self(req);
    const auto* n = s->tree->lookup(parent, name);
    if (!n) {
        fuse_reply_err(req, ENOENT);
        return;
    }
    fuse_entry_param e{};
    e.ino = n->inode;
    e.attr_timeout = 3600;
    e.entry_timeout = 3600;
    s->fill(*n, e.attr);
    fuse_reply_entry(req, &e);
}
void opGetattr(fuse_req_t req, fuse_ino_t ino, fuse_file_info*) {
    auto* s = self(req);
    const auto* n = s->tree->node(ino);
    if (!n) {
        fuse_reply_err(req, ENOENT);
        return;
    }
    struct stat st;
    s->fill(*n, st);
    fuse_reply_attr(req, &st, 3600);
}
void opOpen(fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi) {
    const auto* n = self(req)->tree->node(ino);
    if (!n) {
        fuse_reply_err(req, ENOENT);
        return;
    }
    if (n->directory) {
        fuse_reply_err(req, EISDIR);
        return;
    }
    if ((fi->flags & O_ACCMODE) != O_RDONLY) {
        fuse_reply_err(req, EROFS);
        return;
    }
    fi->keep_cache = 1;  // content never changes
    fuse_reply_open(req, fi);
}
void opRead(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, fuse_file_info*) {
    if (off < 0) {
        fuse_reply_err(req, EINVAL);
        return;
    }
    std::vector<std::uint8_t> buf(std::min<size_t>(size, 1u << 20));
    auto n = self(req)->tree->read(ino, static_cast<std::uint64_t>(off), buf);
    if (!n) {
        fuse_reply_err(req, n.error().code == ErrorCode::NotFound ? ENOENT : EIO);
        return;
    }
    fuse_reply_buf(req, reinterpret_cast<const char*>(buf.data()), *n);
}
void opOpendir(fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi) {
    const auto* n = self(req)->tree->node(ino);
    if (!n) {
        fuse_reply_err(req, ENOENT);
        return;
    }
    if (!n->directory) {
        fuse_reply_err(req, ENOTDIR);
        return;
    }
    if ((fi->flags & O_ACCMODE) != O_RDONLY) {
        fuse_reply_err(req, EROFS);
        return;
    }
    fuse_reply_open(req, fi);
}
void opReaddir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, fuse_file_info*) {
    auto* s = self(req);
    const auto* dir = s->tree->node(ino);
    if (!dir || !dir->directory) {
        fuse_reply_err(req, ENOTDIR);
        return;
    }
    std::vector<char> buf(size);
    size_t used = 0;
    // Entries: ".", "..", then the children; `off` is the index of the next entry.
    const std::size_t total = dir->children.size() + 2;
    for (std::size_t i = static_cast<std::size_t>(off); i < total; ++i) {
        struct stat st{};
        std::string name;
        if (i == 0) {
            name = ".";
            st.st_ino = dir->inode;
            st.st_mode = S_IFDIR;
        } else if (i == 1) {
            name = "..";
            st.st_ino = dir->parent;
            st.st_mode = S_IFDIR;
        } else {
            const auto* c = s->tree->node(dir->children[i - 2]);
            name = c->name;
            st.st_ino = c->inode;
            st.st_mode = c->directory ? S_IFDIR : S_IFREG;
        }
        const size_t need =
            fuse_add_direntry(req, buf.data() + used, size - used, name.c_str(), &st, static_cast<off_t>(i + 1));
        if (need > size - used)
            break;
        used += need;
    }
    fuse_reply_buf(req, buf.data(), used);
}
void opStatfs(fuse_req_t req, fuse_ino_t) {
    struct statvfs sv{};
    sv.f_bsize = 65536;
    sv.f_namemax = 255;
    fuse_reply_statfs(req, &sv);
}
void opAccess(fuse_req_t req, fuse_ino_t ino, int mask) {
    const auto* n = self(req)->tree->node(ino);
    if (!n) {
        fuse_reply_err(req, ENOENT);
        return;
    }
    if (mask & W_OK) {
        fuse_reply_err(req, EROFS);
        return;
    }
    if ((mask & X_OK) && !n->directory) {
        fuse_reply_err(req, EACCES);
        return;
    }
    fuse_reply_err(req, 0);
}
}  // namespace

bool LazyMount::available(std::string* why) {
    if (::access("/dev/fuse", R_OK | W_OK) != 0) {
        if (why)
            *why = "/dev/fuse is not accessible";
        return false;
    }
    if (::geteuid() != 0 && findFusermount().empty()) {
        if (why)
            *why = "fusermount3 not found";
        return false;
    }
    return true;
}

std::unique_ptr<LazyMount> LazyMount::mount(std::shared_ptr<transfer::LazyTree> tree, const std::string& mountpoint,
                                            std::string& error) {
    static const fuse_lowlevel_ops ops = [] {
        fuse_lowlevel_ops o{};
        o.lookup = opLookup;
        o.getattr = opGetattr;
        o.open = opOpen;
        o.read = opRead;
        o.opendir = opOpendir;
        o.readdir = opReaddir;
        o.statfs = opStatfs;
        o.access = opAccess;
        return o;
    }();
    std::unique_ptr<LazyMount> m(new LazyMount());
    m->impl_ = std::make_unique<Impl>();
    m->impl_->tree = std::move(tree);
    m->mountpoint_ = mountpoint;
    // ro, no allow_other (only this user), no suid/dev/exec on anything in a drop.
    const char* argv[] = {"remotewm-seamless-agent", "-o",
                          "ro,nosuid,nodev,noexec,fsname=remotewm-drop,subtype=remotewm-drop,default_permissions"};
    fuse_args args = FUSE_ARGS_INIT(3, const_cast<char**>(argv));
    m->impl_->se = fuse_session_new(&args, &ops, sizeof ops, m->impl_.get());
    fuse_opt_free_args(&args);
    if (!m->impl_->se) {
        error = "fuse_session_new failed";
        return nullptr;
    }
    if (fuse_session_mount(m->impl_->se, mountpoint.c_str()) != 0) {
        fuse_session_destroy(m->impl_->se);
        m->impl_->se = nullptr;
        error = "mount failed";
        return nullptr;
    }
    Impl* impl = m->impl_.get();
    impl->thread = std::thread([impl] {
        fuse_loop_config* cfg = fuse_loop_cfg_create();
        fuse_loop_cfg_set_max_threads(cfg, 16);
        fuse_loop_cfg_set_idle_threads(cfg, 4);
        fuse_session_loop_mt(impl->se, cfg);  // returns when the kernel lets go of the mount, or on exit
        fuse_loop_cfg_destroy(cfg);
        impl->done = true;
    });
    return m;
}

void LazyMount::detach() {
    if (detached_ || !impl_ || !impl_->se)
        return;
    detached_ = true;
    lazyUnmount(mountpoint_);
}

bool LazyMount::finished() const noexcept {
    return !impl_ || impl_->done;
}

LazyMount::~LazyMount() {
    if (!impl_ || !impl_->se)
        return;
    detach();
    // After a lazy unmount the loop ends once nothing refers to the mount any more. Bound the wait: when an
    // application keeps a file open we end the session ourselves (its later reads fail with EIO / ENOTCONN).
    for (int i = 0; i < 50 && !impl_->done; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (!impl_->done) {
        // Still referenced (an application keeps a file open through the detached mount). Leave the serving
        // thread running on its own: the kernel ends it when the last reference goes away. The state it uses
        // (tree, receiver, session) is deliberately leaked to it.
        fuse_session_exit(impl_->se);
        impl_->thread.detach();
        (void)impl_.release();
        return;
    }
    impl_->thread.join();
    fuse_session_unmount(impl_->se);
    fuse_session_destroy(impl_->se);
}

#else  // !REMOTEWM_AGENT_FUSE

struct LazyMount::Impl {};
bool LazyMount::available(std::string* why) {
    if (why)
        *why = "built without libfuse3";
    return false;
}
std::unique_ptr<LazyMount> LazyMount::mount(std::shared_ptr<transfer::LazyTree>, const std::string&,
                                            std::string& error) {
    error = "built without libfuse3";
    return nullptr;
}
void LazyMount::detach() {
    detached_ = true;
}
bool LazyMount::finished() const noexcept {
    return true;
}
LazyMount::~LazyMount() = default;

#endif

}  // namespace remotewm::agent
