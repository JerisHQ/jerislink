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
//     what the ledger (.jlledger-<hex>, next to the staging) says this host
//     made: a line signed with the host's key (HMAC-SHA256, the key where
//     the user's programs cannot read it), still the same folder (volume
//     and file id), older than a day. The ledger is used only while it is
//     the very file this host made for that folder: its first line, signed,
//     holds the folder's and its own volume and file id. Any other file
//     under its name (a copy, a replacement, another folder's ledger), a
//     link or a second hard link is never written or truncated. Without
//     the machine key (a key for this run only) the ledger is not touched.
//   - A send from the viewer (drop, Send to on the viewer PC) stages in
//     Downloads\JerisLink\.jlstaging (hidden, same volume) and moves into
//     Downloads\JerisLink, "name (2).ext" on a clash; then the user's own
//     shell (Explorer, not the host) opens it, after the host checked it
//     is still that folder (file id, no link) and while it holds it so it
//     cannot be renamed or replaced. Only a shell that runs as the user,
//     in this session and not elevated is asked; otherwise nothing is
//     opened (the files are still there).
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

#include <array>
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
// H7b r3: `seqOut` (if given) gets the clipboard's sequence number right
// after the write, read on the owner thread (for undoWrite). Review of
// #106 r4 (item 3): read before CloseClipboard, in the same open as the
// write, so a program's copy right after it is never taken for the host's.
bool writeText(const std::string& utf8, DWORD* seqOut = nullptr);
// Review of #106 r4 (item 3): the viewer's text onto the clipboard, the
// text it held before (for an undo) and the write's sequence number read
// in one OpenClipboard. When it holds `utf8` already, nothing is written.
struct TextWrite {
    bool ok = false;     // the clipboard holds the text: written now, or already
    bool wrote = false;  // written by this call
    DWORD seq = 0;       // the sequence number as the clipboard held it (0 when not ok)
    DWORD err = 0;       // GetLastError on the owner thread when not ok
    std::optional<std::string> before;  // its text just before (nullopt: none)
    bool stale = false;  // replaceTextIfUnchanged: copied since readTextBefore, nothing written
    // Review of #106 r6: a check of the Landing said no; the text did not
    // land (not ok, not wrote).
    bool withheld = false;
    // Review of #106 r8 (item 3): land() set the text, then found the
    // desktop changed (Landed::changed). The text was taken back in the
    // same open, before CloseClipboard (no program saw it): the clipboard
    // emptied again and what it held put back. Not ok; `wrote` says it had
    // been written.
    bool changed = false;
    // Review of #106 r8 (item 1): the backup could not copy every format
    // the clipboard held (`uncopied`, the first that failed), so nothing
    // was touched: not emptied, not written.
    bool refused = false;
    UINT uncopied = 0;
    // When the clipboard was emptied and the write did not stay (withheld
    // after the empty, changed, or the write failed): what it held went
    // back in the same open, every format of it (review of #106 r7, item
    // 1), and this is the sequence number that left. 0: not put back (the
    // clipboard was not touched, or it could not be emptied again: `err`).
    DWORD restored = 0;
    // The formats the backup held (all of what the clipboard held), and
    // of them those SetClipboardData would not take back (review of #106
    // r8, item 1: recorded, never left out silently).
    size_t formats = 0;
    size_t lost = 0;
};
TextWrite replaceText(const std::string& utf8);
// Review of #106 r5 (item 2): replaceText in two steps, so the wait for a
// late renderer happens outside the desktop gate's lock. GetClipboardData
// waits while the program that copied renders its text (delayed
// rendering: WM_RENDERFORMAT is sent to that program); with the gate's
// lock held, frames and input waited with it. readTextBefore() reads the
// text, then the sequence number (a late render moves it), in one
// OpenClipboard and with no lock of the gate's. replaceTextIfUnchanged():
// in one OpenClipboard, while the number is still `before.seq` (nothing
// copied or cleared since, so `before.text` is still what the clipboard
// holds), the same-text check, the write and the write's number, as
// replaceText. When it moved, nothing is written and `stale` is set. It
// reads no clipboard data, so no program is asked to render.
struct TextBefore {
    bool ok = false;  // opened and read
    DWORD seq = 0;    // the sequence number after the read, in the same open
    DWORD err = 0;    // GetLastError on the owner thread when not ok
    std::optional<std::string> text;  // CF_UNICODETEXT as UTF-8 (nullopt: none)
};
TextBefore readTextBefore();
// Review of #106 r6 (items 2 and 3): the checks a write of the viewer's
// text makes at its commit (the host's: the desktop gate and the
// connection still live, VoidFence). They run on the owner thread inside
// replaceTextIfUnchanged's open, once the number was found unchanged, so
// nothing that waits is done under them: not the wait for the owner
// thread's turn, not OpenClipboard's retries while a program holds the
// clipboard, not EmptyClipboard (which sends the old owner
// WM_DESTROYCLIPBOARD). Unset: yes.
// What land() did with set(): not run (`withheld`), run (`landed`), or
// run and then found the desktop changed (`changed`: desktopgate::Commit),
// so the write is taken back.
enum class Landed { withheld, landed, changed };
inline Landed asLanded(bool ran) { return ran ? Landed::landed : Landed::withheld; }
inline Landed asLanded(Landed l) { return l; }
// A commit's answer as land()'s: `C` is an enum with committed, withheld
// and changed (desktopgate::Commit).
template <class C>
Landed landedOf(C c) {
    if (c == C::committed) return Landed::landed;
    if (c == C::changed) return Landed::changed;
    return Landed::withheld;
}
struct Landing {
    // Before the backup, and again after it, right before EmptyClipboard
    // (review of #106 r8, item 2: the backup may wait on a program that
    // renders late, and a takeover or a lock may come meanwhile). False:
    // nothing is touched (`withheld`).
    std::function<bool()> may;
    // Around the text being set (SetClipboardData with the data in hand,
    // which waits on nothing) and its number read: runs set() under its
    // checks, or not at all. Also asked, around nothing, when the clipboard
    // holds the text already. When land is set, all the clipboard holds is
    // copied before EmptyClipboard, into handles ready to set again
    // (review of #106 r7 and r8, item 1); a format that cannot be copied
    // refuses the write, nothing touched (`refused`). Then, in that same
    // open, before CloseClipboard: set() not run (withheld), run and the
    // desktop changed (changed, review of #106 r8, item 3), or run and
    // failed: the clipboard is emptied of the write and the backup put
    // back (`restored`, `lost`).
    std::function<Landed(const std::function<void()>& set)> land;
};
TextWrite replaceTextIfUnchanged(const std::string& utf8, const TextBefore& before);
TextWrite replaceTextIfUnchanged(const std::string& utf8, const TextBefore& before, const Landing& landing);
// The viewer's text onto the clipboard: readTextBefore(), then
// replaceTextIfUnchanged() with `may` and `land` as its Landing. The
// calling thread holds nothing while either waits for the owner thread or
// for the clipboard. A copy between the two (stale) starts it over, at
// most `tries` times in all; a stale `w` after the last is left as it is
// (nothing written). `gap` (tests) runs on the calling thread between each
// read and its write.
template <class MayFn, class LandFn>
void landText(const std::string& utf8, TextWrite& w, MayFn&& may, LandFn&& land, int tries = 3,
              const std::function<void()>& gap = nullptr) {
    Landing l;
    l.may = [&] { return bool(may()); };
    l.land = [&](const std::function<void()>& set) { return asLanded(land(set)); };
    for (int i = 1;; ++i) {
        w = TextWrite{};
        const TextBefore before = readTextBefore();  // may wait on a late renderer
        if (!before.ok) {
            w.err = before.err;
            return;
        }
        if (gap) gap();
        w = replaceTextIfUnchanged(utf8, before, l);
        if (!w.stale || i >= tries) return;
    }
}
DWORD sequence();
bool hasFiles();
// CF_HDROP paths ({} when none).
std::vector<std::wstring> readFiles();
// CF_HDROP plus "Preferred DropEffect" = copy. `seqOut` as writeText's.
bool writeFiles(const std::vector<std::wstring>& paths, DWORD* seqOut = nullptr);
// Review of #106 r6 (item 2): writeFiles with the checks of the write
// (Landing) made at the write, on the clipboard's thread with the
// clipboard open: may() before EmptyClipboard (no: nothing touched),
// land() around the files being set. No lock of the caller's is held
// while the write waits its turn or the old owner. Review of #106 r7
// (item 1): land() saying no after the empty puts back what the clipboard
// held, every format, in the same open (as replaceTextIfUnchanged).
// Review of #106 r8: the backup whole or nothing touched (`refused`),
// may() again after it, and `changed` taken back in the same open, as
// for text (Landing). True only when the files stay on the clipboard;
// `seqOut` then gets their number (also when changed could not be taken
// back: they are still there).
// Review of #106 r8: what TextWrite says of the same steps, for files.
struct HeldBack {
    bool withheld = false;  // may() or land() said no (false returned)
    bool changed = false;   // set, then the desktop changed: taken back (TextWrite::changed)
    bool wrote = false;     // the files were set (with changed: then taken back)
    bool refused = false;   // the backup was not complete: nothing touched (TextWrite::refused)
    UINT uncopied = 0;      // the first format it could not copy
    DWORD restored = 0;     // put back; the number that left (0: not put back)
    size_t formats = 0;     // formats the backup held
    size_t lost = 0;        // of them, those not taken back (TextWrite::lost)
};
bool writeFiles(const std::vector<std::wstring>& paths, DWORD* seqOut, const Landing& landing,
                HeldBack* held = nullptr);
