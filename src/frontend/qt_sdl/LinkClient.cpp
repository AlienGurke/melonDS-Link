/*
    melonDS Link - PC side client, see LinkClient.h
*/

#include "LinkClient.h"
#include <random>
#include <QDateTime>
#include "LinkActivity.h"
#include "LinkActivitySync.h"
#include "LinkLang.h"
#include "LinkPacing.h"
#include "LinkSession.h"
#include "lz4/lz4.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <qos2.h>
#include <mmsystem.h>
typedef SOCKET sock_t;
#define LINK_INVALID_SOCK INVALID_SOCKET
#define closesock closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
typedef int sock_t;
#define LINK_INVALID_SOCK (-1)
#define closesock close
#endif

namespace Link
{

static std::atomic<uint32_t> g_mutedNotes { 0 };

bool NoteShown(Note n)
{
    return n == Note::Always || !(g_mutedNotes.load() & (1u << (int)n));
}

void SetNoteShown(Note n, bool shown)
{
    if (shown) g_mutedNotes &= ~(1u << (int)n);
    else g_mutedNotes |= (1u << (int)n);
}

namespace
{

int64_t nowMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void netInit()
{
#ifdef _WIN32
    static bool done = false;
    if (!done)
    {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        done = true;
    }
#endif
}

void setNonBlocking(sock_t s, bool nb)
{
#ifdef _WIN32
    u_long mode = nb ? 1 : 0;
    ioctlsocket(s, FIONBIO, &mode);
#else
    int flags = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, nb ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
#endif
}

// wait until socket is readable (dir=0) or writable (dir=1)
bool waitSock(sock_t s, int dir, int timeoutMs)
{
#ifdef _WIN32
    WSAPOLLFD p = {};
    p.fd = s;
    p.events = dir ? POLLWRNORM : POLLRDNORM;
    return WSAPoll(&p, 1, timeoutMs) > 0;
#else
    pollfd p = {};
    p.fd = s;
    p.events = dir ? POLLOUT : POLLIN;
    return poll(&p, 1, timeoutMs) > 0;
#endif
}

bool resolve(const std::string& host, uint16_t port, sockaddr_in& out)
{
    addrinfo hints = {};
    hints.ai_family = AF_INET;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
    out = *reinterpret_cast<sockaddr_in*>(res->ai_addr);
    out.sin_port = htons(port);
    freeaddrinfo(res);
    return true;
}

// waitSock in short slices, so a disconnect (`abort`) does not wait for the whole timeout
bool waitSockAbort(sock_t s, int dir, int timeoutMs, const std::atomic<bool>* abort)
{
    if (!abort) return waitSock(s, dir, timeoutMs);
    for (int left = timeoutMs; left > 0; left -= 100)
    {
        if (abort->load()) return false;
        if (waitSock(s, dir, std::min(left, 100))) return true;
    }
    return false;
}

// the last time anything went over the TCP connection (either way): with the last input packet
// the sign of life of the 3DS, see the main loop
std::atomic<int64_t> lastTcpMs { 0 };

bool sendAll(sock_t s, const void* buf, size_t len, int timeoutMs = 5000, const std::atomic<bool>* abort = nullptr)
{
    const char* p = static_cast<const char*>(buf);
    while (len > 0)
    {
        if (!waitSockAbort(s, 1, timeoutMs, abort)) return false;
        int n = send(s, p, (int)len, 0);
        if (n <= 0) return false;
        p += n;
        len -= n;
    }
    return true;
}

std::string strf(const char* f, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof(buf), f, ap);
    va_end(ap);
    return buf;
}

void log(const std::string& line)
{
    Session::Log(line);
}

// Waits until `due` without spinning a core all the time: sleeps until shortly before it
// (the OS wakes a bit late: on Windows ~1 ms even with the 1 ms timer), the rest by yielding
template <class Abort>
void paceUntil(std::chrono::steady_clock::time_point due, Abort abort)
{
    using namespace std::chrono;
#ifdef _WIN32
    constexpr auto margin = microseconds(1200);
#else
    constexpr auto margin = microseconds(300);
#endif
    auto now = steady_clock::now();
#ifdef _WIN32
    // A high resolution timer of this thread's own, not timeBeginPeriod(1): that changes the
    // timer of the whole program (in Azahar-Link the game's window then went black for a
    // frame now and then, 10./11.12.)
    thread_local struct PaceTimer
    {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        ~PaceTimer() { if (h) CloseHandle(h); }
    } timer;
    if (due - now > margin + microseconds(200) && !abort() && timer.h)
    {
        LARGE_INTEGER rel;   // negative: relative, in 100 ns
        rel.QuadPart = -(LONGLONG)(duration_cast<nanoseconds>(due - margin - now).count() / 100);
        if (SetWaitableTimer(timer.h, &rel, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer.h, INFINITE);
    }
#else
    if (due - now > margin + microseconds(200) && !abort()) std::this_thread::sleep_until(due - margin);
#endif
    while (steady_clock::now() < due && !abort())
        std::this_thread::yield();
}

bool recvAll(sock_t s, void* buf, size_t len, int timeoutMs = 10000, const std::atomic<bool>* abort = nullptr)
{
    char* p = static_cast<char*>(buf);
    while (len > 0)
    {
        if (!waitSockAbort(s, 0, timeoutMs, abort)) return false;
        int n = recv(s, p, (int)len, 0);
        if (n <= 0) return false;
        lastTcpMs = nowMs();
        p += n;
        len -= n;
    }
    return true;
}

}

// Helper threads that stay (a frame's BC1 tiles were spread over threads made for each
// frame). Run(fn) calls fn(w) for w = 0 .. Workers()-1 - 0 in the caller's thread - and
// returns when all are done. One caller at a time (the video thread).
class TilePool
{
public:
    explicit TilePool(unsigned helpers) : helpers(helpers)
    {
        for (unsigned i = 0; i < helpers; i++) threads.emplace_back([this, i] { loop(i + 1); });
    }
    ~TilePool()
    {
        {
            std::lock_guard<std::mutex> lock(m);
            quit = true;
        }
        cv.notify_all();
        for (auto& t : threads) t.join();
    }
    unsigned Workers() const { return helpers + 1; }
    void Run(const std::function<void(unsigned)>& fn)
    {
        {
            std::lock_guard<std::mutex> lock(m);
            job = &fn;
            remaining = helpers;
            gen++;
        }
        cv.notify_all();
        fn(0);
        std::unique_lock<std::mutex> lock(m);
        doneCv.wait(lock, [this] { return remaining == 0; });
        job = nullptr;
    }

private:
    void loop(unsigned w)
    {
        uint64_t seen = 0;
        for (;;)
        {
            const std::function<void(unsigned)>* fn;
            {
                std::unique_lock<std::mutex> lock(m);
                cv.wait(lock, [&] { return quit || gen != seen; });
                if (quit) return;
                seen = gen;   // (Run waits for everyone: no round can be missed)
                fn = job;
            }
            (*fn)(w);
            {
                std::lock_guard<std::mutex> lock(m);
                if (--remaining == 0) doneCv.notify_one();
            }
        }
    }
    const unsigned helpers;
    std::vector<std::thread> threads;
    std::mutex m;
    std::condition_variable cv, doneCv;
    const std::function<void(unsigned)>* job = nullptr;
    unsigned remaining = 0;
    uint64_t gen = 0;
    bool quit = false;
};

Client::Client()
{
    netInit();
}

Client::~Client()
{
    Disconnect();
}

std::string Client::GetHost()
{
    std::lock_guard<std::mutex> lock(hostMutex);
    return currentHost;
}

void Client::Connect(const std::string& host, const std::vector<std::string>& others)
{
    Disconnect();
    {
        std::lock_guard<std::mutex> lock(hostMutex);
        currentHost = host;
        rotateHosts = others;
    }
    stopRequested = false;
    state = State::Connecting;
#ifdef _WIN32
    // (the picture's packets are spread out by short sleeps: see paceUntil - no
    // timeBeginPeriod(1) any more, it changed the timer of the whole program)
#endif
    thread = std::thread(&Client::worker, this, host);
    videoThread = std::thread(&Client::videoWorker, this);
}

void Client::Disconnect()
{
    stopRequested = true;
    connAbort = true;
    videoCv.notify_all();
    h264SendCv.notify_all();
    // wake whatever waits for the 3DS right now (without the request lock, which it holds):
    // the joins below then do not wait for a timeout
    {
        std::lock_guard<std::mutex> lock(sockMutex);
        intptr_t s = tcpSock.load();
#ifdef _WIN32
        if (s != -1) shutdown((sock_t)s, SD_BOTH);
#else
        if (s != -1) shutdown((sock_t)s, SHUT_RDWR);
#endif
    }
    if (thread.joinable()) thread.join();
    if (videoThread.joinable()) videoThread.join();
    if (statsFuture.valid()) statsFuture.wait();   // (its request fails at once now)
#ifdef _WIN32
    if (timerPeriodSet) timeEndPeriod(1);
#endif
    timerPeriodSet = false;
    haveVideoAddr = false;
    closeSockets();
    state = State::Disconnected;
    std::lock_guard<std::mutex> lock(inputMutex);
    lastInput = InputSnapshot();
}

void Client::closeTcp()
{
    std::lock_guard<std::mutex> lock(sockMutex);
    intptr_t s = tcpSock.exchange(-1);
    if (s != -1) closesock((sock_t)s);
}

void Client::closeSockets()
{
    std::lock_guard<std::mutex> lock(reqMutex);
    closeTcp();
    std::lock_guard<std::mutex> ulock(udpMutex);
    if (udpSock != -1) { closesock((sock_t)udpSock); udpSock = -1; }
    if (echoSock != -1) { closesock((sock_t)echoSock); echoSock = -1; }
}

// Marks a UDP socket's packets to `to` with a WiFi priority class: "voice" (top), "video"
// (above the other devices' normal traffic, below the buttons) or "background".
// Returns "" or what went wrong.
std::string Client::markQos(intptr_t sock, const void* toSockaddrIn, bool voice, bool background)
{
    sockaddr_in to;
    memcpy(&to, toSockaddrIn, sizeof(to));
#ifdef _WIN32
    static HANDLE qos = nullptr;
    if (!qos)
    {
        QOS_VERSION version = {1, 0};
        if (!QOSCreateHandle(&version, &qos))
        {
            qos = nullptr;
            return strf("QOSCreateHandle %lu", GetLastError());
        }
    }
    QOS_FLOWID flow = 0;
    if (!QOSAddSocketToFlow(qos, (SOCKET)sock, (PSOCKADDR)&to,
                            voice ? QOSTrafficTypeVoice : background ? QOSTrafficTypeBackground : QOSTrafficTypeAudioVideo,
                            QOS_NON_ADAPTIVE_FLOW, &flow))
        return strf("%lu", GetLastError());
    return "";
#else
    (void)to;
    int tos = voice ? 0xC0 : background ? 0x20 : 0xA0;
    if (setsockopt((sock_t)sock, IPPROTO_IP, IP_TOS, &tos, sizeof(tos)) != 0) return strf("%d", errno);
    return "";
#endif
}

void Client::pushMessage(const std::string& msg)
{
    std::lock_guard<std::mutex> lock(msgMutex);
    messages.push_back(msg);
    while (messages.size() > 8) messages.pop_front();
}

bool Client::PopMessage(std::string& msg)
{
    std::lock_guard<std::mutex> lock(msgMutex);
    if (messages.empty()) return false;
    msg = messages.front();
    messages.pop_front();
    return true;
}

InputSnapshot Client::GetInput()
{
    std::lock_guard<std::mutex> lock(inputMutex);
    InputSnapshot s = lastInput;
    if (nowMs() - lastPacketTime > 500) s.valid = false;
    return s;
}

bool Client::Request(uint16_t cmd, const void* payload, uint32_t len,
                     uint16_t& status, std::vector<uint8_t>* out)
{
    std::lock_guard<std::mutex> lock(reqMutex);
    return requestLocked(cmd, payload, len, status, out);
}

int Client::TryRequest(uint16_t cmd, const void* payload, uint32_t len,
                       uint16_t& status, std::vector<uint8_t>* out)
{
    // the connection is busy (a save going to the 3DS, a ROM copy...):
    // don't wait for it, the caller tries again later
    std::unique_lock<std::mutex> lock(reqMutex, std::try_to_lock);
    if (!lock.owns_lock()) return -1;
    return requestLocked(cmd, payload, len, status, out) ? 1 : 0;
}

bool Client::requestLocked(uint16_t cmd, const void* payload, uint32_t len,
                           uint16_t& status, std::vector<uint8_t>* out)
{
    if (tcpSock == -1 || connAbort) return false;
    sock_t s = (sock_t)tcpSock.load();

    LinkHeader h = {};
    h.magic = LINK_MAGIC;
    h.cmd = cmd;
    h.seq = seq++;
    h.len = len;
    if (!sendAll(s, &h, sizeof(h), 5000, &connAbort)) goto fail;
    if (len && !sendAll(s, payload, len, 5000, &connAbort)) goto fail;

    {
        LinkHeader r = {};
        // the 3DS may need a while for SD card work: wait up to 30 s. What it answers at
        // once gets 4 s: a silent 3DS (closed, asleep, out of reach) is noticed quickly,
        // so reconnecting can start right away
        const bool quick = cmd == LINK_CMD_POLLEVENT || cmd == LINK_CMD_PING || cmd == LINK_CMD_HELLO ||
                           cmd == LINK_CMD_STATUSTEXT || cmd == LINK_CMD_OPTIONS || cmd == LINK_CMD_SESSION;
        slowRequest = !quick;
        const bool answered = recvAll(s, &r, sizeof(r), quick ? 4000 : 30000, &connAbort);
        slowRequest = false;
        if (!answered) goto fail;
        if (r.magic != LINK_MAGIC || r.seq != h.seq || r.cmd != (cmd | LINK_RESP) ||
            r.len > LINK_MAX_PAYLOAD)
            goto fail;

        std::vector<uint8_t> tmp(r.len);
        if (r.len && !recvAll(s, tmp.data(), r.len, 10000, &connAbort)) goto fail;
        status = r.status;
        if (out) out->swap(tmp);
        return true;
    }

fail:
    // transport is broken; the worker notices and reports the disconnect
    closeTcp();
    return false;
}

bool Client::Stat(const std::string& path, uint64_t& size, bool& isDir)
{
    return StatStatus(path, size, isDir) == 1;
}

int Client::StatStatus(const std::string& path, uint64_t& size, bool& isDir)
{
    uint16_t status;
    std::vector<uint8_t> out;
    if (!Request(LINK_CMD_STAT, path.data(), (uint32_t)path.size(), status, &out)) return -1;
    if (status == LINK_ERR_NOTFOUND) return 0;
    if (status != LINK_OK || out.size() < sizeof(LinkStatResp)) return -1;
    LinkStatResp r;
    memcpy(&r, out.data(), sizeof(r));
    size = r.size;
    isDir = r.isDir != 0;
    return 1;
}

bool Client::ProtectedPath(const std::string& path)
{
    std::string l = path;
    for (char& ch : l) if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    for (char& ch : l) if (ch == '\\') ch = '/';
    // the 3DS's own title data (installed titles, their saves and extdata) and above all
    // the save of 0004000000185A00
    return l.find("0004000000185a00") != std::string::npos || l.find("00185a00") != std::string::npos ||
           l.find("nintendo 3ds/") != std::string::npos;
}

bool Client::Read(const std::string& path, uint64_t offset, uint32_t length, std::vector<uint8_t>& out)
{
    std::vector<uint8_t> req(sizeof(LinkReadReq) + path.size());
    LinkReadReq r = {};
    r.offset = offset;
    r.length = length;
    memcpy(req.data(), &r, sizeof(r));
    memcpy(req.data() + sizeof(r), path.data(), path.size());
    uint16_t status;
    if (!Request(LINK_CMD_READ, req.data(), (uint32_t)req.size(), status, &out)) return false;
    return status == LINK_OK;
}

bool Client::Write(const std::string& path, uint64_t offset, const void* data, uint32_t length, bool create)
{
    if (ProtectedPath(path)) { log("refused: no writing to " + path); return false; }
    std::vector<uint8_t> req(sizeof(LinkWriteReq) + path.size() + length);
    LinkWriteReq w = {};
    w.offset = offset;
    w.pathLen = (uint16_t)path.size();
    w.flags = create ? LINK_WRITE_CREATE : 0;
    memcpy(req.data(), &w, sizeof(w));
    memcpy(req.data() + sizeof(w), path.data(), path.size());
    if (length) memcpy(req.data() + sizeof(w) + path.size(), data, length);
    uint16_t status;
    if (!Request(LINK_CMD_WRITE, req.data(), (uint32_t)req.size(), status)) return false;
    return status == LINK_OK;
}

uint64_t Client::ReadStream(const std::string& path, uint64_t offset, uint64_t length,
                            const std::function<bool(const uint8_t*, size_t)>& sink, bool& ok,
                            bool compressed, bool skipPadding)
{
    ok = false;
    lastWireBytes = 0;
    std::lock_guard<std::mutex> lock(reqMutex);   // the connection is ours until the end
    if (tcpSock == -1) return 0;
    sock_t s = (sock_t)tcpSock.load();

    std::vector<uint8_t> req(sizeof(LinkStreamReq) + path.size());
    LinkStreamReq r = {};
    r.offset = offset;
    r.length = length;
    memcpy(req.data(), &r, sizeof(r));
    memcpy(req.data() + sizeof(r), path.data(), path.size());

    // skipPadding: the 3DS only spot-checks the padding behind the game data
    const uint16_t cmd = !compressed ? LINK_CMD_READSTREAM : skipPadding ? LINK_CMD_READSTREAMZS : LINK_CMD_READSTREAMZ;
    LinkHeader h = {};
    h.magic = LINK_MAGIC;
    h.cmd = cmd;
    h.seq = seq++;
    h.len = (uint32_t)req.size();

    uint64_t got = 0, wire = 0;
    LinkHeader resp = {};
    uint64_t total = 0;
    std::vector<uint8_t> buf(1024 * 1024), raw;
    // (the 3DS may still be sending a game to another emulator: it answers after that piece, and
    // that is no lost connection)
    struct Slow { std::atomic<bool>& on; ~Slow() { on = false; } } slow { slowRequest };
    slowRequest = true;
    if (!sendAll(s, &h, sizeof(h), 5000, &connAbort) || !sendAll(s, req.data(), req.size(), 5000, &connAbort)) goto broken;
    if (!recvAll(s, &resp, sizeof(resp), 30000, &connAbort) || resp.magic != LINK_MAGIC || resp.seq != h.seq ||
        resp.cmd != (cmd | LINK_RESP))
        goto broken;
    slowRequest = false;
    if (resp.status != LINK_OK)
    {
        if (resp.len > LINK_MAX_PAYLOAD) goto broken;   // (a garbled header)
        if (resp.len) { std::vector<uint8_t> junk(resp.len); if (!recvAll(s, junk.data(), resp.len, 10000, &connAbort)) goto broken; }
        return 0;
    }
    if (resp.len != sizeof(total) || !recvAll(s, &total, sizeof(total), 10000, &connAbort)) goto broken;

    if (!compressed)
    {
        while (got < total)
        {
            if (!waitSockAbort(s, 0, 10000, &connAbort)) goto broken;
            size_t want = (size_t)std::min<uint64_t>(buf.size(), total - got);
            int n = recv(s, (char*)buf.data(), (int)want, 0);
            if (n > 0) lastTcpMs = nowMs();
            if (n <= 0) goto broken;
            got += (uint64_t)n;
            wire += (uint64_t)n;
            lastWireBytes = wire;
            if (!sink(buf.data(), (size_t)n)) goto broken;   // cancelled: the stream must be dropped
        }
    }
    else
    {
        raw.resize(LINK_STREAM_BLOCK_SIZE);
        while (got < total)
        {
            LinkStreamBlock b;
            if (!recvAll(s, &b, sizeof(b), 10000, &connAbort)) goto broken;
            if (b.rawLen == 0 || b.rawLen > LINK_STREAM_BLOCK_SIZE || b.rawLen > total - got) goto broken;
            wire += sizeof(b);
            if (b.mode == LINK_BLOCK_FILL)
            {
                memset(raw.data(), b.fill, b.rawLen);
            }
            else if (b.mode == LINK_BLOCK_RAW)
            {
                if (b.encLen != b.rawLen || !recvAll(s, raw.data(), b.rawLen, 10000, &connAbort)) goto broken;
            }
            else if (b.mode == LINK_BLOCK_LZ4)
            {
                if (b.encLen == 0 || b.encLen > buf.size() || !recvAll(s, buf.data(), b.encLen, 10000, &connAbort)) goto broken;
                int n = LZ4_decompress_safe((const char*)buf.data(), (char*)raw.data(), (int)b.encLen, (int)b.rawLen);
                if (n != (int)b.rawLen) goto broken;
            }
            else goto broken;
            wire += b.encLen;
            lastWireBytes = wire;
            got += b.rawLen;
            if (!sink(raw.data(), b.rawLen)) goto broken;
        }
    }
    ok = true;
    return got;

broken:
    // the stream can't be resumed on this connection; the worker reconnects
    closeTcp();
    return got;
}

bool Client::SpeedTest(uint32_t megabytes, double& bytesPerSec)
{
    LinkTuning t = {};
    t.megabytes = megabytes;
    return SpeedTest(t, bytesPerSec);
}

bool Client::SetTuning(const LinkTuning& t)
{
    uint16_t status;
    return Request(LINK_CMD_SETTUNING, &t, sizeof(t), status) && status == LINK_OK;
}

std::string Client::GetStats()
{
    uint16_t status;
    std::vector<uint8_t> out;
    if (!Request(LINK_CMD_GETSTATS, nullptr, 0, status, &out) || status != LINK_OK) return "";
    return std::string(out.begin(), out.end());
}

bool Client::SpeedTest(const LinkTuning& settings, double& bytesPerSec)
{
    uint32_t megabytes = settings.megabytes;
    bytesPerSec = 0;
    std::lock_guard<std::mutex> lock(reqMutex);
    if (tcpSock == -1 || connAbort) return false;
    sock_t s = (sock_t)tcpSock.load();

    LinkHeader h = {};
    h.magic = LINK_MAGIC;
    h.cmd = LINK_CMD_SPEEDTEST;
    h.seq = seq++;
    h.len = sizeof(settings);
    LinkHeader resp = {};
    uint64_t total = 0, got = 0;
    std::vector<uint8_t> buf(1024 * 1024);
    auto t0 = std::chrono::steady_clock::now();
    (void)megabytes;
    if (!sendAll(s, &h, sizeof(h), 5000, &connAbort) || !sendAll(s, &settings, sizeof(settings), 5000, &connAbort)) goto broken;
    if (!recvAll(s, &resp, sizeof(resp), 10000, &connAbort) || resp.magic != LINK_MAGIC || resp.seq != h.seq ||
        resp.cmd != (LINK_CMD_SPEEDTEST | LINK_RESP))
        goto broken;
    if (resp.status != LINK_OK)
    {
        if (resp.len > LINK_MAX_PAYLOAD) goto broken;   // (a garbled header)
        if (resp.len) { std::vector<uint8_t> junk(resp.len); if (!recvAll(s, junk.data(), resp.len, 10000, &connAbort)) goto broken; }
        return false;   // e.g. an older 3DS app that does not know the test
    }
    if (resp.len != sizeof(total) || !recvAll(s, &total, sizeof(total), 10000, &connAbort)) goto broken;
    t0 = std::chrono::steady_clock::now();
    while (got < total)
    {
        if (!waitSockAbort(s, 0, 10000, &connAbort)) goto broken;
        int n = recv(s, (char*)buf.data(), (int)std::min<uint64_t>(buf.size(), total - got), 0);
        if (n > 0) lastTcpMs = nowMs();
        if (n <= 0) goto broken;
        got += (uint64_t)n;
    }
    {
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        bytesPerSec = secs > 0 ? total / secs : 0;
    }
    return true;

broken:
    closeTcp();
    return false;
}

bool Client::Replace(const std::string& from, const std::string& to)
{
    if (ProtectedPath(from) || ProtectedPath(to)) { log("refused: no replacing " + to); return false; }
    std::vector<uint8_t> req(2 + from.size() + to.size());
    uint16_t fl = (uint16_t)from.size();
    memcpy(req.data(), &fl, 2);
    memcpy(req.data() + 2, from.data(), from.size());
    memcpy(req.data() + 2 + from.size(), to.data(), to.size());
    uint16_t status;
    return Request(LINK_CMD_REPLACE, req.data(), (uint32_t)req.size(), status) && status == LINK_OK;
}

bool Client::TakeLaunchRequest(LaunchRequest& out)
{
    std::lock_guard<std::mutex> lock(launchMutex);
    if (!haveLaunch) return false;
    out = pendingLaunch;
    haveLaunch = false;
    return true;
}

int Client::pollEvents()
{
    uint16_t status;
    std::vector<uint8_t> out;
    int res = TryRequest(LINK_CMD_POLLEVENT, nullptr, 0, status, &out);
    pollWaiting = res == -1;   // the play time exchange then lets it go first (a game picked)
    if (res != 1 || status != LINK_OK) return res;
    if (out.size() < sizeof(LinkEvent)) return 1;
    LinkEvent ev;
    memcpy(&ev, out.data(), sizeof(ev));
    if (out.size() < sizeof(ev) + ev.romPathLen + ev.savePathLen) return 1;
    if (ev.type == LINK_EVENT_ANSWER)
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        answerId = (uint32_t)ev.romSize;
        answerChoice = (int)ev.reserved;
        haveAnswer = true;
        return 1;
    }
    if (ev.type == LINK_EVENT_LANGUAGE)
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        remoteLang.assign((const char*)out.data() + sizeof(ev), std::min<size_t>(ev.romPathLen, 3));
        return 1;
    }
    if (ev.type == LINK_EVENT_STOPGAME) { stopWanted = true; return 1; }
    if (ev.type == LINK_EVENT_BACKUPS || ev.type == LINK_EVENT_RESTORE)
    {
        std::string rom((const char*)out.data() + sizeof(ev), ev.romPathLen);
        std::lock_guard<std::mutex> lock(eventMutex);
        if (ev.type == LINK_EVENT_BACKUPS) { bakListRom = rom; haveBakList = true; }
        else
        {
            restoreRom = rom;
            restoreIndex = (int)ev.reserved;
            restoreToken = (uint32_t)ev.romSize;
            haveRestore = true;
        }
        return 1;
    }
    if (ev.type == LINK_EVENT_RESUME) { resumeWanted = true; return 1; }
    if (ev.type == LINK_EVENT_VIDEO)
    {
        bool on = ev.reserved != 0;
        if (on && !videoWanted) videoResync = true;   // the 3DS has nothing: send everything
        videoWanted = on;
        return 1;
    }
    if (ev.type == LINK_EVENT_SCREENSHOT)
    {
        screenshotWanted = (int)(ev.reserved < LINK_SHOT_MODES ? ev.reserved : LINK_SHOT_BOTH);
        return 1;
    }
    if (ev.type != LINK_EVENT_LAUNCH) return 1;

    LaunchRequest r;
    r.romSize = ev.romSize;
    r.romPath.assign((const char*)out.data() + sizeof(ev), ev.romPathLen);
    r.savePath.assign((const char*)out.data() + sizeof(ev) + ev.romPathLen, ev.savePathLen);
    std::lock_guard<std::mutex> lock(launchMutex);
    pendingLaunch = r;
    haveLaunch = true;
    return 1;
}

