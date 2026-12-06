// Windows reader side of frame rings (see frame_ring_win_writer.inc).

namespace {

// ntdll's NtQuerySection(SectionBasicInformation): the section's size and allocation attributes.
struct SectionBasicInfo {
    void* baseAddress;
    ULONG attributes;
    LARGE_INTEGER maximumSize;
};
constexpr ULONG kSecFile = 0x800000, kSecImage = 0x1000000, kSecReserve = 0x4000000, kSecCommit = 0x8000000;

Result<std::uint64_t> sectionSize(int fd) {
    if (fd == -1 || fd == 0)
        return fail(ErrorCode::InvalidArgument, "frame ring: invalid handle");
    using Fn = LONG(WINAPI*)(HANDLE, int, void*, SIZE_T, SIZE_T*);
    static const Fn query = [] {
        void* p = reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtQuerySection"));
        return reinterpret_cast<Fn>(p);
    }();
    if (!query)
        return fail(ErrorCode::Unsupported, "frame ring: NtQuerySection unavailable");
    SectionBasicInfo info{};
    SIZE_T got = 0;
    const LONG status = query(LongToHandle(fd), 0 /* SectionBasicInformation */, &info, sizeof info, &got);
    if (status < 0)
        return fail(ErrorCode::ProtocolError, "frame ring: handle is not a queryable section");
    // Pagefile-backed and committed: a file-backed section could shrink under us with its file, a SEC_RESERVE one
    // would fault on uncommitted pages (the Windows analogue of SIGBUS).
    if ((info.attributes & (kSecFile | kSecImage | kSecReserve)) != 0 || (info.attributes & kSecCommit) == 0)
        return fail(ErrorCode::ProtocolError, "frame ring: section is not a committed pagefile section");
    if (info.maximumSize.QuadPart < 0)
        return fail(ErrorCode::ProtocolError, "frame ring: section size invalid");
    return static_cast<std::uint64_t>(info.maximumSize.QuadPart);
}

Status checkSectionSize(std::uint64_t size) {
    const auto maxGeo = computeGeometry(kMaxDimension, kMaxDimension, kMaxBuffers);
    const std::uint64_t maxSize = maxGeo ? maxGeo->totalSize : 0;
    if (size < kPixelsOffset || size > maxSize)
        return fail(ErrorCode::ProtocolError, "frame ring: object size out of range");
    return {};
}

}  // namespace

Result<FrameRingReader> FrameRingReader::open(const std::string& name) {
    if (!isValidRingName(name))
        return fail(ErrorCode::InvalidArgument, "frame ring: invalid name");
    HANDLE h = ::OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE | SECTION_QUERY, FALSE, sectionName(name).c_str());
    if (!h) {
        const DWORD err = ::GetLastError();
        return fail(err == ERROR_FILE_NOT_FOUND
                        ? ErrorCode::NotFound
                        : (err == ERROR_ACCESS_DENIED ? ErrorCode::PermissionDenied : ErrorCode::IoError),
                    winErrorText("OpenFileMapping", err));
    }
    return openValidated(HandleToLong(h), false);
}

Status checkRingFd(int fd, std::uint64_t announcedBytes) {
    auto size = sectionSize(fd);
    if (!size)
        return std::unexpected(size.error());
    if (auto st = checkSectionSize(*size); !st)
        return st;
    if (announcedBytes != 0 && *size != announcedBytes)
        return fail(ErrorCode::ProtocolError, "frame ring: object size differs from the announcement");
    return {};
}

Result<FrameRingReader> FrameRingReader::openFd(int fd) {
    return openValidated(fd, true);
}

