#include "setup.hpp"

#include <fcntl.h>
#include <grp.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>

#include "common.hpp"

namespace fs = std::filesystem;

namespace wd {
namespace {

constexpr gid_t kInetGid = 3003;

// /etc/group is read directly: NSS lookups are unreliable in a statically linked binary.
// Returns the name of the group with this GID, or "".
std::string groupName(gid_t gid) {
    std::istringstream in(readFile("/etc/group"));
    for (std::string line; std::getline(in, line);) {
        std::istringstream fields(line);
        std::string name, pw, id;
        if (std::getline(fields, name, ':') && std::getline(fields, pw, ':') && std::getline(fields, id, ':') &&
            id == std::to_string(gid))
            return name;
    }
    return "";
}

std::string home() { return currentEnv()["HOME"]; }
std::string vncDir() { return home() + "/.vnc"; }
std::string plainPath() { return vncDir() + "/webdesk-password.txt"; }

void must(const Argv& argv, const Env& env) {
    const Result r = run(argv, env, false);
    if (r.code != 0) die(argv[0] + " " + (argv.size() > 1 ? argv[1] : "") + " failed (exit " + std::to_string(r.code) + ")");
}

void fixAndroidPermissions() {
    info("configuring Android network permissions (aid_inet, GID 3003)");
    const Env env = currentEnv();
    std::string name = groupName(kInetGid);
    if (name.empty()) {
        if (("\n" + readFile("/etc/group")).find("\naid_inet:") != std::string::npos) must({"groupmod", "-g", "3003", "aid_inet"}, env);
        else must({"groupadd", "-g", "3003", "aid_inet"}, env);
        name = "aid_inet";
    }
    must({"usermod", "-a", "-G", name, "root"}, env);
    makeDir("/etc/apt/apt.conf.d");
    writeFile("/etc/apt/apt.conf.d/01android", "APT::Sandbox::User \"root\";\n");

    // Android has no resolv.conf to inherit, and Ubuntu's default is a dangling systemd symlink.
    if (readFile("/etc/resolv.conf").find("nameserver") == std::string::npos) {
        info("writing /etc/resolv.conf (1.1.1.1, 8.8.8.8)");
        unlink("/etc/resolv.conf");
        writeFile("/etc/resolv.conf", "nameserver 1.1.1.1\nnameserver 8.8.8.8\n");
    }
}

void installPackages() {
    Env env = currentEnv();
    env["DEBIAN_FRONTEND"] = "noninteractive";
    info("apt-get update");
    must({"apt-get", "update"}, env);
    info("installing packages (several hundred MB, this takes a while)");
    // The last line is vncpasswd and dbus-daemon, which recent Ubuntu splits out.
    must({"apt-get", "install", "-y", "-o", "Dpkg::Options::=--force-confold",
          "lxqt-core", "openbox", "pcmanfm-qt", "qterminal", "dbus-x11", "tigervnc-standalone-server",
          "novnc", "websockify", "mesa-utils", "libgl1-mesa-dri", "x11-xserver-utils",
          "tigervnc-tools", "dbus"},
         env);
    must({"dbus-uuidgen", "--ensure=/etc/machine-id"}, env);
    makeDir("/var/lib/dbus");
    if (!exists("/var/lib/dbus/machine-id")) fs::copy_file("/etc/machine-id", "/var/lib/dbus/machine-id");
}

void writeDesktopConfig() {
    makeDir(vncDir(), 0700);
    info("writing " + vncDir() + "/xstartup");
    // Requested as a file; it is generated here, not shipped with the tool.
    writeFile(vncDir() + "/xstartup",
              "#!/bin/sh\n"
              "unset SESSION_MANAGER DBUS_SESSION_BUS_ADDRESS\n"
              "exec dbus-launch --exit-with-session startlxqt\n",
              0755);

    const std::string lxqt = home() + "/.config/lxqt";
    makeDir(lxqt);
    const std::string conf = lxqt + "/session.conf";
    std::istringstream in(readFile(conf));
    std::string out;
    bool general = false, set = false;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("window_manager=", 0) == 0) continue;
        out += line + "\n";
        if (line == "[General]") {
            out += "window_manager=openbox\n";
            general = set = true;
        }
    }
    if (!general && !set) out += "[General]\nwindow_manager=openbox\n";
    writeFile(conf, out);

