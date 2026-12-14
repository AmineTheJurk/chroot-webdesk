#include "common.hpp"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

extern char** environ;

namespace fs = std::filesystem;

namespace wd {

void info(const std::string& msg) { std::cout << "[*] " << msg << std::endl; }
void warn(const std::string& msg) { std::cerr << "[!] " << msg << std::endl; }
void die(const std::string& msg) { throw std::runtime_error(msg); }

void sanitizeEnvironment() {
    const char* term = std::getenv("TERM");
    const std::string keepTerm = term ? term : "xterm-256color";
    const char* pw = std::getenv("CHROOT_WEBDESK_PASSWORD");
    const std::string keepPw = pw ? pw : "";
    const char* vtest = std::getenv("VTEST_SOCKET_NAME");
    const std::string keepVtest = vtest ? vtest : "";

    // Termux leaks LD_PRELOAD, PREFIX, TMPDIR and HOME into the chroot; drop everything.
    clearenv();
    setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
    setenv("HOME", "/root", 1);
    setenv("USER", "root", 1);
    setenv("LOGNAME", "root", 1);
    setenv("SHELL", "/bin/bash", 1);
    setenv("LANG", "C.UTF-8", 1);
    setenv("TERM", keepTerm.c_str(), 1);
    if (!keepPw.empty()) setenv("CHROOT_WEBDESK_PASSWORD", keepPw.c_str(), 1);
    if (!keepVtest.empty()) setenv("VTEST_SOCKET_NAME", keepVtest.c_str(), 1);
}

Env currentEnv() {
    Env env;
    for (char** e = environ; *e; ++e) {
        std::string s = *e;
        const auto eq = s.find('=');
        if (eq != std::string::npos) env[s.substr(0, eq)] = s.substr(eq + 1);
    }
    return env;
}

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    if (in) ss << in.rdbuf();
    return ss.str();
}

void writeFile(const std::string& path, const std::string& data, mode_t mode) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) die("cannot write " + path + ": " + std::strerror(errno));
    size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = write(fd, data.data() + done, data.size() - done);
        if (n <= 0) {
            close(fd);
            die("short write on " + path);
        }
        done += static_cast<size_t>(n);
    }
    fchmod(fd, mode);  // ignore umask
    close(fd);
}

