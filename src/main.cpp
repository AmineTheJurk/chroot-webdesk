// chroot-webdesk: LXQt desktop in an Android chroot, served to a browser over noVNC.
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <iostream>
#include <string>

#include "common.hpp"
#include "desktop.hpp"
#include "mdns.hpp"
#include "setup.hpp"

namespace {

void usage() {
    std::cout << "Usage: chroot-webdesk <command>\n"
                 "  --config                              install and configure everything\n"
                 "  --launch [--res 1280x720] [--port 80] start the desktop\n"
                 "  --stop                                stop it\n"
                 "  --status                              show processes, IP, mDNS, GPU\n"
                 "  --gpu-test                            print the OpenGL renderer\n"
                 "  --passwd                              set the VNC password (prompt, stdin,\n"
                 "                                        or CHROOT_WEBDESK_PASSWORD)\n";
}

}  // namespace

int main(int argc, char** argv) {
    wd::sanitizeEnvironment();
    umask(022);
    const std::string cmd = argc > 1 ? argv[1] : "--help";
    try {
        if (cmd == "--help" || cmd == "-h") {
            usage();
            return 0;
        }
        if (geteuid() != 0) wd::die("must run as root inside the chroot");
        if (cmd == "--mdns-daemon") return wd::runMdnsResponder();

        int w = 1280, h = 720, port = 80;
        for (int i = 2; i < argc; ++i) {
            const std::string a = argv[i];
            char extra = 0;
            if (cmd == "--launch" && a == "--res" && i + 1 < argc) {
                if (std::sscanf(argv[++i], "%dx%d%c", &w, &h, &extra) != 2 || w < 320 || h < 240 ||
                    w > 7680 || h > 4320)
                    wd::die("--res expects WIDTHxHEIGHT, e.g. 1280x720");
            } else if (cmd == "--launch" && a == "--port" && i + 1 < argc) {
                if (std::sscanf(argv[++i], "%d%c", &port, &extra) != 1 || port < 1 || port > 65535)
                    wd::die("--port expects 1-65535");
            } else {
                wd::die("unknown argument: " + a);
            }
        }

        if (cmd == "--config") wd::configure();
        else if (cmd == "--launch") wd::launch(w, h, port);
        else if (cmd == "--stop") wd::stop();
        else if (cmd == "--status") wd::status();
        else if (cmd == "--gpu-test") return wd::gpuTest();
        else if (cmd == "--passwd") wd::changePassword();
        else {
            usage();
            return 1;
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[x] " << e.what() << std::endl;
        return 1;
    }
}