// Consumes fd. Sections cannot change size, so the size must match the header exactly in both modes.
Result<FrameRingReader> FrameRingReader::openValidated(int fd, bool /*sealedMemfd*/) {
    auto closeFd = [fd] {
        if (fd != -1 && fd != 0)
            ::CloseHandle(LongToHandle(fd));
    };
    auto size = sectionSize(fd);
    if (!size) {
        closeFd();
        return std::unexpected(size.error());
    }
    if (auto st = checkSectionSize(*size); !st) {
        closeFd();
        return std::unexpected(st.error());
    }
    const std::uint64_t fileSize = *size;

    const void* hmap = ::MapViewOfFile(LongToHandle(fd), FILE_MAP_READ, 0, 0, kControlOffset);
    if (!hmap) {
        const DWORD err = ::GetLastError();
        closeFd();
        return fail(err == ERROR_ACCESS_DENIED ? ErrorCode::PermissionDenied : ErrorCode::IoError,
                    winErrorText("MapViewOfFile header", err));
    }
    struct Snapshot {
        std::uint32_t magic, width, height, stride, bufferCount, controlOffset, pixelsOffset;
        std::uint16_t version, pixelFormat;
        std::uint64_t slotSpacing, totalSize;
    } snap{};
    {
        const auto* h = static_cast<const layout::RingHeader*>(hmap);
        snap.magic = h->magic;
        snap.version = h->version;
        snap.pixelFormat = h->pixelFormat;
        snap.width = h->width;
        snap.height = h->height;
        snap.stride = h->stride;
        snap.bufferCount = h->bufferCount;
        snap.controlOffset = h->controlOffset;
        snap.pixelsOffset = h->pixelsOffset;
        snap.slotSpacing = h->slotSpacing;
        snap.totalSize = h->totalSize;
    }
    ::UnmapViewOfFile(hmap);

    auto reject = [&](const char* why) {
        closeFd();
        return fail(ErrorCode::ProtocolError, std::string("frame ring: ") + why);
    };
    if (snap.magic != kRingMagic)
        return reject("bad magic");
    if (snap.version != kRingVersion)
        return reject("unsupported version");
    if (!validFormat(snap.pixelFormat))
        return reject("unknown pixel format");
    auto geo = computeGeometry(snap.width, snap.height, snap.bufferCount, static_cast<PixelFormat>(snap.pixelFormat),
                               snap.stride);
    if (!geo || snap.stride == 0)
        return reject("invalid geometry");
    if (snap.controlOffset != kControlOffset || snap.pixelsOffset != kPixelsOffset)
        return reject("bad offsets");
    if (snap.slotSpacing != geo->slotSpacing || snap.totalSize != geo->totalSize)
        return reject("bad sizes");
    // Section sizes are rounded up to whole pages by the system; anything else is a mismatch.
    if (geo->totalSize > fileSize)
        return reject("object smaller than declared geometry");
    if (fileSize - geo->totalSize >= 4096)
        return reject("object size differs from declared geometry");

    const std::size_t mapSize = static_cast<std::size_t>(geo->totalSize);
    void* map = ::MapViewOfFile(LongToHandle(fd), FILE_MAP_READ, 0, 0, mapSize);
    if (!map) {
        const DWORD err = ::GetLastError();
        closeFd();
        return fail(err == ERROR_NOT_ENOUGH_MEMORY ? ErrorCode::ResourceExhausted : ErrorCode::IoError,
                    winErrorText("MapViewOfFile", err));
    }
    void* cmap = ::MapViewOfFile(LongToHandle(fd), FILE_MAP_READ | FILE_MAP_WRITE, 0, kControlOffset,
                                 kPixelsOffset - kControlOffset);
    const DWORD cerr = ::GetLastError();
    closeFd();
    if (!cmap) {
        ::UnmapViewOfFile(map);
        return fail(cerr == ERROR_ACCESS_DENIED ? ErrorCode::PermissionDenied : ErrorCode::IoError,
                    winErrorText("MapViewOfFile control", cerr));
    }

    FrameRingReader r;
    r.geo_ = *geo;
    r.map_ = map;
    r.mapSize_ = mapSize;
    r.controlMap_ = cmap;
    r.header_ = static_cast<const layout::RingHeader*>(map);
    r.control_ = static_cast<layout::RingControl*>(cmap);
    return r;
}
