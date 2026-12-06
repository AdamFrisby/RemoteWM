// RDP clipboard files (ADR 0012) through the engine's real cliprdr callbacks, driven by a fake server: the test
// stands in for the server side of the channel (it calls the Server* callbacks the FreeRDP channel would call and
// records the Client* PDUs the engine sends). This TU compiles engine.cpp itself to reach RdpEngine::Impl (the
// linker then takes engine.o from this test instead of the library).
#include <gtest/gtest.h>

#include <cstring>

#include "../src/engine.cpp"  // NOLINT(bugprone-suspicious-include)

namespace {

using namespace remotewm;
using namespace remotewm::rdp;

struct Pdu {
    std::string kind;
    std::vector<CLIPRDR_FORMAT> formats{};
    std::vector<std::string> formatNames{};
    std::vector<std::uint8_t> data{};
    UINT16 flags = 0;
    UINT32 formatId = 0, generalFlags = 0;
    CLIPRDR_FILE_CONTENTS_REQUEST fileRequest{};
    UINT32 streamId = 0;
};
std::vector<Pdu> g_sent;

UINT sendCaps(CliprdrClientContext*, const CLIPRDR_CAPABILITIES* c) {
    Pdu p{"caps"};
    p.generalFlags = reinterpret_cast<const CLIPRDR_GENERAL_CAPABILITY_SET*>(c->capabilitySets)->generalFlags;
    g_sent.push_back(p);
    return CHANNEL_RC_OK;
}
UINT sendFormatList(CliprdrClientContext*, const CLIPRDR_FORMAT_LIST* l) {
    Pdu p{"format_list"};
    for (UINT32 i = 0; i < l->numFormats; ++i) {
        p.formats.push_back(l->formats[i]);
        p.formatNames.emplace_back(l->formats[i].formatName ? l->formats[i].formatName : "");
    }
    g_sent.push_back(p);
    return CHANNEL_RC_OK;
}
UINT sendFormatListResponse(CliprdrClientContext*, const CLIPRDR_FORMAT_LIST_RESPONSE* r) {
    Pdu p{"format_list_response"};
    p.flags = r->common.msgFlags;
    g_sent.push_back(p);
    return CHANNEL_RC_OK;
}
UINT sendFormatDataRequest(CliprdrClientContext*, const CLIPRDR_FORMAT_DATA_REQUEST* r) {
    Pdu p{"format_data_request"};
    p.formatId = r->requestedFormatId;
    g_sent.push_back(p);
    return CHANNEL_RC_OK;
}
UINT sendFormatDataResponse(CliprdrClientContext*, const CLIPRDR_FORMAT_DATA_RESPONSE* r) {
    Pdu p{"format_data_response"};
    p.flags = r->common.msgFlags;
    if (r->requestedFormatData)
        p.data.assign(r->requestedFormatData, r->requestedFormatData + r->common.dataLen);
    g_sent.push_back(p);
    return CHANNEL_RC_OK;
}
UINT sendFileContentsRequest(CliprdrClientContext*, const CLIPRDR_FILE_CONTENTS_REQUEST* r) {
    Pdu p{"file_contents_request"};
    p.fileRequest = *r;
    g_sent.push_back(p);
    return CHANNEL_RC_OK;
}
UINT sendFileContentsResponse(CliprdrClientContext*, const CLIPRDR_FILE_CONTENTS_RESPONSE* r) {
    Pdu p{"file_contents_response"};
    p.flags = r->common.msgFlags;
    p.streamId = r->streamId;
    if (r->requestedData)
        p.data.assign(r->requestedData, r->requestedData + r->cbRequested);
    g_sent.push_back(p);
    return CHANNEL_RC_OK;
}

// Content provider: entry i holds `content[i]`, which may be LONGER than the declared size (a file that grew).
class Source : public ClipFileSource {
public:
    std::vector<std::string> content;
    int reads = 0;
    Status read(std::uint32_t index, std::uint64_t offset, std::span<std::uint8_t> out) override {
        ++reads;
        if (index >= content.size() || offset + out.size() > content[index].size())
            return fail(ErrorCode::IoError, "source_changed");
        std::memcpy(out.data(), content[index].data() + offset, out.size());
        return {};
    }
};

class FakeServer : public ::testing::Test {
protected:
    void SetUp() override {
        g_sent.clear();
        RdpCallbacks cb;
        cb.onClipboardFilesEvent = [this](std::uint64_t id, ClipFilesEvent ev, std::uint64_t bytes, std::uint64_t reads,
                                          std::uint32_t touched) { events.push_back({id, ev, bytes, reads, touched}); };
        cb.onRemoteClipboardFiles = [this](std::uint64_t serial, std::vector<ClipFileEntry> e, std::string err) {
            listSerial = serial;
            remoteList = std::move(e);
            listError = std::move(err);
            ++lists;
        };
        cb.onRemoteFileData = [this](std::uint64_t id, Result<std::vector<std::uint8_t>> r) {
            fileData.emplace_back(id, std::move(r));
        };
        impl = std::make_unique<RdpEngine::Impl>(sink, std::move(cb), nullptr);
        ctx = {};
        ctx.custom = impl.get();
        ctx.ClientCapabilities = sendCaps;
        ctx.ClientFormatList = sendFormatList;
        ctx.ClientFormatListResponse = sendFormatListResponse;
        ctx.ClientFormatDataRequest = sendFormatDataRequest;
        ctx.ClientFormatDataResponse = sendFormatDataResponse;
        ctx.ClientFileContentsRequest = sendFileContentsRequest;
        ctx.ClientFileContentsResponse = sendFileContentsResponse;
        impl->clip = &ctx;
        // Server capabilities (file streams), then Monitor Ready: the client answers with its capabilities.
        CLIPRDR_GENERAL_CAPABILITY_SET general{};
        general.capabilitySetType = CB_CAPSTYPE_GENERAL;
        general.capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN;
        general.version = CB_CAPS_VERSION_2;
        general.generalFlags = CB_USE_LONG_FORMAT_NAMES | CB_STREAM_FILECLIP_ENABLED | CB_FILECLIP_NO_FILE_PATHS;
        CLIPRDR_CAPABILITIES caps{};
        caps.cCapabilitiesSets = 1;
        caps.capabilitySets = reinterpret_cast<CLIPRDR_CAPABILITY_SET*>(&general);
        RdpEngine::Impl::cbClipServerCaps(&ctx, &caps);
        RdpEngine::Impl::cbClipMonitorReady(&ctx, nullptr);
        impl->drain();
    }
    void TearDown() override { impl->clip = nullptr; }
    const Pdu* last(const std::string& kind) const {
        for (auto it = g_sent.rbegin(); it != g_sent.rend(); ++it)
            if (it->kind == kind)
                return &*it;
        return nullptr;
    }
    std::size_t countOf(const std::string& kind) const {
        std::size_t n = 0;
        for (const auto& p : g_sent)
            n += p.kind == kind;
        return n;
    }
    void serverListResponse(bool ok) {
        CLIPRDR_FORMAT_LIST_RESPONSE r{};
        r.common.msgFlags = ok ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
        RdpEngine::Impl::cbClipServerFormatListResponse(&ctx, &r);
        impl->drain();
    }
    const Pdu* serverAsksFormat(UINT32 id) {
        CLIPRDR_FORMAT_DATA_REQUEST r{};
        r.requestedFormatId = id;
        RdpEngine::Impl::cbClipServerFormatDataRequest(&ctx, &r);
        impl->drain();
        return last("format_data_response");
    }
    const Pdu* serverReads(UINT32 index, UINT32 flags, std::uint64_t offset, UINT32 length, UINT32 stream = 7) {
        CLIPRDR_FILE_CONTENTS_REQUEST r{};
        r.streamId = stream;
        r.listIndex = index;
        r.dwFlags = flags;
        r.nPositionLow = static_cast<UINT32>(offset);
        r.nPositionHigh = static_cast<UINT32>(offset >> 32);
        r.cbRequested = length;
        RdpEngine::Impl::cbClipServerFileContentsRequest(&ctx, &r);
        impl->drain();
        return last("file_contents_response");
    }
    void serverCopies(const std::vector<std::pair<UINT32, std::string>>& formats) {
        std::vector<std::string> names;
        std::vector<CLIPRDR_FORMAT> f;
        for (const auto& [id, name] : formats)
            names.push_back(name);
        for (std::size_t i = 0; i < formats.size(); ++i)
            f.push_back(CLIPRDR_FORMAT{formats[i].first, names[i].empty() ? nullptr : names[i].data()});
        CLIPRDR_FORMAT_LIST l{};
        l.numFormats = static_cast<UINT32>(f.size());
        l.formats = f.data();
        RdpEngine::Impl::cbClipServerFormatList(&ctx, &l);
        impl->drain();
    }
    void serverSendsData(const std::vector<std::uint8_t>& data, bool ok = true) {
        CLIPRDR_FORMAT_DATA_RESPONSE r{};
        r.common.msgFlags = ok ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
        r.common.dataLen = static_cast<UINT32>(data.size());
        r.requestedFormatData = data.data();
        RdpEngine::Impl::cbClipServerFormatDataResponse(&ctx, &r);
        impl->drain();
    }
    void serverSendsContents(UINT32 stream, const std::string& bytes, bool ok = true) {
        CLIPRDR_FILE_CONTENTS_RESPONSE r{};
        r.common.msgFlags = ok ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
        r.streamId = stream;
        r.cbRequested = static_cast<UINT32>(bytes.size());
        r.requestedData = reinterpret_cast<const BYTE*>(bytes.data());
        RdpEngine::Impl::cbClipServerFileContentsResponse(&ctx, &r);
        impl->drain();
    }

