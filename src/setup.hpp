// --config and --passwd.
#pragma once
#include <string>

namespace wd {
void configure();
void changePassword();
std::string storedPassword();
std::string vncPasswdPath();
void joinInetGroup();  // adds aid_inet to the current process so children can use the network
}
