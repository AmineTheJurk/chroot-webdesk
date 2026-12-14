// Shared constants, process/file/network helpers.
#pragma once
#include <sys/types.h>

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace wd {

inline constexpr const char* kRunDir = "/run/chroot-webdesk";
inline constexpr const char* kLogDir = "/var/log/chroot-webdesk";
inline constexpr const char* kShareDir = "/usr/local/share/chroot-webdesk";
inline constexpr const char* kNovncDir = "/usr/share/novnc";
inline constexpr const char* kHostName = "chrootlinux.local";
inline constexpr const char* kSessionTag = "CHROOT_WEBDESK_SESSION";

using Env = std::map<std::string, std::string>;
using Argv = std::vector<std::string>;

// --- output ---
void info(const std::string& msg);
void warn(const std::string& msg);
[[noreturn]] void die(const std::string& msg);

// --- environment ---
// Replaces the inherited (Termux) environment with a clean chroot one.
void sanitizeEnvironment();
Env currentEnv();

// --- files ---
std::string readFile(const std::string& path);
void writeFile(const std::string& path, const std::string& data, mode_t mode = 0644);
bool exists(const std::string& path);
void makeDir(const std::string& path, mode_t mode = 0755);

// --- processes ---
struct Result {
    int code = -1;  // exit status, 128+signal, or 124 on timeout
    std::string out;
};
// Runs a program and waits. capture=false streams to the terminal.
// A captured program is killed early once its output contains stopAfter.
Result run(const Argv& argv, const Env& env, bool capture = true, int timeoutSec = 0,
           const std::string& input = "", const std::string& stopAfter = "");
// Starts a detached process (own session); output goes to logPath. Throws on exec failure.
pid_t spawnDaemon(const Argv& argv, const Env& env, const std::string& logPath);

void savePid(const std::string& name, pid_t pid);
std::optional<pid_t> livePid(const std::string& name);  // checks start time, so reused PIDs never match
void stopProcess(const std::string& name);
void killTaggedStragglers();

// --- network ---
struct Iface {
    std::string name;
    std::string ip;
    unsigned index = 0;
};
std::optional<Iface> lanInterface();  // wlan0 first
bool tcpPortFree(int port);

}  // namespace wd