    const std::string autostart = home() + "/.config/autostart";
    makeDir(autostart);
    for (const char* name : {"picom", "compton"})
        writeFile(autostart + "/" + name + ".desktop",
                  std::string("[Desktop Entry]\nType=Application\nName=") + name + "\nHidden=true\n");
}

// Own web root: symlinks to the packaged noVNC plus our index.html, so upgrades stay clean.
void setupWebRoot() {
    info("preparing noVNC web root (auto-connect, remote resize)");
    if (!exists(std::string(kNovncDir) + "/vnc.html")) die("noVNC not found in " + std::string(kNovncDir));
    const std::string www = std::string(kShareDir) + "/www";
    fs::remove_all(www);
    makeDir(www);
    for (const auto& entry : fs::directory_iterator(kNovncDir)) {
        const std::string n = entry.path().filename().string();
        if (n != "index.html") fs::create_symlink(entry.path(), www + "/" + n);
    }
    writeFile(www + "/index.html",
              "<!doctype html><meta charset=\"utf-8\"><title>chroot-webdesk</title>\n"
              "<meta http-equiv=\"refresh\" content=\"0;url=vnc.html?autoconnect=true&amp;resize=remote&amp;reconnect=true\">\n"
              "<a href=\"vnc.html?autoconnect=true&amp;resize=remote\">Open desktop</a>\n");
}

void storePassword(const std::string& pw) {
    if (pw.size() < 6) die("VNC password needs at least 6 characters");
    const std::string used = pw.substr(0, 8);
    if (pw.size() > 8) warn("VNC only uses the first 8 characters");
    makeDir(vncDir(), 0700);
    // vncpasswd -f turns stdin into the obfuscated format on stdout.
    const Result r = run({"vncpasswd", "-f"}, currentEnv(), true, 10, used + "\n");
    if (r.code != 0 || r.out.empty()) die("vncpasswd failed (run --config first)");
    writeFile(vncPasswdPath(), r.out, 0600);
    writeFile(plainPath(), used + "\n", 0600);  // the banner has to show it
}

std::string randomPassword() {
    const std::string set = "abcdefghjkmnpqrstuvwxyzABCDEFGHJKMNPQRSTUVWXYZ23456789";
    const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) die("cannot open /dev/urandom");
    std::string pw;
    while (pw.size() < 8) {
        unsigned char c = 0;
        if (read(fd, &c, 1) != 1) die("cannot read /dev/urandom");
        if (c < 256 - 256 % set.size()) pw += set[c % set.size()];
    }
    close(fd);
    return pw;
}

std::string promptHidden(const std::string& label) {
    std::cout << label << std::flush;
    termios old{};
    tcgetattr(STDIN_FILENO, &old);
    termios quiet = old;
    quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);
    std::string s;
    std::getline(std::cin, s);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
    std::cout << "\n";
    return s;
}

}  // namespace

std::string vncPasswdPath() { return vncDir() + "/passwd"; }

std::string storedPassword() {
    std::string s = readFile(plainPath());
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

void joinInetGroup() {
    if (groupName(kInetGid).empty()) return;
    // usermod only affects new logins; this covers the running process and its children.
    gid_t groups[64];
    int n = getgroups(63, groups);
    if (n < 0) return;
    for (int i = 0; i < n; ++i)
        if (groups[i] == kInetGid) return;
    groups[n++] = kInetGid;
    if (setgroups(static_cast<size_t>(n), groups) != 0) warn("could not join aid_inet");
}

void configure() {
    fixAndroidPermissions();
    joinInetGroup();
    installPackages();
    writeDesktopConfig();
    setupWebRoot();
    if (!exists(vncPasswdPath()) || storedPassword().empty()) {
        const std::string pw = randomPassword();
        storePassword(pw);
        info("generated VNC password: " + pw);
    }
    info("configuration complete. Next: chroot-webdesk --launch");
}

void changePassword() {
    std::string pw = currentEnv()["CHROOT_WEBDESK_PASSWORD"];
    if (pw.empty()) {
        if (isatty(STDIN_FILENO)) {
            pw = promptHidden("New VNC password (6-8 chars): ");
            if (pw != promptHidden("Repeat: ")) die("passwords do not match");
        } else {
            std::getline(std::cin, pw);
        }
    }
    storePassword(pw);
    info("VNC password updated (applies to new connections)");
}

}  // namespace wd