// Review of #106 r7 (item 2): the checks of a write from a viewer's
// connection, for a paste's files as serveClipboard makes them for its
// text (r6, item 3). may(), before the backup and again before
// EmptyClipboard (r8, item 2): the connection still live (`live`), then
// `desk` (the desktop gate). land(), around the files being set: under
// `fence` (VoidFence: every void takes it before it returns) the
// connection again, then `commit` runs set() under the gate's lock
// (commitOnUserDesktop) and says what came of it (bool: ran; or Landed:
// r8, item 3, `changed` takes the files back). `voided` (if given) is set
// when the connection was found void. So a takeover while the write waits
// its turn on the clipboard's thread, or its backup waits on a program,
// leaves the old viewer's files out, before or after the empty, and a
// write already past the fence lands before the takeover's AUTH_OK.
template <class Fence, class CommitFn>
Landing viewerLanding(Fence& fence, std::function<bool()> live, std::function<bool()> desk, CommitFn commit,
                      bool* voided = nullptr) {
    Landing l;
    l.may = [live, desk, voided] {
        if (!live()) {
            if (voided) *voided = true;
            return false;
        }
        return desk();
    };
    l.land = [&fence, live, commit, voided](const std::function<void()>& set) {
        Landed out = Landed::withheld;
        if (!fence.whileLive(live, [&] { out = asLanded(commit(set)); }) && voided) *voided = true;
        return out;
    };
    return l;
}
// The most a write's backup copies, all formats together (more: refused).
// Review of #106 r9: bitmaps, metafiles and palettes count too, each by its
// size told before it is copied (one whose size cannot be told: refused).
// Review of #106 r11: a bitmap by its copy's size, the copy the same bitmap
// (its own format, colour table and pixels; r10's copy was in the screen's
// colour format).
// Review of #106 r12: only a bitmap that is not a DIB section is copied,
// and checked byte for byte (its BITMAP, dimension and bits); a DIB
// section is refused (its V4 or V5 header cannot be read back).
constexpr size_t kBackupMaxBytes = size_t(256) << 20;
// Tests (review of #106 r8, item 1): SetClipboardData is not asked to put
// `format` back from a backup, as if it had refused it (0: none).
void failRestoreForTest(UINT format);
// Tests: the backup's limit is `bytes` instead of kBackupMaxBytes (0: back
// to kBackupMaxBytes), so a test need not put 256 MiB on the clipboard.
void backupLimitForTest(size_t bytes);
// Tests (review of #106 r11): a bitmap's copy, once made, is taken to differ
// from its source, so the backup refuses it (false: as it is).
void bitmapCopyDiffersForTest(bool differs);

