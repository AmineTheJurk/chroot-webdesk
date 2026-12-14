#include "mdns.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <vector>

#include "common.hpp"

namespace wd {
namespace {

constexpr uint16_t kPort = 5353;
constexpr const char* kGroup = "224.0.0.251";
constexpr uint16_t kTypeA = 1, kTypeAAAA = 28, kTypeNSEC = 47, kTypeANY = 255;
using Bytes = std::vector<uint8_t>;

volatile sig_atomic_t g_stop = 0;
void onSignal(int) { g_stop = 1; }

void put16(Bytes& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v >> 8));
    b.push_back(static_cast<uint8_t>(v & 0xff));
}
uint16_t get16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }

void putName(Bytes& b, const std::string& name) {
    size_t start = 0;
    while (start < name.size()) {
        size_t dot = name.find('.', start);
        if (dot == std::string::npos) dot = name.size();
        b.push_back(static_cast<uint8_t>(dot - start));
        b.insert(b.end(), name.begin() + static_cast<long>(start), name.begin() + static_cast<long>(dot));
        start = dot + 1;
    }
    b.push_back(0);
}

// Reads a possibly compressed DNS name, bounds-checked. pos ends after the name.
bool readName(const uint8_t* d, size_t len, size_t& pos, std::string& out) {
    size_t p = pos;
    bool jumped = false;
    int hops = 0;
    out.clear();
    while (p < len) {
        const uint8_t n = d[p];
        if (n == 0) {
            if (!jumped) pos = p + 1;
            return true;
        }
        if ((n & 0xC0) == 0xC0) {
            if (p + 1 >= len || ++hops > 16) return false;
            if (!jumped) pos = p + 2;
            jumped = true;
            p = static_cast<size_t>(((n & 0x3F) << 8) | d[p + 1]);
            continue;
        }
        if ((n & 0xC0) || p + 1 + n > len || out.size() + n > 255) return false;
        if (!out.empty()) out += '.';
        out.append(reinterpret_cast<const char*>(d + p + 1), n);
        p += 1u + n;
    }
    return false;
}

// Header + optional echoed question + one A (or "no AAAA" NSEC) record.
Bytes buildReply(uint16_t id, uint16_t qtype, const in_addr& ip, uint32_t ttl, bool legacy) {
    Bytes r;
    put16(r, id);
    put16(r, 0x8400);  // response, authoritative
    put16(r, legacy ? 1 : 0);
    put16(r, 1);
    put16(r, 0);
    put16(r, 0);
    if (legacy) {
        putName(r, kHostName);
        put16(r, qtype);
        put16(r, 1);
    }
    putName(r, kHostName);
    const bool nsec = qtype == kTypeAAAA;
    put16(r, nsec ? kTypeNSEC : kTypeA);
    put16(r, legacy ? 1 : 0x8001);  // cache-flush only for multicast-style answers
    put16(r, static_cast<uint16_t>(ttl >> 16));
    put16(r, static_cast<uint16_t>(ttl & 0xffff));
    if (nsec) {
        Bytes rd;
        putName(rd, kHostName);
        rd.insert(rd.end(), {0, 1, 0x40});  // type bitmap: only A exists
        put16(r, static_cast<uint16_t>(rd.size()));
        r.insert(r.end(), rd.begin(), rd.end());
    } else {
        put16(r, 4);
        const auto* b = reinterpret_cast<const uint8_t*>(&ip.s_addr);
        r.insert(r.end(), b, b + 4);
    }
    return r;
}

sockaddr_in groupAddr() {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(kPort);
    inet_pton(AF_INET, kGroup, &a.sin_addr);
    return a;
}

void sendTo(int s, const Bytes& b, const sockaddr_in& to) {
    if (sendto(s, b.data(), b.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to) < 0)
        warn(std::string("mDNS send: ") + std::strerror(errno));
}

}  // namespace

