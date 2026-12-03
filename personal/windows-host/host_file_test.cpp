// JerisLink Windows host (H5) unit and loopback tests:
// - UserContext contract (SYSTEM/service refusal, impersonation failure,
//   exception-safe RAII revert, fatal revert-failure hook, re-entrant nesting,
//   fail-closed storage/clipboard/Send-to when UserContext refuses, real
//   DevUserContext on Windows).
// - Path safety (traversal, absolute, backslash, drive letters, reserved chars,
//   reserved Windows device names, trailing dots/spaces, control chars,
//   invalid UTF-8, depth/length limits, case-insensitive duplicates, file-vs-dir
//   collisions, overflow-safe size limits, free-space margin, real NTFS
//   reparse points/junctions).
// - Upload lifecycle (purpose=paste staging + CF_HDROP + Mark of the Web +
//   staging replacement; purpose=send atomic move + name collisions "name (2)"
//   + Mark of the Web + REVEAL; cancel/hash-fail/disconnect cleanup; session
//   takeover epoch gating at landing points).
// - End-to-end loopback TCP with real AuthConn/SessionBroker:
//   pre-auth rejection, channel pinning, bidirectional text clipboard + loop
//   suppression + oversize/invalid UTF-8 + takeover void, Explorer announce ->
//   viewer's jl::filepull::buildManifest + REQUEST pull + grown-file refusal,
//   real named-pipe HostSendToServer -> PushBroker -> PushSender -> viewer's
//   real jl::filepush::PushReceiver, and Send to shortcut install/uninstall.

#include "host_auth_conn.hpp"
#include "host_clipboard.hpp"
#include "host_crypto_win.hpp"
#include "host_file_storage.hpp"
#include "host_file_transfer.hpp"
#include "host_send_to.hpp"
#include "user_context.hpp"

#include "../windows-client/file_path_safety.hpp"
#include "../windows-client/file_proto.hpp"
#include "../windows-client/file_pull.hpp"
#include "../windows-client/file_push.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace jlh;
using namespace jlh::filexfer;
namespace proto = jl::file;

namespace {

int gPass = 0;
int gFail = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (cond) {                                                            \
            ++gPass;                                                           \
        } else {                                                               \
            ++gFail;                                                           \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
            std::fflush(stdout);                                               \
        }                                                                      \
    } while (0)

uint8_t replyStatusOf(const FileUploadReceiver::Step& s) {
    if (s.send.size() != 1) return 255;
    const auto* r = std::get_if<proto::Reply>(&s.send[0]);
    return r ? r->status : 255;
}

uint8_t resultStatusOf(const FileUploadReceiver::Step& s) {
    if (s.send.size() != 1) return 255;
    const auto* r = std::get_if<proto::Result>(&s.send[0]);
    return r ? r->status : 255;
}

void diagLog(const std::string& msg) {
    if (msg.find("fail") != std::string::npos || msg.find("reject") != std::string::npos ||
        msg.find("skip") != std::string::npos) {
        std::printf("  [diag] %s\n", msg.c_str());
        std::fflush(stdout);
    }
}

std::vector<uint8_t> sha256Of(const std::vector<uint8_t>& data) {
    fileio::Sha256 h;
    if (!data.empty()) h.update(data.data(), data.size());
    return h.finish();
}

std::vector<uint8_t> bytesOf(const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); }