// H7b r3 (review of #106 r3, item 3): takes back one write of the host's
// (writeText or writeFiles; `seq`, its seqOut). In one OpenClipboard, and
// only while the clipboard still holds that write: its owner is the host's
// window and its sequence number is still `seq` (nothing was copied or
// cleared since, here or by any program). Then it is emptied, and `before`
// (if given and set) put back as text. skipped: something else is there
// now, left as it is; failed: the clipboard could not be opened, emptied
// or written. Review of #106 r4 (item 3): `seqOut` (if given) gets the
// sequence number the undo left, read in that same OpenClipboard (0
// unless done).
enum class Undo { done, skipped, failed };
Undo undoWrite(DWORD seq, const std::optional<std::string>* before, DWORD* seqOut = nullptr);
// The check undoWrite makes, with the clipboard open: its owner now, the
// host's window, its sequence number now and the one the write left (0:
// not known, never a match).
inline bool undoMatches(HWND ownerNow, HWND host, DWORD seqNow, DWORD seqAtWrite) {
    return host != nullptr && ownerNow == host && seqAtWrite != 0 && seqNow == seqAtWrite;
}
}  // namespace clip

// A folder a send landed in: its path when it landed and its volume and
// file id (it is shown again only while it is still that folder).
struct SentFolder {
    std::wstring path;
    fsw::FileId id;
};