int runMdnsResponder() {
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    const int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) die(std::string("mDNS socket: ") + std::strerror(errno));
    const int one = 1, ttl = 255;
    // Android runs its own mDNS listener, so the port has to be shared.
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, &one, sizeof one);
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_port = htons(kPort);
    if (bind(s, reinterpret_cast<sockaddr*>(&any), sizeof any) != 0)
        die(std::string("mDNS bind 5353: ") + std::strerror(errno));

    std::string joinedIp;
    ip_mreqn joined{};
    in_addr ip{};
    time_t lastCheck = 0;
    uint8_t buf[9000];

    while (!g_stop) {
        // Follow Wi-Fi changes: rejoin and re-announce when the address changes.
        if (time(nullptr) - lastCheck >= 5) {
            lastCheck = time(nullptr);
            const auto lan = lanInterface();
            const std::string now = lan ? lan->ip : "";
            if (now != joinedIp) {
                if (!joinedIp.empty()) setsockopt(s, IPPROTO_IP, IP_DROP_MEMBERSHIP, &joined, sizeof joined);
                joinedIp.clear();
                if (lan) {
                    joined = ip_mreqn{};
                    inet_pton(AF_INET, kGroup, &joined.imr_multiaddr);
                    inet_pton(AF_INET, lan->ip.c_str(), &joined.imr_address);
                    joined.imr_ifindex = static_cast<int>(lan->index);
                    if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &joined, sizeof joined) == 0) {
                        setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &joined, sizeof joined);
                        inet_pton(AF_INET, lan->ip.c_str(), &ip);
                        joinedIp = now;
                        sendTo(s, buildReply(0, kTypeA, ip, 120, false), groupAddr());
                        info("mDNS: " + std::string(kHostName) + " -> " + now + " on " + lan->name);
                    } else {
                        warn(std::string("mDNS join: ") + std::strerror(errno));
                    }
                }
            }
        }

        pollfd p{s, POLLIN, 0};
        if (poll(&p, 1, 1000) <= 0 || joinedIp.empty()) continue;
        sockaddr_in from{};
        socklen_t fromLen = sizeof from;
        const ssize_t n = recvfrom(s, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n < 12) continue;
        const size_t len = static_cast<size_t>(n);
        if (buf[2] & 0x80) continue;  // a response, not a query
        const uint16_t id = get16(buf), questions = get16(buf + 4);
        const bool legacy = ntohs(from.sin_port) != kPort;  // one-shot resolver
        size_t pos = 12;
        for (uint16_t q = 0; q < questions; ++q) {
            std::string name;
            if (!readName(buf, len, pos, name) || pos + 4 > len) break;
            const uint16_t type = get16(buf + pos), cls = get16(buf + pos + 2);
            pos += 4;
            if (strcasecmp(name.c_str(), kHostName) != 0 || (cls & 0x7FFF) != 1) continue;
            if (type != kTypeA && type != kTypeAAAA && type != kTypeANY) continue;
            const Bytes reply = buildReply(legacy ? id : 0, type, ip, legacy ? 10 : 120, legacy);
            const bool unicast = legacy || (cls & 0x8000);
            sendTo(s, reply, unicast ? from : groupAddr());
        }
    }
    if (!joinedIp.empty()) sendTo(s, buildReply(0, kTypeA, ip, 0, false), groupAddr());  // goodbye
    close(s);
    return 0;
}

std::string mdnsProbe(int timeoutMs) {
    const auto lan = lanInterface();
    if (!lan) return "";
    const int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return "";
    in_addr local{};
    inet_pton(AF_INET, lan->ip.c_str(), &local);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &local, sizeof local);
    Bytes q;
    for (uint16_t v : {0x5744, 0, 1, 0, 0, 0}) put16(q, v);
    putName(q, kHostName);
    put16(q, kTypeA);
    put16(q, 1);
    sendTo(s, q, groupAddr());
    std::string result;
    pollfd p{s, POLLIN, 0};
    uint8_t buf[1500];
    if (poll(&p, 1, timeoutMs) > 0) {
        const ssize_t n = recv(s, buf, sizeof buf, 0);
        // Our reply ends with the 4-byte address.
        if (n > 16 && get16(buf) == 0x5744) {
            char out[INET_ADDRSTRLEN];
            if (inet_ntop(AF_INET, buf + n - 4, out, sizeof out)) result = out;
        }
    }
    close(s);
    return result;
}

}  // namespace wd
