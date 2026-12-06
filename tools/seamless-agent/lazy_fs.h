// Read-only FUSE view of one incoming transfer (ADR 0012 "lazy share"), mounted OVER the transfer's files/
// directory so the paths handed to a drop target stay valid after hydration: when every file is staged the
// mount is detached (fusermount3 -u -z) and the same paths then name the real staged files. Files that an
// application still has open through the mount keep being served until they are closed.
//
// Contents: exactly the manifest's entries (rws::transfer::LazyTree), mode 0444 / 0555, owned by the agent's
// user, mounted without allow_other (only that user can see it). Reads block until the range has arrived
// (demand reads jump ahead of background hydration); a disconnected controller or a cancelled transfer makes
// pending and later reads fail with EIO - never wrong bytes.
//
// Built only when libfuse3 is available (RWS_AGENT_FUSE); available() also needs /dev/fuse and fusermount3 at
// run time. Without it the agent drops staged copies (it waits until the transfer is complete).
#pragma once
#include <atomic>
#include <memory>
#include <string>

#include "rws/transfer/lazy_tree.h"

namespace rws::agent {

class LazyMount {
public:
    // Whether lazy mounts can work here (compiled in, /dev/fuse usable, fusermount3 present). `why` explains.
    static bool available(std::string* why = nullptr);
    // Mounts `tree` on `mountpoint` (an existing empty directory) and starts serving it.
    static std::unique_ptr<LazyMount> mount(std::shared_ptr<transfer::LazyTree> tree, const std::string& mountpoint, std::string& error);
    ~LazyMount();  // detaches (if still mounted) and waits for the serving thread
    // Detaches the mount (lazy unmount): new lookups see the underlying directory; open files are still served.
    void detach();
    bool detached() const noexcept { return detached_; }
    // The kernel released the mount (no open files left) and the serving thread ended.
    bool finished() const noexcept;
    const std::string& mountpoint() const noexcept { return mountpoint_; }

    struct Impl;

private:
    LazyMount() = default;
    std::unique_ptr<Impl> impl_;
    std::string mountpoint_;
    bool detached_ = false;
};

}  // namespace rws::agent
