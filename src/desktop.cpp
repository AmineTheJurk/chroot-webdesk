#include "desktop.hpp"

#include <signal.h>
#include <sys/file.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <sstream>

#include "common.hpp"
#include "gpu.hpp"
#include "mdns.hpp"
#include "setup.hpp"

namespace wd {
namespace {

// Stop order: web front end first, system bus last.
const char* const kServices[] = {"websockify", "session", "Xtigervnc", "mdns", "dbus-daemon"};

std::string logPath(const std::string& n) { return std::string(kLogDir) + "/" + n + ".log"; }
std::string statePath() { return std::string(kRunDir) + "/state"; }

std::map<std::string, std::string> loadState() {
    std::map<std::string, std::string> s;
    std::istringstream in(readFile(statePath()));
    for (std::string line; std::getline(in, line);) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) s[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return s;
}

void prepareDirs() {
    makeDir(kRunDir, 0700);
    makeDir(kLogDir, 0700);
    makeDir(std::string(kRunDir) + "/xdg", 0700);
}

Env sessionEnv(const std::string& display) {
    Env env = currentEnv();
    env.erase("CHROOT_WEBDESK_PASSWORD");
    env["DISPLAY"] = display;
    env["XDG_RUNTIME_DIR"] = std::string(kRunDir) + "/xdg";
    env["XDG_SESSION_TYPE"] = "x11";
    env["XDG_CURRENT_DESKTOP"] = "LXQt";
    env["QT_X11_NO_MITSHM"] = "1";
    env[kSessionTag] = "1";
    return env;
}

bool unixConnect(const std::string& path) {
    const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, path.c_str(), sizeof a.sun_path - 1);
    const bool ok = s >= 0 && connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    if (s >= 0) close(s);
    return ok;
}

// /tmp is shared with Termux (and Termux:X11), so never reuse or delete someone else's display.
int freeDisplay() {
    for (int n = 1; n < 50; ++n) {
        const std::string d = std::to_string(n);
        // A lock whose owner is gone (phone rebooted, server killed) is safe to remove.
        const std::string lockFile = "/tmp/.X" + d + "-lock";
        const int owner = std::atoi(readFile(lockFile).c_str());
        if (owner > 0 && !exists("/proc/" + std::to_string(owner))) {
            unlink(lockFile.c_str());
            unlink(("/tmp/.X11-unix/X" + d).c_str());
        }
        if (!exists("/tmp/.X" + d + "-lock") && !exists("/tmp/.X11-unix/X" + d) && tcpPortFree(5900 + n))
            return n;
    }
    die("no free X display number");
}

pid_t startXServer(int display, int w, int h, const Env& env) {
    const std::string d = std::to_string(display);
    const pid_t pid = spawnDaemon(
        {"Xtigervnc", ":" + d, "-geometry", std::to_string(w) + "x" + std::to_string(h), "-depth", "24",
         "-rfbport", std::to_string(5900 + display), "-localhost", "-SecurityTypes", "VncAuth",
         "-PasswordFile", vncPasswdPath(), "-desktop", "chroot-webdesk", "-AlwaysShared"},
        env, logPath("Xtigervnc"));
    savePid("Xtigervnc", pid);
    for (int i = 0; i < 100; ++i) {
        if (!livePid("Xtigervnc")) break;
        if (unixConnect("/tmp/.X11-unix/X" + d)) return pid;
        usleep(100000);
    }
    die("Xtigervnc did not start, see " + logPath("Xtigervnc"));
}

void startSystemBus(const Env& env) {
    if (unixConnect("/run/dbus/system_bus_socket")) {
        info("D-Bus system bus already running (not managed by us)");
        return;
    }
    makeDir("/run/dbus");
    unlink("/run/dbus/pid");
    unlink("/run/dbus/system_bus_socket");
    savePid("dbus-daemon", spawnDaemon({"dbus-daemon", "--system", "--nofork", "--nopidfile"}, env,
                                       logPath("dbus-daemon")));
    for (int i = 0; i < 50 && !unixConnect("/run/dbus/system_bus_socket"); ++i) usleep(100000);
    if (!unixConnect("/run/dbus/system_bus_socket"))
        warn("system D-Bus did not come up, see " + logPath("dbus-daemon"));
}

std::string url(const std::string& host, int port) {
    return "http://" + host + (port == 80 ? "" : ":" + std::to_string(port));
}

void banner(int port, bool virgl, const std::string& renderer, int w, int h) {
    const auto lan = lanInterface();
    std::cout << "\n==================== chroot-webdesk ====================\n"
              << "  URL        : " << (lan ? url(lan->ip, port) : "(no LAN address - is Wi-Fi on?)") << "\n"
              << "  mDNS URL   : " << url(kHostName, port) << "\n"
              << "  GPU mode   : "
              << (!virgl ? "Software (llvmpipe)"
                  : renderer.find("LLVMPIPE") != std::string::npos || renderer.find("llvmpipe") != std::string::npos
                      ? "VirGL, but the server renders in SOFTWARE (not the Mali)"
                      : "VirGL Hardware (Mali-G72)")
              << "\n"
              << "  Renderer   : " << (renderer.empty() ? "unknown" : renderer) << "\n"
              << "  Resolution : " << w << "x" << h << " (follows the browser window once connected)\n"
              << "  Password   : " << storedPassword() << "\n"
              << "========================================================\n";
}

void startStack(int width, int height, int port) {
    const std::string www = std::string(kShareDir) + "/www";
    startSystemBus(sessionEnv(""));

    const int display = freeDisplay();
    const std::string disp = ":" + std::to_string(display);
    Env env = sessionEnv(disp);
    const auto socket = findVirglSocket();
    if (socket) {
        info("VirGL socket: " + *socket);
        applyVirglEnv(env, *socket);
    } else {
        applySoftwareEnv(env);
    }

    info("starting Xtigervnc on " + disp);
    bool virgl = false;
    std::string renderer;
    try {
        startXServer(display, width, height, env);
        renderer = glxinfoRenderer(env);
        if (socket && !isVirgl(renderer)) renderer = windowRenderer(env);
        virgl = socket && isVirgl(renderer);
    } catch (const std::exception& e) {
        if (!socket) throw;
        warn(e.what());
    }
    if (socket && !virgl) {  // socket exists but GL does not work through it: restart cleanly
        warn("VirGL verification failed (renderer: " + (renderer.empty() ? "none" : renderer) + ")");
        stopProcess("Xtigervnc");
        env = sessionEnv(disp);
        applySoftwareEnv(env);
        startXServer(display, width, height, env);
        renderer = glxinfoRenderer(env);
    }
    if (!virgl) warnVirglMissing();

    info("starting LXQt session");
    savePid("session", spawnDaemon({currentEnv()["HOME"] + "/.vnc/xstartup"}, env, logPath("session")));

    info("starting noVNC/websockify on port " + std::to_string(port));
    Argv ws = {"websockify", "--web", www, "0.0.0.0:" + std::to_string(port),
               "127.0.0.1:" + std::to_string(5900 + display)};
    if (run({"websockify", "--help"}, env, true, 20).out.find("--file-only") != std::string::npos)
        ws.insert(ws.begin() + 1, "--file-only");  // no directory listings
    savePid("websockify", spawnDaemon(ws, env, logPath("websockify")));

    info("starting mDNS responder");
    savePid("mdns", spawnDaemon({"/proc/self/exe", "--mdns-daemon"}, sessionEnv(disp), logPath("mdns")));

    for (int i = 0; i < 100 && tcpPortFree(port); ++i) usleep(100000);
    sleep(2);  // give early crashes time to show
    for (const char* s : {"Xtigervnc", "session", "websockify", "mdns"})
        if (!livePid(s)) die(std::string(s) + " exited during startup, see " + logPath(s));
    if (tcpPortFree(port)) die("websockify is not listening, see " + logPath("websockify"));

    writeFile(statePath(),
              "display=" + disp + "\nport=" + std::to_string(port) + "\nwidth=" + std::to_string(width) +
                  "\nheight=" + std::to_string(height) + "\ngpu=" + (virgl ? "virgl" : "software") +
                  "\nsocket=" + (virgl ? *socket : "") + "\nrenderer=" + renderer + "\n",
              0600);
    banner(port, virgl, renderer, width, height);
}

// Lock so two --launch/--stop invocations cannot interleave. Released on exit.
void lock() {
    prepareDirs();
    const int fd = open((std::string(kRunDir) + "/lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) die("another chroot-webdesk command is running");
}

void stopAll() {
    for (const char* s : kServices) stopProcess(s);
    killTaggedStragglers();
    unlink(statePath().c_str());
}

}  // namespace

void launch(int width, int height, int port) {
    lock();
    if (!exists("/proc/self/stat")) die("/proc is not mounted in the chroot");
    if (!exists("/dev/pts/ptmx")) warn("/dev/pts is not mounted: the terminal will not work");
    for (const char* p : {"/usr/bin/Xtigervnc", "/usr/bin/websockify", "/usr/bin/glxinfo"})
        if (!exists(p)) die(std::string(p) + " is missing: run chroot-webdesk --config");
    if (!exists(std::string(kShareDir) + "/www/index.html") || !exists(vncPasswdPath()))
        die("not configured: run chroot-webdesk --config");
    if (livePid("Xtigervnc") || livePid("websockify")) die("already running (use --status or --stop)");
    joinInetGroup();
    stopAll();  // clear leftovers from a crash or phone reboot
    if (!tcpPortFree(port)) die("port " + std::to_string(port) + " is in use (try --port 8080)");
    try {
        startStack(width, height, port);
    } catch (...) {
        stopAll();  // never leave a half-started stack behind
        throw;
    }
}

void stop() {
    signal(SIGHUP, SIG_IGN);  // may be typed in a terminal inside the desktop
    signal(SIGPIPE, SIG_IGN);
    lock();
    stopAll();
    info("stopped");
}

void status() {
    auto state = loadState();
    std::cout << "Processes:\n";
    bool running = true;
    for (const char* s : kServices) {
        const auto pid = livePid(s);
        std::cout << "  " << s << std::string(13 - std::strlen(s), ' ')
                  << (pid ? "running (pid " + std::to_string(*pid) + ")" : "stopped") << "\n";
        if (!pid && std::string(s) != "dbus-daemon") running = false;
    }
    const auto lan = lanInterface();
    std::cout << "Desktop : " << (running ? "RUNNING" : "not fully running") << "\n";
    std::cout << "LAN IP  : " << (lan ? lan->ip + " (" + lan->name + ")" : "none") << "\n";
    const std::string resolved = livePid("mdns") ? mdnsProbe(1500) : "";
    std::cout << "mDNS    : " << kHostName
              << (resolved.empty() ? " not answering" : " -> " + resolved + " (local self-test)") << "\n";
    // Reports what was verified at launch; --gpu-test re-checks live.
    if (livePid("Xtigervnc") && !state["display"].empty()) {
        const bool virgl = state["gpu"] == "virgl";
        std::cout << "GPU     : " << (virgl ? "VirGL" : "llvmpipe (software)") << "  [" << state["renderer"]
                  << "]\n";
        if (virgl && !findVirglSocket())
            warn("the VirGL server has stopped: restart it in Termux, then --stop and --launch");
        if (lan) std::cout << "URL     : " << url(lan->ip, std::atoi(state["port"].c_str())) << "\n";
    } else {
        std::cout << "GPU     : n/a (desktop not running)\n";
    }
}

// Exit code: 0 VirGL works, 2 software only.
int gpuTest() {
    const auto socket = findVirglSocket();
    const bool temporary = !livePid("Xtigervnc");
    std::string display = loadState()["display"];
    Env env;
    if (temporary) {
        lock();
        if (!exists(vncPasswdPath())) die("not configured: run chroot-webdesk --config");
        const int n = freeDisplay();
        display = ":" + std::to_string(n);
        env = sessionEnv(display);
        if (socket) applyVirglEnv(env, *socket);
        else applySoftwareEnv(env);
        startXServer(n, 640, 480, env);
    } else {
        env = sessionEnv(display);
        if (socket) applyVirglEnv(env, *socket);
        else applySoftwareEnv(env);
    }
    env.erase(kSessionTag);
    std::string r = glxinfoRenderer(env);
    if (socket && !isVirgl(r)) {
        r = windowRenderer(env);
        if (isVirgl(r)) info("glxinfo -B fails under virpipe with this Mesa; checked with a GL window instead");
    }
    if (temporary) stopProcess("Xtigervnc");
    std::cout << "VirGL socket          : " << (socket ? *socket : "not found") << "\n"
              << "OpenGL renderer string: " << (r.empty() ? "(glxinfo failed)" : r) << "\n";
    if (socket && isVirgl(r)) return 0;
    warnVirglMissing();
    return 2;
}

}  // namespace wd
