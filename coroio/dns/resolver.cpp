#include "resolver.hpp"
#include <coroio/socket.hpp>
#include <coroio/sockutils.hpp>
#include <coroio/promises.hpp>
#include <coroio/print_failure.hpp>
#ifdef __linux__
#include <coroio/backends/uring.hpp>
#endif
#include <cerrno>
#include <string_view>
#include <system_error>
#include <utility>
#include <fstream>

namespace NNet {

namespace {

// Based on https://w3.cs.jmu.edu/kirkpams/OpenCSF/Books/csf/html/UDPSockets.html

struct TDnsHeader {
    uint16_t xid = 0;      /* Randomly chosen identifier */
    uint16_t flags = 0;    /* Bit-mask to indicate request/response */
    uint16_t qdcount = 0;  /* Number of questions */
    uint16_t ancount = 0;  /* Number of answers */
    uint16_t nscount = 0;  /* Number of authority records */
    uint16_t arcount = 0;  /* Number of additional records */
} __attribute__((__packed__));

struct TDnsQuestion {
    char* name;        /* Pointer to the domain name in memory */
    uint16_t dnstype;  /* The QTYPE (1 = A) */
    uint16_t dnsclass; /* The QCLASS (1 = IN) */
} __attribute__((__packed__));

struct TDnsRecordA {
    uint16_t type;
    uint16_t clazz;
    uint32_t ttl;
    uint16_t length;
//    char addr[0];
} __attribute__((packed));

static_assert(sizeof(TDnsRecordA) == 10);

void CreatePacket(const std::string& name, EDNSType type, char* packet, int* size, uint16_t xid)
{
    TDnsHeader header = {
        .xid = htons(xid),
        .flags = htons(0x0100), /* Q=0, RD=1 */
        .qdcount = htons(1) /* Sending 1 question */
    };

    std::string query; query.resize(name.size() + 2);
    TDnsQuestion question = {
        .name = &query[0],
        .dnstype = htons (static_cast<uint16_t>(type)),  /* QTYPE 1=A */
        .dnsclass = htons (1), /* QCLASS 1=IN */
    };

    memcpy (question.name + 1, &name[0], name.size());
    uint8_t* prev = (uint8_t*) question.name;
    uint8_t count = 0; /* Used to count the bytes in a field */

    /* Traverse through the name, looking for the . locations */
    for (size_t i = 0; i < name.size(); i++)
    {
        /* A . indicates the end of a field */
        if (name[i] == '.') {
            /* Copy the length to the byte before this field, then
            update prev to the location of the . */
            *prev = count;
            prev = (uint8_t*)question.name + i + 1;
            count = 0;
        }
        else {
            count++;
        }
    }
    *prev = count;

    size_t packetlen = sizeof (header) + name.size() + 2 +
        sizeof (question.dnstype) + sizeof (question.dnsclass);
    assert(packetlen <= 4096);
    *size = packetlen;

    uint8_t *p = (uint8_t *)packet;

    /* Copy the header first */
    memcpy (p, &header, sizeof (header));
    p += sizeof (header);

    /* Copy the question name, QTYPE, and QCLASS fields */
    memcpy(p, question.name, name.size() + 1);
    p += name.size() + 2; /* includes 0 octet for end */
    memcpy(p, &question.dnstype, sizeof (question.dnstype));
    p += sizeof (question.dnstype);
    memcpy(p, &question.dnsclass, sizeof (question.dnsclass));
}

void ParsePacket(uint16_t* xid, std::vector<TAddress>& addresses, char* buf, ssize_t size) {
    TDnsHeader* header = (TDnsHeader*)(&buf[0]);
    *xid = ntohs(header->xid);
    if ((ntohs (header->flags) & 0xf) != 0) {
        throw std::runtime_error("Resolver Error");
    }
    uint8_t* startOfName = (uint8_t*)(&buf[0] + sizeof (TDnsHeader));
    uint8_t fragmentSize = 0;
    uint8_t* p = startOfName; size -= p - (uint8_t*)buf; if (size <= 0) { throw std::runtime_error("Not enough data"); }

    while (*p != 0)
    {
        /* Restore the dot in the name and advance to next length */
        fragmentSize = *p + 1;
        *p = '.';
        p += fragmentSize; size -= fragmentSize; if (size <= 0) { throw std::runtime_error("Not enough data"); }
    }

    addresses.reserve(ntohs(header->ancount));
    if (ntohs(header->ancount) == 0) {
        return;
    }
    p += 5; size -= 5; if (size <= 0) { throw std::runtime_error("Not enough data"); }
    for (int i = 0; i < ntohs (header->ancount); i++)
    {
        uint16_t compression; memcpy(&compression, p, 2);
        p += 2; size -= 2; if (size <= 0) { throw std::runtime_error("Not enough data"); }
        if (! ((ntohs(compression) & 0xC000) == 0xC000)) {
            // skip full name
            while (*p) {
                p++; size--; if (size <= 0) { throw std::runtime_error("Not enough data"); }
            }
            p++; size--; if (size <= 0) { throw std::runtime_error("Not enough data"); }
        }

        TDnsRecordA* record = (TDnsRecordA*)p;

        auto addrLen = ntohs(record->length);
        if (addrLen == 4) {
            sockaddr_in addr;
            addr.sin_port = 0,
            addr.sin_family = AF_INET;
            memcpy(&addr.sin_addr, record+1, sizeof(in_addr));
            addresses.emplace_back(TAddress{addr});
        } else if (addrLen == 16) {
            sockaddr_in6 addr;
            addr.sin6_port = 0,
            addr.sin6_family = AF_INET6;
            memcpy(&addr.sin6_addr, record+1, sizeof(in6_addr));
            addresses.emplace_back(TAddress{addr});
        }
        p += sizeof(TDnsRecordA);
        p += addrLen;
        size -= sizeof(TDnsRecordA); size -= addrLen; if (size < 0) { throw std::runtime_error("Not enough data"); }
    }
}

// Prints the socket error being handled; true if the task may go on. Only an error of one datagram,
// e.g. the ICMP port unreachable of an earlier query, is reported once and leaves the socket usable.
// Another one may persist: every backend throws it before suspending, so the receiver would spin.
bool ReportSocketError(const std::system_error& ex, const std::string& where) {
    NDetail::PrintFailure("TResolver", where.c_str(), std::current_exception());
    switch (ex.code().value()) {
#ifdef _WIN32
    // How Windows reports the ICMP errors of UDP datagrams
    case WSAECONNRESET:
    case WSAENETRESET:
    case WSAEHOSTUNREACH:
    case WSAENETUNREACH:
#else
    case ECONNREFUSED:
    case EHOSTUNREACH:
    case ENETUNREACH:
    case EHOSTDOWN:
    case ENETDOWN:
#endif
        return true;
    default:
        return false;
    }
}

// Suspends until the coroutine is resumed or the deadline passes; true at the deadline.
// A coroutine destroyed while it waits removes its timer.
struct TSuspendUntil {
    ~TSuspendUntil() {
        if (Poller) {
            Poller->RemoveTimer(TimerId, Deadline);
        }
    }

