// Read-only virtual tree of one transfer, backed by a Receiver (ADR 0012 "lazy share, scoped to one drop").
// File-system-shaped operations (inode numbers, lookup, attributes, directory listing, read) with no FUSE
// dependency, so the semantics are unit-testable; the X11 agent binds them to libfuse3 (tools/seamless-agent/
// lazy_fs.cpp). Names are the sanitised local names, so the mount shows exactly what files/ will contain once
// hydrated. Contents: exactly the manifest's entries, nothing else; read-only.
#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/transfer/receiver.h"

namespace remotewm::transfer {

class LazyTree {
public:
    static constexpr std::uint64_t kRootInode = 1;
    struct Node {
        std::uint64_t inode = 0, parent = 0;
        std::string name;               // sanitised local name ("" for the root)
        bool directory = false;
        std::uint64_t size = 0;
        std::int64_t mtimeNs = 0;
        std::uint32_t entry = 0;        // manifest entry id (0 for the root)
        std::vector<std::uint64_t> children;  // directories: in manifest order
    };

    explicit LazyTree(std::shared_ptr<Receiver> receiver);

    const Node* node(std::uint64_t inode) const noexcept;
    const Node* lookup(std::uint64_t parent, std::string_view name) const noexcept;
    std::size_t size() const noexcept { return nodes_.size(); }
    // Reads file content; blocks until the range is there (Receiver::read). IoError on failure / disconnect.
    Result<std::size_t> read(std::uint64_t inode, std::uint64_t offset, std::span<std::uint8_t> out,
                             std::chrono::milliseconds timeout = std::chrono::seconds(120)) const;
    const std::shared_ptr<Receiver>& receiver() const noexcept { return receiver_; }

private:
    std::shared_ptr<Receiver> receiver_;
    std::vector<Node> nodes_;  // inode n at index n - 1
};

}  // namespace remotewm::transfer