    struct Ev {
        std::uint64_t id;
        ClipFilesEvent ev;
        std::uint64_t bytes, reads;
        std::uint32_t touched;
    };
    MemoryFrameSink sink;
    std::unique_ptr<RdpEngine::Impl> impl;
    CliprdrClientContext ctx{};
    std::vector<Ev> events;
    std::uint64_t listSerial = 0;
    std::vector<ClipFileEntry> remoteList;
    std::string listError;
    int lists = 0;
    std::vector<std::pair<std::uint64_t, Result<std::vector<std::uint8_t>>>> fileData;
};

TEST_F(FakeServer, ClientAdvertisesFileStreamsAndKnowsTheServerDoes) {
    const Pdu* caps = last("caps");
    ASSERT_TRUE(caps);
    EXPECT_NE(caps->generalFlags & CB_STREAM_FILECLIP_ENABLED, 0u);
    EXPECT_NE(caps->generalFlags & CB_FILECLIP_NO_FILE_PATHS, 0u);
    EXPECT_NE(caps->generalFlags & CB_HUGE_FILE_SUPPORT_ENABLED, 0u);
    EXPECT_TRUE(impl->caps.clipboardFiles);
}

TEST_F(FakeServer, DropByPasteServesTheListAndClampedRangesFromTheSource) {
    auto src = std::make_shared<Source>();
    src->content = {"", "hello world, and more bytes than declared", "", "0123456789"};
    impl->offerFiles(
        42, {{"dir", true, 0, 0}, {"dir/a.txt", false, 11, 0}, {"empty", false, 0, 0}, {"b.bin", false, 10, 0}}, src);
    impl->drain();
    // Format list: exactly the file formats (they replace text / HTML / images).
    const Pdu* fl = last("format_list");
    ASSERT_TRUE(fl);
    ASSERT_EQ(fl->formatNames.size(), 2u);
    EXPECT_EQ(fl->formatNames[0], "FileGroupDescriptorW");
    EXPECT_EQ(fl->formatNames[1], "Preferred DropEffect");
    const UINT32 groupId = fl->formats[0].formatId, effectId = fl->formats[1].formatId;
    serverListResponse(true);
    ASSERT_FALSE(events.empty());
    EXPECT_EQ(events.back().ev, ClipFilesEvent::Announced);
    EXPECT_EQ(events.back().id, 42u);

    // The paste: descriptor list, drop effect copy.
    const Pdu* list = serverAsksFormat(groupId);
    ASSERT_TRUE(list);
    EXPECT_EQ(list->flags, CB_RESPONSE_OK);
    auto decoded = decodeFileGroupDescriptor(list->data);
    ASSERT_TRUE(decoded);
    ASSERT_EQ(decoded->size(), 4u);
    EXPECT_TRUE((*decoded)[0].directory);
    EXPECT_EQ((*decoded)[1].path, "dir/a.txt");
    EXPECT_EQ(events.back().ev, ClipFilesEvent::ListRequested);
    const Pdu* effect = serverAsksFormat(effectId);
    EXPECT_EQ(effect->data, (std::vector<std::uint8_t>{1, 0, 0, 0}));
    EXPECT_EQ(serverAsksFormat(CF_UNICODETEXT)->flags, CB_RESPONSE_FAIL);  // nothing else is on offer

    // SIZE: the declared size, 8 bytes little endian.
    const Pdu* size = serverReads(1, FILECONTENTS_SIZE, 0, 8);
    EXPECT_EQ(size->flags, CB_RESPONSE_OK);
    EXPECT_EQ(size->data, (std::vector<std::uint8_t>{11, 0, 0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(size->streamId, 7u);
    // RANGE: the bytes; a request past the declared size is clamped (the file grew: never read past 11 bytes).
    const Pdu* r1 = serverReads(1, FILECONTENTS_RANGE, 0, 6);
    EXPECT_EQ(std::string(r1->data.begin(), r1->data.end()), "hello ");
    const Pdu* r2 = serverReads(1, FILECONTENTS_RANGE, 6, 65536);
    EXPECT_EQ(std::string(r2->data.begin(), r2->data.end()), "world");
    const Pdu* eof = serverReads(1, FILECONTENTS_RANGE, 11, 100);
    EXPECT_EQ(eof->flags, CB_RESPONSE_OK);
    EXPECT_TRUE(eof->data.empty());
    // Out of range offset, a directory, an unknown index, no flags: failures, never data.
    EXPECT_EQ(serverReads(1, FILECONTENTS_RANGE, 12, 1)->flags, CB_RESPONSE_FAIL);
    EXPECT_EQ(serverReads(0, FILECONTENTS_RANGE, 0, 1)->flags, CB_RESPONSE_FAIL);
    EXPECT_EQ(serverReads(9, FILECONTENTS_RANGE, 0, 1)->flags, CB_RESPONSE_FAIL);
    EXPECT_EQ(serverReads(1, 0, 0, 1)->flags, CB_RESPONSE_FAIL);
    // A > 4 GiB position is assembled from both words (and refused here: past the declared size).
    EXPECT_EQ(serverReads(3, FILECONTENTS_RANGE, 1ull << 32, 1)->flags, CB_RESPONSE_FAIL);
    // Progress: files read to their end; the empty file counts once its size was asked.
    serverReads(2, FILECONTENTS_SIZE, 0, 8);
    const Pdu* b = serverReads(3, FILECONTENTS_RANGE, 0, 10);
    EXPECT_EQ(std::string(b->data.begin(), b->data.end()), "0123456789");
    ASSERT_EQ(events.back().ev, ClipFilesEvent::Progress);
    EXPECT_EQ(events.back().touched, 4u);  // dir + a.txt + empty + b.bin
    EXPECT_EQ(events.back().bytes, 21u);

    // The server's clipboard changes: our files are gone, nothing more is served.
    serverCopies({{CF_UNICODETEXT, ""}});
    EXPECT_EQ(events.back().ev, ClipFilesEvent::Replaced);
    const int readsBefore = src->reads;
    EXPECT_EQ(serverReads(3, FILECONTENTS_RANGE, 0, 10)->flags, CB_RESPONSE_FAIL);
    EXPECT_EQ(src->reads, readsBefore);
}

TEST_F(FakeServer, ARefusedListEndsTheOffer) {
    auto src = std::make_shared<Source>();
    src->content = {"x"};
    impl->offerFiles(7, {{"x.txt", false, 1, 0}}, src);
    impl->drain();
    serverListResponse(false);
    EXPECT_EQ(events.back().ev, ClipFilesEvent::AnnounceFailed);
    EXPECT_EQ(serverReads(0, FILECONTENTS_RANGE, 0, 1)->flags, CB_RESPONSE_FAIL);
}

TEST_F(FakeServer, ServerFilesAreListedAndPulledInRanges) {
    const UINT32 groupId = 0xC0AB;
    serverCopies({{0xC0AA, "Shell IDList Array"}, {groupId, "FileGroupDescriptorW"}, {0xC0AC, "Preferred DropEffect"}});
    // The client acknowledged the list and asked for the descriptor (metadata only).
    EXPECT_EQ(last("format_list_response")->flags, CB_RESPONSE_OK);
    const Pdu* ask = last("format_data_request");
    ASSERT_TRUE(ask);
    EXPECT_EQ(ask->formatId, groupId);
    EXPECT_EQ(countOf("file_contents_request"), 0u) << "no content before anyone asks";
    auto desc =
        encodeFileGroupDescriptor(std::vector<ClipFileEntry>{{"report.docx", false, 70000, 0}, {"pics", true, 0, 0}});
    serverSendsData(*desc);
    ASSERT_EQ(lists, 1);
    EXPECT_TRUE(listError.empty());
    ASSERT_EQ(remoteList.size(), 2u);
    EXPECT_EQ(remoteList[0].path, "report.docx");

    // Pull a range; the server answers short, the client asks for the rest; a stale stream id is ignored.
    impl->queueRemoteFile(1, listSerial, 0, 1000, 10);
    impl->drain();
    const Pdu* req = last("file_contents_request");
    ASSERT_TRUE(req);
    EXPECT_EQ(req->fileRequest.dwFlags, static_cast<UINT32>(FILECONTENTS_RANGE));
    EXPECT_EQ(req->fileRequest.listIndex, 0u);
    EXPECT_EQ(req->fileRequest.nPositionLow, 1000u);
    EXPECT_EQ(req->fileRequest.cbRequested, 10u);
    const UINT32 stream = req->fileRequest.streamId;
    serverSendsContents(stream + 100, "garbage!!!");  // not ours
    EXPECT_TRUE(fileData.empty());
    serverSendsContents(stream, "abcd");
    const Pdu* rest = last("file_contents_request");
    EXPECT_EQ(rest->fileRequest.nPositionLow, 1004u);
    EXPECT_EQ(rest->fileRequest.cbRequested, 6u);
    serverSendsContents(rest->fileRequest.streamId, "efghijXXXX");  // more than asked: cut to what was asked
    ASSERT_EQ(fileData.size(), 1u);
    ASSERT_TRUE(fileData[0].second);
    EXPECT_EQ(std::string(fileData[0].second->begin(), fileData[0].second->end()), "abcdefghij");

    // A read error from the server.
    impl->queueRemoteFile(2, listSerial, 0, 0, 10);
    impl->drain();
    serverSendsContents(last("file_contents_request")->fileRequest.streamId, "", false);
    ASSERT_EQ(fileData.size(), 2u);
    EXPECT_FALSE(fileData[1].second);

    // Hostile descriptor: refused with a reason.
    serverCopies({{groupId, "FileGroupDescriptorW"}});
    std::vector<std::uint8_t> evil = *encodeFileGroupDescriptor(std::vector<ClipFileEntry>{{"aa", false, 1, 0}});
    evil[4 + 72] = '.';
    evil[4 + 74] = '.';  // ".."
    serverSendsData(evil);
    EXPECT_TRUE(remoteList.empty());
    EXPECT_FALSE(listError.empty());

    // The server copies text: the file list is gone; a read of the old list fails at once.
    serverCopies({{groupId, "FileGroupDescriptorW"}});
    serverSendsData(*desc);
    const auto serial = listSerial;
    serverCopies({{CF_UNICODETEXT, ""}});
    EXPECT_TRUE(remoteList.empty());
    EXPECT_TRUE(listError.empty());
    EXPECT_GT(listSerial, serial);
    impl->queueRemoteFile(3, serial, 0, 0, 10);
    impl->drain();
    ASSERT_EQ(fileData.size(), 3u);
    EXPECT_FALSE(fileData[2].second);
}

}  // namespace
