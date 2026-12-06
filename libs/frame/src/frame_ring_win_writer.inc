// Windows backing objects for frame rings (ADR 0016), included by frame_ring.cpp in place of the memfd / POSIX shm
// code. The production object is an unnamed pagefile-backed section (CreateFileMapping, SEC_COMMIT): its size is fixed
// when it is created and can never change, which is what the memfd seals guarantee on Linux. "fd" values are section
// HANDLEs carried as ints (HandleToLong). Named mode ("Local\remotewm-ring-<name>") exists for tests and tools only.

namespace {
std::wstring sectionName(const std::string& ringName) {
    std::wstring out = L"Local\\remotewm-ring-";
    for (char c : ringName.substr(1))
        out.push_back(static_cast<wchar_t>(c));
    return out;
}
std::string winErrorText(const char* what, DWORD err) {
    return std::string(what) + ": Windows error " + std::to_string(err);
}
}  // namespace

Status unlinkRing(const std::string& name) {
    if (!isValidRingName(name))
        return fail(ErrorCode::InvalidArgument, "frame ring: invalid name");
    return {};  // a named section disappears with its last handle / view
}

unsigned int requiredRingSeals() noexcept {
    return 0;  // sections cannot be resized at all
}

// Maps a freshly created, zero-filled section of exactly geo.totalSize bytes. Consumes `fd` unless keepFd.
Result<FrameRingWriter> FrameRingWriter::adopt(int fd, bool keepFd, std::string name, const RingGeometry& geo) {
    void* map =
        ::MapViewOfFile(LongToHandle(fd), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(geo.totalSize));
    const DWORD mapErr = ::GetLastError();
    if (!map || !keepFd)
        ::CloseHandle(LongToHandle(fd));
    if (!map)
        return fail(mapErr == ERROR_NOT_ENOUGH_MEMORY ? ErrorCode::ResourceExhausted : ErrorCode::IoError,
                    winErrorText("MapViewOfFile", mapErr));

    FrameRingWriter w;
    w.name_ = std::move(name);
    w.fd_ = keepFd ? fd : -1;
    w.geo_ = geo;
    w.map_ = map;
    w.mapSize_ = static_cast<std::size_t>(geo.totalSize);
    w.control_ = new (static_cast<std::byte*>(map) + kControlOffset) layout::RingControl{};
    w.control_->state.store(layout::kInitialState, std::memory_order_relaxed);
    w.control_->acknowledgedFrame.store(0, std::memory_order_relaxed);
    w.control_->acquiredFrame.store(0, std::memory_order_relaxed);
    auto* h = new (map) layout::RingHeader{};
    h->version = kRingVersion;
    h->pixelFormat = static_cast<std::uint16_t>(geo.format);
    h->width = geo.width;
    h->height = geo.height;
    h->stride = geo.stride;
    h->bufferCount = geo.bufferCount;
    h->controlOffset = kControlOffset;
    h->pixelsOffset = kPixelsOffset;
    h->slotSpacing = geo.slotSpacing;
    h->totalSize = geo.totalSize;
    h->publishedFrame.store(0, std::memory_order_relaxed);
    h->droppedFrames.store(0, std::memory_order_relaxed);
    h->magic = kRingMagic;
    w.header_ = h;
    return w;
}

Result<FrameRingWriter> FrameRingWriter::createMemfd(std::uint32_t width, std::uint32_t height,
                                                     std::uint32_t bufferCount, PixelFormat format,
                                                     std::uint32_t stride) {
    auto geo = computeGeometry(width, height, bufferCount, format, stride);
    if (!geo)
        return std::unexpected(geo.error());
    const auto size = geo->totalSize;
    HANDLE h = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                    static_cast<DWORD>(size >> 32), static_cast<DWORD>(size & 0xffffffffu), nullptr);
    if (!h) {
        const DWORD err = ::GetLastError();
        return fail(err == ERROR_COMMITMENT_LIMIT || err == ERROR_NOT_ENOUGH_MEMORY ? ErrorCode::ResourceExhausted
                                                                                    : ErrorCode::IoError,
                    winErrorText("CreateFileMapping", err));
    }
    return adopt(HandleToLong(h), true, std::string{}, *geo);
}

Result<int> FrameRingWriter::dupFd() const {
    if (fd_ == -1)
        return fail(ErrorCode::Unsupported, "frame ring: not an anonymous section ring");
    HANDLE d = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), LongToHandle(fd_), ::GetCurrentProcess(), &d, 0, FALSE,
                           DUPLICATE_SAME_ACCESS))
        return fail(ErrorCode::IoError, winErrorText("DuplicateHandle", ::GetLastError()));
    return HandleToLong(d);
}

Result<FrameRingWriter> FrameRingWriter::create(std::string name, std::uint32_t width, std::uint32_t height,
                                                std::uint32_t bufferCount, PixelFormat format, std::uint32_t stride) {
    if (!isValidRingName(name))
        return fail(ErrorCode::InvalidArgument, "frame ring: invalid name");
    auto geo = computeGeometry(width, height, bufferCount, format, stride);
    if (!geo)
        return std::unexpected(geo.error());
    const auto size = geo->totalSize;
    const std::wstring native = sectionName(name);
    HANDLE h =
        ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, static_cast<DWORD>(size >> 32),
                             static_cast<DWORD>(size & 0xffffffffu), native.c_str());
    const DWORD err = ::GetLastError();
    if (!h)
        return fail(ErrorCode::IoError, winErrorText("CreateFileMapping", err));
    if (err == ERROR_ALREADY_EXISTS) {
        ::CloseHandle(h);
        return fail(ErrorCode::AlreadyExists, "frame ring: section name already exists");
    }
    // The name lives only as long as a handle does (a view is not enough): keep one until destroy().
    HANDLE keep = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), h, ::GetCurrentProcess(), &keep, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        ::CloseHandle(h);
        return fail(ErrorCode::IoError, winErrorText("DuplicateHandle", ::GetLastError()));
    }
    auto w = adopt(HandleToLong(h), false, std::move(name), *geo);
    if (!w) {
        ::CloseHandle(keep);
        return w;
    }
    w->nameHandle_ = HandleToLong(keep);
    return w;
}
