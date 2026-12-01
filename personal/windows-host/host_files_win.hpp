#pragma once

// H5: the Win32 half of clipboard files and Send to (host_files.hpp is the
// portable half). Every file action runs through a UserContext
// (host_user_context.hpp) and the no-follow primitives of host_fs_win.hpp:
//
//   - A paste from the viewer lands in %LOCALAPPDATA%\JerisLinkHost\incoming
//     \t<id>-<tick>\files and the clipboard gets those paths (CF_HDROP,
//     "Preferred DropEffect" copy), so Explorer pastes them. The last paste
//     stays until the next one.
//   - Staging is removed only through the handle the host made it with
//     (cancel, failure, the paste before the kept one), and at start only
//     what the ledger (.jlledger, next to the staging) says this host made,
//     still the same folder (volume and file id), older than a day.
//   - A send from the viewer (drop, Send to on the viewer PC) stages in
//     Downloads\JerisLink\.jlstaging (hidden, same volume) and moves into
//     Downloads\JerisLink, "name (2).ext" on a clash, then Explorer opens it.
//   - An Explorer copy is announced from CF_HDROP: a manifest walked without
//     following any reparse point, each item read later only if it is still
//     the same file (volume, file id, size).
//   - Send to on this PC: "JerisLinkHost.exe --send-to <items>" asks the
//     running host over a named pipe, and the host pushes the files. The
//     host takes a request only from its own user in its own session
//     (clientIsUser); the client talks only to a pipe owned by
//     Administrators whose server, in this session, runs this exe
//     (serverIsHost).
//
// Names a peer sends are checked with jl::file::path::validate (shared with
// the viewer). Logs carry no names.

#include "../windows-client/send_to.hpp"
#include "host_files.hpp"
#include "host_fs_win.hpp"
#include "host_user_context.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace jlh::fileswin {

// SHA-256 through BCrypt.
files::DigestFactory sha256();

// ---- clipboard (the session's desktop)

namespace clip {
// Every call here runs on one thread of the host that owns a message-only
// window, and opens the clipboard with that window: after EmptyClipboard
// the clipboard's owner is the host's window, never NULL.
// The window (nullptr when it could not be made: every call then fails).
HWND ownerWindow();
// CF_UNICODETEXT as UTF-8; nullopt when there is none or it is not valid
// UTF-16. No line-end conversion (as the viewer).
std::optional<std::string> readText();
bool writeText(const std::string& utf8);
DWORD sequence();
bool hasFiles();
// CF_HDROP paths ({} when none).
std::vector<std::wstring> readFiles();
// CF_HDROP plus "Preferred DropEffect" = copy.
bool writeFiles(const std::vector<std::wstring>& paths);
}  // namespace clip

// What outlives one file session: where sends went (REVEAL), the paste kept
// for Explorer, and this host's own clipboard file write (not announced
// back to the viewer).
class Memory {
public:
    void rememberSend(uint32_t transfer, const std::wstring& folder);
    // The folder of `transfer`'s send (known = true), else the last one.
    std::optional<std::wstring> sendFolder(uint32_t transfer, bool& known);
    // The kept paste becomes `top`, its staging folder as the host made and
    // holds it open; returns the one before, to remove through its handle.
    fsw::Handle keepPaste(fsw::Handle top);
    // `id` is the kept paste's staging folder (a sweep leaves it alone).
    bool isKept(const fsw::FileId& id);
    void noteOwnWrite(DWORD sequence) { ownWrite_ = sequence; }
    bool ownWrite(DWORD sequence) const { return sequence != 0 && ownWrite_.load() == sequence; }
    // True once per key ("incoming", "send"): sweep old staging then.
    bool firstSweep(const char* key);

private:
    std::mutex m_;
    std::map<uint32_t, std::wstring> sends_;
    std::vector<uint32_t> order_;
    std::optional<std::wstring> last_;
    fsw::Handle kept_;
    fsw::FileId keptId_;
    std::atomic<DWORD> ownWrite_{0};
    std::vector<std::string> swept_;
};