bool Client::Ask(uint32_t id, const std::string& text)
{
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        if (haveAnswer && answerId == id) haveAnswer = false;
    }
    std::vector<uint8_t> payload(4 + text.size());
    memcpy(payload.data(), &id, 4);
    memcpy(payload.data() + 4, text.data(), text.size());
    uint16_t status;
    return Request(LINK_CMD_ASK, payload.data(), (uint32_t)payload.size(), status) && status == LINK_OK;
}

void Client::CancelAsk(uint32_t id)
{
    uint16_t status;
    Request(LINK_CMD_ASK, &id, 4, status);
}

bool Client::TakeBackupListRequest(std::string& romPath)
{
    std::lock_guard<std::mutex> lock(eventMutex);
    if (!haveBakList) return false;
    romPath = bakListRom;
    haveBakList = false;
    return true;
}

bool Client::TakeRestoreRequest(std::string& romPath, int& index, uint32_t& token)
{
    std::lock_guard<std::mutex> lock(eventMutex);
    if (!haveRestore) return false;
    romPath = restoreRom;
    index = restoreIndex;
    token = restoreToken;
    haveRestore = false;
    return true;
}

bool Client::TakeAnswer(uint32_t id, int& choice)
{
    std::lock_guard<std::mutex> lock(eventMutex);
    if (!haveAnswer || answerId != id) return false;
    choice = answerChoice;
    haveAnswer = false;
    return true;
}

std::string Client::Tr3DS(const char* key)
{
    return TrIn(RemoteLanguage(), key).toStdString();
}

bool Client::SetOptions(uint32_t opts)
{
    options = opts;
    // with the time jump (shown on the 3DS) and the PC's local time (for "clock from the PC")
    uint8_t p[4 + sizeof(LinkOptionsExt)];
    memcpy(p, &opts, 4);
    LinkOptionsExt ext = {};
    ext.timeJump = timeJump.load();
    QDateTime now = QDateTime::currentDateTime();
    ext.pcLocalMs = now.toMSecsSinceEpoch() + (int64_t)now.offsetFromUtc() * 1000 + 2208988800000LL;
    memcpy(p + 4, &ext, sizeof(ext));
    uint16_t status;
    return Request(LINK_CMD_OPTIONS, p, sizeof(p), status) && status == LINK_OK;
}

bool Client::SetStatusText(const std::string& text)
{
    uint16_t status;
    return Request(LINK_CMD_STATUSTEXT, text.data(), (uint32_t)text.size(), status) && status == LINK_OK;
}

// the address this PC would send from to reach `to` (false: no way there at all)
static bool localAddressFor(const sockaddr_in& to, uint32_t& local)
{
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == (sock_t)-1) return false;
    sockaddr_in t = to;
    t.sin_port = htons(9);
    bool ok = connect(s, (sockaddr*)&t, sizeof(t)) == 0;
    sockaddr_in me = {};
    socklen_t len = sizeof(me);
    ok = ok && getsockname(s, (sockaddr*)&me, &len) == 0;
    closesock(s);
    local = ntohl(me.sin_addr.s_addr);
    return ok && local != 0;
}

namespace
{
struct Found3DS { std::string ip, name, console; };

// Asks the home network for 3DS Link apps: LINK_UDP_FIND as a broadcast to the input port
// (to 255.255.255.255 and to the /24 network this PC sends from); every 3DS app answers.
// (the same as in Azahar Link)
// onlyIp: asks just that address (which console is the connected 3DS)
std::vector<Found3DS> find3DS(int waitMs, const std::string& onlyIp = std::string())
{
    std::vector<Found3DS> found;
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == (sock_t)-1) return found;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&yes, sizeof(yes));
    sockaddr_in any = {};
    any.sin_family = AF_INET;
    bind(s, (sockaddr*)&any, sizeof(any));
    const uint32_t nonce = (uint32_t)nowMs() ^ 0x5A17C0DEu;
    const uint32_t msg[2] = { LINK_UDP_FIND, nonce };
    std::vector<uint32_t> targets;
    if (!onlyIp.empty())
    {
        sockaddr_in one = {};
        if (!resolve(onlyIp, LINK_UDP_PORT, one)) { closesock(s); return found; }
        targets.push_back(ntohl(one.sin_addr.s_addr));
    }
    else
    {
        targets.push_back(0xFFFFFFFFu);
        sockaddr_in probe = {};
        probe.sin_family = AF_INET;
        probe.sin_addr.s_addr = htonl(0x08080808u);   // only to learn this PC's own address
        uint32_t local = 0;
        if (localAddressFor(probe, local)) targets.push_back((local & 0xFFFFFF00u) | 0xFFu);
    }
    for (int round = 0; round < 2 && found.empty(); round++)
    {
        for (uint32_t t : targets)
        {
            sockaddr_in to = {};
            to.sin_family = AF_INET;
            to.sin_port = htons(LINK_UDP_PORT);
            to.sin_addr.s_addr = htonl(t);
            sendto(s, (const char*)msg, sizeof(msg), 0, (sockaddr*)&to, sizeof(to));
        }
        const int64_t until = nowMs() + waitMs / 2;
        while (nowMs() < until)
        {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(s, &rd);
            timeval tv = { 0, 50000 };
            if (select((int)s + 1, &rd, nullptr, nullptr, &tv) <= 0) continue;
            LinkFindReply r = {};
            sockaddr_in from = {};
            socklen_t flen = sizeof(from);
            int n = recvfrom(s, (char*)&r, sizeof(r), 0, (sockaddr*)&from, &flen);
            if (n < (int)sizeof(r) || r.magic != LINK_UDP_HERE || r.nonce != nonce) continue;
            const uint32_t a = ntohl(from.sin_addr.s_addr);
            Found3DS f;
            char ip[24];
            snprintf(ip, sizeof(ip), "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
            f.ip = ip;
            f.name.assign(r.name, strnlen(r.name, sizeof(r.name)));
            f.console.assign(r.console, strnlen(r.console, sizeof(r.console)));
            bool dup = false;
            for (const auto& x : found) dup = dup || x.ip == f.ip;
            if (!dup) found.push_back(f);
        }
    }
    closesock(s);
    return found;
}
}

