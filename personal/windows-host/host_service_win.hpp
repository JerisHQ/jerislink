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
// service to run from ("" when they are): each one, opened without
// following links, is no link and only SYSTEM, Administrators and
// TrustedInstaller own it or may change it (pathTrust). `finalPath` gets
// the exe's real full path (no "\\?\").
std::string exePathProblem(const std::wstring& exe, std::wstring& finalPath);

}  // namespace jlh::service
