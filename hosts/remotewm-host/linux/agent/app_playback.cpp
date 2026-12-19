#include "app_playback.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <string_view>

namespace remotewm::wayland_agent {
namespace {
template <typename T>
T number(const spa_dict* props, const char* key) {
    const char* value = props ? spa_dict_lookup(props, key) : nullptr;
    if (!value)
        return 0;
    const auto* end = value + std::strlen(value);
    T n{};
    const auto result = std::from_chars(value, end, n);
    return result.ec == std::errc{} && result.ptr == end ? n : 0;
}
}  // namespace

// Callbacks execute in KWinBackend::wait on the same PipeWire loop as video.
struct AppPlayback::Impl {
    struct Node {
        pw_node* proxy = nullptr;
        spa_hook hook{};
        PlaybackGraph::Source* source = nullptr;
        Impl* owner = nullptr;
        ~Node() {
            if (proxy) {
                spa_hook_remove(&hook);
                pw_proxy_destroy(reinterpret_cast<pw_proxy*>(proxy));
            }
        }
        static void info(void* data, const pw_node_info* info) {
            if (info->change_mask & PW_NODE_CHANGE_MASK_PROPS) {
                auto& n = *static_cast<Node*>(data);
                n.source->pid = number<uint32_t>(info->props, PW_KEY_APP_PROCESS_ID);
                n.owner->discardIfUnverified();
            }
        }
    };

    pw_core* core;
    pw_registry* registry;
    spa_hook registryHook{};
    PlaybackGraph graph;
    std::map<uint32_t, Node> nodes;
    pw_stream* stream = nullptr;
    spa_hook streamHook{};
    uint32_t target = 0;
    PlaybackGraph::Source selected{};
    std::string pcm;

    explicit Impl(pw_core* c) : core(c), registry(pw_core_get_registry(c, PW_VERSION_REGISTRY, 0)) {
        static const pw_registry_events events = {
            .version = PW_VERSION_REGISTRY_EVENTS, .global = global, .global_remove = removed};
        if (registry)
            pw_registry_add_listener(registry, &registryHook, &events, this);
    }
    ~Impl() {
        stop();
        nodes.clear();
        if (registry) {
            spa_hook_remove(&registryHook);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
        }
    }

    static void global(void* data, uint32_t id, uint32_t, const char* type, uint32_t version,
                       const spa_dict* props) {
        auto& self = *static_cast<Impl*>(data);
        if (!props)
            return;
        if (std::strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
            self.graph.links[id] = {number<uint32_t>(props, PW_KEY_LINK_INPUT_NODE),
                                    number<uint32_t>(props, PW_KEY_LINK_OUTPUT_NODE)};
            self.discardIfUnverified();
            return;
        }
        const auto* kind = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (std::strcmp(type, PW_TYPE_INTERFACE_Node) || !kind || std::string_view(kind) != "Stream/Output/Audio")
            return;
        auto& n = self.nodes[id];
        n.proxy = static_cast<pw_node*>(pw_registry_bind(self.registry, id, type,
                                                       std::min(version, uint32_t(PW_VERSION_NODE)), 0));
        if (!n.proxy)
            return;
        n.owner = &self;
        n.source = &self.graph.sources[id];
        n.source->serial = number<uint64_t>(props, "object.serial");
        static const auto events = [] {
            pw_node_events e{};
            e.version = PW_VERSION_NODE_EVENTS;
            e.info = Node::info;
            return e;
        }();
        pw_node_add_listener(n.proxy, &n.hook, &events, &n);
    }

    static void removed(void* data, uint32_t id) {
        auto& self = *static_cast<Impl*>(data);
        self.nodes.erase(id);
        self.graph.sources.erase(id);
        self.graph.links.erase(id);
        self.discardIfUnverified();
    }

    void stop() {
        if (stream) {
            spa_hook_remove(&streamHook);
            pw_stream_destroy(stream);
            stream = nullptr;
        }
        target = 0;
        selected = {};
        pcm.clear();
    }

    bool isolated() const {
        return stream && graph.isolated(pw_stream_get_node_id(stream), target, selected);
    }

    void discardIfUnverified() {
        if (!pcm.empty() && !isolated())
            pcm.clear();
    }

    static void process(void* data) {
        auto& self = *static_cast<Impl*>(data);
        auto* b = pw_stream_dequeue_buffer(self.stream);
        if (!b)
            return;
        if (!self.isolated()) {
            self.pcm.clear();
        } else if (b->buffer->n_datas == 1) {
            const auto& d = b->buffer->datas[0];
            const auto* chunk = d.chunk;
            if (d.data && chunk && chunk->offset <= d.maxsize && chunk->size <= d.maxsize - chunk->offset &&
                chunk->size % 4 == 0 && !(chunk->flags & (SPA_CHUNK_FLAG_EMPTY | SPA_CHUNK_FLAG_CORRUPTED))) {
                constexpr uint32_t limit = 9600; // 50 ms stereo S16LE, discard late frames
                const auto size = std::min(limit, chunk->size);
                self.pcm.append(static_cast<const char*>(d.data) + chunk->offset + chunk->size - size, size);
                if (self.pcm.size() > limit)
                    self.pcm.erase(0, self.pcm.size() - limit);
            }
        }
        pw_stream_queue_buffer(self.stream, b);
    }

    bool start(uint32_t id) {
        target = id;
        selected = graph.sources.at(id);
        const auto serial = std::to_string(selected.serial);
        stream = pw_stream_new(core, "RemoteWM application playback",
            pw_properties_new("target.object", serial.c_str(), "node.dont-fallback", "true",
                              "node.dont-move", "true", "node.dont-reconnect", "true",
                              "stream.monitor", "true", PW_KEY_MEDIA_TYPE, "Audio",
                              PW_KEY_MEDIA_CATEGORY, "Capture", nullptr));
        if (!stream)
            return false;
        static const auto events = [] {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.process = process;
            return e;
        }();
        pw_stream_add_listener(stream, &streamHook, &events, this);
        uint8_t buf[1024];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
        spa_audio_info_raw fmt{};
        fmt.format = SPA_AUDIO_FORMAT_S16_LE;
        fmt.rate = 48000;
        fmt.channels = 2;
        fmt.position[0] = SPA_AUDIO_CHANNEL_FL;
        fmt.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &fmt)};
        return pw_stream_connect(stream, PW_DIRECTION_INPUT, PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                         PW_STREAM_FLAG_DONT_RECONNECT), params, 1) >= 0;
    }
};

AppPlayback::AppPlayback(pw_core* core) : impl_(std::make_unique<Impl>(core)) {}
AppPlayback::~AppPlayback() = default;
void AppPlayback::stop() { impl_->stop(); }

std::string AppPlayback::poll(uint32_t pid, bool& failed) {
    auto& s = *impl_;
    const auto id = s.graph.select(pid);
    if (s.stream && (!id || id != s.target || pid != s.selected.pid || s.graph.sources.at(id).serial != s.selected.serial))
        stop();
    failed = !s.registry || !pid;
    if (!failed && id && !s.stream)
        failed = !s.start(id);
    if (s.stream && pw_stream_get_state(s.stream, nullptr) == PW_STREAM_STATE_ERROR)
        failed = true;
    if (failed) {
        stop();
        return {};
    }
    if (!s.isolated()) {
        s.pcm.clear();
        return {};
    }
    return std::exchange(s.pcm, {});
}

}  // namespace remotewm::wayland_agent