void Client::worker(std::string host)
{
    sockaddr_in tcpAddr = {}, udpAddr = {};
    if (!resolve(host, LINK_TCP_PORT, tcpAddr))
    {
        pushMessage(Tr("client.badaddr").arg(QString::fromStdString(host)).toStdString());
        state = State::Disconnected;
        return;
    }

    // two windows (or PCs) with melonDS would throw each other off the 3DS without end: one that
    // connects again by itself waits while another one is connected
    static const uint32_t windowId = std::random_device{}() | 1u;
    int quickLosses = 0;   // connections in a row that ended at once (an older 3DS app)
    bool everConnected = false;
    int portIndex = 0;     // which of the LINK_TCP_PORTS
    int failedTries = 0;   // no answer in a row (after ~10 s: say why that may be, once)
    // after a connection ended because the 3DS was closed or lost: knock fast for a minute
    // (it is back within seconds of being opened, and its socket restarts come 4 s apart -
    // a knock every 2 s with 1.5 s waits, one port after the other, often missed them)
    const int64_t fastKnockMs = 600000;   // 10 min: the lid may stay closed a while (a knock every ~0.65 s is cheap on the LAN)
    int64_t fastUntil = 0;      // knock fast until then (nowMs)
    int64_t lostAt = 0;         // the connection ended (0: not reconnecting after a loss)
    bool consoleLearned = false;  // the connected 3DS was asked which console it is
    int64_t firstAnswerAt = 0;  // the 3DS first answered a knock after that (even "refused")
    int knockTries = 0;         // tries since then
    unsigned fastStep = 0;
    // the pause after a try that got nothing: 200 ms while knocking fast, else 500 ms
    auto knockPause = [this](bool fast)
    {
        for (int i = 0; i < (fast ? 4 : 10) && !stopRequested; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    };

    // keep trying until the user disconnects
    while (!stopRequested)
    {
        state = State::Connecting;

        // --- TCP connect (non-blocking with timeout) ---
        // the 3DS takes the first free of LINK_TCP_PORTS (one can stay taken ~60 s after the
        // app ended): the last one that worked first, then the others in turn
        // Fast knocking: the 3DS listens on the first free port, after a restart of its socket
        // service nearly always the first one - that one every other try (0 1 0 2 ...)
        const bool fast = lostAt != 0 && nowMs() < fastUntil;
        if (fast)
        {
            static const int fastPorts[4] = {0, 1, 0, 2};
            portIndex = fastPorts[fastStep++ % 4] % LINK_TCP_PORTS;
            // and a datagram to its input port: the 3DS counts anything that reaches it as a
            // sign that its socket service works again (it then does not restart it under a
            // connection being made); its check log shows which came first. Not a hello: that
            // would make the 3DS send its buttons to this throwaway socket
            sock_t ks = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (ks != (sock_t)-1)
            {
                sockaddr_in ka = tcpAddr;
                ka.sin_port = htons(LINK_UDP_PORT);
                const uint32_t knock = 0;
                sendto(ks, (const char*)&knock, sizeof(knock), 0, (sockaddr*)&ka, sizeof(ka));
                closesock(ks);
            }
        }
        if (lostAt) knockTries++;
        tcpAddr.sin_port = htons((uint16_t)(LINK_TCP_PORT + portIndex));
        sock_t ts = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ts == (sock_t)-1)
        {
            knockPause(fast);
            continue;
        }
        setNonBlocking(ts, true);
        connect(ts, (sockaddr*)&tcpAddr, sizeof(tcpAddr));
        // a 3DS in the same WiFi answers far quicker (a few ms; a closed port: refused at once)
        // (fast knocking: 1.2 s on the first port, where the 3DS listens after its socket restart.
        // Right after waking its answer can take longer than 450 ms - a knock given up then
        // left a half-made connection in its queue, and the knocks after it were not answered
        // for 10-20 s; the other ports stay quick)
        bool ok = waitSock(ts, 1, fast ? (portIndex == 0 ? 1200 : 450) : 1500);
        if (ok)
        {
            int err = 0;
            socklen_t elen = sizeof(err);
            getsockopt(ts, SOL_SOCKET, SO_ERROR, (char*)&err, &elen);
            ok = (err == 0);
#ifdef _WIN32
            const bool refused = err == WSAECONNREFUSED;
#else
            const bool refused = err == ECONNREFUSED;
#endif
            // (refused: the 3DS is awake and answers, only not on this port)
            if (lostAt && !firstAnswerAt && (ok || refused)) firstAnswerAt = nowMs();
        }
        if (!ok)
        {
            closesock(ts);
            portIndex = (portIndex + 1) % LINK_TCP_PORTS;
            // the setting "look for the 3DS on the network": after a few tries, then about every
            // half minute - the 3DS may have got another address from the router (not while
            // knocking fast after a loss: it comes back at its address)
            bool foundNow = false;
            // (after a loss: only once the fast knocking is over - the 3DS may have come back
            // with another address)
            if (optionFind && (lostAt == 0 || nowMs() >= fastUntil) && !stopRequested &&
                (failedTries == 3 || (failedTries > 3 && failedTries % 40 == 3)))
            {
                const auto found = find3DS(1000);
                std::vector<std::string> known, consoles;
                {
                    std::lock_guard<std::mutex> lock(hostMutex);
                    known = knownHosts;
                    consoles = knownConsoles;
                }
                // an address this PC knows, else a console found before; the very first time
                // (none known yet) the only one answering - never a stranger's 3DS once the own
                // one is known (as in Azahar Link)
                const Found3DS* pick = nullptr;
                for (const auto& f : found)
                    log("find: " + f.ip + " (" + f.name + ", " + (f.console.empty() ? "-" : f.console) + ") answered");
                for (const auto& f : found)
                    if (!pick && std::find(known.begin(), known.end(), f.ip) != known.end() &&
                        (consoles.empty() || f.console.empty() ||
                         std::find(consoles.begin(), consoles.end(), f.console) != consoles.end()))
                        pick = &f;
                for (const auto& f : found)
                    if (!pick && !f.console.empty() && std::find(consoles.begin(), consoles.end(), f.console) != consoles.end())
                        pick = &f;
                if (!pick && consoles.empty() && found.size() == 1) pick = &found[0];
                if (found.empty()) log("find: no 3DS answered");
                else if (!pick) log("find: no 3DS this PC knows answered - none taken");
                else if (pick->ip != host)
                {
                    sockaddr_in addr = {};
                    if (resolve(pick->ip, LINK_TCP_PORT, addr))
                    {
                        log("find: the 3DS is at " + pick->ip + " now (was " + host + ")");
                        host = pick->ip;
                        tcpAddr = addr;
                        portIndex = 0;
                        foundNow = true;
                        {
                            std::lock_guard<std::mutex> lock(hostMutex);
                            currentHost = host;
                            if (!rotateHosts.empty() && std::find(rotateHosts.begin(), rotateHosts.end(), host) == rotateHosts.end())
                                rotateHosts.insert(rotateHosts.begin(), host);
                        }
                        pushMessage(Tr("client.found").arg(QString::fromStdString(host)).toStdString());
                        std::function<void(const std::string&, const std::string&)> cb;
                        {
                            std::lock_guard<std::mutex> lock(hostMutex);
                            cb = onHostFound;
                        }
                        if (cb) cb(host, pick->console);
                    }
                }
            }
            // the saved 3DS: while this one does not answer, the next of the list every 3 tries
            // (before the first connection only); entries that are no address are passed over
            if (!foundNow && !everConnected && failedTries > 0 && failedTries % 3 == 0)
            {
                std::vector<std::string> list;
                {
                    std::lock_guard<std::mutex> lock(hostMutex);
                    list = rotateHosts;
                }
                if (list.size() > 1)
                {
                    auto it = std::find(list.begin(), list.end(), host);
                    size_t idx = it == list.end() ? list.size() - 1 : (size_t)(it - list.begin());
                    for (size_t step = 1; step < list.size(); step++)
                    {
                        const std::string& next = list[(idx + step) % list.size()];
                        sockaddr_in addr = {};
                        if (next != host && resolve(next, LINK_TCP_PORT, addr))
                        {
                            if (failedTries < 30 || failedTries % 300 < 3)   // (hours: not each)
                                log("saved 3DS: " + host + " does not answer - trying " + next);
                            host = next;
                            tcpAddr = addr;
                            portIndex = 0;
                            std::lock_guard<std::mutex> lock(hostMutex);
                            currentHost = host;
                            break;
                        }
                    }
                }
            }
            if (++failedTries == 6 && !everConnected)
            {
                // no answer: a VPN on the PC or the 3DS in another WiFi - then this PC would
                // go another way than its own network
                uint32_t local = 0;
                const uint32_t target = ntohl(tcpAddr.sin_addr.s_addr);
                const bool sameNet = localAddressFor(tcpAddr, local) && (local >> 8) == (target >> 8);
                const QString mine = local ? QString("%1.%2.%3.%4").arg(local >> 24).arg((local >> 16) & 255)
                                                 .arg((local >> 8) & 255).arg(local & 255)
                                           : QString("-");
                log("no answer from " + host + " - this PC sends from " + mine.toStdString());
                pushMessage((sameNet ? Tr("client.noanswer").arg(QString::fromStdString(host))
                                     : Tr("client.noanswernet").arg(QString::fromStdString(host)).arg(mine))
                                .toStdString());
            }
            // try again soon: after the 3DS woke up, every second counts
            knockPause(fast);
            continue;
        }
        int one = 1;
        setsockopt(ts, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
        int rcvbuf = 1024 * 1024;
        setsockopt(ts, SOL_SOCKET, SO_RCVBUF, (const char*)&rcvbuf, sizeof(rcvbuf));

        {
            std::lock_guard<std::mutex> lock(reqMutex);
            std::lock_guard<std::mutex> slock(sockMutex);
            tcpSock = (intptr_t)ts;
            connAbort = false;
        }
        if (stopRequested)
        {
            closeSockets();   // (Disconnect came between connect and now)
            break;
        }

        // --- HELLO ---
        const uint32_t ver[4] = {LINK_VERSION, LINK_CLIENT_MELONDS, windowId, everConnected ? LINK_HELLOREQ_POLITE : 0u};
        uint16_t status = 0;
        std::vector<uint8_t> resp;
        bool helloOk = Request(LINK_CMD_HELLO, ver, sizeof(ver), status, &resp);
        if (helloOk && status == LINK_ERR_VERSION)
        {
            // checked first: an older app answers with a shorter HELLO
            pushMessage(TrS("client.version"));
            closeSockets();
            state = State::Disconnected;
            return;
        }
        if (helloOk && status == LINK_ERR_TIMEJUMP)
        {
            // a time jump is active on the 3DS: undo it there first. Keep knocking (it
            // reboots after that), the message once
            if (!timeJumpTold)
            {
                timeJumpTold = true;
                log("3DS: a time jump is active there - waiting until it is undone");
                pushMessage(TrS("clock.3dsjump"));
            }
            closeSockets();
            for (int i = 0; i < 30 && !stopRequested; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        timeJumpTold = false;
        if (helloOk && status == LINK_ERR_BUSY)
        {
            if (!busyTold)
            {
                busyTold = true;
                log("3DS: another melonDS is connected to it - waiting until it is free");
                pushMessage(TrS("client.busy"));
            }
            closeSockets();
            for (int i = 0; i < 30 && !stopRequested; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        busyTold = false;
        if (!helloOk || resp.size() < sizeof(LinkHelloResp))
        {
            // the 3DS took the connection but gave no greeting: noted, and a short pause
            static int helloFails = 0;
            if (++helloFails % 20 == 1)
                log(std::string("3DS answered but no greeting (") + (helloOk ? "too short" : "no reply") + ", " +
                    std::to_string(helloFails) + " times so far)");
            closeSockets();
            // (a port that takes the connection but does not answer: the next one, too)
            portIndex = (portIndex + 1) % LINK_TCP_PORTS;
            knockPause(fast);
            continue;
        }
        LinkHelloResp hello;
        memcpy(&hello, resp.data(), sizeof(hello));
        {
            std::lock_guard<std::mutex> lock(eventMutex);
            remoteLang.assign(hello.lang, strnlen(hello.lang, sizeof(hello.lang)));
            if (remoteLang.empty()) remoteLang = "en";
        }
        videoWanted = (hello.flags & LINK_HELLO_VIDEO_OFF) == 0;
        bottomOff = false;
        menuPause = false;
        stateKnown = false;
        idle = false;
        {
            // a fresh connection: the 3DS is open (it reports otherwise right away)
            std::lock_guard<std::mutex> lock(inputMutex);
            console.lidClosed = false;
            lidClosed = false;
        }

        // --- UDP input stream ---
        udpAddr = tcpAddr;
        udpAddr.sin_port = htons(hello.udpPort);
        sock_t us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        {
            sockaddr_in local = {};
            local.sin_family = AF_INET;
            local.sin_addr.s_addr = htonl(INADDR_ANY);
            local.sin_port = 0;
            bind(us, (sockaddr*)&local, sizeof(local));
            setNonBlocking(us, true);
        }
        {
            std::lock_guard<std::mutex> lock(reqMutex);
            std::lock_guard<std::mutex> ulock(udpMutex);
            udpSock = (intptr_t)us;
        }

        {
            sockaddr_in va = tcpAddr;
            va.sin_port = htons(LINK_VIDEO_PORT);
            static_assert(sizeof(va) == sizeof(videoAddr), "sockaddr_in size");
            memcpy(videoAddr, &va, sizeof(va));
            // WiFi priorities: the picture as "video" (above other devices' normal traffic),
            // the 3DS's buttons as "voice" above it; the echo for measuring as "voice" too
            int prio = wifiPrio;
            std::string pic = prio == 2 ? std::string() : markQos((intptr_t)us, &va, false, prio == 1);
            sock_t es = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            std::string echo = "no socket";
            if (es != LINK_INVALID_SOCK)
            {
                echo = markQos((intptr_t)es, &va, true, false);
                std::lock_guard<std::mutex> ulock(udpMutex);
                echoSock = (intptr_t)es;
            }
            log(strf("WiFi priority: picture as %s %s, echo as voice %s",
                     prio == 1 ? "background" : prio == 2 ? "normal" : "video",
                     pic.empty() ? "ok" : ("failed (" + pic + ")").c_str(),
                     echo.empty() ? "ok" : ("failed (" + echo + ")").c_str()));

            // what the 3DS app understands for the picture
            uint16_t st = 0;
            std::vector<uint8_t> caps;
            // (we send lost H.264 packets again when the 3DS asks: older apps ignore this)
            const uint32_t pcCaps = LINK_VIDCAP_NACK;
            bool haveCaps = Request(LINK_CMD_VIDEOCAPS, &pcCaps, sizeof(pcCaps), st, &caps) && st == LINK_OK &&
                            caps.size() >= 4;
            uint32_t c = 0;   // (a u32: later bits are beyond the first byte)
            if (haveCaps) memcpy(&c, caps.data(), 4);
            tileRs = (c & LINK_VIDCAP_TILE_RS) != 0;
            tileTs = (c & LINK_VIDCAP_TILE_TS) != 0;
            tileLz4 = (c & LINK_VIDCAP_TILE_LZ4) != 0;
            tileLz4x = (c & LINK_VIDCAP_TILE_LZ4X) != 0;
            tileTop = (c & LINK_VIDCAP_TILE_TOP) != 0;
            tileBc1 = (c & LINK_VIDCAP_TILE_BC1) != 0;
            echoOk = (c & LINK_VIDCAP_ECHO) != 0;
            h264Supported = H264Encoder::Available() && (c & LINK_VIDCAP_H264) != 0;
            h264Rs = h264Supported && (c & LINK_VIDCAP_H264_RS) != 0;
            nack3ds = h264Supported && (c & LINK_VIDCAP_NACK) != 0;
            h264Failed = false;
            h264Capable = h264Supported && optionH264;
            h264Silent = 0;
            h264NewConnection = true;
            linkGfInit();
            if (haveCaps && caps.size() >= 8)
            {
                int32_t tos;
                memcpy(&tos, caps.data() + 4, 4);
                log(tos == 0 ? std::string("WiFi priority: 3DS buttons as voice ok")
                             : strf("WiFi priority: 3DS buttons as voice failed (%d)", tos));
            }
            log(strf("video: tiles%s%s%s%s", tileRs ? ", parity" : "", tileTs ? ", time stamps" : "",
                     tileLz4 ? (tileLz4x ? ", LZ4 (MDFX)" : ", LZ4") : "", echoOk ? ", echo" : ""));
            log(h264Capable ? "video: H.264 (New 3DS hardware decoder)"
                : h264Supported ? "video: H.264 possible, switched off"
                : !H264Encoder::Available() ? "video: no H.264 in this build"
                : "video: the 3DS has no H.264 decoder (not a New 3DS)");
            videoResync = true;
            haveVideoAddr = true;
        }

        state = State::Connected;
        ActivitySync::Reset();
        connectCount++;
        log("connected to " + host);
        if (NoteShown(Note::Connection))
            pushMessage(Tr("client.connected").arg(QString::fromUtf8(hello.name, (int)strnlen(hello.name, sizeof(hello.name))), QString::fromStdString(host)).toStdString());
        everConnected = true;
        if (optionFind && !consoleLearned)
        {
            // which console this is (so the search later takes this 3DS again, also at another
            // address - and never a stranger's): asked once per run, after the first connection
            consoleLearned = true;
            const auto me = find3DS(600, host);
            if (!me.empty() && !me[0].console.empty())
            {
                std::function<void(const std::string&, const std::string&)> cb;
                bool knownConsole;
                {
                    std::lock_guard<std::mutex> lock(hostMutex);
                    knownConsole = std::find(knownConsoles.begin(), knownConsoles.end(), me[0].console) != knownConsoles.end();
                    cb = onHostFound;
                }
                if (!knownConsole && cb)
                {
                    log("find: the connected 3DS is " + me[0].console);
                    cb(host, me[0].console);
                }
            }
        }
        if (lostAt)
        {
            const int64_t now = nowMs();
            log(strf("connected again after %.1f s, %d tries (the 3DS first answered %.1f s before; %s knocking)",
                     (now - lostAt) / 1000.0, knockTries, firstAnswerAt ? (now - firstAnswerAt) / 1000.0 : 0.0,
                     now < fastUntil ? "fast" : "slow"));
            lostAt = 0;
            firstAnswerAt = 0;
            knockTries = 0;
        }
        SetStatusText(Tr3DS("status.connected"));
        {
            LinkTuning t;
            {
                std::lock_guard<std::mutex> l(tuneMutex);
                t = defaultTuning;
            }
            if (t.sndbuf || t.piece || t.sleepUs || t.flags) SetTuning(t);
        }

        int64_t lastPing = nowMs();
        // the game running here, told to the 3DS: it notes it itself (then this PC does not)
        uint64_t playingSent = ~0ull;
        int64_t playingMs = 0;
        bool playingUnsupported = false;
        Activity::Set3dsLogs(0, -1);
        // The buttons get their own thread at a high priority: nothing else (requests to the
        // 3DS that wait for its answer) may hold them up even a moment
        std::atomic<bool> inputRun { true };
        // (it also says hello to the 3DS every second: nothing else may hold that up -
        // the 3DS forgets a PC that was quiet for 5 s, and the buttons stop)
        std::thread inputThread(&Client::inputLoop, this, (intptr_t)us, (const void*)&udpAddr, &inputRun);
        // the play time exchange: its own thread, so a transfer never holds up the events
        // (a game picked on the 3DS) - and nothing goes while a game runs here
        std::thread activityThread([this, &inputRun]
        {
            while (inputRun && !stopRequested)
            {
                if (Activity::Enabled())
                {
                    const Activity::SyncInfo info = Activity::SyncConfig();
                    ActivitySync::Config cfg;
                    cfg.root = info.root;
                    cfg.pc_id = info.pcId;
                    cfg.pc_name = info.pcName;
                    cfg.send_to_3ds = info.send;
                    cfg.tag = "melonds";
                    cfg.state_file = Session::BaseDir() + "/Sync/activity-uploads.txt";
                    cfg.busy = [] { return Activity::PlayingTid() != 0; };
                    // the events go first: the exchange makes many requests in a row, and
                    // asking for events only tries for the connection
                    auto giveWay = [this, &inputRun]
                    {
                        for (int i = 0; i < 100 && inputRun && !stopRequested && pollWaiting; i++)
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    };
                    for (const std::string& line : ActivitySync::Step(
                             [this, &giveWay, &inputRun](uint16_t cmd, const std::vector<uint8_t>& in, uint16_t& st, std::vector<uint8_t>& out)
                             {
                                 giveWay();
                                 // the connection ends: no more requests (the exchange stops)
                                 if (!inputRun || stopRequested) return false;
                                 return Request(cmd, in.data(), (uint32_t)in.size(), st, &out);
                             },
                             cfg))
                        log(line);
                }
                for (int i = 0; i < 10 && inputRun && !stopRequested; i++)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        });
        const int64_t connectedMs = nowMs();
        lastInputAt = connectedMs;
        while (!stopRequested)
        {
            int64_t t = nowMs();
            // no sign of life for 3 s - no buttons (they come at least every 50 ms) and nothing on
            // the connection: it is gone, also while a save or the play time is on its way (that
            // one would wait up to 30 s for its answer). As in Azahar-Link
            // (20 s while it works on a longer request: another emulator may be copying a game, and
            // the 3DS sends nothing else meanwhile)
            const int64_t silent = slowRequest ? 20000 : 3000;
            if (t - connectedMs > silent && t - lastInputAt.load() > silent && t - lastTcpMs.load() > silent)
            {
                log("no sign of life from the 3DS for " + std::to_string(silent / 1000) + " s");
                break;
            }
            // asking for events is the keep-alive at the same time (no extra ping); never
            // waits for a busy connection (e.g. a save going to the 3DS)
            if (t - lastPing >= 250)
            {
                int r = pollEvents();
                if (r == 0) break;
                lastPing = t;
                if (!playingUnsupported)
                {
                    const uint64_t tid = Activity::PlayingTid();
                    if (tid != playingSent || t - playingMs >= 5000)
                    {
                        uint16_t st = 0;
                        std::vector<uint8_t> ans;
                        // never waits for a busy connection (this loop keeps the events
                        // going); busy: again in 250 ms (playingSent stays as it was)
                        if (TryRequest(LINK_CMD_PLAYING, &tid, 8, st, &ans) == 1)
                        {
                            const bool known = st == LINK_OK && ans.size() >= 4;
                            if (known) { if (tid) Activity::Set3dsLogs(tid, ans[0] ? 1 : 0); }
                            else { playingUnsupported = true; Activity::Set3dsLogs(Activity::kEveryGame, 0); }   // an older 3DS app: this PC counts
                            if (tid != playingSent && tid != 0)
                            {
                                char line[120];
                                snprintf(line, sizeof(line), "play time: %016llX - %s", (unsigned long long)tid,
                                         known && ans[0] ? "the 3DS notes it in its Activity Log" : "counted on this PC (with the 3DS)");
                                log(line);
                            }
                            playingSent = tid;
                            playingMs = t;
                        }
                    }
                }
            }
            // closed (and it goes to sleep): drop the connection now and keep
            // knocking, so it is back as soon as the 3DS wakes up
            if (lidClosed && !(options.load() & LINK_OPT_KEEP_AWAKE))
            {
                lostByLid = true;
                break;
            }
            {
                if (tcpSock.load() == -1) break;   // (closed by a request that failed)
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        inputRun = false;
        // the connection is over in any case: a request still waiting for the 3DS (the play
        // time exchange, up to 30 s) gives up at once - before the joins
        connAbort = true;
        {
            std::lock_guard<std::mutex> lock(sockMutex);
            intptr_t s = tcpSock.load();
#ifdef _WIN32
            if (s != -1) shutdown((sock_t)s, SD_BOTH);
#else
            if (s != -1) shutdown((sock_t)s, SHUT_RDWR);
#endif
        }
        const auto joinStart = std::chrono::steady_clock::now();
        activityThread.join();
        inputThread.join();
        const double joinS = std::chrono::duration<double>(std::chrono::steady_clock::now() - joinStart).count();
        log(strf("connection over (%s%s), knocking again",
                 lostByLid ? "the 3DS was closed" : stopRequested ? "disconnected here" : "lost",
                 joinS > 1.0 ? strf(", its threads took %.1f s to end", joinS).c_str() : ""));
        failedTries = 0;
        if (!stopRequested)
        {
            // closed or lost: fast knocking for a while, timed from here
            lostAt = nowMs();
            fastUntil = lostAt + fastKnockMs;
            firstAnswerAt = 0;
            knockTries = 0;
            fastStep = 0;
        }

        haveVideoAddr = false;
        closeSockets();
        {
            std::lock_guard<std::mutex> lock(inputMutex);
            lastInput = InputSnapshot();
        }
        // (an older 3DS app does not say that another one is connected)
        quickLosses = !lostByLid && nowMs() - connectedMs < 3000 ? quickLosses + 1 : 0;
        for (int i = 0; quickLosses >= 4 && i < 30 && !stopRequested; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!stopRequested && everConnected && !lostByLid)
            if (NoteShown(Note::Connection)) pushMessage(TrS("client.lost"));
        if (lostByLid)
        {
            // it is falling asleep right now: knocking in the next moment would
            // only get a connection that dies with the sleep
            for (int i = 0; i < 15 && !stopRequested; i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        lostByLid = false;
    }

    state = State::Disconnected;
}

void Client::inputLoop(intptr_t sock, const void* helloAddr, std::atomic<bool>* run)
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#endif
    sock_t us = (sock_t)sock;
    sockaddr_in helloTo;
    memcpy(&helloTo, helloAddr, sizeof(helloTo));
    int64_t lastHello = 0;
    while (*run && !stopRequested)
    {
        const int64_t t = nowMs();
        if (t - lastHello >= 1000)
        {
            // + who we are: with Azahar connected too, the 3DS tells the two apart
            uint32_t helo[2] = {LINK_UDP_HELLO, LINK_CLIENT_MELONDS};
            sendto(us, (const char*)helo, sizeof(helo), 0, (sockaddr*)&helloTo, sizeof(helloTo));
            lastHello = t;
        }
        if (!waitSock(us, 0, 20)) continue;

        // what came: the 3DS's input packets, and (LINK_VIDCAP_NACK) its requests for lost
        // picture packets. The requests are looked at first (only noted: the receipts in the
        // input packets beside them must not count those packets lost in the meantime), the
        // buttons go to melonDS next, the packets go again last
        constexpr int kBatch = 32;
        std::array<std::array<uint8_t, 64>, kBatch> dgrams;
        std::array<int, kBatch> dlen {};
        int nd = 0;
        sockaddr_in from = {};
        socklen_t flen = sizeof(from);
        for (; nd < kBatch; nd++)
        {
            flen = sizeof(from);
            int got = (int)recvfrom(us, (char*)dgrams[nd].data(), (int)dgrams[nd].size(), 0, (sockaddr*)&from, &flen);
            if (got <= 0) break;
            dlen[nd] = got;
        }
        std::vector<std::vector<uint8_t>> resends;
        for (int i = 0; i < nd; i++)
        {
            if (dlen[i] != (int)sizeof(LinkVideoNack)) continue;
            LinkVideoNack nk;
            memcpy(&nk, dgrams[i].data(), sizeof(nk));
            if (nk.magic == LINK_NACK_MAGIC) pickResends(nk, resends);
        }
        LinkInputPacket pkt;
        for (int i = 0; i < nd; i++)
        {
            if (dlen[i] != (int)sizeof(pkt)) continue;
            memcpy(&pkt, dgrams[i].data(), sizeof(pkt));
            if (pkt.magic != LINK_MAGIC) continue;
            lastInputAt = nowMs();
            {
                // one that comes late (after a newer one): none of its settings count either
                std::lock_guard<std::mutex> lock(inputMutex);
                // (active and waiting emulators get packets with numbers of their own)
                if (lastInput.valid && lastPacketIdle == ((pkt.flags & LINK_INPUT_IDLE) != 0) &&
                    (uint32_t)(pkt.id - lastPacketId) > 0x7FFFFFFFu) continue;
            }
            // Azahar is the active emulator on the 3DS: no buttons, no picture, no echo -
            // only the state of the console
            const bool nowIdle = (pkt.flags & LINK_INPUT_IDLE) != 0;
            // the bottom picture is off on the 3DS (it may still want the top one from Azahar)
            const bool nowOff = (pkt.flags & LINK_INPUT_NOBOTTOM) != 0;
            if (!nowOff && bottomOff.load()) videoResync = true;   // dark meanwhile: everything
            bottomOff = nowOff;
            topWanted = (pkt.flags & LINK_INPUT_TOP) != 0;
            ffMute = (pkt.flags & LINK_INPUT_FFMUTE) != 0;
            // (another emulator took over: a game paused by the menu stays paused, nobody plays it)
            if (!(pkt.flags & LINK_INPUT_IDLE)) menuPause = (pkt.flags & LINK_INPUT_MENU) != 0;
            topSize = (int)((pkt.flags & LINK_INPUT_TOPSIZE_MASK) >> LINK_INPUT_TOPSIZE_SHIFT);
            if (nowIdle != idle.load())
            {
                idle = nowIdle;
                if (!nowIdle)
                {
                    videoResync = true;   // the 3DS shows our picture again: all of it
                    h264ForceKey = true;
                }
                log(nowIdle ? "3DS: Azahar is the active emulator - melonDS waits"
                            : "3DS: melonDS is the active emulator again");
            }
            if (nowIdle)
            {
                pkt.keys = 0;
                pkt.cpadX = pkt.cpadY = pkt.cstickX = pkt.cstickY = 0;
                pkt.flags = LINK_INPUT_IDLE;
            }
            {
                std::lock_guard<std::mutex> lock(inputMutex);
                lastPacketId = pkt.id;
                lastPacketIdle = nowIdle;
                lastPacketTime = nowMs();
                lastInput.valid = true;
                lastInput.keys = pkt.keys;
                lastInput.cpadX = pkt.cpadX;
                lastInput.cpadY = pkt.cpadY;
                lastInput.touchX = pkt.touchX;
                lastInput.touchY = pkt.touchY;
                lastInput.cstickX = pkt.cstickX;
                lastInput.cstickY = pkt.cstickY;
                lastInput.dsTouchX = pkt.dsTouchX;
                lastInput.dsTouchY = pkt.dsTouchY;
                lastInput.flags = pkt.flags;
                console.known = true;
                console.battery = (pkt.status & 0xFF) <= 100 ? (int)(pkt.status & 0xFF) : -1;
                console.wifi = ((pkt.status >> 8) & 0xFF) <= 3 ? (int)((pkt.status >> 8) & 0xFF) : -1;
                console.charging = (pkt.status & LINK_STATUS_CHARGING) != 0;
                console.lidClosed = (pkt.status & LINK_STATUS_LIDCLOSED) != 0;
                lidClosed = console.lidClosed;
            }
            stateKnown = true;
            {
                // the 3DS sends at least every 50 ms: longer gaps mean its packets get stuck
                // in the WiFi - the picture then has to make room (see videoWorker)
                int64_t inMs = nowMs();
                int64_t gap = lastInputMs ? inMs - lastInputMs : 0;
                lastInputMs = inMs;
                if (gap > inputGapMax) inputGapMax = gap;
                if (gap > 100) inputGaps++;
                inputCount++;
            }
            // every 8th packet straight back: the 3DS measures the round trip; with our
            // clock and how far it is ahead of the pictures' time stamps, so the 3DS works
            // out how long after us it shows each picture
            if (echoOk && haveVideoAddr && !nowIdle && (pkt.id & 7) == 0)
            {
                uint32_t echo[4] = {LINK_ECHO_MAGIC, pkt.id, (uint32_t)nowMs(), emuClockOff.load()};
                sockaddr_in to;
                memcpy(&to, videoAddr, sizeof(to));
                std::lock_guard<std::mutex> lock(udpMutex);
                intptr_t es = echoSock != -1 ? echoSock : udpSock;
                if (es != -1) sendto((sock_t)es, (const char*)echo, sizeof(echo), 0, (sockaddr*)&to, sizeof(to));
            }
            // (the video thread reacts at once - else only with the next picture of melonDS, or
            // after up to 30 ms while nothing comes)
            if ((pkt.flags & LINK_INPUT_NEEDKEY) && !nowIdle && !h264KeyWanted.exchange(true))
            {
                {
                    std::lock_guard<std::mutex> flock(frameMutex);
                    videoWake = true;
                }
                videoCv.notify_all();
            }
            if (pkt.flags & LINK_INPUT_VIDEOACK)
            {
                std::lock_guard<std::mutex> vlock(videoMutex);
                ackSeq = pkt.videoAckSeq;
                ackMask = pkt.videoAckMask;
                ackNew = true;
                // every confirmed seq is kept: the picture's thread may look only every
                // 100 ms (a big frame going out), and a receipt covers just 64 packets
                for (uint32_t d = 0; d < 64; d++)
                    if ((pkt.videoAckMask >> d) & 1)
                    {
                        uint32_t sq = pkt.videoAckSeq - d;
                        ackedRing[sq & (kAckRing - 1)] = sq;
                    }
            }
        }
        if (!resends.empty()) sendResends(resends);
    }
}

void Client::SubmitScreens(const uint32_t* bottom, const uint32_t* top, bool bgra, uint64_t emuFrame)
{
    // converted outside the lock: the sender never waits for the emulator, and back
    static thread_local std::vector<uint16_t> conv, convTop;
    const auto convert = [bgra](const uint32_t* pixels, std::vector<uint16_t>& out)
    {
        out.resize(256 * 192);
        for (int i = 0; i < 256 * 192; i++)
        {
            uint32_t p = pixels[i];
            uint32_t r, g, b;
            if (bgra) { b = p & 0xFF; g = (p >> 8) & 0xFF; r = (p >> 16) & 0xFF; }
            else      { r = p & 0xFF; g = (p >> 8) & 0xFF; b = (p >> 16) & 0xFF; }
            out[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    };
    convert(bottom, conv);
    if (top) convert(top, convTop);
    else convTop.clear();
    std::lock_guard<std::mutex> lock(frameMutex);
    if (framePending) framesOverwritten++;
    pendingFrame.swap(conv);
    pendingTop.swap(convTop);
    pendingEmuFrame = emuFrame;
    framePending = true;
    videoCv.notify_one();
}

namespace
{

constexpr int kWidth = 256;
constexpr int kHeight = 192;
constexpr int kTilesX = LINK_TILES_X;
constexpr int kTiles = LINK_TILE_COUNT;
static_assert(kTilesX * 8 == kWidth && kTiles * 64 == kWidth * kHeight, "DS screen in tiles");
// with the top screen as tiles: its 50x30 tiles after the bottom screen's (see tileBase)
constexpr int kTopTilesX = LINK_TOP_TILES_X;
constexpr int kAllTiles = kTiles + LINK_TOP_TILES;
static_assert(kAllTiles <= 65535 && LINK_TOP_TILES <= (int)LINK_TILE_INDEX_MASK + 1, "tile index does not fit");
// what a picture holds (as LinkCapture in Azahar-Link): the top screen too, without the
// bottom one. With the top screen the picture is laid out as the 3DS's screens (400x480: the
// top screen above, the bottom one below 40 pixels in; 400x240 without the bottom one) and
// coded 240 wide: the top framebuffer (400 rows), then the bottom one (320 rows)
constexpr uint32_t kModeTop = 1;
constexpr uint32_t kModeNoBottom = 4;
constexpr int kTallW = 400;
int tallHeight(uint32_t mode) { return (mode & kModeNoBottom) ? 240 : 480; }
// H.264: bits a second of picture data (the parity comes on top, about half as much again),
// as in Azahar-Link. The 3DS WiFi is 802.11b/g: a few MB/s at best and much less with other
// traffic; Moonlight-N3DS streams steadily at 1.5-3 Mbit/s. At most: with the top screen by
// its setting (sharper / balanced / smoother - what each got with a 30 fps game before, when
// the encoder counted 60 frames a second), the bottom screen alone (its "smoother": less)
constexpr int kH264MinRate = 1'000'000;
constexpr int kH264StartRate = 2'500'000;
constexpr int kH264TopMax[3] = {4'000'000, 3'000'000, 2'000'000};
// The values are for up to 30 frames a second; above that the same bits per frame (a 60 fps
// game keeps the picture quality it had before)
int h264RateMax(uint32_t mode, int profile, int fps)
{
    const int base = (mode & kModeTop) ? kH264TopMax[std::clamp(profile, 0, 2)]
                                       : (profile == 2 ? 2'000'000 : 3'000'000);
    return fps > 30 ? base / 30 * fps : base;
}
int codedHeight(uint32_t mode)
{
    if (!(mode & kModeTop)) return LINK_H264_HEIGHT;
    return 400 + ((mode & kModeNoBottom) ? 0 : LINK_H264_HEIGHT);
}

// The DS screens as the 3DS's: the top one as set on the 3DS (size: 0 1:1, 1 enlarged to
// 320x240, 2 the whole 400x240, stretched), in the middle of its 400x240; the bottom one 1:1 in
// the middle of 320x240 (the 3DS takes it out and enlarges it itself, as without the top screen)
// the top DS screen as the 3DS shows it: 400x240 at `dst` (rows kTallW apart; black around it)
void makeTopCanvas(const std::vector<uint16_t>& top, int size, uint16_t* dst0)
{
    std::fill(dst0, dst0 + (size_t)kTallW * 240, (uint16_t)0);
    uint16_t* const outData = dst0;
    if (size == 2)
    {
        static int srcX[kTallW];
        static bool init = false;
        if (!init)
        {
            for (int x = 0; x < kTallW; x++) srcX[x] = x * kWidth / kTallW;
            init = true;
        }
        for (int y = 0; y < 240; y++)
        {
            const uint16_t* src = top.data() + (y * 4 / 5) * kWidth;
            uint16_t* dst = outData + y * kTallW;
            for (int x = 0; x < kTallW; x++) dst[x] = src[srcX[x]];
        }
    }
    else if (size == 1)
    {
        for (int y = 0; y < 240; y++)
        {
            const uint16_t* src = top.data() + (y * 4 / 5) * kWidth;
            uint16_t* dst = outData + y * kTallW + 40;
            for (int x = 0; x < 320; x++) dst[x] = src[x * 4 / 5];
        }
    }
    else
    {
        for (int y = 0; y < kHeight; y++)
            memcpy(outData + (y + 24) * kTallW + 72, top.data() + y * kWidth, kWidth * 2);
    }
}

void makeTallFrame(const std::vector<uint16_t>& bottom, const std::vector<uint16_t>& top, int size,
                   bool noBottom, std::vector<uint16_t>& out)
{
    const int H = noBottom ? 240 : 480;
    out.assign((size_t)kTallW * H, 0);
    makeTopCanvas(top, size, out.data());
    if (noBottom) return;
    for (int y = 0; y < kHeight; y++)
        memcpy(out.data() + (240 + LINK_DS_OFFSET_Y + y) * kTallW + 40 + LINK_DS_OFFSET_X,
               bottom.data() + y * kWidth, kWidth * 2);
}

// when an emulated frame was made, in ms of emulated time (the pictures' time stamps)
uint32_t madeMs(uint64_t emuFrame)
{
    return (uint32_t)((double)emuFrame * (1000.0 / 59.8261)) & 0x7FFFFFFFu;
}

}

void Client::videoWorker()
{
    std::vector<uint16_t> frame;
    uint32_t tileMode = 0, lastTileMode = 0;   // what the tile pictures hold (kMode*)
    while (!stopRequested)
    {
        bool gotFrame = false;
        {
            std::unique_lock<std::mutex> lock(frameMutex);
            videoCv.wait_for(lock, std::chrono::milliseconds(30),
                             [this] { return framePending || videoWake || stopRequested; });
            videoWake = false;
            if (stopRequested) break;
            if (framePending)
            {
                frame.swap(pendingFrame);
                topFrame.swap(pendingTop);
                framePending = false;
                gotFrame = true;
                curEmuFrame = pendingEmuFrame;
            }
        }
        if (videoGameChanged.exchange(false))
        {
            // (a picture taken just now may still be the old game's: dropped too)
            lastFrame.clear();
            lastTop.clear();
            gotFrame = false;
            h264Held = false;
            tileHeld = false;
        }
        // our clock - the picture's time stamp (see LINK_ECHO_MAGIC)
        if (gotFrame) emuClockOff = (uint32_t)nowMs() - madeMs(curEmuFrame);
        if (!haveVideoAddr) continue;
        videoStats(nowMs());
        if (!videoWanted || lidClosed || idle) continue;
        // the top screen while the 3DS shows it (H.264, or tiles if the 3DS can); with the
        // bottom screen off on the 3DS only the top one
        const bool top = topWanted && (h264Capable || tileTop);
        const uint32_t mode = !top ? 0 : kModeTop | (bottomOff ? kModeNoBottom : 0);
        if (mode != lastMode)
        {
            log(!top ? "video: only the bottom screen goes to the 3DS"
                : (mode & kModeNoBottom) ? "video: the top screen goes to the 3DS, without the bottom screen"
                : "video: the top screen goes to the 3DS too");
            lastMode = mode;
        }
        if (bottomOff && !top) continue;

        // statistics: how many frames apart the picture changes
        if (gotFrame && frame != lastFrame)
        {
            uint64_t gap = curEmuFrame - prevChangedEmu;
            if (prevChangedEmu != 0 && gap >= 1 && gap <= 6) statsSrcGaps[std::min<uint64_t>(gap, 4) - 1]++;
            prevChangedEmu = curEmuFrame;
        }

        processAcks();

        // the buttons: a gap of more than 100 ms makes the picture smaller at once
        // (tiles: less data per second; H.264: lower bit rate)
        if (inputGaps != inputGapsSeen)
        {
            inputGapsSeen = inputGaps;
            inputSqueeze = true;
            if (h264Capable && h264.IsOpen())
            {
                h264Bitrate = std::max(kH264MinRate, (int)(h264Bitrate * 0.8));
                h264.SetBitrate(h264Bitrate);
                rateCutMs = nowMs();
                statsRateCuts++;
            }
        }

        // the option switched while connected: from the next picture on
        const bool wantH264 = h264Supported && optionH264 && !h264Failed;
        if (wantH264 != h264Capable)
        {
            h264Capable = wantH264;
            videoResync = true;
            if (wantH264) h264ForceKey = true;   // the picture on the screen at once
            else tileLevel.assign(kAllTiles, 255);
            log(wantH264 ? "video: switched to H.264" : "video: switched to tiles");
        }
        if (h264Capable)
        {
            // the 3DS lost a frame it could not rebuild: a key frame at once. It keeps asking
            // until one arrived, so not again before the last one could have arrived
            // (none of it confirmed yet: it is on its way still, or waits in a gap of the WiFi)
            const bool keyOnWay = ackProgressMs != 0 && (int32_t)(h264KeySeq - ackProgressSeq) > 0;
            if (h264KeyWanted.exchange(false) && nowMs() - h264KeyMs >= (keyOnWay ? 200 : 70) && !h264ForceKey)
            {
                h264ForceKey = true;
                h264KeyWhy |= kKeyAsked;
                statsKeyAsks++;
                halfKeyAsks++;
            }
            // the receipts showed a data packet the 3DS could not rebuild, but it did not ask
            // (its request got lost, or an older 3DS app): a key frame after all
            if (h264UnrepairedMs != 0 && nowMs() - h264UnrepairedMs >= 150 && !h264ForceKey)
            {
                h264ForceKey = true;
                h264KeyWhy |= kKeyReceipts;
            }
            if (gotFrame)
            {
                lastFrame = frame;
                lastTop = topFrame;
            }
            // (a key frame is due while nothing moves: asked for, or a packet got lost; or the
            // newest picture was held back while the receipts stood still)
            if (gotFrame || (!lastFrame.empty() && (h264ForceKey || h264Held)))
            {
                if (!top) sendH264(lastFrame, 0);
                else if (lastTop.size() == (size_t)(kWidth * kHeight))
                {
                    makeTallFrame(lastFrame, lastTop, topSize, (mode & kModeNoBottom) != 0, tallFrame);
                    sendH264(tallFrame, mode);
                }
            }
            continue;
        }

        // melonDS hands over every frame (60 a second) even if the game drew nothing new: an
        // unchanged one only gets the repairs - the time goes to the next real picture.
        // Steady frame rate: a new picture goes out only if it was made at least tileDiv
        // frames after the last one sent (60/tileDiv pictures a second at most, chosen to fit
        // the WiFi, see tilePace). Measured by when the pictures were made, so a 30 fps game
        // at "20" gets an even 15, not 2-4-2-4. A picture that comes too soon waits: the next
        // one replaces it, or it goes out when no new one comes.
        // with the top screen: the picture for tiles holds both (see tileBase); the top one
        // as the 3DS shows it
        if (gotFrame)
        {
            const bool withTop = top && topFrame.size() == (size_t)(kWidth * kHeight);
            if (withTop)
            {
                frame.resize((size_t)kWidth * kHeight + (size_t)kTallW * 240);
                makeTopCanvas(topFrame, topSize, frame.data() + kWidth * kHeight);
            }
            tileMode = withTop ? mode : 0;
            if (!withTop && bottomOff) continue;   // (the top screen not there yet)
        }
        bool same = gotFrame && frame == lastFrame && tileMode == lastTileMode;
        bool sendNow = false;
        if (gotFrame && !same)
        {
            tileSameCount = 0;
            lastFrame = frame;
            lastTileMode = tileMode;
            // how many frames apart the game draws (2 = a 30 fps game)
            int64_t g = (int64_t)(curEmuFrame - tileLastEmu);
            if (g >= 1 && g <= 6) tileContentGap = 0.8 * tileContentGap + 0.2 * (double)g;
            tileLastEmu = curEmuFrame;
            tileHeld = true;
            int64_t since = (int64_t)(tileLastEmu - tileSentEmu);
            sendNow = since >= tileDiv || since < 0;   // (< 0: started over)
        }
        else if (tileHeld && gotFrame)
        {
            sendNow = (int64_t)(curEmuFrame - tileSentEmu) >= 2 * tileDiv;
        }
        if (sendNow)
        {
            tileHeld = false;
            tileSentEmu = tileLastEmu;
            tileSendEmu = tileLastEmu;
            sendTiles(lastFrame, lastTileMode);
            tilePace();
        }
        else if (same && !tileHeld && tilesPending() && nowMs() - tilesSentMs >= 30)
        {
            // previews (or lost tiles) on the 3DS: sharpen them at once
            sendTiles(frame, tileMode);
        }
        else if (same && !tileHeld && ++tileSameCount % 12 == 0)
        {
            // the slow refresh: 5 a second (lost packets are repaired through the receipts
            // anyway; 15 a second cost ~43 KB/s of WiFi for a picture that stands still)
            sendTiles(frame, tileMode);
        }
        else if (!gotFrame && !lastFrame.empty() && !tileHeld)
        {
            // nothing new (e.g. emulation paused): still repair lost tiles and replace
            // previews with the exact picture - once all is exact, stop. At most ~30 a second
            if ((tilesPending() || !inFlight.empty()) && nowMs() - tilesSentMs >= 30) sendTiles(lastFrame, lastTileMode);
        }
    }
    stopH264Sender();
    tilePool.reset();
}

// How long the 3DS takes to confirm a packet. The shortest of the last seconds is the
// WiFi's own delay; how far the recent ones lie above it is the queue in front of the 3DS.
void Client::stopH264Sender()
{
    if (!h264SendThread.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(h264SendMutex);
        h264SendQuit = true;
        h264SendAbort = true;
    }
    h264SendCv.notify_all();
    h264SendThread.join();
    h264SendQuit = false;
    h264SendAbort = false;
    h264SendHasJob = false;
    h264SendJob.clear();
}

// Sends the packets of each frame handed over, spread out at the pace given with it (the
// 3DS WiFi does not like bursts). Meanwhile the video thread makes the next frame.
void Client::h264SendLoop()
{
    for (;;)
    {
        std::vector<std::vector<uint8_t>> job;
        sockaddr_in to;
        double pace;
        {
            std::unique_lock<std::mutex> lock(h264SendMutex);
            h264SendCv.wait(lock, [this] { return h264SendHasJob || h264SendQuit; });
            if (h264SendQuit) return;
            job = std::move(h264SendJob);
            h264SendJob.clear();
            memcpy(&to, h264SendTo, sizeof(to));
            pace = h264SendPace;
            h264SendHasJob = false;
        }
        h264SendCv.notify_all();   // the slot is free for the next frame
        const auto t0 = std::chrono::steady_clock::now();
        size_t sentBytes = 0;
        for (const auto& pk : job)
        {
            if (h264SendAbort) break;
            {
                std::lock_guard<std::mutex> lock(udpMutex);   // keeps udpSock alive
                if (udpSock == -1) break;
                sendto((sock_t)udpSock, (const char*)pk.data(), (int)pk.size(), 0, (sockaddr*)&to, sizeof(to));
            }
            keepForResend(pk);
            sentBytes += pk.size();
            const auto due = t0 + std::chrono::microseconds((long long)(sentBytes * 1e6 / pace));
            paceUntil(due, [this] { return h264SendAbort.load(); });
        }
    }
}

// Every H.264 packet that went out is kept a while (the last kResendRing), so the 3DS can ask
// for it again (LINK_VIDCAP_NACK) - kept as it went, the 3DS takes it like the first time.
// Kept once it went out (not when handed to this thread): a packet still waiting here cannot
// be asked for (the 3DS asks for the rest of a frame it has not seen the end of).
void Client::keepForResend(const std::vector<uint8_t>& pk)
{
    if (pk.size() < sizeof(LinkFramePacket) || pk.size() > LINK_FRAME_MAX_BYTES) return;
    LinkFramePacket hdr;
    memcpy(&hdr, pk.data(), sizeof(hdr));
    std::lock_guard<std::mutex> lock(resendMutex);
    if (resendRing.empty()) resendRing.resize(kResendRing);
    ResendSlot& sl = resendRing[hdr.seq % kResendRing];
    sl.valid = true;
    sl.seq = hdr.seq;
    sl.frame = hdr.frameId;
    sl.sentMs = nowMs();
    sl.resentMs = 0;
    sl.resends = 0;
    sl.len = (uint16_t)pk.size();
    memcpy(sl.bytes.data(), pk.data(), pk.size());
}

// The 3DS asks for packets again (input thread). Each goes at most twice, and not again
// within 10 ms (the same request may come twice); only packets sent in the last 500 ms (the
// 3DS waits ~30 ms for them, but a gap of the WiFi may lie in between, see probeStall); at most 48 every 100 ms (~0.7 MB/s on top of the picture at
// worst - a WiFi that loses that much needs less data, not more). The ones picked are noted
// for processAcks: it waits for their receipt instead of counting them lost.
void Client::pickResends(const LinkVideoNack& nk, std::vector<std::vector<uint8_t>>& out)
{
    statsNacks++;
    if (!h264Capable || !haveVideoAddr) return;
    const int64_t now = nowMs();
    std::array<uint32_t, 64> seqs;
    size_t n = 0;
    for (uint32_t b = 0; b < 32; b++)
        if ((nk.mask >> b) & 1) seqs[n++] = nk.seq + b;
    std::vector<uint32_t> picked;
    {
        std::lock_guard<std::mutex> lock(resendMutex);
        if (resendRing.empty())
        {
            statsNackSeqs += (uint32_t)n;
            return;
        }
        if (nk.flags & LINK_NACK_TAIL)
        {
            // the rest of a frame: the packets of it from seq on that went out already - but
            // only those the 3DS could have had when it asked. It asks after some ms without a
            // packet of the frame; one that went out later than that (the sender was held up
            // a few ms, then caught up) is on its way, not lost - sending it again only doubled
            // it (the log: ~50 packets a second sent again, all of them there already). Could
            // have been there: sent a round trip (+2 ms) before the request came, or at most
            // 2 ms after the packet before it, which the 3DS has.
            const ResendSlot& prev = resendRing[(nk.seq - 1) % kResendRing];
            const int64_t closeMs = prev.valid && prev.seq == nk.seq - 1 && prev.frame == nk.frameId
                                        ? prev.sentMs + 2 : INT64_MIN;
            const int64_t oldMs = now - resendRttMs.load() - 2;
            uint32_t later = 0;
            for (uint32_t sq = nk.seq, i = 0; n < seqs.size() && i < kResendRing; sq++, i++)
            {
                const ResendSlot& sl = resendRing[sq % kResendRing];
                if (!sl.valid || sl.seq != sq || sl.frame != nk.frameId) break;
                if (sl.sentMs > oldMs && sl.sentMs > closeMs)
                {
                    later++;
                    continue;
                }
                seqs[n++] = sq;
            }
            statsNackSeqs += later;
            statsResentUnneeded += later;
        }
        statsNackSeqs += (uint32_t)n;
        for (size_t i = 0; i < n; i++)
        {
            ResendSlot& sl = resendRing[seqs[i] % kResendRing];
            if (!sl.valid || sl.seq != seqs[i] || now - sl.sentMs > 500)
            {
                statsResentOld++;
                continue;
            }
            if (sl.resends >= 2 || (sl.resentMs != 0 && now - sl.resentMs < 10)) continue;
            if (now - resendWindowMs >= 100)
            {
                resendWindowMs = now;
                resendWindowN = 0;
            }
            if (resendWindowN >= 48)
            {
                statsResentLimited++;
                continue;
            }
            resendWindowN++;
            sl.resends++;
            sl.resentMs = now;
            out.emplace_back(sl.bytes.begin(), sl.bytes.begin() + sl.len);
            picked.push_back(seqs[i]);
        }
    }
    if (!picked.empty())
    {
        std::lock_guard<std::mutex> nlock(nackMutex);
        for (uint32_t sq : picked)
        {
            nackedSeq[sq & (kNackRing - 1)] = sq;
            nackedMs[sq & (kNackRing - 1)] = now;
        }
    }
}

// sends the packets picked above at once, past the pacing of the frames (they are few, and
// the 3DS waits for them), from the picture's socket: the 3DS takes them like the first time
// (input thread, after the receipts that came with the request were noted: a packet they
// confirm is not sent - ackedRing is written by this thread only, so no lock to read it)
// During a dropout nothing new goes out, and if the packets on their way are really lost, the
// 3DS never learns of it: it sees a gap only by a packet behind it, and with nothing new to
// confirm its receipts stand still - until the packets counted as lost after 400 ms, although
// the WiFi was back long before. So every 40 ms one packet that went out already goes again:
// the newest the 3DS can still ask the ones before it for (32 at once). When the WiFi is back,
// the 3DS asks at once and its receipt ends the dropout. One it has already does no harm.
void Client::probeStall(int64_t now)
{
    if (!nack3ds || now - h264ProbeMs < 40) return;
    h264ProbeMs = now;
    uint32_t seq = 0;
    bool have = false;
    for (const SentPacket& p : inFlight)
    {
        if (p.sentMs > now - 80) break;
        const int32_t d = (int32_t)(p.seq - ackProgressSeq);
        if (p.h264 && d > 0 && d <= 33) { seq = p.seq; have = true; }
    }
    if (!have) return;
    std::vector<std::vector<uint8_t>> out;
    {
        std::lock_guard<std::mutex> lock(resendMutex);
        if (resendRing.empty()) return;
        const ResendSlot& sl = resendRing[seq % kResendRing];
        if (!sl.valid || sl.seq != seq) return;
        out.emplace_back(sl.bytes.begin(), sl.bytes.begin() + sl.len);
    }
    sendResends(out);
    statsProbes++;
}

void Client::sendResends(const std::vector<std::vector<uint8_t>>& out)
{
    sockaddr_in to;
    memcpy(&to, videoAddr, sizeof(to));
    std::lock_guard<std::mutex> lock(udpMutex);
    if (udpSock == -1) return;
    uint32_t sent = 0;
    for (const auto& pk : out)
    {
        LinkFramePacket hdr;
        memcpy(&hdr, pk.data(), sizeof(hdr));
        if (ackedRing[hdr.seq & (kAckRing - 1)] == hdr.seq)
        {
            statsResentUnneeded++;
            std::lock_guard<std::mutex> nlock(nackMutex);   // (not sent: nothing to wait for)
            if (nackedSeq[hdr.seq & (kNackRing - 1)] == hdr.seq) nackedMs[hdr.seq & (kNackRing - 1)] = 0;
            continue;
        }
        sendto((sock_t)udpSock, (const char*)pk.data(), (int)pk.size(), 0, (sockaddr*)&to, sizeof(to));
        sent++;
    }
    statsResent += sent;
}

void Client::noteAckDelay(int64_t delay, int64_t now)
{
    if (delay < 0 || delay > 5000) return;
    if (now - ackMinSince > 5000)
    {
        ackMinPrev = ackMinCur;
        ackMinCur = delay;
        ackMinSince = now;
    }
    else ackMinCur = std::min(ackMinCur, delay);
    resendRttMs = std::min<int64_t>(100, std::min(ackMinPrev, ackMinCur));
    ackDelayRecent = 0.7 * ackDelayRecent + 0.3 * (double)delay;
    statsAckDelaySum += delay;
    statsAckDelayN++;
    rateDelaySum += delay;
    rateDelayN++;
    statsAckDelayMax = std::max(statsAckDelayMax, delay);
}

// The steady picture rate: 60, 30, 20, 15 or 10 a second (every tileDiv-th DS frame). Like a
// console holding a frame rate: rather a steady 20 than 30 that keeps dropping. Down at once
// when the WiFi does not keep up; up only after some seconds with room to spare.
namespace
{
constexpr int kTileDivs[] = {1, 2, 3, 4, 6};
}

// a rate that fits how the game draws: a 30 fps game gets 30, 15 or 10 (20 is uneven there -
// every 3rd picture left out - and only with its option). Changes 4 or more frames apart
// (a menu with a blinking cursor, a still screen) have no rhythm to keep: every rate fits,
// each change goes out right away - the test: Pokemon's menus fell to 10-15 a second like
// that, and an animation starting there (the bag opening) came slowly
bool Client::tileDivFits(int d) const
{
    int cg = std::clamp((int)(tileContentGap + 0.5), 1, 6);
    if (cg >= 4) cg = 1;
    return d % cg == 0 || d == 6 || (d == 3 && optionTile20);
}

void Client::tileSlower(bool net)
{
    for (int d : kTileDivs)
        if (d > tileDiv && tileDivFits(d)) { tileDiv = d; break; }
    tileRoomSince = nowMs();
    if (net) tileNetSlowMs = tileRoomSince;
}

// tiles the 3DS does not have exactly yet (previews, lost ones)
bool Client::tilesPending() const
{
    // (only the screens in the picture: a lost packet of a screen that went out of it
    // marks its tiles, but they wait until it comes back)
    for (size_t t = 0; t < tileLevel.size(); t++)
        if (tileLevel[t] != 0 && ((int)t < kTiles ? tilesBottomOn : tilesTopOn)) return true;
    return false;
}

void Client::tilePace()
{
    int64_t now = nowMs();
    if (!tileDivFits(tileDiv)) { tileSlower(); return; }   // (the 20 fps option was switched off)
    // what the pictures need at this rate vs what the WiFi currently allows
    double need = tileFrameBytes * (60.0 / tileDiv);
    if (need > 0.9 * budgetBytes) { tileSlower(true); return; }
    // slower only because of how the game drew (not the WiFi): back up at once, to the fastest
    // rate that fits and has room - the animation that just started must not wait seconds
    if (now - tileNetSlowMs > 3000 && now - queueCutMs > 3000)
    {
        for (int d : kTileDivs)
        {
            if (d >= tileDiv) break;
            if (tileDivFits(d) && tileFrameBytes * (60.0 / d) < 0.6 * budgetBytes)
            {
                tileDiv = d;
                tileRoomSince = now;
                return;
            }
        }
    }
    int faster = 0;
    for (int d : kTileDivs) if (d < tileDiv && tileDivFits(d)) faster = d;
    if (faster == 0) { tileRoomSince = now; return; }
    bool room = tileFrameBytes * (60.0 / faster) < 0.6 * budgetBytes && now - queueCutMs > 3000;
    if (!room) tileRoomSince = now;
    else if (now - tileRoomSince > 3000)
    {
        tileDiv = faster;
        tileRoomSince = now;
    }
}

// Decide for packets in flight whether the 3DS got them; lost packets get
// their tiles queued for resending right away.
void Client::processAcks()
{
    std::lock_guard<std::mutex> lock(videoMutex);   // (ackedRing is filled by the input thread)
    bool valid = ackValid || ackNew;
    ackValid = valid;
    ackNew = false;
    uint32_t aSeq = ackSeq;
    uint64_t aMask = ackMask;

    int64_t now = nowMs();
    // how many packets went out that the 3DS has not confirmed yet: a real queue in the WiFi
    if (valid)
    {
        acksBehind = (int32_t)((videoSeq - 1) - aSeq);
        // (the receipts go further: the WiFi carries our packets)
        if (aSeq != ackProgressSeq || ackProgressMs == 0)
        {
            ackProgressSeq = aSeq;
            ackProgressMs = now;
        }
    }
    // a packet counted lost: what it means for the picture (see below). (afterResend: it
    // went again and no receipt came - the 3DS, which asked for it, also asks for the key
    // frame itself if it really lacks it; its receipt may only have been left out, as one
    // far behind the newest seq is not in the receipts' 64)
    const auto countLost = [&](const SentPacket& p, bool afterResend)
    {
        for (uint16_t t : p.tiles) tileLevel[t] = 255;
        // a data packet not confirmed: the 3DS could not rebuild it from the parity (it
        // confirms a rebuilt one as if it had arrived) and waits for a key frame - unless
        // one went out after it already (as in Azahar-Link: switching the top screen on,
        // the 3DS misses packets while its decoder starts anew, and each would ask for a
        // key frame again). The 3DS asks for the key frame itself; the receipts only stand
        // in if it does not (see videoWorker). And for a while more repair packets go with
        // every frame. A lost parity packet breaks nothing.
        if (p.h264 && !p.parity)
        {
            statsLostData++;
            if (p.parts != 0) statsLostPos[std::min(2, p.index * 3 / p.parts)]++;
            if ((int32_t)(p.seq - h264KeySeq) >= 0)
            {
                if (h264UnrepairedMs == 0 && !afterResend) h264UnrepairedMs = nowMs();
                h264BoostUntil = nowMs() + 20'000;
                h264LossSinceKey = true;
            }
        }
        else if (p.h264) statsLostParity++;
        if (p.h264) halfLost++;
        statLost++;
        statsLost++;
        watchLost++;
    };
    // the 3DS asked for it again and it went again (LINK_VIDCAP_NACK) not long ago
    const auto resentRecently = [&](uint32_t sq)
    {
        const uint32_t slot = sq & (kNackRing - 1);
        std::lock_guard<std::mutex> nlock(nackMutex);
        return nackedSeq[slot] == sq && nackedMs[slot] != 0 && now - nackedMs[slot] < 250;
    };
    while (!inFlight.empty())
    {
        SentPacket& p = inFlight.front();
        bool received = false, lost = false;
        if (valid)
        {
            int32_t d = (int32_t)(aSeq - p.seq);
            if (d >= 0)
            {
                received = (d < 64 && ((aMask >> d) & 1)) || ackedRing[p.seq & (kAckRing - 1)] == p.seq;
                if (p.fec || p.h264)
                    // the 3DS may still rebuild it from the parity at the end of its frame:
                    // only lost once packets after the whole frame were confirmed
                    lost = !received && (int32_t)(aSeq - p.frameEnd) >= 2;
                else
                    lost = !received && d >= 3;   // newer packets arrived, this one did not
            }
        }
        // no receipt in time (e.g. it was the last packet before a pause). With parity 600 ms:
        // a queue in the WiFi is no loss, and counting it as one sends everything again
        // H.264 waits longer as well: a wrong "lost" costs a key frame there
        if (!received && now - p.sentMs > (p.h264 ? 400 : p.fec ? 600 : 150)) lost = true;
        if (!received && !lost) break;
        if (lost && p.h264 && resentRecently(p.seq))
        {
            // it went again: its receipt comes a round trip later (waited for aside, so the
            // packets behind it are judged as usual meanwhile)
            nackWait.push_back(std::move(p));
            inFlight.pop_front();
            continue;
        }
        if (lost) countLost(p, false);
        else
        {
            // a packet that went again, confirmed before it counted as lost (its first one may
            // have come late, or the one sent again came quickly): for the log only
            if (p.h264 && resentRecently(p.seq)) statsResentOk++;
            statReceived++;
            statsReceived++;
            watchReceived++;
            if (p.h264) halfReceived++;
            noteAckDelay(now - p.sentMs, now);
        }
        inFlight.pop_front();
    }

    // Packets that went again: confirmed - the frame was saved (no key frame); for the data
    // rate they still count as lost (the WiFi lost them once). No receipt 250 ms after going
    // again: lost after all, as above
    for (auto it = nackWait.begin(); it != nackWait.end();)
    {
        const int32_t d = (int32_t)(aSeq - it->seq);
        const bool got = (valid && d >= 0 && d < 64 && ((aMask >> d) & 1)) ||
                         ackedRing[it->seq & (kAckRing - 1)] == it->seq;
        if (got)
        {
            statsResentOk++;
            statLost++;
            halfLost++;
            statsReceived++;
            watchReceived++;
            it = nackWait.erase(it);
        }
        else if (!resentRecently(it->seq) || nackWait.size() > 512)
        {
            statsResentLost++;
            countLost(*it, true);
            it = nackWait.erase(it);
        }
        else ++it;
    }

    // Nearly everything "lost": receipts far behind (the WiFi queues our packets) or ahead of
    // what we sent (receipts stuck). Behind: much less data at once so the queue drains;
    // ahead: start over with a full picture.
    if (watchReceived + watchLost >= 200)
    {
        if (watchLost * 10 >= (watchReceived + watchLost) * 9)
        {
            int32_t behind = (int32_t)((videoSeq - 1) - aSeq);
            if (valid && behind < 0)
            {
                log(strf("video: receipts ahead of what was sent (%u vs %u) - starting over", aSeq, videoSeq - 1));
                videoResync = true;
                h264ForceKey = true;
            }
            else
            {
                log(strf("video: the WiFi holds back %d packets - much less data for now", behind));
                queueSqueeze = true;
            }
        }
        watchReceived = watchLost = 0;
    }

    // never let the list grow without bound
    while (inFlight.size() > 2048)
    {
        for (uint16_t t : inFlight.front().tiles) tileLevel[t] = 255;
        inFlight.pop_front();
    }
}

namespace
{

// Encode one 8x8 tile as compactly as possible. Returns the tile type and
// writes the payload into `out` (at most 128 bytes), size into `size`.
unsigned encodeTile(const uint16_t* src, uint8_t* out, size_t& size, int stride)
{
    const int kWidth = stride;   // (rows `stride` apart: the bottom DS screen or the top canvas)
    uint16_t pal[16];
    int n = 0;
    for (int y = 0; y < 8 && n <= 16; y++)
    {
        for (int x = 0; x < 8; x++)
        {
            uint16_t c = src[y * kWidth + x];
            int i = 0;
            while (i < n && pal[i] != c) i++;
            if (i == n)
            {
                if (n == 16) { n = 17; break; }
                pal[n++] = c;
            }
        }
    }

    auto indexOf = [&](uint16_t c) { int i = 0; while (pal[i] != c) i++; return i; };

    if (n == 1)
    {
        memcpy(out, &pal[0], 2);
        size = 2;
        return LINK_TILE_SOLID_T;
    }
    if (n == 2)
    {
        memcpy(out, pal, 4);
        for (int y = 0; y < 8; y++)
        {
            uint8_t row = 0;
            for (int x = 0; x < 8; x++)
                if (indexOf(src[y * kWidth + x])) row |= (uint8_t)(1 << x);
            out[4 + y] = row;
        }
        size = 12;
        return LINK_TILE_PAL2;
    }
    if (n <= 4)
    {
        memset(out, 0, 8);
        memcpy(out, pal, n * 2);
        for (int y = 0; y < 8; y++)
        {
            uint16_t row = 0;
            for (int x = 0; x < 8; x++) row |= (uint16_t)(indexOf(src[y * kWidth + x]) << (x * 2));
            memcpy(out + 8 + y * 2, &row, 2);
        }
        size = 24;
        return LINK_TILE_PAL4;
    }
    if (n <= 16)
    {
        memset(out, 0, 32);
        memcpy(out, pal, n * 2);
        for (int y = 0; y < 8; y++)
        {
            uint32_t row = 0;
            for (int x = 0; x < 8; x++) row |= (uint32_t)indexOf(src[y * kWidth + x]) << (x * 4);
            memcpy(out + 32 + y * 4, &row, 4);
        }
        size = 64;
        return LINK_TILE_PAL16;
    }
    for (int y = 0; y < 8; y++) memcpy(out + y * 16, &src[y * kWidth], 16);
    size = 128;
    return LINK_TILE_RAW;
}

// lossy previews: average 2x2 (HALF, 4x4 result) or 4x4 (QUARTER, 2x2 result) blocks
void encodeReduced(const uint16_t* src, int block, uint16_t* out, int stride)
{
    const int kWidth = stride;
    int n = 8 / block;
    for (int by = 0; by < n; by++)
        for (int bx = 0; bx < n; bx++)
        {
            unsigned r = 0, g = 0, b = 0;
            for (int dy = 0; dy < block; dy++)
                for (int dx = 0; dx < block; dx++)
                {
                    uint16_t c = src[(by * block + dy) * kWidth + bx * block + dx];
                    r += c >> 11; g += (c >> 5) & 0x3F; b += c & 0x1F;
                }
            unsigned cnt = block * block;
            out[by * n + bx] = (uint16_t)(((r / cnt) << 11) | ((g / cnt) << 5) | (b / cnt));
        }
}

// (as in Azahar-Link)
// BC1 (see LINK_VIDCAP_TILE_BC1): (2a + b) / 3 per channel, exactly as the 3DS does it
uint16_t bc1Mix(uint16_t a, uint16_t b) {
    const unsigned r = (2 * (a >> 11) + (b >> 11)) / 3;
    const unsigned g = (2 * ((a >> 5) & 63) + ((b >> 5) & 63)) / 3;
    const unsigned bl = (2 * (a & 31) + (b & 31)) / 3;
    return (uint16_t)((r << 11) | (g << 5) | bl);
}

// the indices for a block with these two colours; returns the error (red and blue count
// twice: 5 bits against green's 6)
unsigned bc1Indices(const int (&px)[16][3], uint16_t c0, uint16_t c1, uint32_t& idx) {
    const uint16_t pal[4] = {c0, c1, bc1Mix(c0, c1), bc1Mix(c1, c0)};
    int pc[4][3];
    for (int k = 0; k < 4; k++) {
        pc[k][0] = pal[k] >> 11;
        pc[k][1] = (pal[k] >> 5) & 63;
        pc[k][2] = pal[k] & 31;
    }
    unsigned err = 0;
    idx = 0;
    for (int i = 0; i < 16; i++) {
        unsigned best = ~0u;
        uint32_t bk = 0;
        for (uint32_t k = 0; k < 4; k++) {
            const int dr = (px[i][0] - pc[k][0]) * 2, dg = px[i][1] - pc[k][1],
                      db = (px[i][2] - pc[k][2]) * 2;
            const unsigned d = (unsigned)(dr * dr + dg * dg + db * db);
            if (d < best) {
                best = d;
                bk = k;
            }
        }
        err += best;
        idx |= bk << (2 * i);
    }
    return err;
}

// one 4x4 block (rows `stride` apart) as BC1: 8 bytes
void encodeBc1Block(const uint16_t* src, int stride, uint8_t* out) {
    int px[16][3];
    for (int i = 0; i < 16; i++) {
        const uint16_t c = src[(i / 4) * stride + (i % 4)];
        px[i][0] = c >> 11;
        px[i][1] = (c >> 5) & 63;
        px[i][2] = c & 31;
    }
    // the two pixels furthest apart as the ends
    int ia = 0, ib = 0, widest = -1;
    for (int a = 0; a < 16; a++) {
        for (int b = a + 1; b < 16; b++) {
            const int dr = (px[a][0] - px[b][0]) * 2, dg = px[a][1] - px[b][1],
                      db = (px[a][2] - px[b][2]) * 2;
            const int d = dr * dr + dg * dg + db * db;
            if (d > widest) {
                widest = d;
                ia = a;
                ib = b;
            }
        }
    }
    const auto pack = [](double r, double g, double b) {
        const int ri = std::clamp((int)(r + 0.5), 0, 31);
        const int gi = std::clamp((int)(g + 0.5), 0, 63);
        const int bi = std::clamp((int)(b + 0.5), 0, 31);
        return (uint16_t)((ri << 11) | (gi << 5) | bi);
    };
    uint16_t c0 = pack(px[ia][0], px[ia][1], px[ia][2]);
    uint16_t c1 = pack(px[ib][0], px[ib][1], px[ib][2]);
    uint32_t idx;
    unsigned err = bc1Indices(px, c0, c1, idx);
    // then the ends that fit these indices best (least squares), twice, if that is closer
    for (int pass = 0; pass < 2 && err > 0; pass++) {
        static constexpr double kW[4] = {1.0, 0.0, 2.0 / 3.0, 1.0 / 3.0};
        double aa = 0, ab = 0, bb = 0, x[3] = {}, y[3] = {};
        for (int i = 0; i < 16; i++) {
            const double w = kW[(idx >> (2 * i)) & 3];
            aa += w * w;
            ab += w * (1 - w);
            bb += (1 - w) * (1 - w);
            for (int ch = 0; ch < 3; ch++) {
                x[ch] += w * px[i][ch];
                y[ch] += (1 - w) * px[i][ch];
            }
        }
        const double det = aa * bb - ab * ab;
        if (det < 1e-6) {
            break;
        }
        double e0[3], e1[3];
        for (int ch = 0; ch < 3; ch++) {
            e0[ch] = (x[ch] * bb - y[ch] * ab) / det;
            e1[ch] = (y[ch] * aa - x[ch] * ab) / det;
        }
        const uint16_t n0 = pack(e0[0], e0[1], e0[2]), n1 = pack(e1[0], e1[1], e1[2]);
        uint32_t nidx;
        const unsigned nerr = bc1Indices(px, n0, n1, nidx);
        if (nerr >= err) {
            break;
        }
        c0 = n0;
        c1 = n1;
        idx = nidx;
        err = nerr;
    }
    memcpy(out, &c0, 2);
    memcpy(out + 2, &c1, 2);
    memcpy(out + 4, &idx, 4);
}

// an 8x8 tile as BC1: four blocks (top left, top right, bottom left, bottom right), 32 bytes
void encodeBc1(const uint16_t* src, int stride, uint8_t* out) {
    for (int blk = 0; blk < 4; blk++) {
        encodeBc1Block(src + (blk >> 1) * 4 * stride + (blk & 1) * 4, stride, out + blk * 8);
    }
}

struct EncTile
{
    int t;
    unsigned type;
    size_t size;
    uint8_t level;      // 0 exact, 1 half, 2 quarter
    uint8_t data[128];
};

// bc1: level 1 as BC1 instead of half the resolution (LINK_VIDCAP_TILE_BC1, with the top screen)
void makeLevel(EncTile& e, const uint16_t* src, uint8_t level, int stride, bool bc1 = false)
{
    e.level = level;
    if (level == 0)
    {
        e.type = encodeTile(src, e.data, e.size, stride);
        return;
    }
    e.type = level == 1 ? LINK_TILE_HALF : LINK_TILE_QUARTER;
    e.size = level == 1 ? 32 : 8;
    if (level == 1 && bc1) encodeBc1(src, stride, e.data);
    else
    {
        uint16_t px[16];
        encodeReduced(src, level == 1 ? 2 : 4, px, stride);
        memcpy(e.data, px, e.size);
    }
    // exact encodings that are already tiny are never worth reducing
    uint8_t tmp[128];
    size_t exactSize;
    unsigned exactType = encodeTile(src, tmp, exactSize, stride);
    if (exactSize <= e.size) { e.type = exactType; e.size = exactSize; memcpy(e.data, tmp, exactSize); e.level = 0; }
}

// Tiles of both screens, numbered one after the other: the bottom DS screen (32x24), then the
// top screen as the 3DS shows it (400x240 = 50x30, LINK_TILE_SCREEN_TOP). The picture for
// tiles holds them the same way: the bottom screen (256 wide), then the top one (400 wide).
int tileBase(int t)
{
    if (t < kTiles) return (t / kTilesX) * 8 * kWidth + (t % kTilesX) * 8;
    t -= kTiles;
    return kWidth * kHeight + (t / kTopTilesX) * 8 * kTallW + (t % kTopTilesX) * 8;
}
int tileStride(int t) { return t < kTiles ? kWidth : kTallW; }

int tilePayload(unsigned type)
{
    switch (type)
    {
    case LINK_TILE_RAW: return 128;
    case LINK_TILE_SOLID_T: return 2;
    case LINK_TILE_PAL2: return 12;
    case LINK_TILE_PAL4: return 24;
    case LINK_TILE_PAL16: return 64;
    case LINK_TILE_HALF: return 32;
    case LINK_TILE_QUARTER: return 8;
    case LINK_TILE_META: return 4;
    default: return -1;
    }
}

}

// Tiles packed with LZ4 (see LinkProto.h): each raw packet (up to about twice the size of a
// packet) is packed; a packed packet that is still too big, or one that packing does not make
// smaller, is split at its middle entry until every piece fits - packed or as it is.
void Client::packTilePackets(std::vector<std::vector<uint8_t>>& packets,
                             std::vector<std::vector<uint16_t>>& packetTiles)
{
    constexpr size_t H = sizeof(LinkFramePacket);
    std::vector<std::vector<uint8_t>> out;
    std::vector<std::vector<uint16_t>> outTiles;
    std::vector<char> lz(LZ4_compressBound(4096));
    for (size_t p = 0; p < packets.size(); p++)
    {
        const std::vector<uint8_t>& raw = packets[p];
        // the entries: where each starts, and whether it is a tile (META is not)
        struct Ent { size_t off, len; bool tile; };
        std::vector<Ent> ents;
        for (size_t off = H; off + 2 <= raw.size();)
        {
            uint16_t head;
            memcpy(&head, &raw[off], 2);
            unsigned type = head >> LINK_TILE_TYPE_SHIFT;
            int sz = tilePayload(type);
            if (sz < 0 || off + 2 + sz > raw.size()) break;
            ents.push_back({off, (size_t)(2 + sz), type != LINK_TILE_META});
            off += 2 + sz;
        }
        // tiles of this packet, in entry order
        const std::vector<uint16_t>& tiles = packetTiles[p];
        std::vector<size_t> tileIndex(ents.size());
        for (size_t i = 0, t = 0; i < ents.size(); i++)
        {
            tileIndex[i] = t;
            if (ents[i].tile) t++;
        }
        // entries [a, b) as one packet, split if needed
        std::function<void(size_t, size_t)> packRange = [&](size_t a, size_t b)
        {
            if (a >= b) return;
            size_t from = ents[a].off, to = ents[b - 1].off + ents[b - 1].len;
            size_t rawLen = to - from;
            int c = LZ4_compress_default((const char*)&raw[from], lz.data(), (int)rawLen, (int)lz.size());
            std::vector<uint8_t> pk;
            LinkFramePacket hdr = {};
            hdr.entryCount = (uint16_t)(b - a);
            // MDFX: with the packed size (a packet rebuilt on the 3DS is zero-padded, and LZ4
            // needs the exact size)
            size_t zh = tileLz4x ? 4 : 2;
            if (c > 0 && (size_t)c + zh < rawLen && H + zh + (size_t)c <= LINK_FRAME_MAX_BYTES)
            {
                hdr.magic = tileLz4x ? LINK_FRAMEZX_MAGIC : LINK_FRAMEZ_MAGIC;
                pk.resize(H + zh + c);
                uint16_t rl = (uint16_t)rawLen, pl = (uint16_t)c;
                memcpy(&pk[H], &rl, 2);
                if (tileLz4x) memcpy(&pk[H + 2], &pl, 2);
                memcpy(&pk[H + zh], lz.data(), c);
            }
            else if (H + rawLen <= LINK_FRAME_MAX_BYTES)
            {
                hdr.magic = LINK_FRAME_MAGIC;
                pk.resize(H + rawLen);
                memcpy(&pk[H], &raw[from], rawLen);
            }
            else
            {
                size_t mid = a + (b - a) / 2;
                packRange(a, mid);
                packRange(mid, b);
                return;
            }
            memcpy(pk.data(), &hdr, H);
            statsCmpRaw += rawLen;
            statsCmpLz4 += pk.size() - H;
            size_t t0 = tileIndex[a];
            size_t t1 = b < ents.size() ? tileIndex[b] : tiles.size();
            out.push_back(std::move(pk));
            outTiles.emplace_back(tiles.begin() + t0, tiles.begin() + t1);
        };
        packRange(0, ents.size());
    }
    // how well it packs: the next frames may then take that much more (see sendTiles)
    size_t rawSum = 0, packedSum = 0;
    for (const auto& pk : out) packedSum += pk.size();
    for (const auto& pk : packets) rawSum += pk.size();
    if (rawSum > 4096) lz4Ratio = 0.8 * lz4Ratio + 0.2 * ((double)packedSum / rawSum);
    packets = std::move(out);
    packetTiles = std::move(outTiles);
}

void Client::sendTiles(const std::vector<uint16_t>& frame, uint32_t mode)
{
    // Rule: every tile whose content changed is sent in the same update, so the 3DS never
    // shows a mix of old and new. The data rate follows the WiFi (less when packets get lost
    // or a queue builds up); a frame may take one picture's time of it. Only if a frame would
    // take longer are tiles sent coarser (half, then quarter resolution). Spare budget
    // sharpens previews and refreshes a few tiles.
    constexpr int kRefreshPerFrame = 12;   // every tile again now and then: all 768 in ~64 frames
    constexpr double kMinRate = 0.5e6, kMaxRate = 4.0e6;   // bytes per second
    constexpr double kMaxFrameSeconds = 0.09;

    // with the top screen (LINK_VIDCAP_TILE_TOP): the bottom screen, then the top one as the
    // 3DS shows it (see makeTopCanvas); without the bottom screen its part stays unused
    const bool withTop = (mode & kModeTop) != 0;
    const bool withBottom = !withTop || !(mode & kModeNoBottom);
    if (frame.size() != (size_t)(kWidth * kHeight) + (withTop ? (size_t)kTallW * 240 : 0)) return;
    auto encodeT0 = std::chrono::steady_clock::now();
    constexpr size_t kAllPixels = (size_t)kWidth * kHeight + (size_t)kTallW * 240;
    if (videoResync.exchange(false) || shownSource.size() != kAllPixels)
    {
        shownSource.assign(kAllPixels, 0);
        tileLevel.assign(kAllTiles, 255);   // send everything
        inFlight.clear();
        nackWait.clear();
        {
            std::lock_guard<std::mutex> lock(videoMutex);
            ackValid = ackNew = false;
        }
        if (videoSeq == 0)   // start where a previous session cannot be ahead
            videoSeq = (uint32_t)(nowMs() * 4);
        budgetBytes = 1.5e6;
        statReceived = statLost = 0;
    }
    // a screen that comes into the picture comes whole
    if (withTop && !tilesTopOn) std::fill(tileLevel.begin() + kTiles, tileLevel.end(), 255);
    if (withBottom && !tilesBottomOn) std::fill(tileLevel.begin(), tileLevel.begin() + kTiles, 255);
    tilesTopOn = withTop;
    tilesBottomOn = withBottom;
    const auto inPicture = [&](int t) { return t < kTiles ? withBottom : withTop; };
    // with the top screen, moving tiles that do not fit go as BC1 (close to the picture)
    // instead of half size (as in Azahar-Link; the 3DS knows it from the layout entry)
    // (encoded on several cores, see the degrade step - in one thread it cost pictures)
    const bool bc1 = tileBc1 && tileTop;

    // adapt the data rate: more while the WiFi keeps up, less when packets get lost
    if (statReceived + statLost >= 30)
    {
        double loss = (double)statLost / (statReceived + statLost);
        if (loss > 0.05) budgetBytes *= 0.8;
        else if (loss < 0.02 && nowMs() - queueCutMs > 1000) budgetBytes += 50e3;   // (not right after a queue)
        budgetBytes = std::min(kMaxRate, std::max(kMinRate, budgetBytes));
        statReceived = statLost = 0;
    }
    // the buttons come first: if their packets got stuck, make room at once
    if (inputSqueeze.exchange(false)) budgetBytes = std::max(kMinRate, budgetBytes * 0.7);
    // a queue builds up in the WiFi: less, before the picture lags behind by hundreds of ms.
    // Cut from what actually goes out, not from the allowance (which may be far above it)
    double actual = std::max(kMinRate, tilesRateActual);
    if (queueSqueeze.exchange(false))
    {
        budgetBytes = std::max(kMinRate, std::min(budgetBytes, actual) * 0.5);
        queueCutMs = nowMs();
        tileSlower(true);
    }
    else if (acksBehind > 150 && nowMs() - queueCutMs > 200)
    {
        // more than ~150 packets out but not confirmed: a real queue
        budgetBytes = std::max(kMinRate, std::min(budgetBytes, actual) * 0.75);
        queueCutMs = nowMs();
        statsQueueCuts++;
        tileSlower(true);
    }
    const double bytesPerSec = budgetBytes;
    // with the 3DS pacing by time stamps a frame must be out within one picture of a 30 fps
    // game (else it is late and the next one waits): bigger changes come as previews first
    // (packed with LZ4 the same bytes on the air hold that much more; the parity goes out too)
    double window = tileTs ? std::min(tileDiv / 60.0, 1.0 / 30.0) : kMaxFrameSeconds;
    if (withTop)
    {
        // with the top screen far more changes: as in Azahar-Link, a picture gets what the WiFi
        // carries at the rate aimed for ("Quality": sharper 15 a second, balanced and smoother
        // 30), with room to spare - else the steady rate halves. What moves comes coarser then
        // and gets exact once it stands still.
        constexpr double kTopFps[3] = {15.0, 30.0, 30.0};
        // (0.75/0.55/0.45 before: at 1.5-2 MB/s the 3DS's WiFi built up queues -
        // receipts after 30-60 ms instead of ~6, pauses of 0.3-0.6 s, then everything
        // coarse at once; a bit less data per picture keeps it out of that)
        constexpr double kTopShare[3] = {0.60, 0.45, 0.35};
        const int q = std::clamp(topQuality.load(), 0, 2);
        window = kTopShare[q] / kTopFps[q];
    }
    size_t budget = (size_t)(bytesPerSec * window /
                             (tileLz4 ? std::clamp(lz4Ratio, 0.35, 1.0) : 1.0) /
                             (tileRs ? 4.0 / 3.0 : 1.0));
    // no more packets than the 3DS can repair (it keeps a frame's packets for that)
    const size_t maxPackets = tileTop ? LINK_TILE_MAX_PACKETS_TOP : LINK_TILE_MAX_PACKETS;
    budget = std::min(budget, (size_t)((maxPackets - 16) * (LINK_FRAME_MAX_BYTES - sizeof(LinkFramePacket)) /
                                       (tileLz4 ? std::clamp(lz4Ratio, 0.35, 1.0) : 1.0)));

    auto contentChanged = [&](int t)
    {
        int base = tileBase(t), w = tileStride(t);
        for (int y = 0; y < 8; y++)
            if (memcmp(&frame[base + y * w], &shownSource[base + y * w], 16) != 0) return true;
        return false;
    };

    // 1) mandatory: changed content or unknown state (lost packets)
    std::vector<EncTile> must;
    std::vector<uint8_t> isMust(kAllTiles, 0);
    size_t total = 0;
    for (int t = 0; t < kAllTiles; t++)
    {
        if (!inPicture(t)) continue;
        if (tileLevel[t] != 255 && !contentChanged(t)) continue;
        isMust[t] = 1;
        EncTile e;
        e.t = t;
        makeLevel(e, &frame[tileBase(t)], 0, tileStride(t));
        total += 2 + e.size;
        must.push_back(e);
    }

    // degrade the biggest tiles step by step until everything fits
    for (uint8_t level = 1; level <= 2 && total > budget; level++)
    {
        std::vector<size_t> idx(must.size());
        for (size_t i = 0; i < idx.size(); i++) idx[i] = i;
        std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) { return must[a].size > must[b].size; });
        if (level == 1 && bc1)
        {
            // which ones is known from the sizes alone (a coarse tile is always 32 bytes); the
            // BC1 encoding of them then runs on several cores (as in Azahar-Link)
            std::vector<size_t> pick;
            for (size_t i : idx)
            {
                if (total <= budget) break;
                if (must[i].level >= 1) continue;
                total = total - must[i].size + 32;
                pick.push_back(i);
            }
            const size_t n = pick.size();
            // (each worker its own tiles: k = w, w + workers, ...)
            if (n >= 64 && !tilePool)
            {
                const unsigned cores = std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
                if (cores > 1) tilePool = std::make_unique<TilePool>(cores - 1);
            }
            const unsigned workers = n >= 64 && tilePool ? tilePool->Workers() : 1u;
            const std::function<void(unsigned)> work = [&](unsigned w)
            {
                for (size_t k = w; k < n; k += workers)
                {
                    EncTile& e = must[pick[k]];
                    makeLevel(e, &frame[tileBase(e.t)], 1, tileStride(e.t), true);
                }
            };
            if (workers > 1) tilePool->Run(work);
            else work(0);
            continue;
        }
        for (size_t i : idx)
        {
            if (total <= budget) break;
            EncTile& e = must[i];
            if (e.level >= level) continue;
            size_t before = e.size;
            makeLevel(e, &frame[tileBase(e.t)], level, tileStride(e.t), bc1);
            total = total - before + e.size;
        }
    }

    // 2) optional, with what is left: sharpen previews, refresh a few tiles
    std::vector<EncTile> extra;
    size_t room = total < budget ? budget - total : 0;
    std::vector<uint8_t> isRefresh(kAllTiles, 0);
    for (int i = 0; i < kRefreshPerFrame; i++) isRefresh[(refreshCursor + i) % kAllTiles] = 1;
    refreshCursor = (refreshCursor + kRefreshPerFrame) % kAllTiles;
    int lastExtra = -1;
    for (int i = 0; i < kAllTiles && room > 12; i++)
    {
        int t = (int)((scanStart + i) % kAllTiles);
        if (isMust[t] || !inPicture(t)) continue;
        if (tileLevel[t] == 0 && !isRefresh[t]) continue;
        EncTile e;
        e.t = t;
        makeLevel(e, &frame[tileBase(t)], 0, tileStride(t));
        if (2 + e.size > room && tileLevel[t] == 2) makeLevel(e, &frame[tileBase(t)], 1, tileStride(t), bc1);   // at least one step sharper
        if (2 + e.size > room || (e.level >= tileLevel[t] && !isRefresh[t])) continue;
        room -= 2 + e.size;
        extra.push_back(e);
        lastExtra = t;
    }
    if (lastExtra >= 0) scanStart = (uint32_t)((lastExtra + 1) % kAllTiles);

    if (must.empty() && extra.empty()) return;
    auto sendT0 = std::chrono::steady_clock::now();
    tilesSentMs = nowMs();
    statsEncodeMs += std::chrono::duration<double, std::milli>(sendT0 - encodeT0).count();

    // 3) pack: mandatory tiles first, then the extras
    std::vector<std::vector<uint8_t>> packets;
    std::vector<std::vector<uint16_t>> packetTiles;
    std::vector<uint8_t> cur;
    std::vector<uint16_t> curTiles;
    uint16_t curEntries = 0;
    auto finish = [&]()
    {
        if (!curEntries) return;
        LinkFramePacket hdr = {};
        hdr.magic = LINK_FRAME_MAGIC;
        hdr.entryCount = curEntries;
        memcpy(cur.data(), &hdr, sizeof(hdr));
        packets.push_back(std::move(cur));
        packetTiles.push_back(std::move(curTiles));
        cur.clear();
        curTiles.clear();
        curEntries = 0;
    };
    // with LZ4 the raw packets may be up to twice as big: each gets packed, and one that
    // does not fit then is split in two halves that fit even unpacked
    const size_t rawLimit = tileLz4 ? 2 * (LINK_FRAME_MAX_BYTES - sizeof(LinkFramePacket)) - 2 + sizeof(LinkFramePacket)
                                    : LINK_FRAME_MAX_BYTES;
    auto add = [&](const EncTile& e)
    {
        size_t need = 2 + e.size;
        if (cur.empty()) cur.resize(sizeof(LinkFramePacket));
        if (cur.size() + need > rawLimit)
        {
            finish();
            cur.resize(sizeof(LinkFramePacket));
        }
        // (the top screen's tiles: their index on it, and the screen)
        uint16_t head = (uint16_t)(e.t < kTiles ? e.t
                                   : (e.t - kTiles) | (LINK_TILE_SCREEN_TOP << LINK_TILE_SCREEN_SHIFT));
        head |= (uint16_t)(e.type << LINK_TILE_TYPE_SHIFT);
        size_t off = cur.size();
        cur.resize(off + need);
        memcpy(&cur[off], &head, 2);
        memcpy(&cur[off + 2], e.data, e.size);
        curEntries++;
        curTiles.push_back((uint16_t)e.t);

        int base = tileBase(e.t), w = tileStride(e.t);
        for (int y = 0; y < 8; y++)
            memcpy(&shownSource[base + y * w], &frame[base + y * w], 16);
        tileLevel[e.t] = e.level;
    };
    if (tileTs)
    {
        // when the picture was made: the 3DS shows them as evenly paced as they were made
        uint32_t made = madeMs(tileSendEmu);
        if (made == 0) made = 1;
        // nothing changed (only sharper previews, refreshes): the time of the picture it
        // belongs to - the 3DS then does not count it as a new picture in its pacing
        if (must.empty() && tileLastMade != 0) made = tileLastMade;
        tileLastMade = made;
        cur.resize(sizeof(LinkFramePacket) + 6);
        uint16_t head = (uint16_t)(LINK_TILE_META << LINK_TILE_TYPE_SHIFT);
        memcpy(&cur[sizeof(LinkFramePacket)], &head, 2);
        memcpy(&cur[sizeof(LinkFramePacket) + 2], &made, 4);
        curEntries = 1;
    }
    if (tileTop)
    {
        // what the picture holds (the 3DS shows the top screen from it; 0: only the bottom)
        const uint32_t layout = (!withTop ? 0 : LINK_FRAME_TOP | (withBottom ? 0 : LINK_FRAME_NOBOTTOM)) |
                                (bc1 ? LINK_FRAME_BC1 : 0u);
        if (cur.empty()) cur.resize(sizeof(LinkFramePacket));
        size_t off = cur.size();
        cur.resize(off + 6);
        uint16_t head = (uint16_t)((LINK_TILE_META << LINK_TILE_TYPE_SHIFT) | LINK_TILE_META_LAYOUT);
        memcpy(&cur[off], &head, 2);
        memcpy(&cur[off + 2], &layout, 4);
        curEntries++;
    }
    for (const EncTile& e : must) add(e);
    for (const EncTile& e : extra) add(e);
    finish();
    if (packets.empty()) return;
    if (tileLz4) packTilePackets(packets, packetTiles);

    // everything before baseSeq is confirmed, or lost and repaired by this frame
    uint32_t baseSeq = inFlight.empty() ? videoSeq : inFlight.front().seq;

    sockaddr_in to;
    memcpy(&to, videoAddr, sizeof(to));
    uint32_t frameId = ++videoFrameId;
    size_t k = packets.size();
    // Reed-Solomon parity (see LinkProto.h): about a third extra (at least 2) - each byte more
    // takes WiFi time from the buttons
    size_t groups = !tileRs || k > maxPackets
                        ? 0
                        : std::min<size_t>(LINK_TILE_MAX_PARITY, std::max<size_t>(2, (k + 2) / 3));
    uint32_t firstSeq = videoSeq;
    for (size_t i = 0; i < k; i++)
    {
        std::vector<uint8_t>& pk = packets[i];
        LinkFramePacket hdr;
        memcpy(&hdr, pk.data(), sizeof(hdr));
        hdr.frameId = frameId;
        hdr.seq = videoSeq++;
        hdr.baseSeq = baseSeq;
        hdr.flags = (uint16_t)((i << LINK_FRAME_INDEX_SHIFT) | (i + 1 == k ? LINK_FRAME_LAST : 0));
        memcpy(pk.data(), &hdr, sizeof(hdr));
    }
    std::vector<uint8_t> parity(groups * LINK_FRAME_MAX_BYTES, 0);
    for (size_t j = 0; j < groups; j++)
    {
        uint8_t* par = &parity[j * LINK_FRAME_MAX_BYTES];
        for (size_t i = 0; i < k; i++)
        {
            uint8_t c = linkCauchy((int)j, (int)i, (int)groups);
            uint8_t tab[256];
            for (int x = 0; x < 256; x++) tab[x] = linkGfMul(c, (uint8_t)x);
            const std::vector<uint8_t>& pk = packets[i];
            for (size_t b = 0; b < pk.size(); b++) par[b] ^= tab[pk[b]];
        }
    }
    auto t0 = std::chrono::steady_clock::now();
    size_t sentBytes = 0;
    std::vector<uint8_t> ppk;
    for (size_t i = 0; i < k + groups; i++)
    {
        bool isParity = i >= k;
        const std::vector<uint8_t>* out = &packets[std::min(i, k - 1)];
        if (isParity)
        {
            LinkFramePacket hdr = {};
            hdr.magic = LINK_TILEPAR_MAGIC;
            hdr.frameId = frameId;
            hdr.seq = firstSeq;
            hdr.baseSeq = (uint32_t)((k << 8) | (groups << 4) | (i - k));
            ppk.resize(sizeof(hdr) + LINK_FRAME_MAX_BYTES);
            memcpy(ppk.data(), &hdr, sizeof(hdr));
            memcpy(ppk.data() + sizeof(hdr), &parity[(i - k) * LINK_FRAME_MAX_BYTES], LINK_FRAME_MAX_BYTES);
            out = &ppk;
        }
        {
            // own lock: requests (e.g. a save going to the 3DS) must not stop the picture
            std::lock_guard<std::mutex> lock(udpMutex);   // keeps udpSock alive
            if (udpSock == -1) return;
            sendto((sock_t)udpSock, (const char*)out->data(), (int)out->size(), 0, (sockaddr*)&to, sizeof(to));
        }
        if (!isParity)
        {
            SentPacket sp;
            sp.seq = firstSeq + (uint32_t)i;
            sp.sentMs = nowMs();
            sp.tiles = std::move(packetTiles[i]);
            sp.fec = groups > 0;
            sp.frameEnd = firstSeq + (uint32_t)(k - 1);
            inFlight.push_back(std::move(sp));
        }
        sentBytes += out->size();

        // pacing at the data rate, so the 3DS WiFi does not get the whole frame as one burst
        auto due = t0 + std::chrono::microseconds((long long)(sentBytes * 1e6 / bytesPerSec));
        paceUntil(due, [this] { return stopRequested.load(); });
    }
    double tookMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sendT0).count();
    statsSendMs += tookMs;
    statsSendMaxMs = std::max(statsSendMaxMs, tookMs);
    if (!must.empty()) tileFrameBytes = 0.8 * tileFrameBytes + 0.2 * (double)sentBytes;
    // what really goes out per second (for cutting when a queue builds up)
    int64_t tnow = nowMs();
    if (tilesRateLastMs != 0 && tnow > tilesRateLastMs)
    {
        double inst = sentBytes * 1000.0 / (double)(tnow - tilesRateLastMs);
        tilesRateActual = 0.8 * tilesRateActual + 0.2 * std::min(inst, 8e6);
    }
    tilesRateLastMs = tnow;
    statsFrames++;
    statsBytes += sentBytes;
}

namespace
{

// R, G, B -> Y, U, V for the encoder: BT.601 TV range, what the 3DS decoder expects (measured
// in Azahar-Link: full range came out ~16 % brighter). Row i: R, G, B and the constant
constexpr float kYuv[3][4] = {{0.256788f, 0.504129f, 0.097906f, 16.0f},
                              {-0.148223f, -0.290993f, 0.439216f, 128.0f},
                              {0.439216f, -0.367788f, -0.071427f, 128.0f}};

// The DS picture in the middle of the 3DS bottom screen (320x240, black around it), turned
// for the 3DS framebuffer (coded column c, row r = screen x r, y 239 - c), as I420.
// The DS picture starts at an even x and y, so no 2x2 colour block mixes it with the black.
void toRotatedI420(const std::vector<uint16_t>& src, std::vector<uint8_t>& yuv)
{
    constexpr int W = LINK_H264_WIDTH, H = LINK_H264_HEIGHT;
    constexpr int ox = LINK_DS_OFFSET_X, oy = LINK_DS_OFFSET_Y;
    yuv.resize(W * H * 3 / 2);
    uint8_t* Y = yuv.data();
    uint8_t* U = Y + W * H;
    uint8_t* V = U + (W / 2) * (H / 2);
    int k[3][4];
    for (int i = 0; i < 3; i++)
    {
        for (int j = 0; j < 3; j++)
            k[i][j] = (int)(kYuv[i][j] * 65536.0f + (kYuv[i][j] < 0 ? -0.5f : 0.5f));
        k[i][3] = (int)(kYuv[i][3] * 65536.0f) + 32768;
    }
    auto clamp8 = [](int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); };
    const uint8_t blackY = clamp8(k[0][3] >> 16);
    const uint8_t blackU = clamp8(k[1][3] >> 16), blackV = clamp8(k[2][3] >> 16);
    for (int r = 0; r < H; r += 2)        // r = screen x
    {
        const int dx = r - ox;
        const bool inX = dx >= 0 && dx + 1 < kWidth;
        for (int c = 0; c < W; c += 2)    // c = 239 - screen y
        {
            const int dy = (239 - c) - oy;   // the lower of the two rows is dy - 1
            if (!inX || dy - 1 < 0 || dy >= kHeight)
            {
                Y[r * W + c] = Y[r * W + c + 1] = Y[(r + 1) * W + c] = Y[(r + 1) * W + c + 1] = blackY;
                U[(r / 2) * (W / 2) + c / 2] = blackU;
                V[(r / 2) * (W / 2) + c / 2] = blackV;
                continue;
            }
            int sr = 0, sg = 0, sb = 0;
            for (int ry = 0; ry < 2; ry++)
                for (int cx = 0; cx < 2; cx++)
                {
                    const uint16_t p = src[(dy - cx) * kWidth + dx + ry];
                    const int R = ((p >> 11) & 31) * 255 / 31;
                    const int G = ((p >> 5) & 63) * 255 / 63;
                    const int B = (p & 31) * 255 / 31;
                    Y[(r + ry) * W + c + cx] = clamp8((k[0][0] * R + k[0][1] * G + k[0][2] * B + k[0][3]) >> 16);
                    sr += R; sg += G; sb += B;
                }
            U[(r / 2) * (W / 2) + c / 2] = clamp8(((k[1][0] * sr + k[1][1] * sg + k[1][2] * sb) / 4 + k[1][3]) >> 16);
            V[(r / 2) * (W / 2) + c / 2] = clamp8(((k[2][0] * sr + k[2][1] * sg + k[2][2] * sb) / 4 + k[2][3]) >> 16);
        }
    }
}

// The tables for tallToRotatedI420: Y, U, V per RGB565 value (kYuv: BT.601 TV range)
void buildYuvLut(std::vector<uint8_t>& ly, std::vector<int32_t>& lu, std::vector<int32_t>& lv,
                 int32_t& k13, int32_t& k23)
{
    int k[3][4];
    for (int i = 0; i < 3; i++)
    {
        for (int j = 0; j < 3; j++)
            k[i][j] = (int)(kYuv[i][j] * 65536.0f + (kYuv[i][j] < 0 ? -0.5f : 0.5f));
        k[i][3] = (int)(kYuv[i][3] * 65536.0f) + 32768;
    }
    ly.resize(65536);
    lu.resize(65536);
    lv.resize(65536);
    for (int p = 0; p < 65536; p++)
    {
        const int R = ((p >> 11) & 31) * 255 / 31;
        const int G = ((p >> 5) & 63) * 255 / 63;
        const int B = (p & 31) * 255 / 31;
        const int y = (k[0][0] * R + k[0][1] * G + k[0][2] * B + k[0][3]) >> 16;
        ly[p] = (uint8_t)(y < 0 ? 0 : y > 255 ? 255 : y);
        lu[p] = k[1][0] * R + k[1][1] * G + k[1][2] * B;
        lv[p] = k[2][0] * R + k[2][1] * G + k[2][2] * B;
    }
    k13 = k[1][3];
    k23 = k[2][3];
}

// The picture with the top screen (see makeTallFrame) turned for the 3DS framebuffers as
// I420, as in Azahar-Link: coded column c, row r = screen x r, y 239 - c; the top screen's
// 400 rows, then the bottom one's 320. U and V: the average of each 2x2 block.
void tallToRotatedI420(const std::vector<uint16_t>& src, uint32_t mode, std::vector<uint8_t>& yuv,
                       const uint8_t* ty, const int32_t* tu, const int32_t* tv, int32_t k13, int32_t k23)
{
    const int sw = kTallW;
    const int W = LINK_H264_WIDTH, H = codedHeight(mode);
    yuv.resize(W * H * 3 / 2);
    uint8_t* Y = yuv.data();
    uint8_t* U = Y + W * H;
    uint8_t* V = U + (W / 2) * (H / 2);
    auto clamp8 = [](int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); };
    // a column of the source, upwards: the top screen's x r, or the bottom one's x r - 400
    auto column = [&](int r)
    {
        return r < 400 ? src.data() + 239 * sw + r : src.data() + (240 + 239) * sw + 40 + (r - 400);
    };
    for (int r = 0; r < H; r += 2)
    {
        const uint16_t* a = column(r);
        const uint16_t* b = column(r + 1);
        uint8_t* y0 = Y + r * W;
        uint8_t* y1 = y0 + W;
        uint8_t* u = U + (r / 2) * (W / 2);
        uint8_t* v = V + (r / 2) * (W / 2);
        for (int c = 0; c < W; c += 2)
        {
            const uint16_t p00 = *a, p10 = *b;
            a -= sw;
            b -= sw;
            const uint16_t p01 = *a, p11 = *b;
            a -= sw;
            b -= sw;
            y0[c] = ty[p00];
            y0[c + 1] = ty[p01];
            y1[c] = ty[p10];
            y1[c + 1] = ty[p11];
            u[c / 2] = clamp8(((tu[p00] + tu[p01] + tu[p10] + tu[p11]) / 4 + k13) >> 16);
            v[c / 2] = clamp8(((tv[p00] + tv[p01] + tv[p10] + tv[p11]) / 4 + k23) >> 16);
        }
    }
}

}

// New 3DS: the picture as H.264. Unchanged pictures are not sent; a lost packet makes the
// next frame a key frame (the 3DS shows nothing broken meanwhile). mode: kMode* - with the
// top screen `frame` is the tall picture (see makeTallFrame), else the DS bottom screen.
void Client::sendH264(const std::vector<uint16_t>& frame, uint32_t mode)
{
    // spread out a bit (the 3DS WiFi does not like bursts), but quick enough that a frame
    // with its parity is there soon: 3 MB/s, 2 MB/s while many packets get lost (h264Pace)
    const double kPaceBytesPerSec = h264Pace;
    const bool tall = (mode & kModeTop) != 0;
    if (frame.size() != (tall ? (size_t)kTallW * tallHeight(mode) : (size_t)(kWidth * kHeight))) return;
    // At most ~60 pictures a second on average: the 3DS shows no more. Fast forward made up to 90
    // a second (12.12.): the WiFi choked (16 % lost, key frames, the picture 0.5 s behind).
    // The newest picture goes with the next round instead (held). By a schedule, and only counting
    // pictures that really went out: "14 ms since the last one" threw away every picture that
    // came a little early - half of them in fast forward, where they come 10 and 20 ms apart.
    static int64_t freeAtMs = 0;
    {
        const int64_t t = nowMs();
        if (!h264ForceKey && t + 10 < freeAtMs && freeAtMs - t < 100)
        {
            h264Held = true;
            return;
        }
    }
    // with the top screen: sharper / balanced / smoother (how coarse, effort; the rate: see
    // h264RateMax), as in Azahar-Link (only the bottom screen: as ever, unless "Smoother":
    // coarser, less data)
    static constexpr int kTopQp[3] = {30, 34, 40};
    const int quality = std::clamp(topQuality.load(), 0, 2);
    const int profile = tall ? quality : quality == 2 ? 2 : -1;
    if (h264.IsOpen() && (mode != h264Mode || profile != h264Profile))
    {
        // the top screen came or went (or the bottom one), or the setting changed: a new
        // encoder (key frame)
        h264.Close();
        videoResync = true;
    }
    if (videoResync.exchange(false) || !h264.IsOpen())
    {
        h264Mode = mode;
        h264Profile = profile;
        if (h264NewConnection.exchange(false))
        {
            h264Bitrate = kH264StartRate / 30 * std::max(30, h264Fps);
            rateDelayBase = 0;
        }
        h264Bitrate = std::clamp(h264Bitrate, kH264MinRate, h264RateMax(mode, profile, h264Fps));
        // (opened for 60 a second as ever - the SPS stays the same -, then set to the frames
        // a second it really gets, see below)
        const bool wasOpen = h264.IsOpen();
        if (!h264.IsOpen() &&
            !(tall ? h264.Open(LINK_H264_WIDTH, codedHeight(mode), 60, h264Bitrate, kTopQp[profile], profile == 0)
                   : h264.Open(LINK_H264_WIDTH, LINK_H264_HEIGHT, 60, h264Bitrate,
                               profile == 2 ? 32 : 26)))
        {
            log("video: the H.264 encoder did not start - tiles instead");
            h264Failed = true;
            h264Capable = false;
            videoResync = true;
            return;
        }
        if (!wasOpen)
        {
            // the new encoder counts 60 a second: set below at once to h264Fps, which stays -
            // h264Bitrate is meant for it (back to 60 here, the fps change below would halve
            // the rate of a 30 fps game with every new encoder: top screen, its setting)
            h264FpsMs = 0;
        }
        else
        {
            // the encoder stays (a new connection, H.264 switched on again ...): it gets the
            // rate as set above (the start rate, or the clamp)
            h264.SetBitrate(h264Bitrate);
        }
        inFlight.clear();
        nackWait.clear();
        h264UnrepairedMs = 0;   // (the new encoder starts with a key frame anyway)
        ackProgressMs = 0;
        h264Stalled = false;
        rateWindowMs = 0;
        {
            std::lock_guard<std::mutex> lock(videoMutex);
            ackValid = ackNew = false;
        }
        if (videoSeq == 0) videoSeq = (uint32_t)(nowMs() * 4);
        h264Last.clear();
        h264ForceKey = true;
        h264KeyWhy |= kKeyEncoder;
        h264SecondKey = true;   // the 3DS decoder needs two (see below)
        statReceived = statLost = 0;
    }

    const int64_t rateNow = nowMs();
    // a queue in the WiFi: lower at once
    if (queueSqueeze.exchange(false))
    {
        h264Bitrate = std::max(kH264MinRate, (int)(h264Bitrate * 0.7));
        h264.SetBitrate(h264Bitrate);
        h264Pace = 2.0e6;
        rateCutMs = rateNow;
        statsRateCuts++;
    }
    // The data rate follows the WiFi, judged about once a second: down by 15 % (25 % when it
    // is bad) only when more than 3 % of the packets got lost (packets the 3DS asked for again
    // count as lost here), or when the receipts came more than 40 ms later than usual in two
    // judgements in a row (a queue that stays in front of the 3DS); a dropout (the receipts
    // stand still, below) lowers it at once. Up by 5 % only after 4 s without that, with few
    // losses, and only while the pictures use the rate (a still picture proves nothing).
    // Calm on purpose: a lost packet now costs a round trip (asked for again), not a key
    // frame, and the log showed it lowered 1-3 times every 10 s for receipts 20 ms late
    // with nothing lost - each time a blurrier picture for nothing.
    if (rateWindowMs == 0)
    {
        rateWindowMs = rateNow;
        rateRiseN = 0;
        rateDelaySum = rateDelayN = 0;
        rateDataBytes = 0;
        statReceived = statLost = 0;
    }
    const uint32_t judged = statReceived + statLost;
    if ((rateNow - rateWindowMs >= 1000 && judged >= 30) || rateNow - rateWindowMs >= 3000)
    {
        const double loss = judged ? (double)statLost / judged : 0.0;
        const bool haveDelay = rateDelayN >= 10;
        const double delay = haveDelay ? (double)rateDelaySum / rateDelayN : 0.0;
        const double rise = haveDelay && rateDelayBase > 0 ? delay - rateDelayBase : 0.0;
        const double used = (double)rateDataBytes * 8.0 * 1000.0 / (double)(rateNow - rateWindowMs);
        int rate = h264Bitrate;
        rateRiseN = rise > 40.0 ? rateRiseN + 1 : 0;
        const bool lossy = judged >= 30 && loss > 0.03;
        const bool queued = rateRiseN >= 2;
        if (lossy || queued)
        {
            if (rateNow - rateCutMs >= 900)
            {
                rate = (int)(rate * (loss > 0.08 || (queued && rise > 80.0) ? 0.75 : 0.85));
                rateCutMs = rateNow;
                rateRiseN = 0;   // (lowered: the queue gets two judgements again to drain)
                statsRateCuts++;
            }
        }
        else if (judged >= 30 && loss < 0.015 && rise < 8.0 && rateNow - rateCutMs >= 4000 &&
                 used >= 0.6 * h264Bitrate)
        {
            rate += std::max(50'000, rate / 20);
            statsRateUps++;
        }
        rate = std::clamp(rate, kH264MinRate, h264RateMax(h264Mode, h264Profile, h264Fps));
        if (rate != h264Bitrate)
        {
            h264Bitrate = rate;
            h264.SetBitrate(rate);
        }
        // sending speed: slower while many get lost, back up slowly
        if (loss > 0.08) h264Pace = 2.0e6;
        else if (loss < 0.03) h264Pace = std::min(3.0e6, h264Pace + 0.25e6);
        // the receipts' usual delay (the 3DS confirms with its input packets): a shorter one
        // is taken at once, a longer one only slowly (a queue must not become the usual)
        if (haveDelay)
            rateDelayBase = rateDelayBase == 0 || delay < rateDelayBase ? delay
                                                                         : 0.95 * rateDelayBase + 0.05 * delay;
        rateWindowMs = rateNow;
        rateDelaySum = rateDelayN = 0;
        rateDataBytes = 0;
        statReceived = statLost = 0;
    }

    // the top screen at 60 or 30 pictures a second: every 2 s by what got lost. Too much -
    // 30 (a 30 fps game loses nothing by it); after a while without losses 60 again. Falling
    // back soon after that makes it wait longer the next time.
    if (tall)
    {
        const int64_t now = nowMs();
        if (halfWindowMs == 0) halfWindowMs = now;
        if (now - halfWindowMs >= 2000)
        {
            const uint32_t n = halfReceived + halfLost;
            const double loss = n ? (double)halfLost / n : 0.0;
            const bool bad = n >= 100 && (loss > 0.06 || halfKeyAsks >= 3);
            const bool good = n < 100 || (loss < 0.02 && halfKeyAsks == 0);
            if (!h264Half && bad)
            {
                h264Half = true;
                halfSinceMs = now;
                halfGoodWindows = 0;
                if (fullSinceMs != 0 && now - fullSinceMs < 20'000)
                    halfHoldMs = std::min<int64_t>(halfHoldMs * 2, 120'000);
                log(strf("video: top screen at 30 pictures a second (%.1f %% lost, %u key frames asked for)",
                         loss * 100.0, halfKeyAsks));
            }
            else if (h264Half)
            {
                halfGoodWindows = good ? halfGoodWindows + 1 : 0;
                if (halfGoodWindows >= 3 && now - halfSinceMs >= halfHoldMs)
                {
                    h264Half = false;
                    fullSinceMs = now;
                    log("video: top screen at 60 pictures a second again");
                }
            }
            else if (fullSinceMs != 0 && now - fullSinceMs > 60'000)
                halfHoldMs = 10'000;   // 60 held a minute: quick again
            halfReceived = halfLost = 0;
            halfKeyAsks = 0;
            halfWindowMs = now;
        }
    }
    else if (h264Half)
    {
        h264Half = false;
        log("video: top screen at 60 pictures a second again");
    }

    // The frames a second the encoder gets: its rate control gives each frame bitrate / fps,
    // so a 30 fps game with the encoder at 60 got only half the rate (and a change of fps
    // without it would double or halve the bytes per frame). By how far apart the pictures
    // change, at most 30 while the top screen goes at 30; changed at most once a second
    // (between the bands it stays as it is)
    {
        const double g = h264ContentGap;
        int want = h264Fps;
        if (g < 1.4) want = 60;
        else if (g > 1.6 && g < 2.4) want = 30;
        else if (g > 2.6) want = 20;
        if (h264Half) want = std::min(want, 30);
        if (want != h264Fps && (h264FpsMs == 0 || rateNow - h264FpsMs >= 1000))
        {
            // the data rate goes along: the same bits per frame as before the change
            const int rate = std::clamp(static_cast<int>(static_cast<int64_t>(h264Bitrate) * want / h264Fps),
                                        kH264MinRate, h264RateMax(h264Mode, h264Profile, want));
            h264Fps = want;
            h264.SetFrameRate(want);
            if (rate != h264Bitrate)
            {
                h264Bitrate = rate;
                h264.SetBitrate(rate);
            }
            h264FpsMs = rateNow;
        }
        else if (h264FpsMs == 0)
        {
            h264.SetFrameRate(h264Fps);
            h264FpsMs = rateNow;
        }
    }

    // A dropout: for 50 ms the receipts went no further, and at least 3 packets sent 80 ms
    // ago or earlier lie beyond the newest one confirmed (the 3DS confirms within ~30 ms as a
    // rule; one or two lost at the end of the last frame are no dropout). Meanwhile no new
    // frame - it would only queue up in front of the 3DS behind the ones that wait, and
    // arrive late. Skipped before the encoder (h264Last stays), so its frames still follow
    // one another; once the receipts go on, the newest picture goes. Packets with no receipt
    // for 400 ms count as lost (processAcks), so a frame goes at least that often. Only once
    // receipts came for this encoder at all.
    size_t waiting = 0;
    if (ackProgressMs != 0 && rateNow - ackProgressMs >= 50)
    {
        for (const SentPacket& p : inFlight)
        {
            if (p.sentMs > rateNow - 80) break;
            if ((int32_t)(p.seq - ackProgressSeq) > 0) waiting++;
        }
    }
    if (waiting >= 3)
    {
        if (!h264Stalled)
        {
            h264Stalled = true;
            h264StallSince = rateNow;
            statsStalls++;
            // less data from now on (at most once in 0.9 s, as above)
            if (rateNow - rateCutMs >= 900)
            {
                h264Bitrate = std::max(kH264MinRate, (int)(h264Bitrate * 0.8));
                h264.SetBitrate(h264Bitrate);
                rateCutMs = rateNow;
                statsRateCuts++;
            }
        }
        if (h264ForceKey || frame != h264Last)
        {
            h264Held = true;
            statsStallHeld++;
        }
        probeStall(rateNow);
        return;   // (a key frame asked for stays due: h264ForceKey is left as it is)
    }
    if (h264Stalled)
    {
        h264Stalled = false;
        statsStallMs += (uint64_t)(rateNow - h264StallSince);
    }
    h264Held = false;

    bool force = h264ForceKey.exchange(false);
    const int64_t now = nowMs();
    if (!force && frame == h264Last)
    {
        // nothing new. Once it stood still for a quarter second, one key frame if something
        // got lost since the last one: the 3DS then shows exactly this picture
        if (h264Settled || !h264LossSinceKey || now - h264ChangedMs < 250) return;
        force = true;
        h264KeyWhy |= kKeyStill;
    }
    // 30 a second: a new picture only every second DS frame (the one in between is
    // skipped; if nothing follows it, it goes out with the next frame)
    if (!force && h264Half && curEmuFrame >= h264SentEmu && curEmuFrame < h264SentEmu + 2) return;
    h264SentEmu = curEmuFrame;
    freeAtMs = std::max(freeAtMs, now) + 16;
    if (frame != h264Last)
    {
        h264ChangedMs = now;
        h264Settled = false;
        // how many DS frames apart the picture changes (for the frames a second, see above)
        const uint64_t gap = curEmuFrame - h264ChangedEmu;
        if (h264ChangedEmu != 0 && gap >= 1 && gap <= 6) h264ContentGap = 0.9 * h264ContentGap + 0.1 * (double)gap;
        h264ChangedEmu = curEmuFrame;
    }
    if (force) h264Settled = true;
    h264Last = frame;
    const auto encodeT0 = std::chrono::steady_clock::now();
    if (tall)
    {
        if (yuvLutY.empty()) buildYuvLut(yuvLutY, yuvLutU, yuvLutV, yuvLutK13, yuvLutK23);
        tallToRotatedI420(frame, mode, h264Yuv, yuvLutY.data(), yuvLutU.data(), yuvLutV.data(), yuvLutK13, yuvLutK23);
    }
    else toRotatedI420(frame, h264Yuv);
    bool key = false;
    if (!h264.Encode(h264Yuv.data(), force, nowMs(), h264Out, key) || h264Out.empty())
    {
        // not sent (an error - the encoder no longer leaves frames out): the picture goes
        // again with the next look even if nothing moves then, else the 3DS kept showing the
        // older one until the next change
        if (force) h264ForceKey = true;   // try again with the next picture
        h264Last.clear();
        h264Held = true;
        return;
    }
    const auto encodeT1 = std::chrono::steady_clock::now();
    statsEncodeMs += std::chrono::duration<double, std::milli>(encodeT1 - encodeT0).count();
    rateDataBytes += h264Out.size();

    sockaddr_in to;
    memcpy(&to, videoAddr, sizeof(to));
    const uint32_t frameId = ++videoFrameId;
    const size_t parts = (h264Out.size() + LINK_H264_PART - 1) / LINK_H264_PART;
    if (parts > 160)
    {
        h264ForceKey = true;   // too big for the 3DS buffer: should never happen
        return;
    }
    // Reed-Solomon parity: any `groups` lost packets of the frame can be rebuilt on the 3DS.
    // About half extra (small frames: as many as data packets); key frames up to 15, and as
    // many as data packets for 20 s after a frame the 3DS could not repair
    const bool busy = nowMs() < h264BoostUntil;
    const size_t maxGroups = key || busy ? LINK_H264_MAX_PARITY : 12;
    const size_t groups = !h264Rs ? 0
        : parts <= 2 || busy ? std::min<size_t>(maxGroups, std::max<size_t>(2, parts))
        : std::min<size_t>(maxGroups, std::max<size_t>(2, (parts + 1) / 2));
    // when the picture was made: the 3DS shows them as evenly paced as they were made
    uint32_t made = madeMs(curEmuFrame);
    if (made == 0) made = 1;
    const size_t lastLen = h264Out.size() - (parts - 1) * LINK_H264_PART;
    std::vector<uint8_t> parity(groups * LINK_H264_PART, 0);
    for (size_t j = 0; j < groups; j++)
    {
        uint8_t* par = &parity[j * LINK_H264_PART];
        for (size_t i = 0; i < parts; i++)
        {
            uint8_t tab[256];
            const uint8_t c = linkCauchy((int)j, (int)i, (int)groups);
            for (int x = 0; x < 256; x++) tab[x] = linkGfMul(c, (uint8_t)x);
            const size_t off = i * LINK_H264_PART;
            const size_t len = std::min<size_t>(LINK_H264_PART, h264Out.size() - off);
            for (size_t b = 0; b < len; b++) par[b] ^= tab[h264Out[off + b]];
        }
    }
    std::vector<std::vector<uint8_t>> job;
    job.reserve(parts + groups);
    for (size_t i = 0; i < parts + groups; i++)
    {
        const bool isParity = i >= parts;
        const size_t off = i * LINK_H264_PART;
        const size_t len = isParity ? LINK_H264_PART : std::min<size_t>(LINK_H264_PART, h264Out.size() - off);
        LinkFramePacket hdr = {};
        hdr.magic = LINK_H264_MAGIC;
        hdr.frameId = frameId;
        hdr.seq = videoSeq++;
        hdr.baseSeq = isParity ? (uint32_t)(LINK_H264_PARITY | (parts << 8) | (groups << 4) | (i - parts)) : made;
        hdr.entryCount = (uint16_t)(isParity ? lastLen : len);
        hdr.flags = (uint16_t)((i << LINK_FRAME_INDEX_SHIFT) | (i + 1 == parts ? LINK_FRAME_LAST : 0) |
                               (key ? LINK_FRAME_KEY : 0) | (tall ? LINK_FRAME_TOP : 0) |
                               ((mode & kModeNoBottom) ? LINK_FRAME_NOBOTTOM : 0));
        std::vector<uint8_t>& pk = job.emplace_back(sizeof(hdr) + len);
        memcpy(pk.data(), &hdr, sizeof(hdr));
        memcpy(pk.data() + sizeof(hdr), isParity ? &parity[(i - parts) * LINK_H264_PART] : &h264Out[off], len);
    }
    // hand the frame to the sender thread (waits only while another frame still waits there)
    if (!h264SendThread.joinable()) h264SendThread = std::thread([this] { h264SendLoop(); });
    const auto w0 = std::chrono::steady_clock::now();
    size_t sentBytes = 0;
    {
        std::unique_lock<std::mutex> lock(h264SendMutex);
        h264SendCv.wait(lock, [this] { return !h264SendHasJob || stopRequested; });
        if (stopRequested) return;
        const int64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        // when it will go out: after the frame being sent now
        const int64_t startUs = std::max(nowUs, h264SendEndUs);
        size_t total = 0;
        for (const auto& pk : job) total += pk.size();
        h264SendEndUs = startUs + (int64_t)(total * 1e6 / kPaceBytesPerSec);
        memcpy(h264SendTo, &to, sizeof(to));
        h264SendPace = kPaceBytesPerSec;
        for (size_t i = 0; i < job.size(); i++)
        {
            sentBytes += job[i].size();
            // its receipt is judged from when it actually goes out
            SentPacket sp;
            sp.seq = videoSeq - (uint32_t)(job.size() - i);
            sp.sentMs = (startUs + (int64_t)(sentBytes * 1e6 / kPaceBytesPerSec)) / 1000;
            sp.h264 = true;
            sp.parity = i >= parts;
            sp.frameEnd = videoSeq - 1;
            if (!sp.parity)
            {
                sp.index = (uint16_t)i;
                sp.parts = (uint16_t)parts;
            }
            inFlight.push_back(std::move(sp));
        }
        if (key) h264KeySeq = videoSeq - (uint32_t)job.size();   // its first packet
        h264SendJob = std::move(job);
        h264SendHasJob = true;
    }
    h264SendCv.notify_all();
    double tookMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count();
    statsSendMs += tookMs;
    statsSendMaxMs = std::max(statsSendMaxMs, tookMs);
    statsFrames++;
    statsBytes += sentBytes;
    if (key)
    {
        statsKeys++;
        const uint32_t why = h264KeyWhy.exchange(0);
        statsKeysBy[(why & kKeyAsked) ? 0 : (why & kKeyReceipts) ? 1 : (why & kKeyStill) ? 2
                    : (why & kKeyEncoder) ? 3 : 4]++;
        h264KeyMs = nowMs();
        h264LossSinceKey = false;
        h264UnrepairedMs = 0;   // (losses before this key frame no longer count)
        // the 3DS hardware decoder shows everything grey (and later frames broken) if its
        // first key frame is all it got: right after the first one, a second. After a change
        // of the picture's size the 3DS starts its decoder anew and does not show the first
        // picture (main.c, mvdResize)
        if (h264SecondKey)
        {
            h264SecondKey = false;
            h264ForceKey = true;
            h264KeyWhy |= kKeyEncoder;
        }
    }
}

// The 3DS's statistics (LINK_CMD_VIDEOSTATS) without waiting: the request goes out in the
// background, its answer is used the next time (10 s later).
bool Client::statsReply(std::vector<uint8_t>& out)
{
    bool have = false;
    if (statsFuture.valid())
    {
        if (statsFuture.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return false;   // the last one is still on its way
        out = statsFuture.get();
        have = !out.empty();
    }
    statsFuture = std::async(std::launch::async, [this]
    {
        uint16_t st = 0;
        std::vector<uint8_t> o;
        if (TryRequest(LINK_CMD_VIDEOSTATS, nullptr, 0, st, &o) == 1 && st == LINK_OK) return o;
        return std::vector<uint8_t>{};
    });
    return have;
}

// every 10 s some lines in the log: how melonDS runs and how the bottom screen goes
void Client::videoStats(int64_t now)
{
    if (statsSince == 0) { statsSince = now; return; }
    int64_t span = now - statsSince;
    if (span < 10000) return;
    for (const std::string& l : Pacing::Take()) log(l);

    double secs = span / 1000.0;
    log(strf("input: %u packets from the 3DS, longest gap %lld ms, gaps over 100 ms %u",
             inputCount.exchange(0), (long long)inputGapMax.exchange(0), inputGaps - inputGapsLogged));
    inputGapsLogged = inputGaps;
    if (statsFrames > 0)
    {
        double loss = statsReceived + statsLost ? 100.0 * statsLost / (statsReceived + statsLost) : 0.0;
        if (statsAckDelayN > 0)
            log(strf("video: receipts after %.0f ms on average (%lld at most, the WiFi's own %lld ms), "
                     "data cut %lld times for a queue",
                     (double)statsAckDelaySum / statsAckDelayN, (long long)statsAckDelayMax,
                     (long long)std::min(ackMinPrev, ackMinCur), (long long)statsQueueCuts));
        if (h264Capable)
            log(strf("video: H.264 %.1f frames/s, %.1f KB per frame, %.0f KB/s, %.1f %% lost, %llu key frames "
                     "(asked for by the 3DS %llu, after receipts %llu, still picture %llu, new encoder %llu, other %llu), "
                     "lost data packets %llu (in the first/middle/last third of their frame %llu/%llu/%llu), "
                     "lost parity packets %llu, "
                     "target %d kbit/s for %d frames/s (lowered %llu times, raised %llu times), sent at %.2f MB/s, "
                     "receipts stood still %llu times (%llu ms together, %llu pictures held back), "
                     "sending took %.1f ms on average (%.1f at most, of it %.1f encoding); %s",
                     statsFrames / secs, statsBytes / 1024.0 / statsFrames, statsBytes / 1024.0 / secs, loss,
                     (unsigned long long)statsKeys, (unsigned long long)statsKeysBy[0],
                     (unsigned long long)statsKeysBy[1], (unsigned long long)statsKeysBy[2],
                     (unsigned long long)statsKeysBy[3], (unsigned long long)statsKeysBy[4],
                     (unsigned long long)statsLostData, (unsigned long long)statsLostPos[0],
                     (unsigned long long)statsLostPos[1], (unsigned long long)statsLostPos[2],
                     (unsigned long long)statsLostParity, h264Bitrate / 1000, h264Fps,
                     (unsigned long long)statsRateCuts, (unsigned long long)statsRateUps, h264Pace / 1e6,
                     (unsigned long long)statsStalls, (unsigned long long)statsStallMs,
                     (unsigned long long)statsStallHeld,
                     statsSendMs / statsFrames, statsSendMaxMs, statsEncodeMs / statsFrames,
                     !nack3ds ? "lost packets not asked for again (older 3DS app)"
                              : strf("lost packets asked for again %u times (%u packets), sent again %u (no longer "
                                     "kept %u, held back by the limit %u, not needed %u), confirmed after that %llu, lost after all %llu",
                                     statsNacks.exchange(0), statsNackSeqs.exchange(0), statsResent.exchange(0),
                                     statsResentOld.exchange(0), statsResentLimited.exchange(0), statsResentUnneeded.exchange(0),
                                     (unsigned long long)statsResentOk, (unsigned long long)statsResentLost).c_str()));
        else
        log(strf("video: tiles %.1f frames/s, %.1f KB per frame, %.0f KB/s, %.1f %% lost, rate %.0f KB/s",
                 statsFrames / secs, statsBytes / 1024.0 / statsFrames, statsBytes / 1024.0 / secs, loss,
                 budgetBytes / 1024));
        if (statsCmpRaw > 0 && tileLz4 && !h264Capable)
            log(strf("video: tiles packed with LZ4 to %.0f %% of their size (%zu KB instead of %zu KB)",
                     100.0 * statsCmpLz4 / statsCmpRaw, statsCmpLz4 / 1024, statsCmpRaw / 1024));
    }
    statsAckDelaySum = statsAckDelayN = statsAckDelayMax = statsQueueCuts = 0;

    std::vector<uint8_t> out;
    if (statsReply(out) && out.size() >= 84)
    {
        uint32_t v[21] = {};
        memcpy(v, out.data(), sizeof(v));
        if (out.size() >= 96)
        {
            uint32_t r[3];
            memcpy(r, out.data() + 84, sizeof(r));
            if (r[0])
                log(strf("input: round trip 3DS -> PC -> 3DS %.1f ms on average, %.1f ms at most (%u measured) "
                         "- one way about %.1f ms", r[1] / 1000.0, r[2] / 1000.0, r[0], r[1] / 2000.0));
        }
        if (out.size() >= 108)
        {
            uint32_t l[3];
            memcpy(l, out.data() + 96, sizeof(l));
            if (l[0])
                log(strf("video: bottom picture on the 3DS %u ms on average (%u at most) after melonDS had it "
                         "(%u pictures)", l[1], l[2], l[0]));
        }
        if (out.size() >= 116)
        {
            uint32_t w[2];
            memcpy(w, out.data() + 108, sizeof(w));
            if (w[0] || w[1])
                log(strf("video: 3DS dropped %u outdated tile packets, %u because it was behind", w[0], w[1]));
        }
        if (h264Capable)
        {
            // H.264: what the decoder did (the first words of the answer)
            std::string extra;
            if (out.size() >= 36)
            {
                uint32_t f[3];
                memcpy(f, out.data() + 24, sizeof(f));
                extra = f[0] ? strf(", freezes %u (together %u ms, longest %u ms)", f[0], f[1], f[2]) : ", no freezes";
            }
            if (out.size() >= 52)
            {
                uint32_t g[4];
                memcpy(g, out.data() + 36, sizeof(g));
                extra += strf(", shown despite a loss %u, shown late %u, uneven %u, waited %u ms on average",
                              g[0], g[1], g[2], g[3]);
            }
            log(strf("video: 3DS shown %u, dropped (waiting for a key frame) %u, rebuilt packets %u, decoder "
                     "errors %u%s, made 1/2/3/4-6 frames apart in melonDS %u/%u/%u/%u",
                     v[0], v[1], v[2], v[3], extra.c_str(),
                     statsSrcGaps[0], statsSrcGaps[1], statsSrcGaps[2], statsSrcGaps[3]));
            // pictures went out, but the 3DS showed none: twice in a row, and tiles again
            if (v[0] == 0 && statsFrames >= 5)
            {
                if (++h264Silent >= 2)
                {
                    log("video: the 3DS shows no H.264 picture - tiles instead");
                    h264Failed = true;
                }
            }
            else h264Silent = 0;
        }
        else
        {
        int pending = (int)std::count_if(tileLevel.begin(), tileLevel.end(), [](uint8_t l) { return l != 0; });
        log(strf("video: 3DS shown %u (by the safety net %u), rebuilt packets %u, shown late %u, uneven %u, "
                 "waited %u ms on average, stood 1/2/3/4+ refreshes %u/%u/%u/%u, 3DS loop too slow %u, "
                 "made 1/2/3/4-6 frames apart in melonDS %u/%u/%u/%u, pictures replaced before sending %u, "
                 "sending took %.1f ms on average (%.1f at most, of it %.1f making the tiles), steady rate "
                 "%d pictures/s, tiles not yet exact %d",
                 v[18], v[19], v[20], v[10], v[11], v[12], v[14], v[15], v[16], v[17], v[13],
                 statsSrcGaps[0], statsSrcGaps[1], statsSrcGaps[2], statsSrcGaps[3], framesOverwritten.exchange(0),
                 statsFrames ? statsSendMs / statsFrames : 0.0, statsSendMaxMs,
                 statsFrames ? statsEncodeMs / statsFrames : 0.0, 60 / tileDiv, pending));
        }
    }
    statsSince = now;
    std::fill(std::begin(statsSrcGaps), std::end(statsSrcGaps), 0u);
    statsSendMs = statsSendMaxMs = statsEncodeMs = 0;
    statsCmpRaw = statsCmpLz4 = 0;
    statsFrames = statsBytes = statsReceived = statsLost = 0;
    statsKeys = statsKeyAsks = 0;
    std::fill(std::begin(statsKeysBy), std::end(statsKeysBy), 0);
    std::fill(std::begin(statsLostPos), std::end(statsLostPos), 0);
    statsLostData = statsLostParity = 0;
    statsResentOk = statsResentLost = 0;
    statsRateCuts = statsRateUps = 0;
    if (statsProbes) log(strf("video: %u packets sent again to look whether the WiFi is back", statsProbes));
    statsProbes = 0;
    statsStalls = statsStallMs = statsStallHeld = 0;
}

Client& Get()
{
    static Client client;
    return client;
}

static std::atomic<int> g_background { 0 };

void Background(std::function<void()> fn)
{
    g_background++;
    std::thread([fn = std::move(fn)]
    {
        fn();
        g_background--;
    }).detach();
}

bool WaitBackground(int maxMs)
{
    for (int waited = 0; g_background.load() > 0; waited += 20)
    {
        if (waited >= maxMs) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

}
