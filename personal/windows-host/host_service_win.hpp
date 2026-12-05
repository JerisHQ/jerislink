#pragma once

// H7a: the JerisLinkHost service on Windows (host_service.hpp has what it
// decides and why).

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace jlh::service {

// The host's own option check for what the service passes on to the agent
// (host_main.cpp's parseArgs): false and `err` set when they are refused.
using OptionCheck = std::function<bool(const std::vector<std::string>& args, std::string& err)>;

// "JerisLinkHost.exe --service [host options]": `args` are the host
// options after --service. Returns the process exit code: 0 after the
// service stopped; kNotFromScm (64) when not started by the service
// control manager.
int runService(const std::vector<std::string>& args, const OptionCheck& check);

// This process runs as LocalSystem.
bool processIsSystem();
// "user=S-1-5-18 session=1 console=1 desktop=Default" for the agent's
// first log line.
std::string processIdentity();

// Why the file at `exe` and the folders above it are not safe for a SYSTEM
// service to run from ("" when they are). The path is checked as written,
// from the drive down: each part, opened without following links, is no
// link (junction, symbolic link, mount point) and only SYSTEM,
// Administrators and TrustedInstaller own it or may change it (pathTrust);
// and Windows resolves the exe to that same path (no short name, subst
// drive or other alias). `finalPath` gets it as Windows spells it (no
// "\\?\"): the path to register.
std::string exePathProblem(const std::wstring& exe, std::wstring& finalPath);

// Review of #102 (round 2, item 1): why the install script must not write
// in `folder` ("" when it may). Checked like the exe's folders above, from
// the drive down. A folder that is there already must be one only SYSTEM,
// Administrators and TrustedInstaller may change; one that is not there
// yet must be in a folder nobody else may add a folder or file to
// (PathRole::NewFolderParent). `finalFolder` gets the folder's path.
std::string installFolderProblem(const std::wstring& folder, std::wstring& finalFolder);

// Review of #102 (item 1): "JerisLinkHost.exe --check-service-path <exe>",
// run by tools/host-service-dev.ps1 -Install with the build's own exe on the
// copy it is about to register, before the service exists: the check the
// service makes when it starts (exePathProblem). Prints one line; returns 0
// when the path is safe, kServiceUnsafePath (2) when it is not, 64 for a
// wrong command line. The exe at <exe> is never run.
int checkServicePath();

// "JerisLinkHost.exe --check-service-folder <folder>", run by
// tools/host-service-dev.ps1 -Install before it writes anything
// (installFolderProblem). Prints "service folder ok: <folder>" and returns
// 0, or "service path unsafe: ..." and returns kServiceUnsafePath (2);
// 64 for a wrong command line.
int checkServiceFolder();

}  // namespace jlh::service
