// Minimal mDNS responder for a single host name (A records).
#pragma once
#include <string>

namespace wd {
int runMdnsResponder();                     // daemon loop, returns on SIGTERM
std::string mdnsProbe(int timeoutMs);       // resolves kHostName over multicast; "" if no answer
}