// What outlives one file session: where sends went (REVEAL), the paste kept
// for Explorer, and this host's own clipboard file write (not announced
// back to the viewer).
class Memory {
public:
    void rememberSend(uint32_t transfer, const SentFolder& folder);
    // The folder of `transfer`'s send (known = true), else the last one.
    std::optional<SentFolder> sendFolder(uint32_t transfer, bool& known);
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
    std::map<uint32_t, SentFolder> sends_;
    std::vector<uint32_t> order_;
    std::optional<SentFolder> last_;
    fsw::Handle kept_;
    fsw::FileId keptId_;
    std::atomic<DWORD> ownWrite_{0};
    std::vector<std::string> swept_;
};

// The key the host signs its staging ledger lines with (HMAC-SHA256).
struct LedgerKey {
    std::array<uint8_t, 32> bytes{};
    // "machine": the value Key of HKLM\SOFTWARE\JerisLinkHost\Ledger, made
    // by the elevated host with a DACL of Administrators and SYSTEM only.
    // Used only while the key's owner is Administrators or SYSTEM, its DACL
    // allows nobody else (ledgerKeyTrust) and the user context cannot open
    // it, so the user's programs can neither read nor change it; lines
    // stay valid across runs.
    // "run": random for this run only (the host is not elevated, or the
    // machine key is not as it must be). Nothing is written to a ledger
    // with it and no ledger is read or changed, so the machine key's
    // ledger is as it was when the key is back.
    // "none": no key at all; nothing is staged.
    std::string source = "run";
    // For "run": why not the machine key ("open err=5", "untrusted_dacl",
    // "user_can_open err=0", "lock_timeout").
    std::string why;
    // "machine" made by this load: the first use on this machine.
    bool made = false;
};
// The host's key, loaded or made on first use and kept for the run; `user`
// is the context it must be hidden from. Registry, not file work: it runs
// with the host's token.
const LedgerKey& ledgerKey(UserContext& user);
// ledgerKey's work for the key at HKLM\`path` (tests use their own path).
// Hosts take turns (a machine-wide lock, ledgerKeyLockName(path), held up to
// lockWaitMs): the first to find no value writes it, then reads it back;
// every host uses what the registry holds, so two hosts started at once use
// the same key. A lock that is not the host's (owned or opened up by anybody
// but Administrators or SYSTEM) or not free in time: "run", why "lock_...".
LedgerKey loadLedgerKey(UserContext& user, const std::wstring& path, DWORD lockWaitMs = 10000);
// The lock's name for HKLM\`path` ("Global\\JerisLinkHost.LedgerKey:" and
// the path with '/' for '\\').
std::wstring ledgerKeyLockName(const std::wstring& path);
// Whether a key with this owner and DACL may hold the ledger key: nullptr
// when its owner is Administrators or SYSTEM and every ACE of its DACL
// either denies or allows only Administrators or SYSTEM;
// "untrusted_owner" or "untrusted_dacl" otherwise (no DACL, a NULL DACL,
// another kind of ACE included).
const char* ledgerKeyTrust(PSECURITY_DESCRIPTOR sd);
// The ledger's file name for `key`: ".jlledger-" and 16 hex of an HMAC of
// the key, so each key has a ledger of its own ("" for no key).
std::wstring ledgerName(const LedgerKey& key);

// Whether the process with `token` may be handed a path to open for the
// user: nullptr when it runs as `user`, in `session`, and is not elevated
// (not TokenIsElevated, below High integrity, no admin group enabled
// (isAdminGroup)). "shell_elevated" when it is the user's in that session
// but elevated; "shell_unverified" when it is another user's or session's,
// or anything cannot be read.
const char* shellTokenVerdict(HANDLE token, PSID user, DWORD session);
// shellTokenVerdict for the session's desktop shell (GetShellWindow's
// process) against this process's user and session; `pid` gets its pid.
const char* desktopShellVerdict(DWORD& pid);
// H7a: the same against the user of `ctx` (the agent runs as SYSTEM; its
// user is the session's, SessionContext) in this process's session.
const char* desktopShellVerdict(DWORD& pid, UserContext& ctx);