std::wstring makeTempRoot(const wchar_t* tag) {
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"jl-h5-test-" + tag + L"-" + fileio::nt::randomTransferFolderName();
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

bool writeTextFile(const std::wstring& path, const std::string& content) {
    HANDLE h = CreateFileW(fileio::longPath(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    const BOOL ok = content.empty() ? TRUE : WriteFile(h, content.data(), DWORD(content.size()), &wrote, nullptr);
    CloseHandle(h);
    return ok && wrote == content.size();
}

std::string readTextFile(const std::wstring& path) {
    HANDLE h = CreateFileW(fileio::longPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        CloseHandle(h);
        return {};
    }
    std::string out(size_t(sz.QuadPart), '\0');
    DWORD got = 0;
    if (!out.empty()) ReadFile(h, out.data(), DWORD(out.size()), &got, nullptr);
    CloseHandle(h);
    out.resize(got);
    return out;
}

bool pathExists(const std::wstring& path) {
    return GetFileAttributesW(fileio::longPath(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Creates a real NTFS directory junction (works for standard users without
// SeCreateSymbolicLinkPrivilege) via cmd.exe /c mklink /J.
bool createJunction(const std::wstring& linkPath, const std::wstring& targetPath) {
    std::wstring cmd = L"cmd.exe /c mklink /J \"" + linkPath + L"\" \"" + targetPath + L"\" >nul 2>&1";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    const DWORD attr = GetFileAttributesW(fileio::longPath(linkPath).c_str());
    return code == 0 && attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

// Counting UserContext wrapper around DevUserContext so tests can assert every
// file/clipboard operation passed through UserContext and track openFolder().
class TrackingUserContext final : public UserContext {
public:
    explicit TrackingUserContext(UserContext& inner) : inner_(inner) {}

    UserContextStatus run(const std::function<void()>& fn) override {
        ++runCalls;
        return inner_.run(fn);
    }
    UserContextStatus resolvePaths(UserPaths& out) override {
        ++resolveCalls;
        return inner_.resolvePaths(out);
    }
    UserContextStatus openFolder(const std::wstring& folder) override {
        ++openFolderCalls;
        std::lock_guard<std::mutex> lock(mu_);
        openedFolders.push_back(folder);
        return UserContextStatus::Ok;
    }

    std::atomic<int> runCalls{0};
    std::atomic<int> resolveCalls{0};
    std::atomic<int> openFolderCalls{0};
    std::mutex mu_;
    std::vector<std::wstring> openedFolders;

private:
    UserContext& inner_;
};

// Always refuses as SYSTEM (fail-closed test double).
class RefusingSystemContext final : public UserContext {
public:
    UserContextStatus run(const std::function<void()>&) override {
        ++refusals;
        return UserContextStatus::RefusedSystem;
    }
    UserContextStatus resolvePaths(UserPaths&) override {
        ++refusals;
        return UserContextStatus::RefusedSystem;
    }
    UserContextStatus openFolder(const std::wstring&) override {
        ++refusals;
        return UserContextStatus::RefusedSystem;
    }
    std::atomic<int> refusals{0};
};

// In-memory clipboard backend that still routes through UserContext so tests
// never touch the runner's real desktop clipboard AND verify UserContext usage.
class FakeClipboardBackend final : public HostClipboardBackend {
public:
    explicit FakeClipboardBackend(UserContext& ctx) : ctx_(ctx) {}

    uint32_t sequenceNumber() override {
        std::lock_guard<std::mutex> lock(mu_);
        return seq_;
    }

    std::optional<std::string> readTextUtf8(bool* oversize = nullptr) override {
        if (oversize) *oversize = false;
        std::optional<std::string> res;
        if (ctx_.run([&] {
                if (!UserContext::currentThreadInUserContext()) return;
                std::lock_guard<std::mutex> lock(mu_);
                res = text_;
            }) != UserContextStatus::Ok) {
            return std::nullopt;
        }
        if (oversize && res && res->size() > kMaxClipboardBytes) *oversize = true;
        return res;
    }

    std::optional<uint32_t> writeTextUtf8(const std::string& utf8) override {
        return writeTextUtf8IfLive(utf8, {});
    }

    std::optional<uint32_t> writeTextUtf8IfLive(const std::string& utf8,
                                                const std::function<bool()>& isLive) override {
        if (isLive && !isLive()) return std::nullopt;
        if (!jl::file::path::validUtf8(utf8)) return std::nullopt;
        if (onWriteForTest) onWriteForTest();
        if (isLive && !isLive()) return std::nullopt;
        std::optional<uint32_t> seq;
        if (ctx_.run([&] {
                if (!UserContext::currentThreadInUserContext()) return;
                std::lock_guard<std::mutex> lock(mu_);
                if (isLive && !isLive()) return;
                text_ = utf8;
                files_.reset();
                seq = ++seq_;
                ++writes;
            }) != UserContextStatus::Ok) {
            return std::nullopt;
        }
        return seq;
    }

    std::optional<std::vector<std::wstring>> readFileDropPaths() override {
        std::optional<std::vector<std::wstring>> res;
        if (ctx_.run([&] {
                if (!UserContext::currentThreadInUserContext()) return;
                std::lock_guard<std::mutex> lock(mu_);
                res = files_;
            }) != UserContextStatus::Ok) {
            return std::nullopt;
        }
        return res;
    }

    std::optional<uint32_t> writeFileDropPaths(const std::vector<std::wstring>& paths) override {
        return writeFileDropPathsIfLive(paths, {});
    }

    std::optional<uint32_t> writeFileDropPathsIfLive(const std::vector<std::wstring>& paths,
                                                     const std::function<bool()>& isLive) override {
        if (isLive && !isLive()) return std::nullopt;
        if (paths.empty()) return std::nullopt;
        if (onFileWriteForTest) onFileWriteForTest();
        if (isLive && !isLive()) return std::nullopt;
        std::optional<uint32_t> seq;
        if (ctx_.run([&] {
                if (!UserContext::currentThreadInUserContext()) return;
                std::lock_guard<std::mutex> lock(mu_);
                if (isLive && !isLive()) return;
                files_ = paths;
                text_.reset();
                seq = ++seq_;
                ownFileSeq_.store(*seq);
                ++fileWrites;
            }) != UserContextStatus::Ok) {
            return std::nullopt;
        }
        return seq;
    }

    uint32_t ownFileWriteSeq() const override { return ownFileSeq_.load(); }

    // Test helper simulating a local user copying text or files in Explorer.
    void setLocalText(const std::string& utf8) {
        std::lock_guard<std::mutex> lock(mu_);
        text_ = utf8;
        files_.reset();
        ++seq_;
    }
    void setLocalFiles(const std::vector<std::wstring>& paths) {
        std::lock_guard<std::mutex> lock(mu_);
        files_ = paths;
        text_.reset();
        ++seq_;
    }

    std::atomic<int> writes{0};
    std::atomic<int> fileWrites{0};
    std::function<void()> onWriteForTest;
    std::function<void()> onFileWriteForTest;

private:
    UserContext& ctx_;
    std::mutex mu_;
    uint32_t seq_ = 1;
    std::optional<std::string> text_;
    std::optional<std::vector<std::wstring>> files_;
    std::atomic<uint32_t> ownFileSeq_{0};
};

// -------------------------------------------------- 1. UserContext contract

void testUserContextContract() {
    std::printf("== testUserContextContract ==\n");
    CHECK(!UserContext::currentThreadInUserContext());

    // (a) TokenUserContext refuses SYSTEM / disallowed accounts (fail-closed).
    {
        int impersonateCalls = 0, revertCalls = 0, closeCalls = 0, fnCalls = 0, pathCalls = 0, openCalls = 0;
        TokenOps ops;
        ops.acquireImpersonationToken = [](TokenOps::TokenHandle& out) {
            out = 0x1234u;
            return UserContextStatus::Ok;
        };
        ops.isDisallowedAccount = [](TokenOps::TokenHandle) { return true; };  // SYSTEM!
        ops.impersonate = [&](TokenOps::TokenHandle) {
            ++impersonateCalls;
            return true;
        };
        ops.revert = [&] {
            ++revertCalls;
            return true;
        };
        ops.closeToken = [&](TokenOps::TokenHandle) { ++closeCalls; };
        ops.resolvePathsWithToken = [&](TokenOps::TokenHandle, UserPaths&) {
            ++pathCalls;
            return UserContextStatus::Ok;
        };
        ops.openFolderWithToken = [&](TokenOps::TokenHandle, const std::wstring&) {
            ++openCalls;
            return UserContextStatus::Ok;
        };

        TokenUserContext ctx(ops);
        CHECK(ctx.run([&] { ++fnCalls; }) == UserContextStatus::RefusedSystem);
        CHECK(fnCalls == 0 && impersonateCalls == 0 && revertCalls == 0 && closeCalls == 1);
        UserPaths up;
        CHECK(ctx.resolvePaths(up) == UserContextStatus::RefusedSystem);
        CHECK(pathCalls == 0 && closeCalls == 2);
        CHECK(ctx.openFolder(L"C:\\Users\\demo\\Downloads\\JerisLink") == UserContextStatus::RefusedSystem);
        CHECK(openCalls == 0 && closeCalls == 3);
        CHECK(!UserContext::currentThreadInUserContext());
    }

    // (b) Token acquisition failure & impersonation failure fail closed.
    {
        int fnCalls = 0, revertCalls = 0, closeCalls = 0;
        TokenOps ops;
        ops.acquireImpersonationToken = [](TokenOps::TokenHandle&) { return UserContextStatus::NoActiveUser; };
        ops.isDisallowedAccount = [](TokenOps::TokenHandle) { return false; };
        ops.impersonate = [](TokenOps::TokenHandle) { return true; };
        ops.revert = [&] {
            ++revertCalls;
            return true;
        };
        ops.closeToken = [&](TokenOps::TokenHandle) { ++closeCalls; };
        TokenUserContext noUser(ops);
        CHECK(noUser.run([&] { ++fnCalls; }) == UserContextStatus::NoActiveUser);
        CHECK(fnCalls == 0 && revertCalls == 0 && closeCalls == 0);

        ops.acquireImpersonationToken = [](TokenOps::TokenHandle& out) {
            out = 0x5678u;
            return UserContextStatus::Ok;
        };
        ops.impersonate = [](TokenOps::TokenHandle) { return false; };
        TokenUserContext impFail(ops);
        CHECK(impFail.run([&] { ++fnCalls; }) == UserContextStatus::ImpersonateFailed);
        CHECK(fnCalls == 0 && revertCalls == 0 && closeCalls == 1);
    }

    // (c) Normal run, nested re-entrancy, exception RAII revert, fatal revert hook.
    {
        int acqCalls = 0, impCalls = 0, revCalls = 0, closeCalls = 0, fatalCalls = 0;
        bool failRevert = false;
        TokenOps ops;
        ops.acquireImpersonationToken = [&](TokenOps::TokenHandle& out) {
            ++acqCalls;
            out = 0x9999u;
            return UserContextStatus::Ok;
        };
        ops.isDisallowedAccount = [](TokenOps::TokenHandle) { return false; };
        ops.impersonate = [&](TokenOps::TokenHandle) {
            ++impCalls;
            return true;
        };
        ops.revert = [&] {
            ++revCalls;
            return !failRevert;
        };
        ops.onRevertFailed = [&] { ++fatalCalls; };
        ops.closeToken = [&](TokenOps::TokenHandle) { ++closeCalls; };

        TokenUserContext ctx(ops);
        bool sawInside = false, sawNested = false, stillInsideAfterNested = false;
        const auto st = ctx.run([&] {
            sawInside = UserContext::currentThreadInUserContext();
            const auto st2 = ctx.run([&] { sawNested = UserContext::currentThreadInUserContext(); });
            CHECK(st2 == UserContextStatus::Ok);
            stillInsideAfterNested = UserContext::currentThreadInUserContext() && revCalls == 0;
        });
        CHECK(st == UserContextStatus::Ok);
        CHECK(sawInside && sawNested && stillInsideAfterNested);
        CHECK(!UserContext::currentThreadInUserContext());
        CHECK(acqCalls == 1 && impCalls == 1 && revCalls == 1 && closeCalls == 1 && fatalCalls == 0);

        // Exception inside fn still reverts and closes token.
        bool caught = false;
        try {
            ctx.run([] {
                CHECK(UserContext::currentThreadInUserContext());
                throw std::runtime_error("boom");
            });
        } catch (const std::runtime_error&) {
            caught = true;
        }
        CHECK(caught && !UserContext::currentThreadInUserContext());
        CHECK(acqCalls == 2 && impCalls == 2 && revCalls == 2 && closeCalls == 2 && fatalCalls == 0);

        // Fatal revert failure invokes onRevertFailed and returns RevertFailed.
        failRevert = true;
        CHECK(ctx.run([] {}) == UserContextStatus::RevertFailed);
        CHECK(fatalCalls == 1 && !UserContext::currentThreadInUserContext());

        // Verification failure after SetThreadToken MUST still run RAII revert
        // and invoke onRevertFailed if revert fails (Point 4).
        int fnAfterBadVerify = 0;
        ops.verifyImpersonation = [] { return false; };
        TokenUserContext ctxBadVerify(ops);
        failRevert = false;
        const int revBefore = revCalls;
        CHECK(ctxBadVerify.run([&] { ++fnAfterBadVerify; }) == UserContextStatus::ImpersonateFailed);
        CHECK(fnAfterBadVerify == 0 && revCalls == revBefore + 1 && fatalCalls == 1 &&
              !UserContext::currentThreadInUserContext());

        failRevert = true;
        CHECK(ctxBadVerify.run([&] { ++fnAfterBadVerify; }) == UserContextStatus::RevertFailed);
        CHECK(fnAfterBadVerify == 0 && revCalls == revBefore + 2 && fatalCalls == 2 &&
              !UserContext::currentThreadInUserContext());
    }

    // (d) Real Win32 DevUserContext on CI runner (non-SYSTEM).
    {
        win::DevUserContext dev;
        bool inside = false;
        CHECK(dev.run([&] { inside = UserContext::currentThreadInUserContext(); }) == UserContextStatus::Ok);
        CHECK(inside && !UserContext::currentThreadInUserContext());
        UserPaths paths;
        CHECK(dev.resolvePaths(paths) == UserContextStatus::Ok);
        CHECK(!paths.userSid.empty() && paths.userSid.rfind(L"S-1-5-", 0) == 0);
        CHECK(paths.downloadsJerisLink.find(L"\\JerisLink") != std::wstring::npos);
        CHECK(paths.stagingRoot.find(L"\\JerisLinkHost\\incoming") != std::wstring::npos);
        CHECK(paths.downloadsJerisLink.find(L"systemprofile") == std::wstring::npos);
    }

    // (e) Defense-in-depth: fail-closed when UserContext refuses as SYSTEM.
    {
        const std::wstring root = makeTempRoot(L"sysrefuse");
        const std::wstring pasteRoot = root + L"\\paste";
        const std::wstring sendDir = root + L"\\send";
        const std::wstring srcFile = root + L"\\a.txt";
        CHECK(writeTextFile(srcFile, "hello"));

        RefusingSystemContext sysCtx;
        FakeClipboardBackend fakeClip(sysCtx);
        SendFolderTracker tracker;
        FileUploadReceiver::Config cfg;
        cfg.pasteStagingRootOverride = pasteRoot;
        cfg.sendDownloadsDirOverride = sendDir;
        FileUploadReceiver rx(sysCtx, fakeClip, tracker, [] { return true; }, {}, nullptr, cfg);

        auto s1 = rx.handle(proto::Offer{1, proto::purpose::kPaste, 1, 5});
        CHECK(s1.send.empty());
        auto s2 = rx.handle(proto::Entry{1, 0, proto::kind::kFile, 5, 0, bytesOf("a.txt")});
        CHECK(s2.send.size() == 1);
        const auto* rep = std::get_if<proto::Reply>(&s2.send[0]);
        CHECK(rep && rep->status == proto::status::kDenied);
        CHECK(!pathExists(pasteRoot));  // zero filesystem side effects!
        CHECK(sysCtx.refusals.load() > 0);

        const auto built = FileAnnouncer::buildManifest(sysCtx, {srcFile});
        CHECK(!built.ok && built.reason == "refused_system");

        std::shared_ptr<PushJob> job;
        CHECK(jlh::sendto::preparePushJob(sysCtx, {srcFile}, job) == jlh::sendto::HostReply::NotTrusted);
        CHECK(!job);

        WinClipboardBackend winClip(sysCtx);
        CHECK(!winClip.writeTextUtf8("abc").has_value());
        CHECK(!winClip.writeFileDropPaths({srcFile}).has_value());

        CHECK(!jlh::sendto::installSendToShortcut(sysCtx, L"C:\\JerisLinkHost.exe", root + L"\\sendto"));
        CHECK(!pathExists(root + L"\\sendto\\JerisLink.lnk"));

        win::DevUserContext dev;
        dev.run([&] { fileio::nt::removeTreeNoFollow(root); });
    }
}

// ---------------------------------- 2. Path safety, junctions, collisions, limits

void testPathSafetyAndLimits() {
    std::printf("== testPathSafetyAndLimits ==\n");
    win::DevUserContext dev;
    TrackingUserContext ctx(dev);
    FakeClipboardBackend clip(ctx);
    SendFolderTracker tracker;
    const std::wstring root = makeTempRoot(L"safety");
    const std::wstring pasteRoot = root + L"\\paste";
    const std::wstring sendDir = root + L"\\Downloads\\JerisLink";

    FileUploadReceiver::Config cfg;
    cfg.pasteStagingRootOverride = pasteRoot;
    cfg.sendDownloadsDirOverride = sendDir;

    auto rejectSinglePath = [&](uint32_t tid, const std::vector<uint8_t>& rawPath) -> uint8_t {
        FileUploadReceiver rx(ctx, clip, tracker, [] { return true; }, {}, nullptr, cfg);
        auto s1 = rx.handle(proto::Offer{tid, proto::purpose::kPaste, 1, 1});
        if (!s1.send.empty()) {
            const auto* r = std::get_if<proto::Reply>(&s1.send[0]);
            return r ? r->status : 255;
        }
        auto s2 = rx.handle(proto::Entry{tid, 0, proto::kind::kFile, 1, 0, rawPath});
        if (s2.send.size() != 1) return 255;
        const auto* r = std::get_if<proto::Reply>(&s2.send[0]);
        return r ? r->status : 255;
    };

    // Traversal, absolute, backslash, drive, reserved chars/names, trailing dot/space, control, UTF-8, limits.
    const std::vector<std::vector<uint8_t>> badPaths = {
        bytesOf("../evil.txt"),
        bytesOf("a/../b.txt"),
        bytesOf("."),
        bytesOf(".."),
        bytesOf("/abs.txt"),
        bytesOf("a\\b.txt"),
        bytesOf("C:\\evil.txt"),
        bytesOf("C:evil.txt"),
        bytesOf("a//b.txt"),
        bytesOf("CON"),
        bytesOf("con.txt"),
        bytesOf("NUL .log"),
        bytesOf("COM1"),
        bytesOf("LPT9.dat"),
        bytesOf("file:stream.txt"),
        bytesOf("bad*name.txt"),
        bytesOf("bad?name.txt"),
        bytesOf("bad\"name.txt"),
        bytesOf("bad<name>.txt"),
        bytesOf("bad|name.txt"),
        bytesOf("trailing."),
        bytesOf("trailing "),
        std::vector<uint8_t>{'a', 0x01, 'b'},
        std::vector<uint8_t>{0xFF, 0xFE, 'a'},
        std::vector<uint8_t>{0xC0, 0xAF, 'a'},  // overlong '/'
        bytesOf(std::string(256, 'a')),          // component > 255
    };
    uint32_t tid = 10;
    for (const auto& bp : badPaths) {
        CHECK(rejectSinglePath(++tid, bp) == proto::status::kBadPath);
    }
    // Depth > 32
    {
        std::string deep;
        for (int i = 0; i < 33; ++i) {
            if (i) deep += '/';
            deep += 'a';
        }
        CHECK(rejectSinglePath(++tid, bytesOf(deep)) == proto::status::kBadPath);
    }

    // Case-insensitive duplicate & file-vs-dir collision.
    {
        FileUploadReceiver rx(ctx, clip, tracker, [] { return true; }, {}, nullptr, cfg);
        rx.handle(proto::Offer{100, proto::purpose::kPaste, 2, 2});
        CHECK(rx.handle(proto::Entry{100, 0, proto::kind::kFile, 1, 0, bytesOf("Report.txt")}).send.empty());
        auto s = rx.handle(proto::Entry{100, 1, proto::kind::kFile, 1, 0, bytesOf("report.txt")});
        const auto* r = s.send.size() == 1 ? std::get_if<proto::Reply>(&s.send[0]) : nullptr;
        CHECK(r && r->status == proto::status::kBadPath);
    }
    {
        FileUploadReceiver rx(ctx, clip, tracker, [] { return true; }, {}, nullptr, cfg);
        rx.handle(proto::Offer{101, proto::purpose::kPaste, 2, 2});
        CHECK(rx.handle(proto::Entry{101, 0, proto::kind::kFile, 1, 0, bytesOf("sub")}).send.empty());
        auto s = rx.handle(proto::Entry{101, 1, proto::kind::kFile, 1, 0, bytesOf("sub/child.txt")});
        const auto* r = s.send.size() == 1 ? std::get_if<proto::Reply>(&s.send[0]) : nullptr;
        CHECK(r && r->status == proto::status::kBadPath);
    }
    {
        // Dir with non-zero size refused.
        FileUploadReceiver rx(ctx, clip, tracker, [] { return true; }, {}, nullptr, cfg);
        rx.handle(proto::Offer{102, proto::purpose::kPaste, 1, 5});
        auto s = rx.handle(proto::Entry{102, 0, proto::kind::kDir, 5, 0, bytesOf("folder")});
        const auto* r = s.send.size() == 1 ? std::get_if<proto::Reply>(&s.send[0]) : nullptr;
        CHECK(r && r->status == proto::status::kBadPath);
    }

    // Size limits, entry limits, uint64 overflow wrap attack, free-space margin.
    {
        FileUploadReceiver rx(ctx, clip, tracker, [] { return true; }, {}, nullptr, cfg);
        auto s0 = rx.handle(proto::Offer{200, proto::purpose::kPaste, 0, 0});
        CHECK(replyStatusOf(s0) == proto::status::kTooBig);
        auto sMany = rx.handle(proto::Offer{201, proto::purpose::kPaste, proto::kMaxEntries + 1, 1});
        CHECK(replyStatusOf(sMany) == proto::status::kTooBig);
        auto sBig = rx.handle(proto::Offer{202, proto::purpose::kPaste, 1, proto::kMaxTotalBytes + 1});
        CHECK(replyStatusOf(sBig) == proto::status::kTooBig);

        // Overflow wrap attack: two entries whose sizes wrap past UINT64_MAX to equal offer.total.
        rx.handle(proto::Offer{203, proto::purpose::kPaste, 2, 9});
        CHECK(rx.handle(proto::Entry{203, 0, proto::kind::kFile, UINT64_MAX - 10, 0, bytesOf("a.bin")}).send.empty());
        auto sWrap = rx.handle(proto::Entry{203, 1, proto::kind::kFile, 20, 0, bytesOf("b.bin")});
        CHECK(replyStatusOf(sWrap) == proto::status::kTooBig);

        // Free space margin: free < total + 1 GiB -> kNoSpace.
        FileUploadReceiver::Config lowCfg = cfg;
        lowCfg.freeSpaceOverride = [](const std::wstring&) -> std::optional<uint64_t> {
            return fileio::kFreeSpaceMarginBytes + 50;  // 1 GiB + 50 bytes free
        };
        FileUploadReceiver rxLow(ctx, clip, tracker, [] { return true; }, {}, nullptr, lowCfg);
        rxLow.handle(proto::Offer{204, proto::purpose::kPaste, 1, 100});
        auto sLow = rxLow.handle(proto::Entry{204, 0, proto::kind::kFile, 100, 0, bytesOf("a.bin")});
        CHECK(replyStatusOf(sLow) == proto::status::kNoSpace);
    }

    // Real NTFS directory junctions / reparse points MUST be refused!
    {
        const std::wstring victim = root + L"\\victim";
        CreateDirectoryW(victim.c_str(), nullptr);
        CHECK(writeTextFile(victim + L"\\canary.txt", "do-not-touch"));

        // (1) send destination is a junction to victim -> refused, victim untouched.
        const std::wstring juncSend = root + L"\\junc-send";
        CHECK(createJunction(juncSend, victim));
        FileUploadReceiver::Config jCfg = cfg;
        jCfg.sendDownloadsDirOverride = juncSend;
        FileUploadReceiver rxJ(ctx, clip, tracker, [] { return true; }, {}, nullptr, jCfg);
        rxJ.handle(proto::Offer{300, proto::purpose::kSend, 1, 3});
        auto sJ = rxJ.handle(proto::Entry{300, 0, proto::kind::kFile, 3, 0, bytesOf("pwn.txt")});
        CHECK(replyStatusOf(sJ) == proto::status::kFailed);
        CHECK(!pathExists(victim + L"\\pwn.txt"));
        CHECK(!pathExists(victim + L"\\.jlstaging"));

        // (2) paste staging root is a junction to victim -> refused.
        const std::wstring juncPaste = root + L"\\junc-paste";
        CHECK(createJunction(juncPaste, victim));
        FileUploadReceiver::Config jpCfg = cfg;
        jpCfg.pasteStagingRootOverride = juncPaste;
        FileUploadReceiver rxJP(ctx, clip, tracker, [] { return true; }, {}, nullptr, jpCfg);
        rxJP.handle(proto::Offer{301, proto::purpose::kPaste, 1, 3});
        auto sJP = rxJP.handle(proto::Entry{301, 0, proto::kind::kFile, 3, 0, bytesOf("pwn.txt")});
        CHECK(replyStatusOf(sJP) == proto::status::kFailed);

        // (3) FileAnnouncer skips junction inside copied folder; refuses junction-only copy.
        const std::wstring copyDir = root + L"\\copy-src";
        CreateDirectoryW(copyDir.c_str(), nullptr);
        CHECK(writeTextFile(copyDir + L"\\real.txt", "real"));
        CHECK(createJunction(copyDir + L"\\link-sub", victim));
        const auto built = FileAnnouncer::buildManifest(ctx, {copyDir});
        CHECK(built.ok && built.skipped == 1 && built.items.size() == 2);  // copy-src dir + real.txt only!
        const auto linkOnly = FileAnnouncer::buildManifest(ctx, {copyDir + L"\\link-sub"});
        CHECK(!linkOnly.ok && linkOnly.reason == "only_links");

        // (4) Send to refuses folder and junction.
        std::shared_ptr<PushJob> pj;
        CHECK(jlh::sendto::preparePushJob(ctx, {copyDir}, pj) == jlh::sendto::HostReply::FoldersUnsupported);
        CHECK(jlh::sendto::preparePushJob(ctx, {copyDir + L"\\link-sub"}, pj) == jlh::sendto::HostReply::LinkRefused);

        // (5) removeTreeNoFollow removes junction without touching victim\canary.txt!
        const std::wstring cleanDir = root + L"\\clean-me";
        CreateDirectoryW(cleanDir.c_str(), nullptr);
        CHECK(createJunction(cleanDir + L"\\to-victim", victim));
        ctx.run([&] { fileio::nt::removeTreeNoFollow(cleanDir); });
        CHECK(!pathExists(cleanDir));
        CHECK(pathExists(victim + L"\\canary.txt") && readTextFile(victim + L"\\canary.txt") == "do-not-touch");

        // (6) installSendToShortcut refuses junction SendTo folder.
        CHECK(!jlh::sendto::installSendToShortcut(ctx, L"C:\\JerisLinkHost.exe", juncSend));
        CHECK(!pathExists(victim + L"\\JerisLink.lnk"));

        // (7) Ancestor junctions MUST be refused across openManagedRootDir,
        //     removeTreeNoFollow, FileAnnouncer, and preparePushJob (Point 3).
        const std::wstring victimSub = victim + L"\\sub";
        CreateDirectoryW(victimSub.c_str(), nullptr);
        CHECK(writeTextFile(victimSub + L"\\deep.txt", "untouched"));
        const std::wstring ancJunc = root + L"\\anc-junc";
        CHECK(createJunction(ancJunc, victim));
        {
            HANDLE hManaged = INVALID_HANDLE_VALUE;
            ctx.run([&] { hManaged = fileio::nt::openManagedRootDir(ancJunc + L"\\sub\\leaf", /*create=*/true); });
            CHECK(hManaged == INVALID_HANDLE_VALUE);
            CHECK(!pathExists(victimSub + L"\\leaf"));

            ctx.run([&] { fileio::nt::removeTreeNoFollow(ancJunc + L"\\sub"); });
            CHECK(pathExists(victimSub + L"\\deep.txt") && readTextFile(victimSub + L"\\deep.txt") == "untouched");

            const auto ancBuilt = FileAnnouncer::buildManifest(ctx, {ancJunc + L"\\sub\\deep.txt"});
            CHECK(!ancBuilt.ok && ancBuilt.reason == "reparse_ancestor");

            std::shared_ptr<PushJob> ancJob;
            CHECK(jlh::sendto::preparePushJob(ctx, {ancJunc + L"\\sub\\deep.txt"}, ancJob) ==
                  jlh::sendto::HostReply::LinkRefused);
            CHECK(!ancJob);
        }
    }

    // Point 7: overflow-safe mtime range validation and bounded clipboard buffer parsers.
    {
        FILETIME ft{};
        CHECK(!fileio::nt::unixSecondsToFileTime(0, ft));
        CHECK(!fileio::nt::unixSecondsToFileTime(-1, ft));
        CHECK(!fileio::nt::unixSecondsToFileTime(INT64_MIN, ft));
        CHECK(!fileio::nt::unixSecondsToFileTime(INT64_MAX, ft));
        CHECK(!fileio::nt::unixSecondsToFileTime(fileio::nt::kMaxValidUnixSeconds + 1, ft));
        CHECK(fileio::nt::unixSecondsToFileTime(1700000000LL, ft));
        CHECK(fileio::nt::unixSecondsToFileTime(fileio::nt::kMaxValidUnixSeconds, ft));

        // Bounded CF_UNICODETEXT parser: unterminated buffer, huge wchar count, multi-byte UTF-8 overflow.
        {
            const wchar_t rawNoNul[4] = {L'A', L'B', L'C', L'D'};
            std::string out;
            bool over = false;
            CHECK(jlh::detail::parseClipboardUnicodeBuffer(rawNoNul, sizeof(rawNoNul), 64, out, over));
            CHECK(out == "ABCD" && !over);

            std::wstring big(kMaxClipboardBytes + 16, L'a');
            CHECK(!jlh::detail::parseClipboardUnicodeBuffer(big.data(), big.size() * sizeof(wchar_t),
                                                            kMaxClipboardBytes, out, over));
            CHECK(over && out.empty());

            // 25,000 CJK chars = 50,000 bytes UTF-16 (< 60 KiB wchars) but 75,000 bytes UTF-8 (> 60 KiB).
            std::wstring cjk(25000, L'\x4E2D');
            CHECK(!jlh::detail::parseClipboardUnicodeBuffer(cjk.data(), cjk.size() * sizeof(wchar_t),
                                                            kMaxClipboardBytes, out, over));
            CHECK(over && out.empty());
        }

        // Bounded CF_HDROP (DROPFILES) parser: valid wide & ANSI, truncated, missing double-NUL, over cap.
        {
            auto buildWideDrop = [](const std::vector<std::wstring>& ps, bool addFinalNul) {
                std::vector<uint8_t> buf(sizeof(DROPFILES), 0);
                DROPFILES df{};
                df.pFiles = sizeof(DROPFILES);
                df.fWide = TRUE;
                std::memcpy(buf.data(), &df, sizeof(df));
                for (const auto& p : ps) {
                    const auto* b = reinterpret_cast<const uint8_t*>(p.c_str());
                    buf.insert(buf.end(), b, b + (p.size() + 1) * sizeof(wchar_t));
                }
                if (addFinalNul) {
                    buf.push_back(0);
                    buf.push_back(0);
                }
                return buf;
            };
            const auto okDrop = buildWideDrop({L"C:\\a.txt", L"C:\\b.txt"}, true);
            const auto parsed = jlh::detail::parseDropFilesBuffer(okDrop.data(), okDrop.size());
            CHECK(parsed && parsed->size() == 2 && (*parsed)[0] == L"C:\\a.txt" && (*parsed)[1] == L"C:\\b.txt");

            // Missing double-NUL terminator rejected.
            const auto noDoubleNul = buildWideDrop({L"C:\\a.txt"}, false);
            CHECK(!jlh::detail::parseDropFilesBuffer(noDoubleNul.data(), noDoubleNul.size()).has_value());

            // Truncated buffer / bad pFiles / exceeds maxFiles or maxTotalChars rejected.
            CHECK(!jlh::detail::parseDropFilesBuffer(okDrop.data(), sizeof(DROPFILES) - 1).has_value());
            CHECK(!jlh::detail::parseDropFilesBuffer(okDrop.data(), okDrop.size(), /*maxFiles=*/1).has_value());
            CHECK(!jlh::detail::parseDropFilesBuffer(okDrop.data(), okDrop.size(), 10, 32767, /*maxTotal=*/10)
                       .has_value());

            // ANSI DROPFILES valid case.
            std::vector<uint8_t> ansi(sizeof(DROPFILES), 0);
            DROPFILES adf{};
            adf.pFiles = sizeof(DROPFILES);
            adf.fWide = FALSE;
            std::memcpy(ansi.data(), &adf, sizeof(adf));
            const char aPath[] = "C:\\ansi.txt";
            ansi.insert(ansi.end(), aPath, aPath + sizeof(aPath));
            ansi.push_back('\0');
            const auto parsedAnsi = jlh::detail::parseDropFilesBuffer(ansi.data(), ansi.size());
            CHECK(parsedAnsi && parsedAnsi->size() == 1 && (*parsedAnsi)[0] == L"C:\\ansi.txt");
        }
    }

    // Point 1: Real WinClipboardBackend (valid message-only HWND owner) with CF_UNICODETEXT & CF_HDROP!
    {
        WinClipboardBackend realClip(ctx);
        const std::string textPayload = "Real Win32 Clipboard \xE6\xB8\xAC\xE8\xA9\xA6 123";
        const auto seq1 = realClip.writeTextUtf8(textPayload);
        CHECK(seq1.has_value());
        bool over = false;
        const auto readBack = realClip.readTextUtf8(&over);
        CHECK(readBack && *readBack == textPayload && !over);

        const auto seqEmpty = realClip.writeTextUtf8("");
        CHECK(seqEmpty.has_value());
        const auto readEmpty = realClip.readTextUtf8(&over);
        CHECK(readEmpty && readEmpty->empty() && !over);

        const std::wstring f1 = root + L"\\clip-drop-1.txt";
        const std::wstring f2 = root + L"\\clip-drop-2.txt";
        CHECK(writeTextFile(f1, "one"));
        CHECK(writeTextFile(f2, "two"));
        const auto dropSeq = realClip.writeFileDropPaths({f1, f2});
        CHECK(dropSeq.has_value());
        CHECK(realClip.ownFileWriteSeq() == *dropSeq);
        const auto readDrop = realClip.readFileDropPaths();
        CHECK(readDrop && readDrop->size() == 2 && (*readDrop)[0] == f1 && (*readDrop)[1] == f2);

        // Verify DROPEFFECT_COPY is set on the real clipboard.
        DWORD dropEffect = 0;
        ctx.run([&] {
            if (OpenClipboard(nullptr)) {
                const UINT prefFmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
                HANDLE hEff = prefFmt ? GetClipboardData(prefFmt) : nullptr;
                if (hEff && GlobalSize(hEff) >= sizeof(DWORD)) {
                    if (const auto* p = static_cast<const DWORD*>(GlobalLock(hEff))) {
                        dropEffect = *p;
                        GlobalUnlock(hEff);
                    }
                }
                CloseClipboard();
            }
        });
        CHECK(dropEffect == DROPEFFECT_COPY);
    }

    // Name collisions in Downloads\JerisLink (file & directory) + ZoneId=3!
    {
        CreateDirectoryW((root + L"\\Downloads").c_str(), nullptr);
        CreateDirectoryW(sendDir.c_str(), nullptr);
        CHECK(writeTextFile(sendDir + L"\\report.pdf", "orig1"));
        CHECK(writeTextFile(sendDir + L"\\report (2).pdf", "orig2"));
        CreateDirectoryW((sendDir + L"\\docs").c_str(), nullptr);

        HostFileStats stats;
        FileUploadReceiver rx(ctx, clip, tracker, [] { return true; }, diagLog, &stats, cfg);
        const std::vector<uint8_t> pdfData = bytesOf("new-pdf-payload");
        const std::vector<uint8_t> docData = bytesOf("nested-doc");
        rx.handle(proto::Offer{400, proto::purpose::kSend, 3, pdfData.size() + docData.size()});
        rx.handle(proto::Entry{400, 0, proto::kind::kFile, pdfData.size(), 1700000000, bytesOf("report.pdf")});
        rx.handle(proto::Entry{400, 1, proto::kind::kDir, 0, 1700000000, bytesOf("docs")});
        auto acc = rx.handle(proto::Entry{400, 2, proto::kind::kFile, docData.size(), 1700000000, bytesOf("docs/a.txt")});
        CHECK(replyStatusOf(acc) == proto::status::kOk);

        rx.handle(proto::Data{400, 0, 0, pdfData});
        rx.handle(proto::FileEnd{400, 0, sha256Of(pdfData)});
        rx.handle(proto::Data{400, 2, 0, docData});
        auto done = rx.handle(proto::FileEnd{400, 2, sha256Of(docData)});
        bool gotOk = false;
        for (const auto& m : done.send) {
            if (const auto* r = std::get_if<proto::Result>(&m)) {
                gotOk = (r->transfer == 400 && r->status == proto::status::kOk && r->filesOk == 2);
            }
        }
        CHECK(gotOk);
        CHECK(readTextFile(sendDir + L"\\report.pdf") == "orig1");
        CHECK(readTextFile(sendDir + L"\\report (2).pdf") == "orig2");
        CHECK(readTextFile(sendDir + L"\\report (3).pdf") == "new-pdf-payload");
        CHECK(fileio::nt::readZoneIdFromPath(sendDir + L"\\report (3).pdf") == 3);
        CHECK(readTextFile(sendDir + L"\\docs (2)\\a.txt") == "nested-doc");
        CHECK(fileio::nt::readZoneIdFromPath(sendDir + L"\\docs (2)\\a.txt") == 3);
        CHECK(stats.zoneMarked.load() == 2 && stats.zoneFailed.load() == 0);
        CHECK(ctx.openFolderCalls.load() == 1);
    }

    ctx.run([&] { fileio::nt::removeTreeNoFollow(root); });
}

// ------------------------- 3. Upload lifecycle, paste CF_HDROP, cleanup, takeover

void testUploadLifecycleAndTakeover() {
    std::printf("== testUploadLifecycleAndTakeover ==\n");
    win::DevUserContext dev;
    TrackingUserContext ctx(dev);
    FakeClipboardBackend clip(ctx);
    SendFolderTracker tracker;
    const std::wstring root = makeTempRoot(L"lifecycle");
    const std::wstring pasteRoot = root + L"\\paste";
    const std::wstring sendDir = root + L"\\send";

    FileUploadReceiver::Config cfg;
    cfg.pasteStagingRootOverride = pasteRoot;
    cfg.sendDownloadsDirOverride = sendDir;

    // (a) Paste upload: nested file + 0-byte file -> CF_HDROP written, ZoneId=3, old kept dir cleaned on 2nd paste.
    {
        FileUploadReceiver::clearKeptPasteDirForTest(ctx);
        HostFileStats stats;
        FileUploadReceiver rx(ctx, clip, tracker, [] { return true; }, diagLog, &stats, cfg);
        const auto body = bytesOf("paste-body-123");
        rx.handle(proto::Offer{501, proto::purpose::kPaste, 3, body.size()});
        rx.handle(proto::Entry{501, 0, proto::kind::kDir, 0, 0, bytesOf("dirA")});
        rx.handle(proto::Entry{501, 1, proto::kind::kFile, body.size(), 1700000000, bytesOf("dirA/hello.txt")});
        auto acc = rx.handle(proto::Entry{501, 2, proto::kind::kFile, 0, 1700000000, bytesOf("empty.txt")});
        CHECK(replyStatusOf(acc) == proto::status::kOk);

        rx.handle(proto::Data{501, 1, 0, body});
        rx.handle(proto::FileEnd{501, 1, sha256Of(body)});
        auto fin = rx.handle(proto::FileEnd{501, 2, sha256Of({})});
        bool okRes = false;
        for (const auto& m : fin.send) {
            if (const auto* r = std::get_if<proto::Result>(&m))
                okRes = (r->status == proto::status::kOk && r->filesOk == 2);
        }
        CHECK(okRes);
        const auto dropPaths = clip.readFileDropPaths();
        CHECK(dropPaths && dropPaths->size() == 2);
        const std::wstring firstKept = FileUploadReceiver::lastKeptPasteDir();
        CHECK(!firstKept.empty() && pathExists(firstKept + L"\\files\\dirA\\hello.txt"));
        CHECK(fileio::nt::readZoneIdFromPath(firstKept + L"\\files\\dirA\\hello.txt") == 3);
        CHECK(fileio::nt::readZoneIdFromPath(firstKept + L"\\files\\empty.txt") == 3);

        // Second paste deletes firstKept!
        const auto body2 = bytesOf("second");
        rx.handle(proto::Offer{502, proto::purpose::kPaste, 1, body2.size()});
        rx.handle(proto::Entry{502, 0, proto::kind::kFile, body2.size(), 0, bytesOf("two.txt")});
        rx.handle(proto::Data{502, 0, 0, body2});
        rx.handle(proto::FileEnd{502, 0, sha256Of(body2)});
        CHECK(!pathExists(firstKept));
        CHECK(pathExists(FileUploadReceiver::lastKeptPasteDir() + L"\\files\\two.txt"));
        FileUploadReceiver::clearKeptPasteDirForTest(ctx);
    }

    // (b) Bad SHA-256 and CANCEL clean up staging completely.
    {
        FileUploadReceiver rx(ctx, clip, tracker, [] { return true; }, {}, nullptr, cfg);
        const auto body = bytesOf("abc");
        rx.handle(proto::Offer{503, proto::purpose::kPaste, 1, body.size()});
        rx.handle(proto::Entry{503, 0, proto::kind::kFile, body.size(), 0, bytesOf("bad.txt")});
        rx.handle(proto::Data{503, 0, 0, body});
        std::vector<uint8_t> badSha(32, 0xAA);
        auto res = rx.handle(proto::FileEnd{503, 0, badSha});
        CHECK(resultStatusOf(res) == proto::status::kFailed);
        // Cancelled upload cleans up and drains stale DATA without closing session.
        rx.handle(proto::Offer{504, proto::purpose::kPaste, 1, 10});
        rx.handle(proto::Entry{504, 0, proto::kind::kFile, 10, 0, bytesOf("cancel.txt")});
        rx.handle(proto::Data{504, 0, 0, bytesOf("12345")});
        auto cres = rx.handle(proto::Cancel{504, proto::status::kCancelled});
        CHECK(resultStatusOf(cres) == proto::status::kCancelled);
        auto drain = rx.handle(proto::Data{504, 0, 5, bytesOf("67890")});
        CHECK(drain.closeReason.empty() && drain.send.empty());
    }

    // (c) Takeover mid-landing voids send move, clipboard write, and REVEAL!
    {
        bool liveFlag = true;
        FileUploadReceiver::Config tCfg = cfg;
        tCfg.beforeLandForTest = [&](const char*) { liveFlag = false; };
        FileUploadReceiver rx(ctx, clip, tracker, [&] { return liveFlag; }, {}, nullptr, tCfg);
        const auto body = bytesOf("should-not-land");
        rx.handle(proto::Offer{505, proto::purpose::kSend, 1, body.size()});
        rx.handle(proto::Entry{505, 0, proto::kind::kFile, body.size(), 0, bytesOf("nope.txt")});
        rx.handle(proto::Data{505, 0, 0, body});
        auto fin = rx.handle(proto::FileEnd{505, 0, sha256Of(body)});
        bool sentResult = false;
        for (const auto& m : fin.send) {
            if (std::holds_alternative<proto::Result>(m)) sentResult = true;
        }
        CHECK(!sentResult);
        CHECK(!pathExists(sendDir + L"\\nope.txt"));
        CHECK(!rx.reveal(505));  // voided session cannot reveal!
    }

    // (d) R2 Point 3: Non-blocking SessionBroker::onVoid() under hung file I/O.
    //     Thread 1 blocks on a latch inside beforeSendItemMoveForTest(1, ...)
    //     WAITING for Thread 2's takeover (broker.admit) AND policy revocation
    //     (broker.voidAll) to finish first. If SessionBroker::onVoid() waited on
    //     any I/O lock, Thread 2 would deadlock! Once unblocked, Thread 1 sees
    //     revocation, rolls back item 0, and leaves raceDir completely clean.
    {
        const std::wstring raceDir = root + L"\\send-race";
        CreateDirectoryW(raceDir.c_str(), nullptr);
        CommitGate gate;
        auth::SessionBroker broker(auth::win::tagsFactory(), {});
        broker.onVoid([&] { gate.noteRevoked(); });

        auth::Key k1{}, k2{};
        k1.fill(0x11);
        k2.fill(0x22);
        auth::SessionId s1{1, 2, 3, 4, 5, 6, 7, 8};
        auth::SessionId s2{8, 7, 6, 5, 4, 3, 2, 1};
        const auto adm1 = broker.admit("127.0.0.1", auth::Channel::Control, k1, s1, std::nullopt, false,
                                       broker.policyGeneration(), {});
        CHECK(adm1.refused == auth::SessionBroker::Refusal::None);
        const auto admFile = broker.admit("127.0.0.1", auth::Channel::File, std::nullopt, std::nullopt, s1, false,
                                          broker.policyGeneration(), {});
        CHECK(admFile.refused == auth::SessionBroker::Refusal::None);

        std::promise<void> item0Moved;
        std::promise<void> allowUnblock;
        auto allowFuture = allowUnblock.get_future();

        FileUploadReceiver::Config rCfg = cfg;
        rCfg.sendDownloadsDirOverride = raceDir;
        rCfg.commitGate = &gate;
        rCfg.beforeSendItemMoveForTest = [&](size_t idx, const std::string&) {
            if (idx == 1) {
                item0Moved.set_value();
                // Simulate hung I/O: stay blocked until Thread 2 completes BOTH
                // takeover and policy revocation without blocking!
                CHECK(allowFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
            }
        };

        FileUploadReceiver rx(
            ctx, clip, tracker, [&] { return broker.live(admFile.token); }, diagLog, nullptr, rCfg);
        const auto d1 = bytesOf("item-zero");
        const auto d2 = bytesOf("item-one");
        rx.handle(proto::Offer{506, proto::purpose::kSend, 2, d1.size() + d2.size()});
        rx.handle(proto::Entry{506, 0, proto::kind::kFile, d1.size(), 0, bytesOf("zero.txt")});
        rx.handle(proto::Entry{506, 1, proto::kind::kFile, d2.size(), 0, bytesOf("one.txt")});
        rx.handle(proto::Data{506, 0, 0, d1});
        rx.handle(proto::FileEnd{506, 0, sha256Of(d1)});
        rx.handle(proto::Data{506, 1, 0, d2});

        std::thread takeoverThread([&] {
            item0Moved.get_future().wait();
            const uint64_t ep0 = gate.revocationEpoch();
            const auto adm2 = broker.admit("127.0.0.2", auth::Channel::Control, k2, s2, std::nullopt, false,
                                           broker.policyGeneration(), {});
            CHECK(adm2.refused == auth::SessionBroker::Refusal::None);
            CHECK(gate.revocationEpoch() > ep0);
            // Policy revocation (voidAll) MUST also complete immediately while Thread 1 is hung!
            const uint64_t ep1 = gate.revocationEpoch();
            broker.voidAll(auth::CloseReason::Policy, true);
            CHECK(gate.revocationEpoch() > ep1);
            allowUnblock.set_value();
        });

        auto fin = rx.handle(proto::FileEnd{506, 1, sha256Of(d2)});
        takeoverThread.join();
        bool sentResult = false;
        for (const auto& m : fin.send) {
            if (std::holds_alternative<proto::Result>(m)) sentResult = true;
        }
        CHECK(!sentResult);  // voided session sends no Result
        CHECK(!pathExists(raceDir + L"\\zero.txt"));
        CHECK(!pathExists(raceDir + L"\\one.txt"));
    }

    // (e) R2 Point 6: Multi-item Send rollback verifies NTFS FILE_ID_INFO so
    //     an unrelated replacement file at the same name is NEVER moved/deleted,
    //     and locked/replaced items report accurate files_ok.
    {
        const std::wstring rbDir = root + L"\\send-rollback";
        CreateDirectoryW(rbDir.c_str(), nullptr);
        FileUploadReceiver::Config rbCfg = cfg;
        rbCfg.sendDownloadsDirOverride = rbDir;
        bool failSecond = true;
        rbCfg.failSendItemForTest = [&](size_t idx, const std::string&) { return failSecond && idx == 1; };

        FileUploadReceiver rx(ctx, clip, tracker, [] { return true; }, diagLog, nullptr, rbCfg);
        const auto aData = bytesOf("alpha");
        const auto bData = bytesOf("beta");
        rx.handle(proto::Offer{507, proto::purpose::kSend, 2, aData.size() + bData.size()});
        rx.handle(proto::Entry{507, 0, proto::kind::kFile, aData.size(), 0, bytesOf("alpha.txt")});
        rx.handle(proto::Entry{507, 1, proto::kind::kFile, bData.size(), 0, bytesOf("beta.txt")});
        rx.handle(proto::Data{507, 0, 0, aData});
        rx.handle(proto::FileEnd{507, 0, sha256Of(aData)});
        rx.handle(proto::Data{507, 1, 0, bData});
        auto failStep = rx.handle(proto::FileEnd{507, 1, sha256Of(bData)});
        bool sawFailedZero = false;
        for (const auto& m : failStep.send) {
            if (const auto* r = std::get_if<proto::Result>(&m)) {
                sawFailedZero = (r->transfer == 507 && r->status == proto::status::kFailed && r->filesOk == 0);
            }
        }
        CHECK(sawFailedZero);
        CHECK(!pathExists(rbDir + L"\\alpha.txt"));  // rolled back!
        CHECK(!pathExists(rbDir + L"\\beta.txt"));

        // Retry succeeds cleanly with original names and zero "(2)" duplicates!
        failSecond = false;
        rx.handle(proto::Offer{508, proto::purpose::kSend, 2, aData.size() + bData.size()});
        rx.handle(proto::Entry{508, 0, proto::kind::kFile, aData.size(), 0, bytesOf("alpha.txt")});
        rx.handle(proto::Entry{508, 1, proto::kind::kFile, bData.size(), 0, bytesOf("beta.txt")});
        rx.handle(proto::Data{508, 0, 0, aData});
        rx.handle(proto::FileEnd{508, 0, sha256Of(aData)});
        rx.handle(proto::Data{508, 1, 0, bData});
        auto okStep = rx.handle(proto::FileEnd{508, 1, sha256Of(bData)});
        bool sawOkTwo = false;
        for (const auto& m : okStep.send) {
            if (const auto* r = std::get_if<proto::Result>(&m)) {
                sawOkTwo = (r->transfer == 508 && r->status == proto::status::kOk && r->filesOk == 2);
            }
        }
        CHECK(sawOkTwo);
        CHECK(readTextFile(rbDir + L"\\alpha.txt") == "alpha");
        CHECK(readTextFile(rbDir + L"\\beta.txt") == "beta");
        CHECK(!pathExists(rbDir + L"\\alpha (2).txt"));

        // Partial rollback failure: lock item 0 without FILE_SHARE_DELETE before item 1 fails.
        const std::wstring partDir = root + L"\\send-partial-rb";
        CreateDirectoryW(partDir.c_str(), nullptr);
        HANDLE lockH = INVALID_HANDLE_VALUE;
        FileUploadReceiver::Config partCfg = cfg;
        partCfg.sendDownloadsDirOverride = partDir;
        partCfg.beforeSendItemMoveForTest = [&](size_t idx, const std::string&) {
            if (idx == 1) {
                lockH = CreateFileW(fileio::longPath(partDir + L"\\keep.txt").c_str(), GENERIC_READ, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
        };
        partCfg.failSendItemForTest = [](size_t idx, const std::string&) { return idx == 1; };
        FileUploadReceiver rxPart(ctx, clip, tracker, [] { return true; }, diagLog, nullptr, partCfg);
        rxPart.handle(proto::Offer{509, proto::purpose::kSend, 2, aData.size() + bData.size()});
        rxPart.handle(proto::Entry{509, 0, proto::kind::kFile, aData.size(), 0, bytesOf("keep.txt")});
        rxPart.handle(proto::Entry{509, 1, proto::kind::kFile, bData.size(), 0, bytesOf("drop.txt")});
        rxPart.handle(proto::Data{509, 0, 0, aData});
        rxPart.handle(proto::FileEnd{509, 0, sha256Of(aData)});
        rxPart.handle(proto::Data{509, 1, 0, bData});
        auto partStep = rxPart.handle(proto::FileEnd{509, 1, sha256Of(bData)});
        if (lockH != INVALID_HANDLE_VALUE) CloseHandle(lockH);
        bool sawPartialOne = false;
        for (const auto& m : partStep.send) {
            if (const auto* r = std::get_if<proto::Result>(&m)) {
                sawPartialOne = (r->transfer == 509 && r->status == proto::status::kFailed && r->filesOk == 1);
            }
        }
        CHECK(sawPartialOne);  // exact landed count = 1, NOT staged 2!
        CHECK(pathExists(partDir + L"\\keep.txt"));
        CHECK(!pathExists(partDir + L"\\drop.txt"));

        // File-ID verified rollback: if an external actor replaces item 0 with an
        // unrelated file at the same name before item 1 fails, rollback MUST NOT
        // move or delete the unrelated file!
        const std::wstring swapDir = root + L"\\send-swap-rb";
        CreateDirectoryW(swapDir.c_str(), nullptr);
        FileUploadReceiver::Config swapCfg = cfg;
        swapCfg.sendDownloadsDirOverride = swapDir;
        swapCfg.beforeSendItemMoveForTest = [&](size_t idx, const std::string&) {
            if (idx == 1) {
                const std::wstring landedPath = swapDir + L"\\victim.txt";
                const std::wstring movedAway = swapDir + L"\\moved-away.txt";
                CHECK(MoveFileW(landedPath.c_str(), movedAway.c_str()) != FALSE);
                CHECK(writeTextFile(landedPath, "unrelated-user-file"));
            }
        };
        swapCfg.failSendItemForTest = [](size_t idx, const std::string&) { return idx == 1; };
        FileUploadReceiver rxSwap(ctx, clip, tracker, [] { return true; }, diagLog, nullptr, swapCfg);
        rxSwap.handle(proto::Offer{510, proto::purpose::kSend, 2, aData.size() + bData.size()});
        rxSwap.handle(proto::Entry{510, 0, proto::kind::kFile, aData.size(), 0, bytesOf("victim.txt")});
        rxSwap.handle(proto::Entry{510, 1, proto::kind::kFile, bData.size(), 0, bytesOf("fail.txt")});
        rxSwap.handle(proto::Data{510, 0, 0, aData});
        rxSwap.handle(proto::FileEnd{510, 0, sha256Of(aData)});
        rxSwap.handle(proto::Data{510, 1, 0, bData});
        auto swapStep = rxSwap.handle(proto::FileEnd{510, 1, sha256Of(bData)});
        bool sawSwapPartial = false;
        for (const auto& m : swapStep.send) {
            if (const auto* r = std::get_if<proto::Result>(&m)) {
                sawSwapPartial = (r->transfer == 510 && r->status == proto::status::kFailed && r->filesOk == 1);
            }
        }
        CHECK(sawSwapPartial);
        CHECK(readTextFile(swapDir + L"\\victim.txt") == "unrelated-user-file");
        CHECK(!pathExists(swapDir + L"\\fail.txt"));
    }

    // (f) R2 Point 7: Exclusive HostStagingOwnership + `.jltransfer.lock`
    //     orphan-only sweep (deletes ONLY closed recognized UUID orphans,
    //     NEVER touches live transfers, unrecognized dirs, or junctions).
    {
        UserPaths up;
        CHECK(ctx.resolvePaths(up) == UserContextStatus::Ok);
        const std::wstring lockTag = fileio::nt::randomTransferFolderName();
        HostStagingOwnership owner1, owner2;
        CHECK(owner1.tryAcquire(up.userSid, lockTag));
        CHECK(!owner2.tryAcquire(up.userSid, lockTag));  // second host instance cannot acquire!
        owner1.release();
        CHECK(owner2.tryAcquire(up.userSid, lockTag));  // after release, ownership succeeds
        owner2.release();

        const std::wstring sweepDest = root + L"\\send-sweep";
        const std::wstring jlstaging = sweepDest + L"\\.jlstaging";
        const std::wstring orphanDir = jlstaging + L"\\deadbeef000011112222333344445555";
        const std::wstring unmarkedUuid = jlstaging + L"\\11112222333344445555666677778888";
        const std::wstring userDir = jlstaging + L"\\user-notes";
        const std::wstring victim = root + L"\\sweep-victim";
        CreateDirectoryW(sweepDest.c_str(), nullptr);
        CreateDirectoryW(jlstaging.c_str(), nullptr);
        CreateDirectoryW(orphanDir.c_str(), nullptr);
        CreateDirectoryW((orphanDir + L"\\parts").c_str(), nullptr);
        CHECK(writeTextFile(orphanDir + L"\\parts\\0.jlpart", "stale-part"));
        CHECK(writeTextFile(orphanDir + L"\\" + fileio::nt::kTransferLockFileName, fileio::nt::kTransferLockMagic));
        CreateDirectoryW(unmarkedUuid.c_str(), nullptr);
        CHECK(writeTextFile(unmarkedUuid + L"\\keep.txt", "no-marker"));
        CreateDirectoryW(userDir.c_str(), nullptr);
        CHECK(writeTextFile(userDir + L"\\note.txt", "not-jerislink"));
        CreateDirectoryW(victim.c_str(), nullptr);
        CHECK(writeTextFile(victim + L"\\safe.txt", "keep-me"));
        CHECK(createJunction(jlstaging + L"\\junc-victim", victim));

        // Start a LIVE transfer in sweepDest (holds `.jltransfer.lock` exclusively).
        FileUploadReceiver::Config liveCfg = cfg;
        liveCfg.sendDownloadsDirOverride = sweepDest;
        FileUploadReceiver rxLive(ctx, clip, tracker, [] { return true; }, {}, nullptr, liveCfg);
        const auto liveData = bytesOf("active-transfer-payload");
        auto liveAcc = rxLive.handle(proto::Offer{511, proto::purpose::kSend, 1, liveData.size()});
        liveAcc = rxLive.handle(proto::Entry{511, 0, proto::kind::kFile, liveData.size(), 0, bytesOf("live.txt")});
        CHECK(liveAcc.send.size() == 1);
        rxLive.handle(proto::Data{511, 0, 0, liveData});

        // Explicitly invoke sweepSendStaging WHILE rxLive is active!
        FileUploadReceiver::sweepSendStaging(ctx, sweepDest);

        // Orphan WITH closed `.jltransfer.lock` is removed; everything else stays intact!
        CHECK(!pathExists(orphanDir));
        CHECK(pathExists(unmarkedUuid + L"\\keep.txt") && readTextFile(unmarkedUuid + L"\\keep.txt") == "no-marker");
        CHECK(pathExists(userDir + L"\\note.txt") && readTextFile(userDir + L"\\note.txt") == "not-jerislink");
        CHECK(pathExists(victim + L"\\safe.txt") && readTextFile(victim + L"\\safe.txt") == "keep-me");

        // Live transfer still finishes cleanly because its exclusive lock protected it!
        auto liveFin = rxLive.handle(proto::FileEnd{511, 0, sha256Of(liveData)});
        bool liveOk = false;
        for (const auto& m : liveFin.send) {
            if (const auto* r = std::get_if<proto::Result>(&m)) {
                liveOk = (r->transfer == 511 && r->status == proto::status::kOk && r->filesOk == 1);
            }
        }
        CHECK(liveOk);
        CHECK(readTextFile(sweepDest + L"\\live.txt") == "active-transfer-payload");
    }

    // (g) R2 Point 5: Concurrent paste uploads update CF_HDROP and keptDir()
    //     atomically under the same CommitGate so an older completion can NEVER
    //     delete a newer upload's staged paste directory.
    {
        const std::wstring concPasteRoot = root + L"\\paste-concurrent";
        CreateDirectoryW(concPasteRoot.c_str(), nullptr);
        FileUploadReceiver::clearKeptPasteDirForTest(ctx);
        CommitGate pasteGate;
        FakeClipboardBackend concClip(ctx);

        std::promise<void> bothReady;
        std::atomic<int> arrived{0};
        auto readyFuture = bothReady.get_future().share();

        auto runPaste = [&](uint32_t tid, const std::string& name, const std::string& body) {
            FileUploadReceiver::Config pCfg;
            pCfg.pasteStagingRootOverride = concPasteRoot;
            pCfg.sendDownloadsDirOverride = root + L"\\send-unused";
            pCfg.commitGate = &pasteGate;
            pCfg.beforeLandForTest = [&](const char*) {
                if (arrived.fetch_add(1) == 1) bothReady.set_value();
                readyFuture.wait();
            };
            SendFolderTracker localTracker;
            FileUploadReceiver rxP(ctx, concClip, localTracker, [] { return true; }, {}, nullptr, pCfg);
            const auto bytes = bytesOf(body);
            rxP.handle(proto::Offer{tid, proto::purpose::kPaste, 1, bytes.size()});
            rxP.handle(proto::Entry{tid, 0, proto::kind::kFile, bytes.size(), 0, bytesOf(name)});
            rxP.handle(proto::Data{tid, 0, 0, bytes});
            auto fin = rxP.handle(proto::FileEnd{tid, 0, sha256Of(bytes)});
            bool ok = false;
            for (const auto& m : fin.send) {
                if (const auto* r = std::get_if<proto::Result>(&m)) ok = (r->status == proto::status::kOk);
            }
            CHECK(ok);
        };

        std::thread t1(runPaste, 520, "first.txt", "first-paste");
        std::thread t2(runPaste, 521, "second.txt", "second-paste");
        t1.join();
        t2.join();

        const auto drop = concClip.readFileDropPaths();
        const std::wstring kept = FileUploadReceiver::lastKeptPasteDir();
        CHECK(drop.has_value() && drop->size() == 1);
        CHECK(!kept.empty());
        if (drop && !drop->empty()) {
            // CF_HDROP path MUST live inside `lastKeptPasteDir()` AND still exist on disk!
            CHECK(drop->at(0).rfind(kept + L"\\files\\", 0) == 0);
            CHECK(pathExists(drop->at(0)));
        }
        FileUploadReceiver::clearKeptPasteDirForTest(ctx);
    }

    // (h) R2 Point 4: DevUserContext::openFolderGuarded + SendFolderTracker::reveal
    //     re-verify session liveness AND destination directory NTFS FILE_ID_INFO
    //     while holding the verified directory handle open across Explorer handoff.
    {
        const std::wstring revDir = root + L"\\reveal-guarded";
        const std::wstring revVictim = root + L"\\reveal-victim";
        CreateDirectoryW(revDir.c_str(), nullptr);
        CreateDirectoryW(revVictim.c_str(), nullptr);

        win::DevUserContext realDev;
        FILE_ID_INFO origDirId{};
        bool gotOrigId = false;
        realDev.run([&] {
            HANDLE h = fileio::nt::openManagedRootDir(revDir, false);
            if (h != INVALID_HANDLE_VALUE) {
                gotOrigId = fileio::nt::fileIdOf(h, origDirId);
                CloseHandle(h);
            }
        });
        CHECK(gotOrigId);

        std::atomic<int> launchCalls{0};
        std::wstring launchedPath;
        bool pinnedMatchedOrigId = false;
        realDev.setFolderLauncherForTest([&](const std::wstring& path, HANDLE pinnedDir) -> bool {
            ++launchCalls;
            launchedPath = path;
            FILE_ID_INFO pinId{};
            pinnedMatchedOrigId = (pinnedDir != INVALID_HANDLE_VALUE && fileio::nt::fileIdOf(pinnedDir, pinId) &&
                                   fileio::nt::sameFileId(pinId, origDirId));
            return true;
        });

        SendFolderTracker guardedTracker;
        guardedTracker.record(601, revDir, origDirId);

        // (1) Live session + matching FILE_ID_INFO -> launches with pinned matching dir handle.
        std::atomic<bool> sessionLive{true};
        CHECK(guardedTracker.reveal(601, realDev, [&] { return sessionLive.load(); }));
        CHECK(launchCalls.load() == 1);
        CHECK(pinnedMatchedOrigId);
        CHECK(!launchedPath.empty());

        // (2) Revoked session -> refused, launcher NOT called.
        sessionLive.store(false);
        CHECK(!guardedTracker.reveal(601, realDev, [&] { return sessionLive.load(); }));
        CHECK(launchCalls.load() == 1);

        // (3) Directory swapped with a new directory (different FILE_ID_INFO) -> refused!
        sessionLive.store(true);
        const std::wstring revDirOld = root + L"\\reveal-guarded-old";
        CHECK(MoveFileW(revDir.c_str(), revDirOld.c_str()) != FALSE);
        CHECK(CreateDirectoryW(revDir.c_str(), nullptr) != FALSE);
        CHECK(!guardedTracker.reveal(601, realDev, [&] { return sessionLive.load(); }));
        CHECK(launchCalls.load() == 1);

        // (4) Directory replaced with a junction -> refused!
        CHECK(RemoveDirectoryW(revDir.c_str()) != FALSE);
        CHECK(createJunction(revDir, revVictim));
        CHECK(!guardedTracker.reveal(601, realDev, [&] { return sessionLive.load(); }));
        CHECK(launchCalls.load() == 1);
    }

    ctx.run([&] { fileio::nt::removeTreeNoFollow(root); });
}

// ------------------------------------ 4. End-to-end Loopback TCP + Auth + Pipe

bool sendAllBlock(SOCKET s, const uint8_t* p, size_t n) {
    size_t off = 0;
    while (off < n) {
        const int r = send(s, reinterpret_cast<const char*>(p + off), int(n - off), 0);
        if (r <= 0) return false;
        off += size_t(r);
    }
    return true;
}

bool recvExactBlock(SOCKET s, uint8_t* p, size_t n) {
    size_t off = 0;
    while (off < n) {
        const int r = recv(s, reinterpret_cast<char*>(p + off), int(n - off), 0);
        if (r <= 0) return false;
        off += size_t(r);
    }
    return true;
}

bool sendMrc1(SOCKET s, uint8_t type, const std::vector<uint8_t>& payload) {
    const auto f = mrc1Frame(type, payload);
    return sendAllBlock(s, f.data(), f.size());
}

bool recvMrc1(SOCKET s, Mrc1Header& hdr, std::vector<uint8_t>& payload) {
    uint8_t h[8]{};
    if (!recvExactBlock(s, h, 8)) return false;
    const auto parsed = parseMrc1Header(h);
    if (!parsed) return false;
    hdr = *parsed;
    payload.resize(hdr.length);
    return hdr.length == 0 || recvExactBlock(s, payload.data(), hdr.length);
}

SOCKET connectLoopback(uint16_t port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    DWORD to = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

bool clientAuth(SOCKET s, const auth::Key& key, auth::Channel chan,
                std::optional<auth::SessionId> resume, auth::SessionId& sessionOut) {
    Mrc1Header hdr;
    std::vector<uint8_t> ch;
    if (!recvMrc1(s, hdr, ch) || hdr.type != auth::kMsgChallenge || ch.size() < auth::kChallengeBytes) return false;
    auth::Nonce hostNonce{};
    auth::HostId hostId{};
    std::memcpy(hostNonce.data(), ch.data(), auth::kNonceBytes);
    std::memcpy(hostId.data(), ch.data() + auth::kNonceBytes + auth::kSaltBytes + 4 + 1, auth::kHostIdBytes);
    auth::Nonce clientNonce{};
    auth::win::random(clientNonce.data(), clientNonce.size());
    auth::Mac macC{};
    if (!auth::macClient(auth::win::hmac, key, hostNonce, clientNonce, chan, hostId,
                         resume ? &*resume : nullptr, macC))
        return false;
    std::vector<uint8_t> resp;
    resp.insert(resp.end(), clientNonce.begin(), clientNonce.end());
    resp.insert(resp.end(), macC.begin(), macC.end());
    if (resume) resp.insert(resp.end(), resume->begin(), resume->end());
    if (!sendMrc1(s, auth::kMsgResponse, resp)) return false;
    std::vector<uint8_t> res;
    constexpr size_t kOkResultBytes = 1 + auth::kMacBytes + auth::kSessionIdBytes;
    if (!recvMrc1(s, hdr, res) || hdr.type != auth::kMsgResult || res.size() < kOkResultBytes || res[0] != 0)
        return false;
    std::memcpy(sessionOut.data(), res.data() + 1 + auth::kMacBytes, auth::kSessionIdBytes);
    return true;
}

// Memory-backed PushReceiver Sink so we can drive the viewer's real
// jl::filepush::PushReceiver directly over loopback against our Windows host!
class MemoryPushSink final : public jl::filepush::Sink {
public:
    bool prepare() override { return true; }
    bool begin(const std::wstring& name) override {
        curName_ = name;
        curBuf_.clear();
        return true;
    }
    bool write(const uint8_t* data, size_t size) override {
        curBuf_.insert(curBuf_.end(), data, data + size);
        return true;
    }
    bool commit() override {
        delivered[curName_] = curBuf_;
        return true;
    }
    void abort() override { curBuf_.clear(); }
    void finished(uint32_t files) override { finishedCount = files; }

    std::map<std::wstring, std::vector<uint8_t>> delivered;
    uint32_t finishedCount = 0;

private:
    std::wstring curName_;
    std::vector<uint8_t> curBuf_;
};

class NullBlocklist final : public auth::BlocklistStore {
public:
    std::optional<std::vector<auth::BlockedEntry>> load() override { return std::vector<auth::BlockedEntry>{}; }
    std::optional<std::vector<auth::BlockedEntry>> update(const std::vector<auth::BlockedEntry>&,
                                                          const std::set<std::string>&) override {
        return std::vector<auth::BlockedEntry>{};
    }
};

void testLoopbackAllChannels() {
    std::printf("== testLoopbackAllChannels ==\n");
    win::DevUserContext dev;
    TrackingUserContext ctx(dev);
    FakeClipboardBackend clip(ctx);
    CommitGate commitGate;
    ClipboardCoord coord;
    SendFolderTracker tracker;
    PushBroker pushBroker;
    HostFileStats stats;
    const std::wstring root = makeTempRoot(L"loopback");

    auto secret = std::make_shared<auth::AuthSecret>();
    for (size_t i = 0; i < secret->key.size(); ++i) secret->key[i] = uint8_t(i + 7);
    for (size_t i = 0; i < secret->salt.size(); ++i) secret->salt[i] = uint8_t(i + 1);
    for (size_t i = 0; i < secret->hostId.size(); ++i) secret->hostId[i] = uint8_t(0xA0 + i);

    NullBlocklist bl;
    auth::AuthGuard guard({}, bl, nullptr, auth::AuthGuard::defaultHooks({}));
    auth::SessionBroker broker(auth::win::tagsFactory(), {});
    auth::AuthCounters counters;
    std::atomic<bool> running{true};

    auth::AuthEnv env;
    env.hmac = auth::win::hmac;
    env.random = auth::win::random;
    env.guard = &guard;
    env.broker = &broker;
    env.counters = &counters;
    env.wallNow = [] { return int64_t(std::time(nullptr)); };
    env.stopping = [&] { return !running.load(); };
    env.log = diagLog;
    env.policy = [&] {
        auth::PolicySnapshot ps;
        ps.secret = secret;
        ps.generation = broker.policyGeneration();
        return ps;
    };
    env.endpoint = "127.0.0.1:0";
    broker.onVoid([&] {
        commitGate.noteRevoked();
        pushBroker.abortRevoked();
    });

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(ls != INVALID_SOCKET);
    sockaddr_in bindA{};
    bindA.sin_family = AF_INET;
    bindA.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bindA.sin_port = 0;
    CHECK(bind(ls, reinterpret_cast<sockaddr*>(&bindA), sizeof(bindA)) == 0);
    CHECK(listen(ls, 16) == 0);
    int alen = sizeof(bindA);
    CHECK(getsockname(ls, reinterpret_cast<sockaddr*>(&bindA), &alen) == 0);
    const uint16_t port = ntohs(bindA.sin_port);

    FileUploadReceiver::Config rxCfg;
    rxCfg.pasteStagingRootOverride = root + L"\\paste";
    rxCfg.sendDownloadsDirOverride = root + L"\\send";
    rxCfg.commitGate = &commitGate;

    std::atomic<int64_t> testHelloTimeoutMs{1000};
    std::atomic<int64_t> testFrameTimeoutMs{1000};
    std::mutex reasonMu;
    std::string lastClipReason;
    std::string lastFileReason;

    std::mutex threadsMu;
    std::vector<std::thread> workers;
    std::thread acceptThread([&] {
        while (running) {
            sockaddr_in from{};
            int flen = sizeof(from);
            SOCKET c = accept(ls, reinterpret_cast<sockaddr*>(&from), &flen);
            if (c == INVALID_SOCKET) break;
            auth::setNonBlocking(c);
            std::lock_guard<std::mutex> lock(threadsMu);
            workers.emplace_back([&, c] {
                auth::AuthConn ac(env, c, "127.0.0.1");
                const auto ok = ac.authenticate();
                if (!ok) {
                    auth::finishSocket(c, ac.resetRequested());
                    return;
                }
                const auto life = std::make_shared<auth::ConnLife>();
                const auto token = ac.admit(*ok, life);
                if (!token) {
                    auth::finishSocket(c, ac.resetRequested());
                    return;
                }
                const auto stop = [&] { return !running.load() || life->revoked(); };
                if (ok->channel == auth::Channel::Clipboard) {
                    Mrc1Header hdr;
                    std::vector<uint8_t> pl;
                    const int64_t dl = auth::monoMs() + testHelloTimeoutMs.load();
                    const ReadResult rr =
                        readMrc1FrameBefore(c, hdr, pl, kReadSliceMs, dl, stop, auth::monoMs, 0);
                    std::string why = "bad_hello";
                    if (rr == ReadResult::Ok && ac.admitMessage(*ok, *life, hdr.type, true) &&
                        hdr.type == kMsgClipboardHello && hdr.length == 0) {
                        why = runClipboardSession(c, ac, *ok, life, clip, coord, [&] { return running.load(); }, {},
                                                  20, nullptr, &commitGate, testFrameTimeoutMs.load());
                    } else if (rr == ReadResult::Timeout) {
                        why = "hello_timeout";
                    } else if (life->revoked()) {
                        why = "replaced";
                    }
                    std::lock_guard<std::mutex> rl(reasonMu);
                    lastClipReason = why;
                } else if (ok->channel == auth::Channel::File) {
                    Mrc1Header hdr;
                    std::vector<uint8_t> pl;
                    const int64_t dl = auth::monoMs() + testHelloTimeoutMs.load();
                    const ReadResult rr = readMrc1FrameBefore(c, hdr, pl, kReadSliceMs, dl, stop, auth::monoMs,
                                                              proto::kMaxPayload);
                    std::string why = "bad_hello";
                    if (rr == ReadResult::Ok && ac.admitMessage(*ok, *life, hdr.type, true) &&
                        hdr.type == kMsgFileHello) {
                        const auto dec = proto::decode(hdr.type, pl);
                        const auto* hello = dec ? std::get_if<proto::Hello>(&*dec) : nullptr;
                        if (hello && hello->proto >= 1) {
                            why = runFileSession(c, ac, *ok, life, hello->caps, ctx, clip, coord, tracker, pushBroker,
                                                 stats, [&] { return running.load(); }, diagLog, rxCfg, 20,
                                                 kIdleTimeoutMs, testFrameTimeoutMs.load());
                        }
                    } else if (rr == ReadResult::Timeout) {
                        why = "hello_timeout";
                    } else if (life->revoked()) {
                        why = "replaced";
                    }
                    std::lock_guard<std::mutex> rl(reasonMu);
                    lastFileReason = why;
                } else {
                    // Control channel: answer pings until closed/revoked, reject 0x30/0x50.
                    Mrc1Header hdr;
                    std::vector<uint8_t> pl;
                    bool first = true;
                    while (readMrc1FrameUntil(c, hdr, pl, kReadSliceMs, stop) == ReadResult::Ok) {
                        if (!ac.admitMessage(*ok, *life, hdr.type, first)) break;
                        first = false;
                        if (isValidPing(hdr)) {
                            if (ac.sendChecked(life.get(), "control", kMsgPong, pl, -1, true) !=
                                auth::CheckedSend::Sent)
                                break;
                        }
                    }
                }
                ac.finish(*ok, *token, *life);
                auth::finishSocket(c, ac.resetRequested());
            });
        }
    });

    // (a) Pre-auth: sending CLIPBOARD_HELLO or FILE_HELLO before AUTH returns AUTH_REQUIRED and closes.
    {
        for (uint8_t t : {kMsgClipboardHello, kMsgFileHello}) {
            SOCKET s = connectLoopback(port);
            CHECK(s != INVALID_SOCKET);
            Mrc1Header hdr;
            std::vector<uint8_t> ch;
            CHECK(recvMrc1(s, hdr, ch) && hdr.type == auth::kMsgChallenge);
            std::vector<uint8_t> body = (t == kMsgFileHello) ? std::vector<uint8_t>{1, 0, 0} : std::vector<uint8_t>{};
            CHECK(sendMrc1(s, t, body));
            std::vector<uint8_t> res;
            CHECK(recvMrc1(s, hdr, res) && hdr.type == auth::kMsgResult && !res.empty() &&
                  res[0] == uint8_t(auth::Status::AuthRequired));
            closesocket(s);
        }
    }

    // (b) Channel pinning (all directions): Control -> File, Control -> Clipboard,
    //     Clipboard -> File, and File -> Clipboard are all rejected and closed!
    {
        // Control -> File (0x50) and Control -> Clipboard (0x30) on dedicated Control sessions.
        for (uint8_t forbidden : {kMsgFileHello, kMsgClipboardHello}) {
            SOCKET cBad = connectLoopback(port);
            CHECK(cBad != INVALID_SOCKET);
            auth::SessionId tmpSid{};
            CHECK(clientAuth(cBad, secret->key, auth::Channel::Control, std::nullopt, tmpSid));
            const std::vector<uint8_t> body =
                (forbidden == kMsgFileHello) ? std::vector<uint8_t>{1, 0, 0} : std::vector<uint8_t>{};
            CHECK(sendMrc1(cBad, forbidden, body));
            Mrc1Header hdr;
            std::vector<uint8_t> pl;
            CHECK(!recvMrc1(cBad, hdr, pl));
            closesocket(cBad);
        }
    }

    // Establish primary Control session for subsequent tests.
    SOCKET ctl = connectLoopback(port);
    CHECK(ctl != INVALID_SOCKET);
    auth::SessionId sid{};
    CHECK(clientAuth(ctl, secret->key, auth::Channel::Control, std::nullopt, sid));

    // Reverse channel pinning: Clipboard -> File (0x50) and File -> Clipboard (0x30).
    {
        SOCKET cbBad = connectLoopback(port);
        auth::SessionId dummy{};
        CHECK(clientAuth(cbBad, secret->key, auth::Channel::Clipboard, sid, dummy));
        CHECK(sendMrc1(cbBad, kMsgFileHello, {1, 0, 0}));
        Mrc1Header hdr;
        std::vector<uint8_t> pl;
        CHECK(!recvMrc1(cbBad, hdr, pl));
        closesocket(cbBad);

        SOCKET fsBad = connectLoopback(port);
        CHECK(clientAuth(fsBad, secret->key, auth::Channel::File, sid, dummy));
        CHECK(sendMrc1(fsBad, kMsgClipboardHello, {}));
        CHECK(!recvMrc1(fsBad, hdr, pl));
        closesocket(fsBad);
    }

    // (c) Bidirectional text clipboard loopback + oversize + invalid UTF-8 + own CF_HDROP suppression.
    {
        SOCKET cb = connectLoopback(port);
        auth::SessionId dummy{};
        CHECK(clientAuth(cb, secret->key, auth::Channel::Clipboard, sid, dummy));
        CHECK(sendMrc1(cb, kMsgClipboardHello, {}));

        // Viewer -> Host UTF-8 text.
        const std::string fromViewer = "Hello \xE5\xBB\xA3\xE6\x9D\xB1\xE8\xA9\xB1";
        CHECK(sendMrc1(cb, kMsgClipboardText, bytesOf(fromViewer)));
        // Ping confirms host processed the prior frame without echoing it back.
        CHECK(sendMrc1(cb, kMsgPing, {1, 2, 3, 4}));
        Mrc1Header hdr;
        std::vector<uint8_t> pl;
        CHECK(recvMrc1(cb, hdr, pl) && hdr.type == kMsgPong && pl == std::vector<uint8_t>({1, 2, 3, 4}));
        CHECK(clip.readTextUtf8() == fromViewer);
        CHECK(coord.received.load() == 1 && coord.sent.load() == 0);

        // Invalid UTF-8 rejected, clipboard unchanged.
        CHECK(sendMrc1(cb, kMsgClipboardText, {0xFF, 0xFE}));
        CHECK(sendMrc1(cb, kMsgPing, {5, 6, 7, 8}));
        CHECK(recvMrc1(cb, hdr, pl) && hdr.type == kMsgPong);
        CHECK(coord.invalidUtf8.load() == 1 && clip.readTextUtf8() == fromViewer);

        // Host -> Viewer oversize (> 60 KiB) skipped.
        clip.setLocalText(std::string(kMaxClipboardBytes + 1, 'x'));
        for (int i = 0; i < 50 && coord.skippedOversize.load() == 0; ++i) Sleep(20);
        CHECK(coord.skippedOversize.load() == 1 && coord.sent.load() == 0);

        // Host -> Viewer normal text arrives!
        clip.setLocalText("From Windows Host");
        CHECK(recvMrc1(cb, hdr, pl) && hdr.type == kMsgClipboardText &&
              std::string(pl.begin(), pl.end()) == "From Windows Host");
        for (int i = 0; i < 50 && coord.sent.load() == 0; ++i) Sleep(5);
        CHECK(coord.sent.load() == 1);

        closesocket(cb);
    }

    // (d) File session: HELLO_ACK, Explorer announce -> viewer buildManifest + REQUEST pull,
    //     grown-file refusal, AND real HostSendToServer named pipe -> PushBroker -> viewer PushReceiver!
    {
        SOCKET fs = connectLoopback(port);
        auth::SessionId dummy{};
        CHECK(clientAuth(fs, secret->key, auth::Channel::File, sid, dummy));
        const auto hello = proto::encode(proto::Hello{proto::kVersion,
                                                      uint16_t(proto::caps::kAnnounce | proto::caps::kPushService)});
        CHECK(hello && sendMrc1(fs, proto::type::kHello, *hello));

        Mrc1Header hdr;
        std::vector<uint8_t> pl;
        CHECK(recvMrc1(fs, hdr, pl) && hdr.type == proto::type::kHelloAck);
        const auto ackMsg = proto::decode(hdr.type, pl);
        const auto* ack = ackMsg ? std::get_if<proto::HelloAck>(&*ackMsg) : nullptr;
        CHECK(ack && ack->proto == proto::kVersion && ack->caps == kHostFileCaps &&
              ack->maxChunk == proto::kMaxChunk && ack->maxTotal == proto::kMaxTotalBytes);

        // Explorer announce + viewer buildManifest + REQUEST pull.
        const std::wstring annDir = root + L"\\announce-src";
        CreateDirectoryW(annDir.c_str(), nullptr);
        const std::string fileBody = "Explorer copied content 1234567890!";
        CHECK(writeTextFile(annDir + L"\\note.txt", fileBody));
        clip.setLocalFiles({annDir + L"\\note.txt"});

        CHECK(recvMrc1(fs, hdr, pl));
        const auto offMsg = proto::decode(hdr.type, pl);
        const auto* offer = offMsg ? std::get_if<proto::Offer>(&*offMsg) : nullptr;
        CHECK(offer && offer->purpose == proto::purpose::kAnnounce && offer->entries == 1 &&
              offer->total == fileBody.size());

        std::vector<proto::Entry> entries;
        CHECK(recvMrc1(fs, hdr, pl));
        const auto entMsg = proto::decode(hdr.type, pl);
        const auto* entPtr = entMsg ? std::get_if<proto::Entry>(&*entMsg) : nullptr;
        CHECK(entPtr != nullptr);
        if (offer && entPtr) {
            entries.push_back(*entPtr);

            // Verify manifest directly with the viewer's own buildManifest()!
            jl::filepull::Manifest vm;
            CHECK(jl::filepull::buildManifest(*offer, entries, vm).empty());
            CHECK(vm.files == 1 && vm.total == fileBody.size() && vm.items[0].rel == L"note.txt");

            // Pull bytes via REQUEST.
            const auto reqPkt = proto::encode(proto::Request{offer->transfer, 0, 0, uint32_t(fileBody.size())});
            CHECK(reqPkt && sendMrc1(fs, proto::type::kRequest, *reqPkt));
            CHECK(recvMrc1(fs, hdr, pl));
            const auto dMsg = proto::decode(hdr.type, pl);
            const auto* data = dMsg ? std::get_if<proto::Data>(&*dMsg) : nullptr;
            CHECK(data && std::string(data->bytes.begin(), data->bytes.end()) == fileBody);
            CHECK(recvMrc1(fs, hdr, pl));
            const auto feMsg = proto::decode(hdr.type, pl);
            const auto* fe = feMsg ? std::get_if<proto::FileEnd>(&*feMsg) : nullptr;
            CHECK(fe && fe->sha256 == sha256Of(bytesOf(fileBody)));

            // Mutate (grow) file on disk -> second REQUEST must be refused!
            CHECK(writeTextFile(annDir + L"\\note.txt", fileBody + "EXTRA"));
            CHECK(sendMrc1(fs, proto::type::kRequest, *reqPkt));
            CHECK(recvMrc1(fs, hdr, pl));
            const auto failMsg = proto::decode(hdr.type, pl);
            const auto* failRep = failMsg ? std::get_if<proto::Reply>(&*failMsg) : nullptr;
            CHECK(failRep && failRep->status == proto::status::kFailed);
        }

        // Host right-click Send to named pipe -> PushBroker -> PushSender -> viewer's real PushReceiver!
        const std::wstring pushSrc1 = root + L"\\push-src-1.txt";
        const std::wstring pushSrc2 = root + L"\\empty-push.txt";
        const std::string pushBody = "Sent via host right-click Send to!";
        CHECK(writeTextFile(pushSrc1, pushBody));
        CHECK(writeTextFile(pushSrc2, ""));

        const std::wstring testPipe =
            L"\\\\.\\pipe\\JerisLinkHost.SendTo.Test." + fileio::nt::randomTransferFolderName();
        jlh::sendto::HostSendToServer pipeServer;
        CHECK(pipeServer.startForBroker(ctx, pushBroker, testPipe, 8000));

        // Build-dir binary may live in a user-writable checkout; disable only
        // requireProtectedImage for the in-process loopback check, and test
        // full production defaults (requireProtectedImage=true) immediately below.
        jlh::sendto::ServerTrustPolicy inProcPolicy;
        inProcPolicy.requireProtectedImage = false;
        std::future<jlh::sendto::HostReply> sendRes = std::async(std::launch::async, [&] {
            return jlh::sendto::sendHostItems(testPipe, {pushSrc1, pushSrc2}, 10000, inProcPolicy);
        });

        auto sinkPtr = std::make_unique<MemoryPushSink>();
        MemoryPushSink* sink = sinkPtr.get();
        jl::filepush::PushReceiver viewerPush(std::move(sinkPtr), [] {
            class Adapter : public jl::filepull::Digest {
            public:
                void update(const uint8_t* d, size_t n) override { h_.update(d, n); }
                std::vector<uint8_t> finish() override { return h_.finish(); }
            private:
                fileio::Sha256 h_;
            };
            return std::make_unique<Adapter>();
        });

        auto sendViewerOut = [&](const std::vector<proto::Message>& out) -> bool {
            for (const auto& m : out) {
                const auto enc = proto::encode(m);
                if (!enc || !sendMrc1(fs, proto::typeOf(m), *enc)) return false;
            }
            return true;
        };

        // Drive viewer PushReceiver until RESULT completes.
        bool pushDone = false;
        for (int iter = 0; !pushDone && iter < 200; ++iter) {
            while (auto q = viewerPush.nextRequest()) {
                const auto enc = proto::encode(*q);
                CHECK(enc && sendMrc1(fs, proto::type::kRequest, *enc));
            }
            if (!recvMrc1(fs, hdr, pl)) {
                CHECK(false);
                break;
            }
            const auto msg = proto::decode(hdr.type, pl);
            if (!msg.has_value()) {
                CHECK(false);
                break;
            }
            std::vector<proto::Message> replies;
            if (const auto* o = std::get_if<proto::Offer>(&*msg)) replies = viewerPush.onOffer(*o);
            else if (const auto* e = std::get_if<proto::Entry>(&*msg)) replies = viewerPush.onEntry(*e);
            else if (const auto* d = std::get_if<proto::Data>(&*msg)) replies = viewerPush.onData(*d);
            else if (const auto* f = std::get_if<proto::FileEnd>(&*msg)) replies = viewerPush.onFileEnd(*f);
            else if (const auto* r = std::get_if<proto::Reply>(&*msg)) replies = viewerPush.onReply(*r);
            CHECK(sendViewerOut(replies));
            for (const auto& rm : replies) {
                if (const auto* res = std::get_if<proto::Result>(&rm)) {
                    CHECK(res->status == proto::status::kOk && res->filesOk == 2);
                    pushDone = true;
                }
            }
        }
        CHECK(pushDone);
        CHECK(sendRes.get() == jlh::sendto::HostReply::Started);
        CHECK(sink->finishedCount == 2);
        CHECK(sink->delivered[L"push-src-1.txt"] == bytesOf(pushBody));
        CHECK(sink->delivered[L"empty-push.txt"].empty());

        // R2 Point 1 + Non-blocking #2: Named pipe security hardening & real
        // separate Medium-IL -> High-IL process boundary verification.
        // (1) Verify pipe DACL user ACE is strictly narrowed to kPipeClientAccess
        //     (0x00120183) with NO GA, GENERIC_WRITE, WRITE_DAC, WRITE_OWNER, or
        //     FILE_CREATE_PIPE_INSTANCE.
        {
            UserPaths up;
            CHECK(ctx.resolvePaths(up) == UserContextStatus::Ok);
            HANDLE hInspect = CreateFileW(testPipe.c_str(), jlh::sendto::kPipeClientAccess, 0, nullptr, OPEN_EXISTING,
                                          SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            CHECK(hInspect != INVALID_HANDLE_VALUE);
            if (hInspect != INVALID_HANDLE_VALUE) {
                PACL dacl = nullptr;
                PSECURITY_DESCRIPTOR sd = nullptr;
                CHECK(GetSecurityInfo(hInspect, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                      nullptr, &sd) == ERROR_SUCCESS &&
                      dacl != nullptr);
                bool foundUserAce = false;
                bool userAceNarrow = false;
                if (dacl) {
                    ACL_SIZE_INFORMATION aclInfo{};
                    if (GetAclInformation(dacl, &aclInfo, sizeof(aclInfo), AclSizeInformation)) {
                        for (DWORD i = 0; i < aclInfo.AceCount; ++i) {
                            LPVOID rawAce = nullptr;
                            if (!GetAce(dacl, i, &rawAce) || !rawAce) continue;
                            const auto* hdr = static_cast<const ACE_HEADER*>(rawAce);
                            if (hdr->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
                            const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(rawAce);
                            PSID aceSid = reinterpret_cast<PSID>(const_cast<DWORD*>(&ace->SidStart));
                            std::wstring sidStr;
                            if (jlh::sendto::detail::sidToString(aceSid, sidStr) && sidStr == up.userSid) {
                                foundUserAce = true;
                                const DWORD forbidden = FILE_CREATE_PIPE_INSTANCE | WRITE_DAC | WRITE_OWNER | DELETE |
                                                        GENERIC_WRITE | GENERIC_ALL;
                                userAceNarrow =
                                    (ace->Mask == jlh::sendto::kPipeClientAccess) && ((ace->Mask & forbidden) == 0);
                            }
                        }
                    }
                }
                if (sd) LocalFree(sd);
                CloseHandle(hInspect);
                CHECK(foundUserAce);
                CHECK(userAceNarrow);
            }
        }
        // (2) Client rejects server whose executable FILE_ID_INFO does not match expected binary.
        {
            jlh::sendto::ServerTrustPolicy badPolicy;
            badPolicy.expectedImagePath = pushSrc1;  // different FILE_ID_INFO!
            badPolicy.requireProtectedImage = false;
            CHECK(jlh::sendto::sendHostItems(testPipe, {pushSrc1}, 3000, badPolicy) ==
                  jlh::sendto::HostReply::NotTrusted);
        }
        // (3) Server refuses legacy JLS1 path-only requests (BadRequest) AND refuses
        //     JLH2 handles opened without FILE_READ_DATA (Failed).
        {
            auto sendRawPipe = [&](const std::vector<uint8_t>& payload) -> jlh::sendto::HostReply {
                HANDLE hp = INVALID_HANDLE_VALUE;
                for (int tries = 0; tries < 50; ++tries) {
                    hp = CreateFileW(testPipe.c_str(), jlh::sendto::kPipeClientAccess, 0, nullptr, OPEN_EXISTING,
                                     SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
                    if (hp != INVALID_HANDLE_VALUE) break;
                    if (GetLastError() != ERROR_PIPE_BUSY) return jlh::sendto::HostReply::NotRunning;
                    WaitNamedPipeW(testPipe.c_str(), 100);
                }
                if (hp == INVALID_HANDLE_VALUE) return jlh::sendto::HostReply::NotRunning;
                DWORD mode = PIPE_READMODE_MESSAGE;
                SetNamedPipeHandleState(hp, &mode, nullptr, nullptr);
                DWORD wrote = 0;
                const BOOL wok = WriteFile(hp, payload.data(), DWORD(payload.size()), &wrote, nullptr);
                uint8_t rbuf[16]{};
                DWORD got = 0;
                const BOOL rok = wok && ReadFile(hp, rbuf, sizeof(rbuf), &got, nullptr);
                CloseHandle(hp);
                jlh::sendto::HostReply r = jlh::sendto::HostReply::Failed;
                return (rok && jlh::sendto::decodeHostReply(rbuf, got, r)) ? r : jlh::sendto::HostReply::Failed;
            };
            const auto legacyJls1 = jl::sendto::encodeRequest({pushSrc1});
            CHECK(sendRawPipe(legacyJls1) == jlh::sendto::HostReply::BadRequest);

            // Handle opened with ONLY FILE_READ_ATTRIBUTES (no FILE_READ_DATA) MUST fail DuplicateHandle!
            HANDLE hAttrOnly = CreateFileW(fileio::longPath(pushSrc1).c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            CHECK(hAttrOnly != INVALID_HANDLE_VALUE);
            if (hAttrOnly != INVALID_HANDLE_VALUE) {
                const auto badJlh2 = jlh::sendto::encodeHandleRequest(
                    {{uint64_t(reinterpret_cast<uintptr_t>(hAttrOnly)), "push-src-1.txt"}});
                CHECK(sendRawPipe(badJlh2) == jlh::sendto::HostReply::Failed);
                CloseHandle(hAttrOnly);
            }
        }
        // (4) Protected-executable check + REAL separate Medium-IL child process
        //     talking to a High-IL server running from a protected-DACL directory
        //     under default production ServerTrustPolicy{} (requireProtectedImage=true)!
        {
            HANDLE procTok = nullptr;
            if (OpenProcessToken(GetCurrentProcess(),
                                 TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_PRIVILEGES |
                                     TOKEN_ADJUST_DEFAULT,
                                 &procTok) &&
                procTok) {
                const bool elevated = jlh::sendto::detail::isTokenElevatedOrHigh(procTok);
                if (elevated) {
                    const std::wstring selfExe = jlh::sendto::detail::processDosImagePath(nullptr);
                    CHECK(!selfExe.empty());

                    // Unprotected (user-writable) copy MUST fail isExecutablePathProtected.
                    const std::wstring writableDir = root + L"\\writable-bin";
                    const std::wstring writableExe = writableDir + L"\\JerisLinkHostFileTest.exe";
                    CreateDirectoryW(writableDir.c_str(), nullptr);
                    CHECK(writeTextFile(writableExe, "stub"));
                    bool writableProtected = true;
                    ctx.run([&] {
                        HANDLE hW = fileio::nt::openPathNoReparse(
                            writableExe, FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, false);
                        if (hW != INVALID_HANDLE_VALUE) {
                            writableProtected = jlh::sendto::detail::isExecutablePathProtected(writableExe, hW);
                            CloseHandle(hW);
                        }
                    });
                    CHECK(!writableProtected);

                    // Protected directory + protected copy of this test binary:
                    // ONLY SYSTEM & Administrators have write; AU/Users have GRGX.
                    const std::wstring protDir = root + L"\\protected-bin";
                    const std::wstring protExe = protDir + L"\\JerisLinkHostFileTest.exe";
                    PSECURITY_DESCRIPTOR protSd = nullptr;
                    CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(
                              L"D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)(A;OICI;GRGX;;;AU)(A;OICI;GRGX;;;BU)",
                              SDDL_REVISION_1, &protSd, nullptr) != FALSE);
                    SECURITY_ATTRIBUTES protSa{sizeof(protSa), protSd, FALSE};
                    CHECK(CreateDirectoryW(protDir.c_str(), &protSa) != FALSE);
                    bool copiedExe = false;
                    {
                        HANDLE hSrc = CreateFileW(selfExe.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                        HANDLE hDst = CreateFileW(protExe.c_str(), GENERIC_WRITE, 0, &protSa, CREATE_ALWAYS,
                                                  FILE_ATTRIBUTE_NORMAL, nullptr);
                        if (hSrc != INVALID_HANDLE_VALUE && hDst != INVALID_HANDLE_VALUE) {
                            std::vector<uint8_t> buf(65536);
                            DWORD got = 0;
                            copiedExe = true;
                            while (ReadFile(hSrc, buf.data(), DWORD(buf.size()), &got, nullptr) && got > 0) {
                                DWORD wrote = 0;
                                if (!WriteFile(hDst, buf.data(), got, &wrote, nullptr) || wrote != got) {
                                    copiedExe = false;
                                    break;
                                }
                            }
                        }
                        if (hSrc != INVALID_HANDLE_VALUE) CloseHandle(hSrc);
                        if (hDst != INVALID_HANDLE_VALUE) CloseHandle(hDst);
                    }
                    LocalFree(protSd);
                    CHECK(copiedExe);

                    bool protCheckOk = false;
                    ctx.run([&] {
                        HANDLE hP = fileio::nt::openPathNoReparse(
                            protExe, FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, false);
                        if (hP != INVALID_HANDLE_VALUE) {
                            protCheckOk = jlh::sendto::detail::isExecutablePathProtected(protExe, hP);
                            CloseHandle(hP);
                        }
                    });
                    CHECK(protCheckOk);

                    // Create Admin-only file AND normal user-readable file.
                    const std::wstring adminFile = root + L"\\admin-only-secret.txt";
                    const std::wstring okFile = root + L"\\medium-ok.txt";
                    const std::wstring outFile = root + L"\\medium-received.txt";
                    PSECURITY_DESCRIPTOR adminSd = nullptr;
                    CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(
                              L"D:P(A;;FA;;;BA)(A;;FA;;;SY)", SDDL_REVISION_1, &adminSd, nullptr) != FALSE);
                    SECURITY_ATTRIBUTES adminSa{sizeof(adminSa), adminSd, FALSE};
                    HANDLE hAdm = CreateFileW(fileio::longPath(adminFile).c_str(), GENERIC_WRITE, 0, &adminSa,
                                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    LocalFree(adminSd);
                    CHECK(hAdm != INVALID_HANDLE_VALUE);
                    if (hAdm != INVALID_HANDLE_VALUE) {
                        const char secretText[] = "admin-secret";
                        DWORD wrote = 0;
                        WriteFile(hAdm, secretText, DWORD(sizeof(secretText) - 1), &wrote, nullptr);
                        CloseHandle(hAdm);
                    }
                    CHECK(readTextFile(adminFile) == "admin-secret");
                    CHECK(writeTextFile(okFile, "medium-il-allowed-body"));

                    // Spawn High-IL server from the protected binary.
                    const std::wstring boundaryTag = fileio::nt::randomTransferFolderName();
                    const std::wstring boundaryPipe = L"\\\\.\\pipe\\JerisLinkHost.SendTo.Boundary." + boundaryTag;
                    const std::wstring readyEvName = L"Local\\JerisLinkTestPipeReady." + boundaryTag;
                    HANDLE hReady = CreateEventW(nullptr, TRUE, FALSE, readyEvName.c_str());
                    CHECK(hReady != nullptr);

                    std::wstring srvCmd = L"\"" + protExe + L"\" --pipe-server-test \"" + boundaryPipe + L"\" \"" +
                                          readyEvName + L"\" \"" + outFile + L"\"";
                    STARTUPINFOW srvSi{};
                    srvSi.cb = sizeof(srvSi);
                    PROCESS_INFORMATION srvPi{};
                    CHECK(CreateProcessW(protExe.c_str(), srvCmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                         nullptr, nullptr, &srvSi, &srvPi) != FALSE);
                    CHECK(WaitForSingleObject(hReady, 10000) == WAIT_OBJECT_0);

                    // Build a real Medium-IL restricted primary token (Administrators disabled).
                    LUID quotaLuid{};
                    if (LookupPrivilegeValueW(nullptr, SE_INCREASE_QUOTA_NAME, &quotaLuid)) {
                        TOKEN_PRIVILEGES tp{};
                        tp.PrivilegeCount = 1;
                        tp.Privileges[0].Luid = quotaLuid;
                        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
                        AdjustTokenPrivileges(procTok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
                    }
                    BYTE adminSidBuf[SECURITY_MAX_SID_SIZE]{};
                    DWORD adminSidSz = sizeof(adminSidBuf);
                    CHECK(CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, adminSidBuf, &adminSidSz));
                    SID_AND_ATTRIBUTES disableSid{};
                    disableSid.Sid = adminSidBuf;
                    HANDLE restricted = nullptr;
                    // LUA_TOKEN (without DISABLE_MAX_PRIVILEGE) creates a genuine UAC
                    // Medium-IL filtered token: strips admin privileges & marks
                    // Administrators DENY_ONLY while preserving SeChangeNotifyPrivilege
                    // so Windows DLL/loader initialization succeeds cleanly.
                    CHECK(CreateRestrictedToken(procTok, LUA_TOKEN, 1, &disableSid, 0, nullptr, 0, nullptr,
                                                &restricted) &&
                          restricted);
                    if (restricted) {
                        SID_IDENTIFIER_AUTHORITY mlAuth = SECURITY_MANDATORY_LABEL_AUTHORITY;
                        PSID medSid = nullptr;
                        CHECK(AllocateAndInitializeSid(&mlAuth, 1, SECURITY_MANDATORY_MEDIUM_RID, 0, 0, 0, 0, 0, 0, 0,
                                                       &medSid) &&
                              medSid);
                        if (medSid) {
                            const DWORD tmlBytes = DWORD(sizeof(TOKEN_MANDATORY_LABEL) + GetLengthSid(medSid));
                            std::vector<uint8_t> tmlBuf(tmlBytes, 0);
                            auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(tmlBuf.data());
                            tml->Label.Attributes = SE_GROUP_INTEGRITY;
                            tml->Label.Sid = medSid;
                            const BOOL setIl = SetTokenInformation(restricted, TokenIntegrityLevel, tml, tmlBytes);
                            if (!setIl) {
                                std::printf("  SetTokenInformation(TokenIntegrityLevel) failed err=%lu\n",
                                            (unsigned long)GetLastError());
                            }
                            CHECK(setIl != FALSE);
                            FreeSid(medSid);
                        }
                        // Temporarily allow this user's own SID onto the current
                        // WindowStation & Desktop (opened with READ_CONTROL|WRITE_DAC)
                        // so user32.dll initializes cleanly inside the non-admin
                        // Medium-IL child on headless CI desktops (restoring original
                        // DACLs immediately on scope exit).
                        auto userObjName = [](HANDLE h) -> std::wstring {
                            wchar_t buf[256]{};
                            DWORD needed = 0;
                            if (h && GetUserObjectInformationW(h, UOI_NAME, buf, sizeof(buf), &needed)) {
                                return std::wstring(buf);
                            }
                            return {};
                        };
                        const std::wstring winstaName = userObjName(GetProcessWindowStation());
                        const std::wstring deskName = userObjName(GetThreadDesktop(GetCurrentThreadId()));
                        std::wstring desktopSpec = (!winstaName.empty() && !deskName.empty())
                                                       ? (winstaName + L"\\" + deskName)
                                                       : std::wstring(L"winsta0\\default");

                        struct ScopedWinObjAce {
                            HANDLE obj = nullptr;
                            bool closeAsWinsta = false;
                            bool closeAsDesk = false;
                            PSECURITY_DESCRIPTOR origSd = nullptr;
                            PACL origDacl = nullptr;
                            bool modified = false;
                            DWORD lastErr = 0;
                            void grantHandle(HANDLE h, PSID sid, DWORD access, bool isWinsta, bool isDesk) {
                                if (!h || !sid) {
                                    lastErr = GetLastError();
                                    return;
                                }
                                obj = h;
                                closeAsWinsta = isWinsta;
                                closeAsDesk = isDesk;
                                lastErr = GetSecurityInfo(h, SE_WINDOW_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                                                          nullptr, &origDacl, nullptr, &origSd);
                                if (lastErr != ERROR_SUCCESS) return;
                                EXPLICIT_ACCESS_W ea{};
                                ea.grfAccessPermissions = access;
                                ea.grfAccessMode = GRANT_ACCESS;
                                ea.grfInheritance = NO_INHERITANCE;
                                ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
                                ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
                                ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
                                PACL newDacl = nullptr;
                                lastErr = SetEntriesInAclW(1, &ea, origDacl, &newDacl);
                                if (lastErr == ERROR_SUCCESS && newDacl) {
                                    lastErr = SetSecurityInfo(h, SE_WINDOW_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                                                              nullptr, newDacl, nullptr);
                                    if (lastErr == ERROR_SUCCESS) modified = true;
                                    LocalFree(newDacl);
                                }
                            }
                            ~ScopedWinObjAce() {
                                if (modified && obj) {
                                    SetSecurityInfo(obj, SE_WINDOW_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                                    origDacl, nullptr);
                                }
                                if (origSd) LocalFree(origSd);
                                if (obj) {
                                    if (closeAsWinsta) CloseWindowStation(reinterpret_cast<HWINSTA>(obj));
                                    else if (closeAsDesk) CloseDesktop(reinterpret_cast<HDESK>(obj));
                                }
                            }
                        };
                        auto myUserBuf = jlh::sendto::detail::tokenUserBytes(nullptr);
                        PSID myUserSid = jlh::sendto::detail::sidFromBuf(myUserBuf);
                        ScopedWinObjAce winstaAce, deskAce;
                        if (!winstaName.empty()) {
                            HWINSTA hw = OpenWindowStationW(winstaName.c_str(), FALSE, READ_CONTROL | WRITE_DAC);
                            winstaAce.grantHandle(hw, myUserSid, GENERIC_ALL, true, false);
                        }
                        if (!deskName.empty()) {
                            HDESK hd = OpenDesktopW(deskName.c_str(), 0, FALSE, READ_CONTROL | WRITE_DAC);
                            deskAce.grantHandle(hd, myUserSid, GENERIC_ALL, false, true);
                        }

                        std::wstring cliCmd = L"\"" + protExe + L"\" --pipe-client-test \"" + boundaryPipe + L"\" \"" +
                                              adminFile + L"\" \"" + okFile + L"\"";
                        STARTUPINFOW cliSi{};
                        cliSi.cb = sizeof(cliSi);
                        cliSi.lpDesktop = desktopSpec.data();
                        PROCESS_INFORMATION cliPi{};
                        const BOOL cliStarted =
                            CreateProcessAsUserW(restricted, protExe.c_str(), cliCmd.data(), nullptr, nullptr, FALSE,
                                                 DETACHED_PROCESS, nullptr, nullptr, &cliSi, &cliPi);
                        if (!cliStarted) {
                            std::printf("  CreateProcessAsUserW failed err=%lu\n", (unsigned long)GetLastError());
                        }
                        CHECK(cliStarted != FALSE);
                        DWORD cliExit = 999;
                        if (cliStarted) {
                            CHECK(WaitForSingleObject(cliPi.hProcess, 15000) == WAIT_OBJECT_0);
                            GetExitCodeProcess(cliPi.hProcess, &cliExit);
                            if (cliExit != 0) {
                                std::printf("  medium-il client exited with code=%lu (0x%08lx) desk=%s wMod=%d(err=%lu) dMod=%d(err=%lu)\n",
                                            (unsigned long)cliExit, (unsigned long)cliExit,
                                            fileio::wideToUtf8(desktopSpec).c_str(), int(winstaAce.modified),
                                            (unsigned long)winstaAce.lastErr, int(deskAce.modified),
                                            (unsigned long)deskAce.lastErr);
                            }
                            CHECK(cliExit == 0);
                            CloseHandle(cliPi.hThread);
                            CloseHandle(cliPi.hProcess);
                        }
                        CloseHandle(restricted);
                        if (cliExit != 0 && srvPi.hProcess) TerminateProcess(srvPi.hProcess, 9);
                    }
                    if (srvPi.hProcess) {
                        CHECK(WaitForSingleObject(srvPi.hProcess, 15000) == WAIT_OBJECT_0);
                        DWORD srvExit = 999;
                        GetExitCodeProcess(srvPi.hProcess, &srvExit);
                        CHECK(srvExit == 0);
                        CloseHandle(srvPi.hThread);
                        CloseHandle(srvPi.hProcess);
                    }
                    if (hReady) CloseHandle(hReady);
                    CHECK(readTextFile(outFile) == "medium-il-allowed-body");
                }
                CloseHandle(procTok);
            }
        }

        pipeServer.stop();
        closesocket(fs);
    }

    // (d2) Point 6: HELLO timeout and partial-frame timeout close cleanly and clean up staging!
    {
        testHelloTimeoutMs.store(300);
        testFrameTimeoutMs.store(300);

        // (1) Clipboard channel stalls after AUTH with no CLIPBOARD_HELLO -> hello_timeout.
        {
            SOCKET s = connectLoopback(port);
            auth::SessionId dummy{};
            CHECK(clientAuth(s, secret->key, auth::Channel::Clipboard, sid, dummy));
            Mrc1Header hdr;
            std::vector<uint8_t> pl;
            CHECK(!recvMrc1(s, hdr, pl));
            closesocket(s);
            for (int i = 0; i < 40; ++i) {
                std::lock_guard<std::mutex> rl(reasonMu);
                if (lastClipReason == "hello_timeout") break;
                Sleep(25);
            }
            std::lock_guard<std::mutex> rl(reasonMu);
            CHECK(lastClipReason == "hello_timeout");
        }

        // (2) File channel sends only 3 bytes of FILE_HELLO header and stalls -> hello_timeout.
        {
            SOCKET s = connectLoopback(port);
            auth::SessionId dummy{};
            CHECK(clientAuth(s, secret->key, auth::Channel::File, sid, dummy));
            const uint8_t partial[3] = {'M', 'R', 'C'};
            CHECK(sendAllBlock(s, partial, sizeof(partial)));
            Mrc1Header hdr;
            std::vector<uint8_t> pl;
            CHECK(!recvMrc1(s, hdr, pl));
            closesocket(s);
            for (int i = 0; i < 40; ++i) {
                std::lock_guard<std::mutex> rl(reasonMu);
                if (lastFileReason == "hello_timeout") break;
                Sleep(25);
            }
            std::lock_guard<std::mutex> rl(reasonMu);
            CHECK(lastFileReason == "hello_timeout");
        }

        // (3) File session sends OFFER + ENTRY (creating staging), then stalls mid-DATA frame -> frame_timeout + cleanup!
        {
            SOCKET s = connectLoopback(port);
            auth::SessionId dummy{};
            CHECK(clientAuth(s, secret->key, auth::Channel::File, sid, dummy));
            const auto hello = proto::encode(proto::Hello{proto::kVersion, proto::caps::kUpload});
            CHECK(hello && sendMrc1(s, proto::type::kHello, *hello));
            Mrc1Header hdr;
            std::vector<uint8_t> pl;
            CHECK(recvMrc1(s, hdr, pl) && hdr.type == proto::type::kHelloAck);

            const auto off = proto::encode(proto::Offer{900, proto::purpose::kSend, 1, 100});
            const auto ent = proto::encode(proto::Entry{900, 0, proto::kind::kFile, 100, 0, bytesOf("stalled.bin")});
            CHECK(off && sendMrc1(s, proto::type::kOffer, *off));
            CHECK(ent && sendMrc1(s, proto::type::kEntry, *ent));
            CHECK(recvMrc1(s, hdr, pl) && hdr.type == proto::type::kReply);

            // Send MRC1 header claiming 100 payload bytes, then only 4 payload bytes and stall.
            const uint8_t halfFrame[12] = {'M', 'R', 'C', '1', 1, proto::type::kData, 0, 100, 1, 2, 3, 4};
            CHECK(sendAllBlock(s, halfFrame, sizeof(halfFrame)));
            CHECK(!recvMrc1(s, hdr, pl));  // host timed out and closed!
            closesocket(s);
            for (int i = 0; i < 40; ++i) {
                std::lock_guard<std::mutex> rl(reasonMu);
                if (lastFileReason == "frame_timeout") break;
                Sleep(25);
            }
            {
                std::lock_guard<std::mutex> rl(reasonMu);
                CHECK(lastFileReason == "frame_timeout");
            }
            // Verify .jlstaging has zero leftover transfer directories after normal cleanup!
            std::vector<std::wstring> leftover;
            ctx.run([&] {
                HANDLE hStg = fileio::nt::openManagedRootDir(rxCfg.sendDownloadsDirOverride + L"\\.jlstaging", false);
                if (hStg != INVALID_HANDLE_VALUE) {
                    fileio::nt::enumDirNames(hStg, leftover);
                    CloseHandle(hStg);
                }
            });
            CHECK(leftover.empty());
        }

        // (4) Clipboard session stalls mid-frame -> frame_timeout.
        {
            SOCKET s = connectLoopback(port);
            auth::SessionId dummy{};
            CHECK(clientAuth(s, secret->key, auth::Channel::Clipboard, sid, dummy));
            CHECK(sendMrc1(s, kMsgClipboardHello, {}));
            const uint8_t halfHdr[4] = {'M', 'R', 'C', '1'};
            CHECK(sendAllBlock(s, halfHdr, sizeof(halfHdr)));
            Mrc1Header hdr;
            std::vector<uint8_t> pl;
            CHECK(!recvMrc1(s, hdr, pl));
            closesocket(s);
            for (int i = 0; i < 40; ++i) {
                std::lock_guard<std::mutex> rl(reasonMu);
                if (lastClipReason == "frame_timeout") break;
                Sleep(25);
            }
            std::lock_guard<std::mutex> rl(reasonMu);
            CHECK(lastClipReason == "frame_timeout");
        }

        testHelloTimeoutMs.store(2000);
        testFrameTimeoutMs.store(2000);
    }

    // (d3) R2 Point 3: Hung clipboard I/O MUST NOT block SessionBroker takeover
    //      or policy revocation, and the revoked session MUST NOT clobber the
    //      new session's clipboard when its blocked call later unblocks!
    {
        SOCKET cb = connectLoopback(port);
        auth::SessionId dummy{};
        CHECK(clientAuth(cb, secret->key, auth::Channel::Clipboard, sid, dummy));
        CHECK(sendMrc1(cb, kMsgClipboardHello, {}));

        std::promise<void> inClipWrite;
        std::promise<void> allowClipUnblock;
        auto allowClipFuture = allowClipUnblock.get_future();
        std::atomic<bool> hookedOnce{false};
        clip.onWriteForTest = [&] {
            if (!hookedOnce.exchange(true)) {
                inClipWrite.set_value();
                // Simulate hung Win32 clipboard call: wait until takeover +
                // new session's clipboard write finish! Would deadlock if
                // SessionBroker::onVoid() blocked on clipboard I/O.
                CHECK(allowClipFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
            }
        };

        CHECK(sendMrc1(cb, kMsgClipboardText, bytesOf("stale-hung-must-not-write")));
        CHECK(sendMrc1(cb, kMsgClipboardText, bytesOf("second-must-not-write")));

        SOCKET newCtl = connectLoopback(port);
        CHECK(newCtl != INVALID_SOCKET);
        auth::SessionId newSid{};
        inClipWrite.get_future().wait();
        // Takeover completes IMMEDIATELY while old clipboard write is hung!
        CHECK(clientAuth(newCtl, secret->key, auth::Channel::Control, std::nullopt, newSid));
        clip.onWriteForTest = nullptr;
        // New session writes to the clipboard before old session even unblocks.
        CHECK(clip.writeTextUtf8("from-new-session").has_value());
        const int writesAfterNew = clip.writes.load();
        // Unblock the old hung clipboard session: it MUST see !isLive() and drop both frames!
        allowClipUnblock.set_value();
        Sleep(120);
        CHECK(clip.writes.load() == writesAfterNew);
        CHECK(clip.readTextUtf8() == "from-new-session");

        closesocket(cb);
        closesocket(newCtl);
    }

    // (e) R2 Point 2: Send to shortcut install via verified open directory
    //     handle (IPersistStream + handle-relative temp+rename):
    //     (1) Normal install + overwrite + IShellLinkW verification + uninstall.
    //     (2) Mid-install directory swap -> junction to victim: shortcut lands
    //         ONLY in the originally verified directory handle, NEVER victim!
    {
        const std::wstring sendToDir = root + L"\\fake-sendto";
        const std::wstring fakeExe = root + L"\\JerisLinkHost.exe";
        CHECK(writeTextFile(fakeExe, "stub"));
        CHECK(jlh::sendto::installSendToShortcut(ctx, fakeExe, sendToDir));
        const std::wstring lnk = sendToDir + L"\\JerisLink.lnk";
        CHECK(pathExists(lnk));
        // Reinstalling over an existing plain shortcut also succeeds cleanly.
        CHECK(jlh::sendto::installSendToShortcut(ctx, fakeExe, sendToDir));
        CHECK(pathExists(lnk));

        // Verify shortcut target and arguments through IShellLinkW.
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        IShellLinkW* sl = nullptr;
        CHECK(SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                         reinterpret_cast<void**>(&sl))) &&
              sl);
        if (sl) {
            IPersistFile* pf = nullptr;
            CHECK(SUCCEEDED(sl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&pf))) && pf);
            if (pf) {
                CHECK(SUCCEEDED(pf->Load(lnk.c_str(), STGM_READ)));
                wchar_t target[MAX_PATH]{};
                wchar_t args[256]{};
                CHECK(SUCCEEDED(sl->GetPath(target, MAX_PATH, nullptr, 0)));
                CHECK(SUCCEEDED(sl->GetArguments(args, 256)));
                CHECK(std::wstring(args) == jl::sendto::kFlag);
                CHECK(std::wstring(target).find(L"JerisLinkHost.exe") != std::wstring::npos);
                pf->Release();
            }
            sl->Release();
        }
        if (SUCCEEDED(hr)) CoUninitialize();

        CHECK(jlh::sendto::uninstallSendToShortcut(ctx, sendToDir));
        CHECK(!pathExists(lnk));

        // Mid-install path swap test: rename sendToDir to sendToMoved and put a
        // junction at sendToDir -> victim right before publish.
        const std::wstring swapSendTo = root + L"\\swap-sendto";
        const std::wstring swapMoved = root + L"\\swap-sendto-moved";
        const std::wstring swapVictim = root + L"\\swap-sendto-victim";
        CreateDirectoryW(swapSendTo.c_str(), nullptr);
        CreateDirectoryW(swapVictim.c_str(), nullptr);
        CHECK(jlh::sendto::installSendToShortcut(ctx, fakeExe, swapSendTo, [&] {
            CHECK(MoveFileW(swapSendTo.c_str(), swapMoved.c_str()) != FALSE);
            CHECK(createJunction(swapSendTo, swapVictim));
        }));
        CHECK(!pathExists(swapVictim + L"\\JerisLink.lnk"));
        CHECK(pathExists(swapMoved + L"\\JerisLink.lnk"));
    }

    closesocket(ctl);
    running = false;
    closesocket(ls);
    acceptThread.join();
    {
        std::lock_guard<std::mutex> lock(threadsMu);
        for (auto& t : workers) t.join();
    }
    ctx.run([&] { fileio::nt::removeTreeNoFollow(root); });
}

// Child helper: runs a real High-IL HostSendToServer from a protected binary
// directory for the Medium-IL -> High-IL cross-process boundary test.
int runPipeServerChild(const std::wstring& pipeName, const std::wstring& readyEvName, const std::wstring& outFile) {
    win::DevUserContext devCtx;
    UserPaths paths;
    if (devCtx.resolvePaths(paths) != UserContextStatus::Ok) return 2;
    HANDLE doneEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!doneEv) return 3;

    jlh::sendto::HostSendToServer srv;
    const bool ok = srv.startWithHandles(
        pipeName, paths.userSid, paths.sessionId,
        [&](DWORD clientPid, const std::vector<jlh::sendto::ClientHandleItem>& items) -> jlh::sendto::HostReply {
            std::shared_ptr<filexfer::PushJob> job;
            const auto prep = jlh::sendto::preparePushJobFromClientHandles(devCtx, clientPid, paths.userSid,
                                                                           paths.sessionId, items, job);
            if (prep != jlh::sendto::HostReply::Started || !job || job->files().empty()) return prep;
            std::string body(size_t(job->files()[0].size), '\0');
            DWORD got = 0;
            if (!body.empty() &&
                (!ReadFile(job->files()[0].handle, body.data(), DWORD(body.size()), &got, nullptr) ||
                 got != body.size())) {
                return jlh::sendto::HostReply::Failed;
            }
            if (!writeTextFile(outFile, body)) return jlh::sendto::HostReply::Failed;
            SetEvent(doneEv);
            return jlh::sendto::HostReply::Started;
        });
    if (!ok) {
        CloseHandle(doneEv);
        return 4;
    }
    HANDLE hReady = OpenEventW(EVENT_MODIFY_STATE, FALSE, readyEvName.c_str());
    if (hReady) {
        SetEvent(hReady);
        CloseHandle(hReady);
    }
    const DWORD wait = WaitForSingleObject(doneEv, 15000);
    Sleep(250);  // allow client to read JHR1 reply cleanly before closing pipe
    srv.stop();
    CloseHandle(doneEv);
    return wait == WAIT_OBJECT_0 ? 0 : 5;
}

// Child helper: runs under a real Medium-IL restricted token (Administrators
// disabled) and exercises default production ServerTrustPolicy{} against the
// High-IL server across a real process boundary.
int runPipeClientChild(const std::wstring& pipeName, const std::wstring& adminFile, const std::wstring& okFile) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) || !tok) return 10;
    const bool elevated = jlh::sendto::detail::isTokenElevatedOrHigh(tok);
    CloseHandle(tok);
    if (elevated) return 11;  // MUST be genuinely non-elevated Medium IL!

    // (1) Narrowed pipe DACL refuses WRITE_DAC, WRITE_OWNER, and creating
    //     another pipe instance (FILE_CREATE_PIPE_INSTANCE / CreateNamedPipeW).
    HANDLE hWdac = CreateFileW(pipeName.c_str(), WRITE_DAC, 0, nullptr, OPEN_EXISTING,
                               SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (hWdac != INVALID_HANDLE_VALUE) {
        CloseHandle(hWdac);
        return 12;
    }
    HANDLE hWown = CreateFileW(pipeName.c_str(), WRITE_OWNER, 0, nullptr, OPEN_EXISTING,
                               SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (hWown != INVALID_HANDLE_VALUE) {
        CloseHandle(hWown);
        return 18;
    }
    HANDLE hInst = CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX,
                                    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES,
                                    64, 64, 0, nullptr);
    if (hInst != INVALID_HANDLE_VALUE) {
        CloseHandle(hInst);
        return 13;
    }

    // (2) Admin-only file cannot be opened by non-elevated client -> Failed!
    const auto adminReply = jlh::sendto::sendHostItems(pipeName, {adminFile}, 5000);
    if (adminReply != jlh::sendto::HostReply::Failed) return 14;

    // (3) Raw legacy JLS1 path-only request for adminFile is refused (BadRequest)!
    {
        HANDLE hp = INVALID_HANDLE_VALUE;
        for (int tries = 0; tries < 50; ++tries) {
            hp = CreateFileW(pipeName.c_str(), jlh::sendto::kPipeClientAccess, 0, nullptr, OPEN_EXISTING,
                             SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (hp != INVALID_HANDLE_VALUE) break;
            if (GetLastError() != ERROR_PIPE_BUSY) return 15;
            WaitNamedPipeW(pipeName.c_str(), 100);
        }
        if (hp == INVALID_HANDLE_VALUE) return 15;
        if (!jlh::sendto::detail::hostServerIsTrusted(hp)) {
            CloseHandle(hp);
            return 16;
        }
        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(hp, &mode, nullptr, nullptr);
        const auto legacy = jl::sendto::encodeRequest({adminFile});
        DWORD wrote = 0, got = 0;
        uint8_t rbuf[16]{};
        const BOOL ok = WriteFile(hp, legacy.data(), DWORD(legacy.size()), &wrote, nullptr) &&
                        ReadFile(hp, rbuf, sizeof(rbuf), &got, nullptr);
        CloseHandle(hp);
        jlh::sendto::HostReply r = jlh::sendto::HostReply::Failed;
        if (!ok || !jlh::sendto::decodeHostReply(rbuf, got, r) || r != jlh::sendto::HostReply::BadRequest) return 17;
    }

    // (4) User-readable file succeeds under default production ServerTrustPolicy{}
    //     (verifying WTS exact pUserSid + FILE_ID_INFO + protected exe + JLH2)!
    const auto okReply = jlh::sendto::sendHostItems(pipeName, {okFile}, 5000);
    if (okReply != jlh::sendto::HostReply::Started) return 20 + int(okReply);
    return 0;
}

}  // namespace

int main() {
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv) {
        if (wargc == 5 && std::wstring(wargv[1]) == L"--pipe-server-test") {
            const int rc = runPipeServerChild(wargv[2], wargv[3], wargv[4]);
            LocalFree(wargv);
            return rc;
        }
        if (wargc == 5 && std::wstring(wargv[1]) == L"--pipe-client-test") {
            const int rc = runPipeClientChild(wargv[2], wargv[3], wargv[4]);
            LocalFree(wargv);
            return rc;
        }
        LocalFree(wargv);
    }

    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    testUserContextContract();
    testPathSafetyAndLimits();
    testUploadLifecycleAndTakeover();
    testLoopbackAllChannels();

    WSACleanup();
    std::printf("host_file_test: %d passed, %d failed\n", gPass, gFail);
    std::fflush(stdout);
    return gFail == 0 ? 0 : 1;
}