    bool await_ready() {
        return false;
    }

    void await_suspend(std::coroutine_handle<> h) {
        TimerId = Poller->AddTimer(Deadline, h);
    }

    bool await_resume() {
        return std::exchange(Poller, nullptr)->RemoveTimer(TimerId, Deadline);
    }

    TPollerBase* Poller;
    TTime Deadline;
    unsigned TimerId = 0;
};

} // namespace

TResolvConf::TResolvConf(const std::string& fn)
{
    std::ifstream input(fn);
    Load(input);
}

TResolvConf::TResolvConf(std::istream& input) {
    Load(input);
}

void TResolvConf::Load(std::istream& input) {
    for (std::string line; getline(input, line);) {
        std::vector<std::string> tokens;
        const char* sep = " ";
        for (char* tok = strtok(line.data(), sep); tok; tok = strtok(nullptr, sep)) {
            tokens.push_back(tok);
        }
        if (tokens.size() == 2 && tokens[0] == "nameserver") {
            auto addr = TAddress{tokens[1], 53};
            Nameservers.emplace_back(std::move(addr));
        }
    }

    if (Nameservers.empty()) {
        Nameservers.emplace_back(TAddress{"127.0.0.1", 53});
    }
}

TResolver::~TResolver()
{ }

TFuture<void> TResolver::SenderTask() {
    co_await Socket.Connect(DnsAddr);
    char buf[512];
    while (true) {
        while (AddResolveQueue.empty()) {
            SenderSuspended = co_await Self();
            co_await std::suspend_always{};
        }
        SenderSuspended = {};
        auto req = AddResolveQueue.front(); AddResolveQueue.pop();
        int len;
        memset(buf, 0, sizeof(buf));
        Inflight[Xid] = req;
        CreatePacket(req.Name, req.Type, buf, &len, Xid);
        Xid = 1 + (Xid + 1) % 65535;
        try {
            co_await TByteWriter(Socket).Write(buf, len);
        } catch (const std::system_error& ex) {
            // The request is not sent and times out
            if (!ReportSocketError(ex, "sending to " + DnsAddr.ToString())) {
                throw;
            }
        }
    }
    co_return;
}

// Called from a suspended task: a waiter may destroy the waiters after it, or the resolver and its tasks
void TResolver::ResumeWaiters(TResolveResult&& result, const TResolveRequest& req, const bool& alive) {
    auto maybeWaiting = WaitingAddrs.find(req);
    if (maybeWaiting != WaitingAddrs.end()) {
        Results[req] = std::move(result);
        auto handles = std::move(maybeWaiting->second.Handles);
        WaitingAddrs.erase(maybeWaiting);
        for (auto it = handles.begin(); alive && it != handles.end(); ++it) {
            if (auto h = it->lock()) {
                h->resume();
            }
        }
    }
}

TFuture<void> TResolver::ReceiverTask() {
    char buf[512];
    while (true) {
        ssize_t size = 0;
        try {
            size = co_await Socket.ReadSome(buf, sizeof(buf));
        } catch (const std::system_error& ex) {
            // The query the error belongs to times out
            if (!ReportSocketError(ex, "reading from " + DnsAddr.ToString())) {
                throw;
            }
            continue;
        }
        if (size < 0) {
            continue;
        }
        if (size < static_cast<int>(sizeof(TDnsHeader))) {
            continue;
        }

        std::vector<TAddress> addresses;
        std::exception_ptr exception;
        uint16_t xid;
        try {
            ParsePacket(&xid, addresses, buf, size);
        } catch (const std::exception& ex) {
            exception = std::current_exception();
        }

        co_await TSuspendedCall{[&](const bool& alive) {
            ResumeWaiters(TResolveResult {
                .Addresses = std::move(addresses),
                .Exception = exception
            }, Inflight[xid], alive);
        }};
    }
    co_return;
}

void TResolver::ResumeSender() {
    if (SenderSuspended) {
        SenderSuspended.resume();
    }
}

TFuture<std::vector<TAddress>> TResolver::Resolve(const std::string& hostname, EDNSType type, TTime deadline) {
    auto handle = std::make_shared<std::coroutine_handle<>>(co_await Self());
    if (type == EDNSType::DEFAULT) {
        type = DefaultType;
    }

    TResolveRequest req = {.Name = hostname, .Type = type};

    const auto now = TClock::now();
    const auto limit = now + std::chrono::seconds(2);
    auto& waiting = WaitingAddrs[req];
    std::erase_if(waiting.Handles, [](const auto& h) { return h.expired(); });
    // A query that nobody waits for or that is 2 s old may be lost: send a new one
    if (waiting.Handles.empty() || waiting.QueryDeadline <= now) {
        waiting.QueryDeadline = limit;
        Results[req].Retries = 5;
        AddResolveQueue.emplace(req);
    }
    waiting.Handles.emplace_back(handle);
    ResumeSender();
    if (co_await TSuspendUntil{Poller, std::min(deadline, limit)}) {
        throw std::system_error(std::make_error_code(std::errc::timed_out));
    }
    auto& result = Results[req];
    if (result.Exception) {
        std::rethrow_exception(result.Exception);
    }
    co_return result.Addresses;
}

THostPort::THostPort(const std::string& hostPort) {
    auto pos = hostPort.rfind(':');
    if (pos == std::string::npos) {
        throw std::runtime_error("Cannot parse hostPort");
    }
}

THostPort::THostPort(const std::string& host, int port)
    : Host(host)
    , Port(port)
{ }

} // namespace NNet