struct DiskConfig {
    // Where pastes stage: "" means %LOCALAPPDATA%\JerisLinkHost\incoming.
    // Otherwise an existing folder the staging goes straight into.
    std::wstring incoming;
    // The folder a send lands in: "" means Downloads\JerisLink.
    std::wstring sendFolder;
    // Puts the paste on the clipboard (default clip::writeFiles); returns
    // the clipboard sequence after the write, 0 when it failed.
    std::function<DWORD(const std::vector<std::wstring>&)> setClipboardFiles;
    // Opens a folder for the user, called once the folder is checked and
    // while it is held (default: the user's shell, Explorer, asked on its
    // own thread to explore it; never the host itself).
    std::function<void(const std::wstring&)> openFolder;
    // Who would open it: nullptr (and its pid) when it may, else why not
    // (default desktopShellVerdict; tests set one).
    std::function<const char*(DWORD& pid)> shellCheck;
    // H7b r2 (review of #106 r2, item 3): runs `open` (the step that hands
    // the folder to the shell) at the one moment it may, or not at all:
    // nullptr when it ran and stands, else why not (a "shell_" reason:
    // nothing was opened, or `undo` ended what `open` started because the
    // input desktop moved while it ran). Default: `open` at once.
    std::function<const char*(const std::function<void()>& open, const std::function<void()>& undo)> openUnder;
    // Unix seconds for the ledger and its sweep (default the system clock;
    // tests move it on).
    std::function<int64_t()> now;
    // The ledger's key (default ledgerKey(ctx); tests set one).
    std::optional<LedgerKey> ledgerKey;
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
    // this host just made there, signed; the ledger is made when there is
    // none. False (and logged) when the ledger cannot be written or is not
    // the file this host made for `base` (other_file, link, links, ...):
    // then nothing is written to it. With a key for this run only, nothing
    // is written anywhere and it returns true (a later run could not
    // verify the line).
    bool record(HANDLE base, const std::wstring& name, const fsw::FileId& id);
    int64_t now() const;
    // Shows the folder a send landed in, inside the user context: opened
    // again by its path without following a link, it must be a folder with
    // the id `id`; it is held (no FILE_SHARE_DELETE: neither it nor a folder
    // above it can be renamed or replaced) while openFolder is called, and
    // only when the shell is fit (shellCheck). In the agent
    // (UserContext::startsExplorer) Explorer is started with the user's
    // own restricted token instead of asking the shell over COM: made
    // suspended, and let run only inside openUnder (ended otherwise).
    // Returns "ok" or why not ("link", "not_folder", "other_folder",
    // "missing", "busy", "failed"; "shell_elevated", "shell_unverified",
    // or openUnder's "shell_" reason:
    // nothing was opened, the folder is as it is; "open_failed": the
    // agent's Explorer did not start, file.open_folder=failed says why).
    const char* showFolder(const SentFolder& folder, uint32_t transfer);

private:
    // Once per run and purpose: removes what the ledger in `base` lists,
    // signed with the host's key, that is still the folder recorded (same
    // volume and file id, opened without following a link), older than a
    // day and not the kept paste. Drops, without opening anything, lines
    // that do not verify (edited, forged, an earlier format or key), and
    // lines for names that are gone or now another folder (those are left
    // alone). The ledger is rewritten only when it is the file this host
    // made for `base` with the machine key; with a key for this run only it
    // is not opened at all.
    void sweep(HANDLE base, const char* key);
    const LedgerKey& key();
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
    // Refused: the step that refused it ("path", "open", "link", "folder",
    // "access", "name", "size", "mtime", "user_context"), the item (0-based)
    // and, for "open", the NTSTATUS (fsw::lastStatus). nullptr when not
    // refused.
    const char* step = nullptr;
    size_t item = 0;
    long status = 0;
};
// A Send to request as push files: full paths of plain files the user may
// read, opened as themselves (a folder, link or anything else: BadRequest).
PushBuild buildPush(UserContext& ctx, const std::vector<std::wstring>& items);
jl::sendto::Reply pipeReply(files::PushReply r);
// \\.\pipe\JerisLinkHost.SendTo.<user sid>.<session>, this process's
// user (the "--send-to" client, a host started by hand).
std::wstring hostPipeName();
// H7a: the same for the user `sid` (the agent: its context's user) in this
// process's session; "" when `sid` is "".
std::wstring hostPipeName(const std::wstring& sid);
// The host's pipe server, for each client once its request is read: the
// client's session (as Windows reports it for the pipe, and its token's)
// is the host's, and its token's user is the host's user. The pipe is
// made owned by Administrators (ServerOptions::owner "BA").
bool clientIsUser(HANDLE pipe);
// H7a: the same with the client's user checked against `ctx`'s user, not
// this process's (the agent runs as SYSTEM).
bool clientIsUser(HANDLE pipe, UserContext& ctx);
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