struct DiskConfig {
    // Where pastes stage: "" means %LOCALAPPDATA%\JerisLinkHost\incoming.
    // Otherwise an existing folder the staging goes straight into.
    std::wstring incoming;
    // The folder a send lands in: "" means Downloads\JerisLink.
    std::wstring sendFolder;
    // Puts the paste on the clipboard (default clip::writeFiles); returns
    // the clipboard sequence after the write, 0 when it failed.
    std::function<DWORD(const std::vector<std::wstring>&)> setClipboardFiles;
    // Opens a folder for the user (default Explorer, on its own thread).
    std::function<void(const std::wstring&)> openFolder;
    // Unix seconds for the ledger and its sweep (default the system clock;
    // tests move it on).
    std::function<int64_t()> now;
};

// The disk side of uploads, one per file session.
class Disk final : public files::UploadDisk {
public:
    Disk(UserContext& ctx, Memory& mem, DiskConfig cfg, std::function<bool()> live, files::LogFn log);
    std::optional<std::string> checkPath(const std::vector<uint8_t>& raw) override;
    std::string fold(const std::string& path) override;
    std::optional<uint64_t> freeBytes(uint8_t purpose) override;
    std::unique_ptr<files::Staging> begin(uint32_t transfer, uint8_t purpose,
                                          const std::vector<files::UploadEntry>& entries, uint8_t& status) override;
    void reveal(uint32_t transfer) override;

    // For the staging: the folder staging for `purpose` goes in (made as
    // needed, refused when the user may not write there), and where a send
    // lands.
    fsw::Handle base(uint8_t purpose, fsw::Handle* sendFolder);
    UserContext& ctx() { return ctx_; }
    Memory& memory() { return mem_; }
    const DiskConfig& config() const { return cfg_; }
    void log(const std::string& s) {
        if (log_) log_(s);
    }

    // The ledger in `base` gets the staging folder `name` (file id `id`)
    // this host just made there.
    bool record(HANDLE base, const std::wstring& name, const fsw::FileId& id);
    int64_t now() const;

private:
    // Once per run and purpose: removes what the ledger in `base` lists that
    // is still the folder recorded (same volume and file id, opened without
    // following a link), older than a day and not the kept paste; drops
    // lines for names that are gone or now another folder (those are left
    // alone).
    void sweep(HANDLE base, const char* key);
    UserContext& ctx_;
    Memory& mem_;
    DiskConfig cfg_;
    std::function<bool()> live_;
    files::LogFn log_;
};

// ---- Explorer copy (announce)

// The manifest of copied paths: depth first, parents first, children sorted,
// reparse points (links, junctions, cloud placeholders) skipped and counted,
// anything the user may not read refused ("unreadable"). Refusal reasons as
// the Mac: bad_path, too_many, too_big, unreadable, missing, only_links,
// empty.
files::Manifest buildManifest(UserContext& ctx, const std::vector<std::wstring>& paths);
// Opens an announced file as itself, only if it is still the same file and
// the user may read it.
files::Opener announceOpener(UserContext& ctx);

// ---- Send to

struct PushBuild {
    std::optional<jl::sendto::Reply> refused;
    std::vector<files::PushFile> files;
};
// A Send to request as push files: full paths of plain files the user may
// read, opened as themselves (a folder, link or anything else: BadRequest).
PushBuild buildPush(UserContext& ctx, const std::vector<std::wstring>& items);
jl::sendto::Reply pipeReply(files::PushReply r);
// \\.\pipe\JerisLinkHost.SendTo.<user sid>.<session>
std::wstring hostPipeName();
// The host's pipe server, for each client once its request is read: the
// client's session (as Windows reports it for the pipe, and its token's)
// is the host's, and its token's user is the host's user. The pipe is
// made owned by Administrators (ServerOptions::owner "BA").
bool clientIsUser(HANDLE pipe);
// The "--send-to" client, before it sends anything: the server is in this
// session, the pipe is owned by Administrators or SYSTEM (an unelevated
// program cannot make that, so not a squatter that took the name first),
// and the server process runs this very exe.
// `why` (when given) gets the check that failed and its Win32 error.
bool serverIsHost(HANDLE pipe, std::string* why = nullptr);
// One request to the host at `name` (serverIsHost first: NotTrusted).
jl::sendto::Reply askHost(const std::wstring& name, const std::vector<std::wstring>& items, DWORD timeoutMs,
                          std::string* why = nullptr);
// "JerisLinkHost.exe --send-to <items>": asks the running host, shows a
// dialog when nothing was sent, returns the exit code (send_to.hpp).
int runSendTo(const jl::sendto::Args& args);
// "--install-send-to": the user's Send to menu gets "JerisLink" (this exe).
int installSendTo();

}  // namespace jlh::fileswin
