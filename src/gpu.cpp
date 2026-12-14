#include "gpu.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <sstream>
#include <vector>

namespace wd {
namespace {

bool acceptsConnections(const std::string& path) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) return false;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) return false;
    std::strcpy(a.sun_path, path.c_str());
    const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;
    const bool ok = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;  // stale files fail here
    close(s);
    return ok;
}

}  // namespace

std::optional<std::string> findVirglSocket() {
    std::vector<std::string> candidates;
    const Env env = currentEnv();
    if (const auto it = env.find("VTEST_SOCKET_NAME"); it != env.end()) candidates.push_back(it->second);
    for (const char* p : {"/tmp/.virgl_test", "/tmp/virgl_test", "/tmp/.virgl_test_server",
                          "/tmp/virgl_test_server"})
        candidates.emplace_back(p);
    for (const auto& c : candidates)
        if (acceptsConnections(c)) return c;
    return std::nullopt;
}

void applyVirglEnv(Env& env, const std::string& socket) {
    env["GALLIUM_DRIVER"] = "virpipe";
    env["MESA_GL_VERSION_OVERRIDE"] = "4.3";
    env["VTEST_SOCKET_NAME"] = socket;
    env["LIBGL_ALWAYS_SOFTWARE"] = "1";  // virpipe lives in Mesa's software-winsys loader path
}

void applySoftwareEnv(Env& env) {
    env.erase("MESA_GL_VERSION_OVERRIDE");
    env.erase("VTEST_SOCKET_NAME");
    env["GALLIUM_DRIVER"] = "llvmpipe";
    env["LIBGL_ALWAYS_SOFTWARE"] = "1";
}

namespace {
std::string valueAfter(const std::string& text, const std::string& key, char sep) {
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (line.rfind(key, 0) != 0) continue;
        const auto at = line.find_first_not_of(std::string(" ") + sep, key.size());
        return at == std::string::npos ? "" : line.substr(at);
    }
    return "";
}
}  // namespace

std::string glxinfoRenderer(const Env& env) {
    const Result r = run({"glxinfo", "-B"}, env, true, 20);  // a wedged server must not hang us
    return r.code == 0 ? valueAfter(r.out, "OpenGL renderer string", ':') : "";
}

// Some Mesa releases abort glxinfo with BadMatch (X_GetImage) under virpipe because it uses a
// hidden window, while ordinary visible GL windows work. glxgears shows one briefly.
std::string windowRenderer(const Env& env) {
    const Result r = run({"stdbuf", "-oL", "glxgears", "-info"}, env, true, 15, "", "GL_VERSION");
    return valueAfter(r.out, "GL_RENDERER", '=');
}

bool isVirgl(const std::string& renderer) {
    std::string low = renderer;
    std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return std::tolower(c); });
    return low.find("virgl") != std::string::npos;
}

void warnVirglMissing() {
    warn("VirGL is not available: using llvmpipe (software rendering).");
    warn("In a Termux (non-root) session, run:  virgl_test_server_android &");
    warn("then --stop and --launch again. Termux's $PREFIX/tmp must be bind-mounted on /tmp.");
}

}  // namespace wd
