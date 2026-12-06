#include "remotewm/transfer/lazy_tree.h"

#include <map>

namespace remotewm::transfer {

LazyTree::LazyTree(std::shared_ptr<Receiver> receiver) : receiver_(std::move(receiver)) {
    nodes_.push_back(Node{kRootInode, kRootInode, "", true, 0, 0, 0, {}});
    const Manifest& m = receiver_->manifest();
    const auto& local = receiver_->localPaths();
    std::map<std::string, std::uint64_t> dirs;  // local relative path -> inode
    dirs[""] = kRootInode;
    for (std::size_t i = 0; i < m.entries.size(); ++i) {
        const Entry& e = m.entries[i];
        const std::string& path = local[i];
        const std::size_t slash = path.rfind('/');
        const std::string parentPath = slash == std::string::npos ? "" : path.substr(0, slash);
        auto parent = dirs.find(parentPath);
        if (parent == dirs.end())
            continue;  // cannot happen for a validated manifest
        Node n;
        n.inode = nodes_.size() + 1;
        n.parent = parent->second;
        n.name = slash == std::string::npos ? path : path.substr(slash + 1);
        n.directory = e.kind == EntryKind::Directory;
        n.size = e.size;
        n.mtimeNs = e.mtimeNs;
        n.entry = e.id;
        nodes_[parent->second - 1].children.push_back(n.inode);
        if (n.directory)
            dirs[path] = n.inode;
        nodes_.push_back(std::move(n));
    }
}

const LazyTree::Node* LazyTree::node(std::uint64_t inode) const noexcept {
    if (inode == 0 || inode > nodes_.size())
        return nullptr;
    return &nodes_[inode - 1];
}

const LazyTree::Node* LazyTree::lookup(std::uint64_t parent, std::string_view name) const noexcept {
    const Node* p = node(parent);
    if (!p || !p->directory)
        return nullptr;
    for (std::uint64_t c : p->children)
        if (nodes_[c - 1].name == name)
            return &nodes_[c - 1];
    return nullptr;
}

Result<std::size_t> LazyTree::read(std::uint64_t inode, std::uint64_t offset, std::span<std::uint8_t> out,
                                   std::chrono::milliseconds timeout) const {
    const Node* n = node(inode);
    if (!n)
        return fail(ErrorCode::NotFound, "no such inode");
    if (n->directory)
        return fail(ErrorCode::InvalidArgument, "is a directory");
    return receiver_->read(n->entry, offset, out, timeout);
}

}  // namespace remotewm::transfer
