// VirGL socket detection and renderer verification.
#pragma once
#include <optional>
#include <string>

#include "common.hpp"

namespace wd {
std::optional<std::string> findVirglSocket();      // only returns a socket that accepts connections
void applyVirglEnv(Env& env, const std::string& socket);
void applySoftwareEnv(Env& env);
std::string glxinfoRenderer(const Env& env);       // "" if glxinfo fails; env needs DISPLAY
std::string windowRenderer(const Env& env);        // same, asked from a real (mapped) GL window
bool isVirgl(const std::string& renderer);
void warnVirglMissing();
}