bool exists(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

void makeDir(const std::string& path, mode_t mode) {
    fs::create_directories(path);
    chmod(path.c_str(), mode);
}

namespace {

// execvpe with C++ containers; only returns on failure.
void execWith(const Argv& argv, const Env& env) {
    std::vector<std::string> envStr;
    for (const auto& [k, v] : env) envStr.push_back(k + "=" + v);
    std::vector<char*> a, e;
    for (const auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
    for (const auto& s : envStr) e.push_back(const_cast<char*>(s.c_str()));
    a.push_back(nullptr);
    e.push_back(nullptr);
    execvpe(a[0], a.data(), e.data());
}

// Field 22 of /proc/<pid>/stat. Empty for dead or zombie processes.
std::string startTime(pid_t pid) {
    const std::string s = readFile("/proc/" + std::to_string(pid) + "/stat");
    const auto close = s.rfind(')');
    if (close == std::string::npos) return "";
    std::istringstream in(s.substr(close + 2));
    std::string field, state;
    in >> state;
    if (state == "Z") return "";
    for (int i = 4; i <= 22; ++i) in >> field;
    return field;
}

std::vector<pid_t> allPids() {
    std::vector<pid_t> pids;
    if (DIR* d = opendir("/proc")) {
        while (dirent* ent = readdir(d)) {
            const pid_t p = static_cast<pid_t>(std::atoi(ent->d_name));
            if (p > 1) pids.push_back(p);
        }
        closedir(d);
    }
    return pids;
}

std::string pidFile(const std::string& name) { return std::string(kRunDir) + "/" + name + ".pid"; }

}  // namespace

Result run(const Argv& argv, const Env& env, bool capture, int timeoutSec, const std::string& input,
           const std::string& stopAfter) {
    int out[2] = {-1, -1}, in[2] = {-1, -1};
    if (capture && pipe2(out, O_CLOEXEC) != 0) die("pipe failed");
    if (!input.empty() && pipe2(in, O_CLOEXEC) != 0) die("pipe failed");
    std::cout.flush();
    const pid_t pid = fork();
    if (pid < 0) die("fork failed");
    if (pid == 0) {
        setpgid(0, 0);
        if (capture) {
            dup2(out[1], STDOUT_FILENO);
            dup2(out[1], STDERR_FILENO);
        }
        if (!input.empty()) dup2(in[0], STDIN_FILENO);
        execWith(argv, env);
        _exit(127);
    }
    if (!input.empty()) {  // inputs here are tiny, well under the pipe buffer
        close(in[0]);
        if (write(in[1], input.data(), input.size()) < 0) warn("could not feed " + argv[0]);
        close(in[1]);
    }
    if (capture) close(out[1]);

    Result r;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);
    bool timedOut = false, reaped = false, eof = !capture, satisfied = false;
    int status = 0;
    char buf[4096];
    while (!reaped || !eof) {
        if (!eof) {
            pollfd p{out[0], POLLIN, 0};
            if (poll(&p, 1, 100) > 0) {
                const ssize_t n = read(out[0], buf, sizeof buf);
                if (n > 0) r.out.append(buf, static_cast<size_t>(n));
                else eof = true;
            }
        } else {
            usleep(20000);
        }
        if (!reaped && waitpid(pid, &status, WNOHANG) == pid) reaped = true;
        satisfied = !stopAfter.empty() && r.out.find(stopAfter) != std::string::npos;
        if (satisfied || (timeoutSec > 0 && std::chrono::steady_clock::now() > deadline)) {
            timedOut = !satisfied;
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            if (!reaped) waitpid(pid, &status, 0);
            break;
        }
    }
    if (capture) close(out[0]);
    r.code = timedOut ? 124 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return r;
}

pid_t spawnDaemon(const Argv& argv, const Env& env, const std::string& logPath) {
    int err[2];
    if (pipe2(err, O_CLOEXEC) != 0) die("pipe failed");
    std::cout.flush();
    const pid_t pid = fork();
    if (pid < 0) die("fork failed");
    if (pid == 0) {
        setsid();
        signal(SIGHUP, SIG_IGN);
        const int devnull = open("/dev/null", O_RDONLY);
        const int log = open(logPath.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        if (log >= 0) {
            dup2(log, STDOUT_FILENO);
            dup2(log, STDERR_FILENO);
        }
        execWith(argv, env);
        const int e = errno;
        if (write(err[1], &e, sizeof e) < 0) _exit(126);
        _exit(127);
    }
    close(err[1]);
    int e = 0;
    const ssize_t n = read(err[0], &e, sizeof e);  // EOF means exec succeeded
    close(err[0]);
    if (n > 0) {
        waitpid(pid, nullptr, 0);
        die("cannot start " + argv[0] + ": " + std::strerror(e));
    }
    return pid;
}

void savePid(const std::string& name, pid_t pid) {
    writeFile(pidFile(name), std::to_string(pid) + " " + startTime(pid) + "\n", 0600);
}

std::optional<pid_t> livePid(const std::string& name) {
    std::istringstream in(readFile(pidFile(name)));
    long pid = 0;
    std::string started;
    if (!(in >> pid >> started) || pid <= 1) return std::nullopt;
    waitpid(static_cast<pid_t>(pid), nullptr, WNOHANG);  // reap if it is our own child
    if (startTime(static_cast<pid_t>(pid)) != started) return std::nullopt;
    return static_cast<pid_t>(pid);
}

void stopProcess(const std::string& name) {
    if (const auto pid = livePid(name)) {
        info("stopping " + name + " (pid " + std::to_string(*pid) + ")");
        kill(-*pid, SIGTERM);  // the daemon leads its own process group
        for (int i = 0; i < 50 && livePid(name); ++i) usleep(100000);
        if (livePid(name)) kill(-*pid, SIGKILL);
    }
    unlink(pidFile(name).c_str());
}

// Desktop apps and dbus-launch may leave our process groups; they still carry the env tag.
void killTaggedStragglers() {
    const std::string tag = std::string(kSessionTag) + "=1";
    for (const int sig : {SIGTERM, SIGKILL}) {
        bool any = false;
        for (const pid_t pid : allPids()) {
            if (pid == getpid() || pid == getppid()) continue;
            const std::string env = readFile("/proc/" + std::to_string(pid) + "/environ");
            std::istringstream in(env);
            for (std::string entry; std::getline(in, entry, '\0');) {
                if (entry == tag) {
                    any = kill(pid, sig) == 0 || any;
                    break;
                }
            }
        }
        if (!any) return;
        usleep(1000000);
    }
}

std::optional<Iface> lanInterface() {
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return std::nullopt;
    std::optional<Iface> best;
    int bestRank = 100;
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        const std::string n = i->ifa_name;
        // wlan0, then hotspot, USB and Ethernet. Never mobile data or VPN.
        if (n.rfind("rmnet", 0) == 0 || n.rfind("tun", 0) == 0 || n.rfind("dummy", 0) == 0) continue;
        const int rank = n == "wlan0" ? 0
                         : (n == "swlan0" || n == "ap0" || n == "wlan1") ? 1
                         : (n.rfind("rndis", 0) == 0 || n.rfind("eth", 0) == 0) ? 2 : 3;
        if (rank >= bestRank) continue;
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, ip, sizeof ip);
        best = Iface{n, ip, if_nametoindex(n.c_str())};
        bestRank = rank;
    }
    freeifaddrs(list);
    return best;
}

bool tcpPortFree(int port) {
    const int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) die(std::string("cannot create a socket (Android aid_inet?): ") + std::strerror(errno));
    const int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    const bool ok = bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    close(s);
    return ok;
}

}  // namespace wd
