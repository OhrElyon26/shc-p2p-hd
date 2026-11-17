// SHC-P2P dplayx.dll ???????? DirectPlay 4A proxy for Stronghold Crusader HD.
//
// Design goals (see PROJECT.md ????4/????5):
//   * 32-bit PE32, static CRT, loads side-by-side with the game, no registry.
//   * The full 53-slot IDirectPlay4A vtable, with the game's caps probe
//     contract honoured on BOTH slot 18 and slot 19 (see ????5.2 note).
//   * Server-thread-free COM: every method runs on the game thread; a single
//     receive thread only fills a queue, so no COM call ever blocks on I/O.
//   * All transport lives in the Rust sidecar; this DLL speaks SCDP over
//     127.0.0.1 UDP only (47631 out, 47632 in).
#define WIN32_LEAN_AND_MEAN
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
// IMP-3: both queues are drained from the front under load (every received
// packet, every queued message). std::vector's erase(begin()) shifts the whole
// buffer, which is O(n) per pop; std::deque is O(1).
#include <deque>
#include <atomic>
#include <new>
#include <cstdlib>

#include "dplayx.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "ole32.lib")

namespace {

// ---------------------------------------------------------------------------
// SCDP bridge protocol (DLL <-> sidecar). Mirrors sidecar/src/scdp.rs.
// ---------------------------------------------------------------------------
constexpr char kMagic[4] = {'S', 'C', 'D', 'P'};
constexpr uint8_t kVersion = 1;
constexpr uint16_t kDefaultOutPort = 47631; // DLL -> sidecar
constexpr uint16_t kDefaultInPort = 47632;  // sidecar -> DLL

#pragma pack(push, 1)
struct ScdpHeader {
    char magic[4];
    uint8_t version;
    uint8_t type;
    uint16_t flags;
    uint16_t len;
    uint16_t reserved;
    uint32_t session;
};
#pragma pack(pop)
static_assert(sizeof(ScdpHeader) == 16, "SCDP header must be 16 bytes");

enum ScdpType : uint8_t {
    kHello = 1,
    kHelloAck = 2,
    kHostStart = 3,
    kHostReady = 4,
    kJoin = 5,
    kJoined = 6,
    kSessions = 7,
    kPeerJoin = 8,
    kPeerLeave = 9,
    kData = 10,
    kQuality = 11,
    kError = 12,
    kBye = 13,
    kPing = 14,
    kPong = 15,
    kPlayerName = 16,
    kListSessions = 17,
    kSessionLost = 18,
    kChat = 19,
};

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
CRITICAL_SECTION g_logCs;
bool g_logCsInit = false;
HANDLE g_logFile = INVALID_HANDLE_VALUE;
wchar_t g_logPathW[MAX_PATH] = {0};
wchar_t g_moduleDirW[MAX_PATH] = {0};
char g_moduleDir[MAX_PATH] = {0};
DWORD g_pid = 0;

long long NowMs() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (long long)(u.QuadPart / 10000ULL);
}

void LogV(const char* level, const char* fmt, va_list ap) {
    if (!g_logCsInit) return;
    char msg[2048];
    _vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, ap);

    SYSTEMTIME st;
    GetSystemTime(&st);
    EnterCriticalSection(&g_logCs);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        char line[2304];
        int n = _snprintf_s(line, sizeof(line), _TRUNCATE,
                "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ [%lu] [%s] %s\r\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                st.wMilliseconds, g_pid, level, msg);
        if (n > 0) {
            DWORD written = 0;
            WriteFile(g_logFile, line, (DWORD)n, &written, nullptr);
        }
    }
    LeaveCriticalSection(&g_logCs);
}

void Log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    LogV("INFO", fmt, ap);
    va_end(ap);
}

void LogWarn(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    LogV("WARN", fmt, ap);
    va_end(ap);
}

void OpenLogFile() {
    wchar_t localAppData[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        GetTempPathW(MAX_PATH, localAppData);
    }
    wchar_t dir[MAX_PATH];
    swprintf_s(dir, L"%s\\StrongholdCrusaderHD", localAppData);
    CreateDirectoryW(dir, nullptr);
    swprintf_s(g_logPathW, L"%s\\dplayx.log", dir);

    // Roll at 5 MB: .2 <- .1 <- current. Keep three files total.
    wchar_t oldPath[MAX_PATH], newPath[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(g_logPathW, GetFileExInfoStandard, &fad)) {
        ULONGLONG sz = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        if (sz > 5ULL * 1024 * 1024) {
            swprintf_s(oldPath, L"%s.2", g_logPathW);
            swprintf_s(newPath, L"%s.1", g_logPathW);
            DeleteFileW(oldPath);
            MoveFileW(newPath, oldPath);
            MoveFileW(g_logPathW, newPath);
        }
    }
    g_logFile = CreateFileW(g_logPathW, FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}
void CloseLogFile() {
    if (!g_logCsInit) return;
    EnterCriticalSection(&g_logCs);
    if (g_logFile != INVALID_HANDLE_VALUE) { CloseHandle(g_logFile); g_logFile = INVALID_HANDLE_VALUE; }
    LeaveCriticalSection(&g_logCs);
}

bool GuidEq(const GUID& a, const GUID& b) { return IsEqualGUID(a, b) != FALSE; }

bool GuidIsZero(const GUID& g) {
    return g.Data1 == 0 && g.Data2 == 0 && g.Data3 == 0 &&
           g.Data4[0] == 0 && g.Data4[1] == 0 && g.Data4[2] == 0 && g.Data4[3] == 0 &&
           g.Data4[4] == 0 && g.Data4[5] == 0 && g.Data4[6] == 0 && g.Data4[7] == 0;
}

void MakeGuid(GUID& g) {
    CoCreateGuid(&g);
    if (GuidIsZero(g)) {
        g.Data1 = GetTickCount();
        g.Data2 = (WORD)(GetCurrentProcessId() & 0xFFFF);
        g.Data3 = (WORD)(GetCurrentThreadId() & 0xFFFF);
        for (int i = 0; i < 8; ++i) g.Data4[i] = (BYTE)(rand() & 0xFF);
    }
}

// ---------------------------------------------------------------------------
// Byte buffer helpers (little-endian)
// ---------------------------------------------------------------------------
// Wire strings are UTF-8; the game passes ANSI (CP_ACP). The conversion lives
// in dll/wire_codec.h so tests can compile the exact shipped code (N-11).
#include "wire_codec.h"
using shcwire::AnsiToUtf8;
using shcwire::Utf8ToAnsi;

struct Buf {
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) { b.push_back((uint8_t)(v & 0xFF)); b.push_back((uint8_t)(v >> 8)); }
    void u32(uint32_t v) {
        for (int i = 0; i < 4; ++i) b.push_back((uint8_t)((v >> (8 * i)) & 0xFF));
    }
    void bytes(const void* p, size_t n) {
        const uint8_t* q = (const uint8_t*)p;
        b.insert(b.end(), q, q + n);
    }
    /// Write a game (ANSI) string onto the UTF-8 wire.
    void str16(const std::string& s) {
        std::string u = AnsiToUtf8(s);
        // BUG-9: the wire length is a u16, so a >64 KiB name would wrap and
        // desync the whole frame. Truncate on a UTF-8 boundary.
        if (u.size() > 0xFFFF) {
            size_t cut = 0xFFFF;
            while (cut > 0 && ((unsigned char)u[cut] & 0xC0) == 0x80) --cut;
            u.resize(cut);
        }
        u16((uint16_t)u.size());
        bytes(u.data(), u.size());
    }
};

struct Rd {
    const uint8_t* p;
    size_t n;
    size_t off = 0;
    bool ok = true;
    bool need(size_t k) { if (off + k > n) { ok = false; return false; } return true; }
    uint8_t u8() { if (!need(1)) return 0; return p[off++]; }
    uint16_t u16() {
        if (!need(2)) return 0;
        uint16_t v = (uint16_t)(p[off] | (p[off + 1] << 8)); off += 2; return v;
    }
    uint32_t u32() {
        if (!need(4)) return 0;
        uint32_t v = (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) |
                     ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
        off += 4; return v;
    }
    /// Read a UTF-8 wire string back into the game's ANSI encoding.
    std::string str16() {
        uint16_t l = u16();
        if (!need(l)) return std::string();
        std::string s((const char*)p + off, (const char*)p + off + l);
        off += l;
        return Utf8ToAnsi(s);
    }
};

// ---------------------------------------------------------------------------
// Bridge (UDP loopback to the sidecar)
// ---------------------------------------------------------------------------
struct BridgeEvent {
    uint8_t type = 0;
    std::vector<uint8_t> payload;
};

class Bridge {
public:
    bool Start(bool listener) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            LogWarn("bridge: WSAStartup failed %d", WSAGetLastError());
            return false;
        }
        m_wsaInit = true;
        m_out = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        m_in = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (m_out == INVALID_SOCKET || m_in == INVALID_SOCKET) {
            LogWarn("bridge: socket() failed %d", WSAGetLastError());
            // Cleanup must not depend on the listener path having started.
            CloseSockets();
            return false;
        }
        m_sidecar.sin_family = AF_INET;
        m_sidecar.sin_port = htons(m_outPort);
        m_sidecar.sin_addr.s_addr = inet_addr("127.0.0.1");

        if (listener) {
            BOOL yes = TRUE;
            setsockopt(m_in, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_port = htons(m_inPort);
            local.sin_addr.s_addr = inet_addr("127.0.0.1");
            if (bind(m_in, (sockaddr*)&local, sizeof(local)) == SOCKET_ERROR) {
                LogWarn("bridge: bind 127.0.0.1:%u failed %d", (unsigned)m_inPort, WSAGetLastError());
                // A failed bind used to leak both sockets and the WSA refcount,
                // so every retry burned two handles (Start is retried on each
                // Open attempt).
                CloseSockets();
                return false;
            }
            InitializeCriticalSection(&m_cs);
            m_csInit = true;
            m_run.store(true);
            m_thread = CreateThread(nullptr, 0, &Bridge::ThreadEntry, this, 0, nullptr);
            SendHello();
        } else {
            closesocket(m_in);
            m_in = INVALID_SOCKET;
        }
        Log("bridge: started out=%u in=%u", (unsigned)m_outPort, (unsigned)m_inPort);
        return true;
    }

    void Stop() {
        // Clear the run flag, but never return early: a partial Start (bind
        // failed) still owns sockets and a WSA refcount that have to be
        // released. Every step below is idempotent.
        m_run.store(false);
        if (m_thread) { WaitForSingleObject(m_thread, 2000); CloseHandle(m_thread); m_thread = nullptr; }
        CloseSockets();
        if (m_csInit) { DeleteCriticalSection(&m_cs); m_csInit = false; }
        // Pop() must not touch the deleted critical section afterwards.
        m_q.clear();
    }

    /// BUG-10: teardown safe to run under the loader lock. DllMain runs with
    /// the loader lock held, so it must never WaitForSingleObject on a thread
    /// that could take that same lock. Signal the loop and let the OS reclaim
    /// the sockets when the process exits.
    void RequestStop() { m_run.store(false); }

    void Send(uint8_t type, const void* data, size_t len) {
        if (m_out == INVALID_SOCKET || len > 60012) return;
        ScdpHeader h{};
        memcpy(h.magic, kMagic, 4);
        h.version = kVersion;
        h.type = type;
        h.len = (uint16_t)len;
        std::vector<uint8_t> pkt(sizeof(h) + len);
        memcpy(pkt.data(), &h, sizeof(h));
        if (len) memcpy(pkt.data() + sizeof(h), data, len);
        sendto(m_out, (const char*)pkt.data(), (int)pkt.size(), 0,
               (const sockaddr*)&m_sidecar, sizeof(m_sidecar));
    }

    void SendHello() {
        Buf b;
        b.u32(1);          // protocol version
        b.u32(0x48434853); // "SHCH" build tag, informational
        b.u32(g_pid);
        Send(kHello, b.b.data(), b.b.size());
    }

    bool Pop(BridgeEvent& ev) {
        if (!m_csInit) return false;
        EnterCriticalSection(&m_cs);
        bool got = false;
        if (!m_q.empty()) { ev = std::move(m_q.front()); m_q.pop_front(); got = true; }
        LeaveCriticalSection(&m_cs);
        return got;
    }

    // Endpoint ID is reported once by HELLO_ACK; game thread reads it via Poll.
    std::string endpointId;

private:
    static DWORD WINAPI ThreadEntry(LPVOID self) { ((Bridge*)self)->Loop(); return 0; }

    /// Release both sockets and drop the WSA refcount exactly once. Safe to
    /// call from Start's failure paths and from Stop.
    void CloseSockets() {
        if (m_in != INVALID_SOCKET) { closesocket(m_in); m_in = INVALID_SOCKET; }
        if (m_out != INVALID_SOCKET) { closesocket(m_out); m_out = INVALID_SOCKET; }
        if (m_wsaInit) { WSACleanup(); m_wsaInit = false; }
    }

    void Loop() {
        timeval tv{0, 100000};
        char buf[65536];
        while (m_run.load()) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(m_in, &fds);
            int rc = select(0, &fds, nullptr, nullptr, &tv);
            if (!m_run.load()) break;
            if (rc <= 0) continue;
            sockaddr_in from{};
            int fromLen = sizeof(from);
            int n = recvfrom(m_in, buf, sizeof(buf), 0, (sockaddr*)&from, &fromLen);
            if (n < (int)sizeof(ScdpHeader)) continue;
            ScdpHeader h;
            memcpy(&h, buf, sizeof(h));
            if (memcmp(h.magic, kMagic, 4) != 0 || h.version != kVersion) continue;
            size_t plen = h.len;
            if (plen > (size_t)(n - (int)sizeof(h))) plen = (size_t)(n - (int)sizeof(h));
            if (h.type == kPong) continue;
            BridgeEvent ev;
            ev.type = h.type;
            ev.payload.assign((uint8_t*)buf + sizeof(h), (uint8_t*)buf + sizeof(h) + plen);
            EnterCriticalSection(&m_cs);
            if (m_q.size() < 4096) m_q.push_back(std::move(ev));
            LeaveCriticalSection(&m_cs);
        }
    }

public:
    uint16_t m_outPort = kDefaultOutPort;
    uint16_t m_inPort = kDefaultInPort;

private:
    SOCKET m_out = INVALID_SOCKET;
    SOCKET m_in = INVALID_SOCKET;
    sockaddr_in m_sidecar{};
    HANDLE m_thread = nullptr;
    std::atomic<bool> m_run{false};
    CRITICAL_SECTION m_cs;
    bool m_csInit = false;
    bool m_wsaInit = false;
    std::deque<BridgeEvent> m_q;
};

// ---------------------------------------------------------------------------
// Object state
// ---------------------------------------------------------------------------
enum class DpState { Idle, Hosting, Joining, Joined, Closed };

struct PlayerInfo {
    DPID id = 0;
    std::string name;
    bool local = false;
    bool host = false;
};

struct Msg {
    DPID from = 0;
    DPID to = 0;
    DWORD flags = 0;
    std::vector<uint8_t> data;
};

struct SessionInfo {
    GUID guid{};
    std::string name;
    uint32_t players = 0;
    uint32_t maxPlayers = 8;
    uint8_t kind = 0; // 0 = internet, 1 = LAN
    std::string endpointId;
};

struct DpObject {
    const struct DpVtbl* vtbl = nullptr;
    LONG ref = 1;
    Bridge bridge;
    bool bridgeStarted = false;

    CRITICAL_SECTION cs;
    bool csInit = false;

    DpState state = DpState::Idle;
    int selfIndex = 0;
    bool selfIndexKnown = false;
    // BUG-5: true once a kSessions reply lands after the latest kListSessions.
    bool sessionsUpdated = false;
    std::string endpointId;

    std::vector<PlayerInfo> players;
    std::deque<Msg> inbox;
    std::vector<SessionInfo> sessions;

    DPSESSIONDESC2 session{};
    std::string sessionName = "Stronghold Crusader";
    GUID sessionGuid{};
    uint32_t maxPlayers = 8;

    DWORD lastQualityDirect = 0;
    DWORD lastRttMs = 0;
    bool hostReady = false;
    bool joinFailed = false;
    bool helloAck = false;
    DWORD lastHelloMs = 0;
    DWORD lastGroupId = 255;
    std::string lastError;

    // The provider GUID the caller passed to DirectPlayCreate. Echoed back
    // inside the DPAID_ServiceProvider chunk from GetPlayerAddress; the game
    // asks for DPSPGUID_MODEM, so defaulting to TCP/IP would be a mismatch.
    GUID providerGuid = DPSPGUID_TCPIP_;
};

DpObject* g_obj = nullptr;

void EnsurePoll(DpObject* o);

// ---------------------------------------------------------------------------
// Vtable declarations
// ---------------------------------------------------------------------------
struct DpVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(DpObject*, REFIID, void**);
    ULONG(STDMETHODCALLTYPE* AddRef)(DpObject*);
    ULONG(STDMETHODCALLTYPE* Release)(DpObject*);
    HRESULT(STDMETHODCALLTYPE* AddPlayerToGroup)(DpObject*, DPID, DPID);
    HRESULT(STDMETHODCALLTYPE* Close)(DpObject*);
    HRESULT(STDMETHODCALLTYPE* CreateGroup)(DpObject*, LPDPID, LPDPNAME, LPVOID, DWORD, DWORD);
    HRESULT(STDMETHODCALLTYPE* CreatePlayer)(DpObject*, LPDPID, LPDPNAME, HANDLE, LPVOID, DWORD, DWORD);
    HRESULT(STDMETHODCALLTYPE* DeletePlayerFromGroup)(DpObject*, DPID, DPID);
    HRESULT(STDMETHODCALLTYPE* DestroyGroup)(DpObject*, DPID);
    HRESULT(STDMETHODCALLTYPE* DestroyPlayer)(DpObject*, DPID);
    HRESULT(STDMETHODCALLTYPE* EnumGroupPlayers)(DpObject*, DPID, LPGUID, LPDPENUMPLAYERSCALLBACK2, LPVOID, DWORD);
    HRESULT(STDMETHODCALLTYPE* EnumGroups)(DpObject*, LPGUID, LPDPENUMPLAYERSCALLBACK2, LPVOID, DWORD);
    HRESULT(STDMETHODCALLTYPE* EnumPlayers)(DpObject*, LPGUID, LPDPENUMPLAYERSCALLBACK2, LPVOID, DWORD);
    HRESULT(STDMETHODCALLTYPE* EnumSessions)(DpObject*, LPDPSESSIONDESC2, DWORD, LPDPENUMSESSIONSCALLBACK2, LPVOID, DWORD);
    HRESULT(STDMETHODCALLTYPE* GetCaps)(DpObject*, LPDPCAPS, DWORD);
    HRESULT(STDMETHODCALLTYPE* GetGroupData)(DpObject*, DPID, LPVOID, LPDWORD, DWORD);
    HRESULT(STDMETHODCALLTYPE* GetGroupName)(DpObject*, DPID, LPVOID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* GetMessageCount)(DpObject*, DPID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* GetPlayerAddress)(DpObject*, DPID, LPVOID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* GetPlayerCaps)(DpObject*, DPID, LPDPCAPS, DWORD);
    HRESULT(STDMETHODCALLTYPE* GetPlayerData)(DpObject*, DPID, LPVOID, LPDWORD, DWORD);
    HRESULT(STDMETHODCALLTYPE* GetPlayerName)(DpObject*, DPID, LPVOID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* GetSessionDesc)(DpObject*, LPVOID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* Initialize)(DpObject*, LPGUID);
    HRESULT(STDMETHODCALLTYPE* Open)(DpObject*, LPDPSESSIONDESC2, DWORD);
    HRESULT(STDMETHODCALLTYPE* Receive)(DpObject*, LPDPID, LPDPID, DWORD, LPVOID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* Send)(DpObject*, DPID, DPID, DWORD, LPVOID, DWORD);
    HRESULT(STDMETHODCALLTYPE* SetGroupData)(DpObject*, DPID, LPVOID, DWORD, DWORD);
    HRESULT(STDMETHODCALLTYPE* SetGroupName)(DpObject*, DPID, LPDPNAME, DWORD);
    HRESULT(STDMETHODCALLTYPE* SetPlayerData)(DpObject*, DPID, LPVOID, DWORD, DWORD);
    HRESULT(STDMETHODCALLTYPE* SetPlayerName)(DpObject*, DPID, LPDPNAME, DWORD);
    HRESULT(STDMETHODCALLTYPE* SetSessionDesc)(DpObject*, LPDPSESSIONDESC2, DWORD);
    HRESULT(STDMETHODCALLTYPE* AddGroupToGroup)(DpObject*, DPID, DPID);
    HRESULT(STDMETHODCALLTYPE* CreateGroupInGroup)(DpObject*, DPID, LPDPID, LPDPNAME, LPVOID, DWORD, DWORD);
    HRESULT(STDMETHODCALLTYPE* DeleteGroupFromGroup)(DpObject*, DPID, DPID);
    HRESULT(STDMETHODCALLTYPE* EnumConnections)(DpObject*, LPCGUID, LPDPENUMCONNECTIONSCALLBACK, LPVOID, DWORD);
    HRESULT(STDMETHODCALLTYPE* EnumGroupsInGroup)(DpObject*, DPID, LPGUID, LPDPENUMPLAYERSCALLBACK2, LPVOID, DWORD);
    HRESULT(STDMETHODCALLTYPE* GetGroupConnectionSettings)(DpObject*, DWORD, DPID, LPVOID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* InitializeConnection)(DpObject*, LPVOID, DWORD);
    HRESULT(STDMETHODCALLTYPE* SecureOpen)(DpObject*, LPCDPSESSIONDESC2, DWORD, LPVOID, LPVOID);
    HRESULT(STDMETHODCALLTYPE* SendChatMessage)(DpObject*, DPID, DPID, DWORD, LPVOID);
    HRESULT(STDMETHODCALLTYPE* SetGroupConnectionSettings)(DpObject*, DWORD, DPID, LPVOID);
    HRESULT(STDMETHODCALLTYPE* StartSession)(DpObject*, DWORD, DPID);
    HRESULT(STDMETHODCALLTYPE* GetGroupFlags)(DpObject*, DPID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* GetGroupParent)(DpObject*, DPID, LPDPID);
    HRESULT(STDMETHODCALLTYPE* GetPlayerAccount)(DpObject*, DPID, DWORD, LPVOID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* GetPlayerFlags)(DpObject*, DPID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* GetGroupOwner)(DpObject*, DPID, LPDPID);
    HRESULT(STDMETHODCALLTYPE* SetGroupOwner)(DpObject*, DPID, DPID);
    HRESULT(STDMETHODCALLTYPE* SendEx)(DpObject*, DPID, DPID, DWORD, LPVOID, DWORD, DWORD, DWORD, LPVOID, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* GetMessageQueue)(DpObject*, DPID, DPID, DWORD, LPDWORD, LPDWORD);
    HRESULT(STDMETHODCALLTYPE* CancelMessage)(DpObject*, DWORD, DWORD);
    HRESULT(STDMETHODCALLTYPE* CancelPriority)(DpObject*, DWORD, DWORD, DWORD);
};

static_assert(sizeof(DpVtbl) / sizeof(void*) == 53, "IDirectPlay4A vtable must be 53 slots");
static_assert(offsetof(DpVtbl, GetPlayerCaps) / sizeof(void*) == 19,
              "GetPlayerCaps is slot 19 (0x4C) in the DirectX dplay.h layout");
static_assert(offsetof(DpVtbl, GetPlayerAddress) / sizeof(void*) == 18,
              "GetPlayerAddress is slot 18 (0x48), where the game's probe is observed");

DpVtbl g_vtbl; // filled at DllMain
bool g_vtblInit = false;

// ---------------------------------------------------------------------------
// Player helpers
// ---------------------------------------------------------------------------
/// Read a caller-supplied size pointer without letting a bad address fault the
/// game. The retail game has been observed passing a stack address rather than
/// a `DWORD*` for these out-params, so every `*size` access is SEH-guarded.
bool SafeReadSize(LPDWORD size, DWORD* out) {
    if (!size) return false;
    __try { *out = *size; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

/// Write a required size back through a caller-supplied pointer, same guard.
void SafeWriteSize(LPDWORD size, DWORD value) {
    if (!size) return;
    __try { *size = value; }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

/// Copy a payload into a caller-supplied buffer, SEH-guarded. GetPlayerAddress
/// receives a buffer whose real size the game may have misreported, so a plain
/// memcpy could fault inside our own DLL and get blamed on the game.
bool SafeCopyOut(void* dst, const void* src, DWORD n) {
    if (!dst || !src || !n) return false;
    __try { memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

/// BUG-9: DpObject state (players/inbox/sessions) is touched from the game's
/// worker threads as well as its main thread, and the struct's CRITICAL_SECTION
/// was initialized but never taken. Lock at every entry point that reads or
/// writes that state. `Lock` is recursive, so a nested EnsurePoll that pumps
/// events into the same vectors is still safe.
struct DpLock {
    CRITICAL_SECTION* cs;
    bool held;
    explicit DpLock(DpObject* o) : cs(o && o->csInit ? &o->cs : nullptr), held(false) {
        if (cs) { EnterCriticalSection(cs); held = true; }
    }
    ~DpLock() { if (held) LeaveCriticalSection(cs); }
    DpLock(const DpLock&) = delete;
    DpLock& operator=(const DpLock&) = delete;
};

PlayerInfo* FindPlayer(DpObject* o, DPID id) {
    for (auto& p : o->players) if (p.id == id) return &p;
    return nullptr;
}

DPID SelfId(DpObject* o) { return (DPID)(1 + o->selfIndex); }

void AddOrUpdatePlayer(DpObject* o, DPID id, const std::string& name, bool host) {
    PlayerInfo* p = FindPlayer(o, id);
    if (!p) {
        PlayerInfo np;
        np.id = id;
        np.name = name;
        np.host = host;
        o->players.push_back(np);
    } else if (!name.empty()) {
        p->name = name;
    }
}

void PushSystemCreate(DpObject* o, DPID id, const std::string& name) {
    DPMSG_CREATEPLAYERORGROUP m{};
    m.dwType = DPSYS_CREATEPLAYERORGROUP;
    m.dwPlayerType = DPPLAYERTYPE_PLAYER;
    m.dpId = id;
    m.dwCurrentPlayers = (DWORD)o->players.size();
    // Strings must stay alive until the game consumes the message; DPNAME
    // points into the heap copy below, freed in Receive.
    size_t nameLen = name.size() + 1;
    uint8_t* blob = (uint8_t*)malloc(sizeof(m) + nameLen);
    if (!blob) return;
    memcpy(blob, &m, sizeof(m));
    memcpy(blob + sizeof(m), name.c_str(), nameLen);
    LPDPMSG_CREATEPLAYERORGROUP out = (LPDPMSG_CREATEPLAYERORGROUP)blob;
    out->dpnName.dwSize = sizeof(DPNAME);
    out->dpnName.dwFlags = 0;
    out->dpnName.lpszShortNameA = (LPSTR)(blob + sizeof(m));
    out->dpnName.lpszLongNameA = (LPSTR)(blob + sizeof(m));
    Msg msg;
    msg.from = DPID_SYSMSG;
    msg.to = DPID_ALLPLAYERS;
    msg.flags = 0;
    msg.data.assign(blob, blob + sizeof(m) + nameLen);
    free(blob);
    o->inbox.push_back(std::move(msg));
}

void PushSystemDestroy(DpObject* o, DPID id, const std::string& name) {
    DPMSG_DESTROYPLAYERORGROUP m{};
    m.dwType = DPSYS_DESTROYPLAYERORGROUP;
    m.dwPlayerType = DPPLAYERTYPE_PLAYER;
    m.dpId = id;
    size_t nameLen = name.size() + 1;
    uint8_t* blob = (uint8_t*)malloc(sizeof(m) + nameLen);
    if (!blob) return;
    memcpy(blob, &m, sizeof(m));
    memcpy(blob + sizeof(m), name.c_str(), nameLen);
    LPDPMSG_DESTROYPLAYERORGROUP out = (LPDPMSG_DESTROYPLAYERORGROUP)blob;
    out->dpnName.dwSize = sizeof(DPNAME);
    out->dpnName.lpszShortNameA = (LPSTR)(blob + sizeof(m));
    out->dpnName.lpszLongNameA = (LPSTR)(blob + sizeof(m));
    Msg msg;
    msg.from = DPID_SYSMSG;
    msg.to = DPID_ALLPLAYERS;
    msg.data.assign(blob, blob + sizeof(m) + nameLen);
    free(blob);
    o->inbox.push_back(std::move(msg));
}

// ---------------------------------------------------------------------------
// Bridge event pump (game thread only)
// ---------------------------------------------------------------------------
bool FindIn(const std::vector<PlayerInfo>& v, DPID id) {
    for (const auto& p : v) if (p.id == id) return true;
    return false;
}

void HandleEvent(DpObject* o, BridgeEvent& ev) {
    Rd r{ev.payload.data(), ev.payload.size()};
    switch (ev.type) {
    case kHelloAck: {
        o->helloAck = true;
        uint32_t status = r.u32();
        std::string ep = r.str16();
        o->endpointId = ep;
        Log("bridge: hello ack status=%u endpoint=%s", status, ep.c_str());
        break;
    }
    case kHostReady: {
        uint32_t status = r.u32();
        if (r.ok && r.n >= r.off + 16) {
            memcpy(&o->sessionGuid, r.p + r.off, 16);
            r.off += 16;
        }
        o->hostReady = (status == 0);
        if (status != 0) o->lastError = "host start failed";
        Log("bridge: host ready status=%u", status);
        break;
    }
    case kJoined: {
        // Only a real join (or a roster refresh while joined) may touch the
        // player table; a replay must not resurrect a closed session (N-06).
        if (o->state != DpState::Joining && o->state != DpState::Joined) break;
        uint32_t status = r.u32();
        uint32_t selfIdx = r.u32();
        uint32_t count = r.u32();
        if (!r.ok) break;
        PlayerInfo previousLocal{};
        bool hadLocal = false;
        for (auto& p : o->players) { if (p.local) { previousLocal = p; hadLocal = true; break; } }
        // BUG-3: selfIndex only becomes trustworthy once a JOIN reply assigns
        // it. Before that it is 0, so SelfId() is 1 - the host's DPID - and a
        // player the game created up front carries that id with local=true.
        // Trusting that id below tagged the *host* as us, and Send() then
        // looped host-bound traffic straight back into our own inbox.
        bool hadKnownLocal = hadLocal && o->selfIndexKnown;
        o->selfIndex = (int)selfIdx;
        o->selfIndexKnown = true;
        o->joinFailed = (status != 0);
        if (status != 0) {
            o->state = DpState::Idle;
            o->lastError = "join failed";
            Log("bridge: joined status=%u (failed)", status);
            break;
        }
        // Merge the host's roster with what the game already created locally.
        // The local entry carries the display name the game chose, so reuse it
        // for the slot we were just assigned (BUG-3).
        std::vector<PlayerInfo> merged;
        for (uint32_t i = 0; i < count && r.ok; ++i) {
            uint32_t idx = r.u32();
            std::string name = r.str16();
            if (!r.ok) break;
            DPID id = (DPID)(1 + idx);
            PlayerInfo p;
            p.id = id;
            p.name = name;
            p.host = (idx == 0);
            p.local = ((int)idx == (int)selfIdx);
            // The player the game created up front owns the display name it
            // chose; carry it onto whatever slot we were really assigned.
            if (p.local && !previousLocal.name.empty()) p.name = previousLocal.name;
            merged.push_back(p);
        }
        std::string sessName = r.str16();
        if (!sessName.empty()) o->sessionName = sessName;
        if (r.ok && r.n >= r.off + 2) {
            uint16_t maxPlayers = r.u16();
            if (maxPlayers >= 2 && maxPlayers <= 8) o->maxPlayers = maxPlayers;
        }
        // Only re-append the old local entry when its id was real. Appending
        // the pre-join placeholder would add a phantom duplicate of the host.
        if (hadKnownLocal && !FindIn(merged, previousLocal.id)) merged.push_back(previousLocal);
        o->players = merged;
        o->state = DpState::Joined;
        o->hostReady = true;
        Log("bridge: joined status=%u self=%u peers=%u session=%s", status,
            selfIdx, count, o->sessionName.c_str());
        break;
    }
    case kSessions: {
        uint32_t count = r.u32();
        o->sessions.clear();
        for (uint32_t i = 0; i < count && r.ok; ++i) {
            SessionInfo s;
            if (!r.need(16 + 4 + 4 + 1)) break;
            memcpy(&s.guid, r.p + r.off, 16); r.off += 16;
            s.players = r.u32();
            s.maxPlayers = r.u32();
            s.kind = r.u8();
            s.name = r.str16();
            s.endpointId = r.str16();
            if (!r.ok) break;
            o->sessions.push_back(std::move(s));
        }
        o->sessionsUpdated = true;
        Log("bridge: session list count=%zu", o->sessions.size());
        break;
    }
    case kPeerJoin: {
        uint32_t idx = r.u32();
        std::string name = r.str16();
        if (!r.ok) break;
        DPID id = (DPID)(1 + idx);
        if (o->selfIndexKnown && (int)idx == o->selfIndex) break; // our own join echo
        if (PlayerInfo* existing = FindPlayer(o, id)) {
            if (!name.empty() && existing->name != name) {
                existing->name = name;
                Log("bridge: peer rename idx=%u name=%s", idx, name.c_str());
            }
        } else {
            AddOrUpdatePlayer(o, id, name, idx == 0);
            PushSystemCreate(o, id, name);
            Log("bridge: peer join idx=%u id=%lu name=%s", idx, (unsigned long)id, name.c_str());
        }
        break;
    }
    case kPeerLeave: {
        uint32_t idx = r.u32();
        DPID id = (DPID)(1 + idx);
        PlayerInfo* p = FindPlayer(o, id);
        if (p) {
            std::string name = p->name;
            for (size_t i = 0; i < o->players.size(); ++i) {
                if (o->players[i].id == id) { o->players.erase(o->players.begin() + i); break; }
            }
            PushSystemDestroy(o, id, name);
            Log("bridge: peer leave idx=%u", idx);
        }
        break;
    }
    case kData: {
        uint32_t from = r.u32();
        uint32_t to = r.u32();
        uint32_t flags = r.u32();
        if (!r.ok) break;
        // Only accept what is addressed to this process (B-10).
        bool mine = (to == DPID_ALLPLAYERS || to == SelfId(o) ||
                     (o->state == DpState::Hosting && to == DPID_SERVERPLAYER));
        if (!mine) break;
        Msg m;
        m.from = (DPID)from;
        m.to = (DPID)to;
        m.flags = flags;
        m.data.assign(r.p + r.off, r.p + r.n);
        if (o->inbox.size() < 8192) o->inbox.push_back(std::move(m));
        break;
    }
    case kQuality: {
        uint32_t idx = r.u32();
        uint8_t direct = r.u8();
        uint16_t rtt = r.u16();
        o->lastQualityDirect = direct;
        o->lastRttMs = rtt;
        Log("bridge: quality idx=%u direct=%u rtt=%ums", idx, direct, rtt);
        break;
    }
    case kChat: {
        // Lobby chat relayed by the sidecar; logged for diagnostics only.
        uint32_t sender = r.u32();
        std::string cname = r.str16();
        std::string text = r.str16();
        Log("chat from %lu (%s): %s", (unsigned long)sender, cname.c_str(), text.c_str());
        break;
    }
    case kError: {
        uint32_t code = r.u32();
        std::string text = r.str16();
        o->lastError = text;
        if (o->state == DpState::Joining) { o->joinFailed = true; o->state = DpState::Idle; }
        LogWarn("bridge: error %u: %s", (unsigned)code, text.c_str());
        break;
    }
    case kSessionLost: {
        DWORD lostType = DPSYS_SESSIONLOST;
        Msg m;
        m.from = DPID_SYSMSG;
        m.to = DPID_ALLPLAYERS;
        m.data.assign((uint8_t*)&lostType, (uint8_t*)&lostType + sizeof(lostType));
        o->inbox.push_back(std::move(m));
        o->state = DpState::Idle;
        o->selfIndexKnown = false;
        LogWarn("bridge: session lost");
        break;
    }
    default:
        break;
    }
}

void EnsurePoll(DpObject* o) {
    if (!o) return;
    // v1.1.6 BUG-3: this is the single funnel that mutates o->inbox,
    // o->players, o->sessions and o->maxPlayers (via HandleEvent). Locking the
    // individual COM entry points is not enough: they each call EnsurePoll
    // *first*, so the poll thread could append while a previous caller was
    // still reading. CRITICAL_SECTION is recursive, so a caller that already
    // holds the lock is unaffected.
    DpLock lk(o);
    BridgeEvent ev;
    // Drain generously: the bridge queue holds up to 4096 events, and a game
    // frame can deliver a burst of DATA. The old 256 cap left a backlog that
    // Receive() then reported as DPERR_NOMESSAGES, so the game under-read its
    // own traffic after a spike.
    int guard = 0;
    while (guard++ < 4096 && o->bridge.Pop(ev)) HandleEvent(o, ev);
    // Resend HELLO until the sidecar acknowledges (N-31): the game may start
    // before the sidecar, and HELLO used to be sent exactly once.
    if (!o->helloAck && o->bridgeStarted) {
        DWORD now = GetTickCount();
        if (o->lastHelloMs == 0 || now - o->lastHelloMs > 1000) {
            o->lastHelloMs = now;
            o->bridge.SendHello();
        }
    }
}

// ---------------------------------------------------------------------------
// COM methods
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE QI(DpObject* o, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!o) return E_NOINTERFACE;
    // Serve the ANSI family (2A/3A are prefixes of the 4A vtable) and the
    // custom IID; reject the Unicode interfaces (N-23/R-07).
    if (GuidEq(riid, IID_IUnknown) || GuidEq(riid, IID_IDirectPlay4A_) ||
        GuidEq(riid, IID_IDirectPlay3A_) || GuidEq(riid, IID_IDirectPlay2A_)) {
        InterlockedIncrement(&o->ref);
        *ppv = (void*)o;
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE AddRef(DpObject* o) {
    if (!o) return 0;
    return (ULONG)InterlockedIncrement(&o->ref);
}

ULONG STDMETHODCALLTYPE Release(DpObject* o) {
    if (!o) return 1;
    LONG v = InterlockedDecrement(&o->ref);
    if (v < 1) InterlockedCompareExchange(&o->ref, 1, v);
    // Constraint C5: the game's caps probe releases twice and then keeps using
    // the object. Release must return 1, never 0, and must never free it.
    return 1;
}

HRESULT STDMETHODCALLTYPE AddPlayerToGroup(DpObject* o, DPID, DPID) { EnsurePoll(o); return S_OK; }
HRESULT STDMETHODCALLTYPE Close(DpObject* o) {
    if (!o) return DPERR_INVALIDOBJECT;
    DpLock lk(o); EnsurePoll(o);
    bool wasActive = (o->state == DpState::Hosting || o->state == DpState::Joined ||
                      o->state == DpState::Joining);
    o->state = DpState::Closed;
    o->players.clear();
    o->inbox.clear();
    o->sessions.clear();
    o->selfIndex = 0;
    o->selfIndexKnown = false;
    o->hostReady = false;
    o->joinFailed = false;
    memset(&o->sessionGuid, 0, sizeof(o->sessionGuid));
    if (wasActive) o->bridge.Send(kBye, nullptr, 0);
    Log("Close()");
    return S_OK;
}

HRESULT STDMETHODCALLTYPE CreateGroup(DpObject* o, LPDPID pid, LPDPNAME, LPVOID, DWORD, DWORD) {
    if (!o) return DPERR_INVALIDOBJECT;
    DpLock lk(o); EnsurePoll(o);
    // BUG-10: 256 + players.size() collides as soon as a player leaves -
    // the count drops and the next group reuses a live id. lastGroupId is a
    // monotonic counter, so every group keeps its own id.
    DPID id = (DPID)(++o->lastGroupId);
    if (id == 0) id = (DPID)(++o->lastGroupId); // never hand out 0
    if (pid) *pid = id;
    Log("CreateGroup id=%lu", (unsigned long)id);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE CreatePlayer(DpObject* o, LPDPID pid, LPDPNAME name, HANDLE, LPVOID, DWORD, DWORD) {
    if (!o) return DPERR_INVALIDOBJECT;
    DpLock lk(o); EnsurePoll(o);
    DPID id = SelfId(o);
    std::string nm = "Player";
    if (name && name->lpszShortNameA) nm = name->lpszShortNameA;
    else if (name && name->lpszLongNameA) nm = name->lpszLongNameA;
    PlayerInfo* p = FindPlayer(o, id);
    if (p) { p->name = nm; p->local = true; }
    else {
        PlayerInfo np;
        np.id = id;
        np.name = nm;
        np.local = true;
        np.host = (o->state == DpState::Hosting);
        o->players.push_back(np);
    }
    if (pid) *pid = id;
    Buf nb;
    nb.str16(nm);
    o->bridge.Send(kPlayerName, nb.b.data(), nb.b.size());
    Log("CreatePlayer id=%lu name=%s", (unsigned long)id, nm.c_str());
    return S_OK;
}
HRESULT STDMETHODCALLTYPE DeletePlayerFromGroup(DpObject*, DPID, DPID) { return S_OK; }
HRESULT STDMETHODCALLTYPE DestroyGroup(DpObject*, DPID) { return S_OK; }
HRESULT STDMETHODCALLTYPE DestroyPlayer(DpObject* o, DPID id) {
    if (!o) return DPERR_INVALIDOBJECT;
    DpLock lk(o); EnsurePoll(o);
    for (size_t i = 0; i < o->players.size(); ++i) {
        if (o->players[i].id == id) { o->players.erase(o->players.begin() + i); return S_OK; }
    }
    return DPERR_INVALIDPLAYER;
}

HRESULT STDMETHODCALLTYPE EnumGroupPlayers(DpObject*, DPID, LPGUID, LPDPENUMPLAYERSCALLBACK2 cb, LPVOID ctx, DWORD) {
    if (!cb) return DPERR_INVALIDPARAM;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE EnumGroups(DpObject*, LPGUID, LPDPENUMPLAYERSCALLBACK2, LPVOID, DWORD) {
    return S_OK;
}

HRESULT STDMETHODCALLTYPE EnumPlayers(DpObject* o, LPGUID, LPDPENUMPLAYERSCALLBACK2 cb, LPVOID ctx, DWORD flags) {
    if (!o || !cb) return DPERR_INVALIDPARAM;
    DpLock lk(o); EnsurePoll(o);
    std::vector<PlayerInfo> snap = o->players; // callback may pump events (N-02)
    for (auto& p : snap) {
        if ((flags & DPENUMPLAYERS_LOCAL) && !p.local) continue;
        if ((flags & DPENUMPLAYERS_REMOTE) && p.local) continue;
        DPNAME n{};
        n.dwSize = sizeof(n);
        n.lpszShortNameA = (LPSTR)p.name.c_str();
        n.lpszLongNameA = (LPSTR)p.name.c_str();
        DWORD pf = (p.local ? DPENUMPLAYERS_LOCAL : 0) | (p.host ? DPENUMPLAYERS_SERVERPLAYER : 0);
        if (!cb(p.id, DPPLAYERTYPE_PLAYER, &n, pf, ctx)) break;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE EnumSessions(DpObject* o, LPDPSESSIONDESC2, DWORD timeout,
                                       LPDPENUMSESSIONSCALLBACK2 cb, LPVOID ctx, DWORD) {
    if (!o) return DPERR_INVALIDOBJECT;
    if (!cb) return DPERR_INVALIDPARAM;
    // N-16: DirectPlay blocks EnumSessions for the caller's dwTimeout while it
    // enumerates. The old code always slept 300 ms and never looked at the
    // parameter, so a caller asking for a long scan got a spurious
    // DPERR_NOSESSIONS, and one asking for a short scan still stalled.
    DWORD wait = timeout ? timeout : 300;
    if (wait < 150) wait = 150;      // still allow one bridge round trip
    if (wait > 5000) wait = 5000;    // never hang the game thread
    // BUG-5: the list is a cache filled by kSessions. Without clearing the
    // "fresh" flag first, an earlier scan's results satisfied the early-exit
    // test below and the game was offered a host that had already gone away.
    { DpLock lk(o); o->sessionsUpdated = false; }
    o->bridge.Send(kListSessions, nullptr, 0);
    for (DWORD waited = 0; waited < wait; waited += 10) {
        Sleep(10);
        EnsurePoll(o);
        // The request is one UDP datagram to the sidecar; re-ask so a single
        // lost packet does not turn a live session into DPERR_NOSESSIONS.
        if (waited && waited % 250 == 0) o->bridge.Send(kListSessions, nullptr, 0);
        // Sessions are already on hand and the bridge has had a fair chance:
        // return early instead of burning the caller's whole timeout.
        // v1.1.6 BUG-3: flag is written by the poll thread. Lock taken and
        // released per iteration; it must never span the Sleep above or the
        // game thread would stall behind this scan.
        if (waited >= 100) {
            DpLock lk(o);
            if (o->sessionsUpdated) break;
        }
    }
    DWORD t = timeout;
    // v1.1.6 BUG-3: snapshot under the lock; the callback below may pump events
    // (N-02) and would otherwise mutate the vector we are iterating.
    std::vector<SessionInfo> snap;
    {
        DpLock lk(o);
        if (o->sessions.empty()) return DPERR_NOSESSIONS;
        snap = o->sessions;
    }
    for (auto& s : snap) {
        DPSESSIONDESC2 sd{};
        sd.dwSize = sizeof(sd);
        sd.guidInstance = s.guid;
        sd.guidApplication = GUID_NULL;
        sd.dwMaxPlayers = s.maxPlayers;
        sd.dwCurrentPlayers = s.players;
        sd.lpszSessionNameA = (LPSTR)s.name.c_str();
        if (!cb(&sd, &t, 0, ctx)) break;
    }
    return S_OK;
}

void FillCaps(DpObject* o, LPDPCAPS c) {
    memset(c, 0, sizeof(DPCAPS));
    c->dwSize = sizeof(DPCAPS);
    c->dwFlags = (o && o->state == DpState::Hosting) ? DPCAPS_ISHOST : 0;
    c->dwFlags |= DPCAPS_GUARANTEEDSUPPORTED;
    c->dwMaxBufferSize = 60000 - 12;
    c->dwMaxQueueSize = 0;
    c->dwMaxPlayers = 8;
    c->dwMaxLocalPlayers = 1;
    c->dwHundredBaud = 0;
    c->dwLatency = 0;
    c->dwHeaderLength = 8;
    c->dwTimeout = 0;
}

HRESULT STDMETHODCALLTYPE GetCaps(DpObject* o, LPDPCAPS caps, DWORD flags) {
    // No DpLock here: MSVC forbids mixing __try with a C++ object that has a
    // destructor (C2712). EnsurePoll only pumps the event queue under the
    // bridge's own lock, and the SEH blocks below already contain a fault.
    EnsurePoll(o);
    if (!caps) {
        // C2: the game passes a stack address in dwFlags; always write the
        // required size (40) through it, SEH-guarded so a bad pointer can
        // never take the game down.
        __try { *(DWORD*)(uintptr_t)flags = sizeof(DPCAPS); }
        __except (EXCEPTION_EXECUTE_HANDLER) { /* ignore a bad size pointer */ }
        return DPERR_BUFFERTOOSMALL;
    }
    __try {
        FillCaps(o, caps);
        return S_OK;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return DPERR_BUFFERTOOSMALL;
    }
}

HRESULT STDMETHODCALLTYPE GetGroupData(DpObject*, DPID, LPVOID, LPDWORD size, DWORD) {
    if (size) *size = 0;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE GetGroupName(DpObject*, DPID, LPVOID, LPDWORD size) {
    if (size) *size = 0;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE GetMessageCount(DpObject* o, DPID, LPDWORD count) {
    if (!o || !count) return DPERR_INVALIDPARAM;
    EnsurePoll(o);
    DpLock lk(o); // v1.1.6 BUG-3: o->inbox is filled by the poll thread
    *count = (DWORD)o->inbox.size();
    return S_OK;
}

// Build the DPADDRESS chunk list that GetPlayerAddress (slot 18) must return.
//
// Layout is a flat run of chunks, no pointers:
//   {GUID DPAID_TotalSize;         DWORD 4;   DWORD total_bytes}
//   {GUID DPAID_ServiceProvider;   DWORD 16;  GUID provider}
//   {GUID DPAID_Modem;             DWORD n;   "<connection name>\0\0"}
//
// The game's consumer matches guidDataType against DPAID_Modem and copies the
// payload out as a NUL-terminated ANSI string, so the modem chunk must be
// double-NUL terminated (REG_MULTI_SZ style). A single NUL makes the consumer
// read past the chunk into the next one and print binary garbage as device
// names.
static void AppendChunk(std::vector<uint8_t>& out, const GUID& id, const void* data, DWORD len) {
    const size_t at = out.size();
    out.resize(at + sizeof(GUID) + sizeof(DWORD) + len);
    memcpy(&out[at], &id, sizeof(GUID));
    memcpy(&out[at + sizeof(GUID)], &len, sizeof(DWORD));
    if (len && data) memcpy(&out[at + sizeof(GUID) + sizeof(DWORD)], data, len);
}

static std::vector<uint8_t> BuildAddressList(DpObject* o) {
    std::vector<uint8_t> out;

    // TotalSize is filled in last, once the real length is known.
    const size_t total_at = out.size();
    DWORD zero = 0;
    AppendChunk(out, DPAID_TotalSize_, &zero, sizeof(DWORD));

    // Echo the provider the caller actually requested in DirectPlayCreate.
    GUID sp = (o ? o->providerGuid : DPSPGUID_TCPIP_);
    AppendChunk(out, DPAID_ServiceProvider_, &sp, sizeof(GUID));

    // REG_MULTI_SZ style: the consumer walks this list of device names and
    // stops on the empty string, so it needs an explicit second NUL. With only
    // one NUL it reads past the chunk and prints binary garbage as modem names.
    static const char kConn[] = "Direct Cable Connection\0";
    AppendChunk(out, DPAID_Modem_, kConn, (DWORD)sizeof(kConn));

    DWORD total = (DWORD)out.size();
    memcpy(&out[total_at + sizeof(GUID) + sizeof(DWORD)], &total, sizeof(DWORD));
    return out;
}

// 18 GetPlayerAddress
//
// Contract (dplay.h): the caller probes with data == NULL / a small *size to
// learn the required length, then calls again with a real buffer.
//   data == NULL or *size < need -> *size = need, return DPERR_BUFFERTOOSMALL
//   *size >= need                -> copy the list, *size = need, return S_OK
//
// Returning a DPCAPS here (as this used to) is the crash: the game walks the
// buffer as a chunk list, treats DPCAPS.dwSize (40) as a GUID and then reads a
// wildly wrong chunk length, faulting with c0000005 inside DPLAYX.dll.
HRESULT STDMETHODCALLTYPE GetPlayerAddress(DpObject* o, DPID, LPVOID data, LPDWORD size) {
    EnsurePoll(o);
    if (!size) return DPERR_INVALIDPARAM;

    const std::vector<uint8_t> list = BuildAddressList(o);
    const DWORD need = (DWORD)list.size();

    // The size pointer is a caller-supplied stack address and has been seen
    // bad in the wild, so every read and write of it stays SEH-guarded.
    DWORD have = 0;
    const bool readable = SafeReadSize(size, &have);

    if (!data || (readable && have < need)) {
        SafeWriteSize(size, need);
        return DPERR_BUFFERTOOSMALL;
    }
    if (!SafeCopyOut(data, list.data(), need)) return DPERR_INVALIDPARAM;
    SafeWriteSize(size, need);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE GetPlayerCaps(DpObject* o, DPID, LPDPCAPS caps, DWORD flags) {
    EnsurePoll(o);
    if (!caps) {
        // Constraint C2: the game passes a stack address in dwFlags and expects
        // the required size (40) written through it plus BUFFERTOOSMALL.
        // Always write it, SEH-guarded - the >0x10000 heuristic could skip the
        // write and leave the game to GlobalAlloc(0) / crash at 0x4875ed.
        __try { *(DWORD*)(uintptr_t)flags = sizeof(DPCAPS); }
        __except (EXCEPTION_EXECUTE_HANDLER) { /* ignore a bad size pointer */ }
        return DPERR_BUFFERTOOSMALL;
    }
    __try {
        FillCaps(o, caps);
        return S_OK;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return DPERR_BUFFERTOOSMALL;
    }
}

HRESULT STDMETHODCALLTYPE GetPlayerData(DpObject*, DPID, LPVOID, LPDWORD size, DWORD) {
    if (size) *size = 0;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE GetPlayerName(DpObject* o, DPID id, LPVOID data, LPDWORD size) {
    if (!o || !size) return DPERR_INVALIDPARAM;
    EnsurePoll(o);
    DpLock lk(o); // v1.1.6 BUG-3: p->name is rewritten by SetPlayerName / poll
    PlayerInfo* p = FindPlayer(o, id);
    if (!p) return DPERR_INVALIDPLAYER;
    DWORD need = (DWORD)(sizeof(DPNAME) + p->name.size() + 1);
    DWORD avail = 0;
    bool have = SafeReadSize(size, &avail);
    if (!data || !have || avail < need) { SafeWriteSize(size, need); return DPERR_BUFFERTOOSMALL; }
    // v1.1.6 BUG-3: build the header locally and copy it out under SEH, rather
    // than memset/field-writing straight through the caller's pointer.
    DPNAME dn{};
    dn.dwSize = sizeof(DPNAME);
    char* s = (char*)data + sizeof(DPNAME);
    dn.lpszShortNameA = s;
    dn.lpszLongNameA = s;
    if (!SafeCopyOut(data, &dn, sizeof(dn)) ||
        !SafeCopyOut(s, p->name.c_str(), (DWORD)p->name.size() + 1)) {
        SafeWriteSize(size, need);
        return DPERR_INVALIDPARAM;
    }
    SafeWriteSize(size, need);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE GetSessionDesc(DpObject* o, LPVOID data, LPDWORD size) {
    if (!o || !size) return DPERR_INVALIDPARAM;
    EnsurePoll(o);
    DpLock lk(o); // v1.1.6 BUG-3
    DWORD need = sizeof(DPSESSIONDESC2) + (DWORD)o->sessionName.size() + 1;
    DWORD avail = 0;
    bool have = SafeReadSize(size, &avail);
    if (!data || !have || avail < need) { SafeWriteSize(size, need); return DPERR_BUFFERTOOSMALL; }
    DPSESSIONDESC2 sd = o->session;
    sd.dwSize = sizeof(sd);
    sd.guidInstance = o->sessionGuid;
    sd.dwMaxPlayers = o->maxPlayers;
    sd.dwCurrentPlayers = (DWORD)o->players.size();
    char* str = (char*)data + sizeof(DPSESSIONDESC2);
    sd.lpszSessionNameA = str;
    sd.lpszPasswordA = nullptr;
    // v1.1.6 BUG-3: SEH-guarded copy-out (was two raw memcpys).
    if (!SafeCopyOut(data, &sd, sizeof(sd)) ||
        !SafeCopyOut(str, o->sessionName.c_str(), (DWORD)o->sessionName.size() + 1)) {
        SafeWriteSize(size, need);
        return DPERR_INVALIDPARAM;
    }
    SafeWriteSize(size, need);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE Initialize(DpObject*, LPGUID) { return S_OK; }

HRESULT STDMETHODCALLTYPE Open(DpObject* o, LPDPSESSIONDESC2 sd, DWORD flags) {
    if (!o) return DPERR_INVALIDOBJECT;
    EnsurePoll(o);
    if (!o->bridgeStarted) return DPERR_NOCONNECTION;
    if (flags & DPOPEN_CREATE) {
        o->hostReady = false;
        o->state = DpState::Hosting;
        o->selfIndex = 0;
        o->selfIndexKnown = true;
        if (sd) {
            if (sd->lpszSessionNameA && sd->lpszSessionNameA[0]) o->sessionName = sd->lpszSessionNameA;
            o->maxPlayers = sd->dwMaxPlayers ? sd->dwMaxPlayers : 8;
            o->sessionGuid = sd->guidInstance;
            o->session = *sd;
        }
        if (GuidIsZero(o->sessionGuid)) MakeGuid(o->sessionGuid);
        Buf b;
        b.u16((uint16_t)o->maxPlayers);
        b.str16(o->sessionName);
        o->bridge.Send(kHostStart, b.b.data(), b.b.size());
        for (int i = 0; i < 200 && !o->hostReady; ++i) { Sleep(10); EnsurePoll(o); }
        Log("Open(CREATE) session=%s ready=%d", o->sessionName.c_str(), (int)o->hostReady);
        if (!o->hostReady) { o->state = DpState::Idle; return DPERR_NOCONNECTION; }
        return S_OK;
    }
    if (flags & DPOPEN_JOIN) {
        o->joinFailed = false;
        o->state = DpState::Joining;
        GUID target{};
        if (sd) target = sd->guidInstance;
        std::string ep;
        for (auto& s : o->sessions) {
            if (GuidEq(s.guid, target) || GuidIsZero(target)) { ep = s.endpointId; break; }
        }
        Buf b;
        b.bytes(&target, 16);
        b.str16(ep);
        o->bridge.Send(kJoin, b.b.data(), b.b.size());
        for (int i = 0; i < 350 && o->state != DpState::Joined && !o->joinFailed; ++i) {
            Sleep(10); EnsurePoll(o);
        }
        Log("Open(JOIN) target=%08lx state=%d err=%s", (unsigned long)target.Data1,
            (int)o->state, o->lastError.c_str());
        if (o->state != DpState::Joined) { o->state = DpState::Idle; return DPERR_NOCONNECTION; }
        return S_OK;
    }
    return DPERR_INVALIDFLAGS;
}

HRESULT STDMETHODCALLTYPE Receive(DpObject* o, LPDPID from, LPDPID to, DWORD flags,
                                  LPVOID data, LPDWORD size) {
    if (!o || !size) return DPERR_INVALIDPARAM;
    DpLock lk(o); EnsurePoll(o);
    size_t pick = (size_t)-1;
    for (size_t i = 0; i < o->inbox.size(); ++i) {
        Msg& m = o->inbox[i];  // deque: random access, non-contiguous
        if ((flags & DPRECEIVE_FROMPLAYER) && from && *from != m.from) continue;
        if ((flags & DPRECEIVE_TOPLAYER) && to && *to != m.to) continue;
        pick = i;
        break;
    }
    if (pick == (size_t)-1) return DPERR_NOMESSAGES;
    Msg& m = o->inbox[pick];
    DWORD need = (DWORD)m.data.size();
    DWORD avail = 0;
    bool have = SafeReadSize(size, &avail);
    // BUG-9: *size comes from the game. Dereferencing it and memcpy-ing into
    // `data` unguarded turned a bad size into a fault inside our DLL.
    if (!data || !have || avail < need) { SafeWriteSize(size, need); return DPERR_BUFFERTOOSMALL; }
    if (!SafeCopyOut(data, m.data.data(), need)) { SafeWriteSize(size, need); return DPERR_INVALIDPARAM; }
    SafeWriteSize(size, need);
    if (m.from == DPID_SYSMSG && m.data.size() >= sizeof(DWORD)) {
        DWORD t = *(DWORD*)data;
        if (t == DPSYS_CREATEPLAYERORGROUP) {
            auto* p = (LPDPMSG_CREATEPLAYERORGROUP)data;
            char* base = (char*)data + sizeof(*p);
            p->dpnName.lpszShortNameA = (LPSTR)base;
            p->dpnName.lpszLongNameA = (LPSTR)base;
        } else if (t == DPSYS_DESTROYPLAYERORGROUP) {
            auto* p = (LPDPMSG_DESTROYPLAYERORGROUP)data;
            char* base = (char*)data + sizeof(*p);
            p->dpnName.lpszShortNameA = (LPSTR)base;
            p->dpnName.lpszLongNameA = (LPSTR)base;
        }
    }
    if (from) *from = m.from;
    if (to) *to = (m.from == DPID_SYSMSG) ? SelfId(o) : m.to;
    if (!(flags & DPRECEIVE_PEEK)) o->inbox.erase(o->inbox.begin() + pick);  // O(n) to the nearer end
    return S_OK;
}

HRESULT STDMETHODCALLTYPE Send(DpObject* o, DPID from, DPID to, DWORD flags, LPVOID data, DWORD size) {
    if (!o) return DPERR_INVALIDOBJECT;
    if (size && !data) return DPERR_INVALIDPARAM;
    if (size > 60000 - 12) return DPERR_SENDTOOBIG;
    DpLock lk(o); EnsurePoll(o);
    if (!o->bridgeStarted) return DPERR_NOCONNECTION;
    if (o->state != DpState::Hosting && o->state != DpState::Joined && o->state != DpState::Joining)
        { Log("Send in state %d returns NOCONNECTION", (int)o->state); return DPERR_NOCONNECTION; }
    if (to != DPID_ALLPLAYERS && to != DPID_SERVERPLAYER && !FindPlayer(o, to))
        return DPERR_INVALIDPLAYER;

    Buf b;
    b.u32(from);
    b.u32(to);
    b.u32(flags);
    if (size) b.bytes(data, size);
    o->bridge.Send(kData, b.b.data(), b.b.size());

    // Local delivery only to a LOCAL player (B-11). DPID_ALLPLAYERS excludes
    // the sender in real DirectPlay, so it is not delivered locally at all.
    if (to != DPID_ALLPLAYERS) {
        PlayerInfo* p = FindPlayer(o, to);
        if (p && p->local) {
            Msg m;
            m.from = from;
            m.to = to;
            m.flags = flags;
            if (size) m.data.assign((uint8_t*)data, (uint8_t*)data + size);
            o->inbox.push_back(std::move(m));
        }
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SetGroupData(DpObject*, DPID, LPVOID, DWORD, DWORD) { return S_OK; }
HRESULT STDMETHODCALLTYPE SetGroupName(DpObject*, DPID, LPDPNAME, DWORD) { return S_OK; }
HRESULT STDMETHODCALLTYPE SetPlayerData(DpObject*, DPID, LPVOID, DWORD, DWORD) { return S_OK; }

HRESULT STDMETHODCALLTYPE SetPlayerName(DpObject* o, DPID id, LPDPNAME name, DWORD) {
    if (!o) return DPERR_INVALIDOBJECT;
    EnsurePoll(o);
    DpLock lk(o); // v1.1.6 BUG-3
    PlayerInfo* p = FindPlayer(o, id);
    if (!p) return DPERR_INVALIDPLAYER;
    if (name && name->lpszShortNameA) {
        p->name = name->lpszShortNameA;
        Buf nb;
        nb.str16(p->name);
        o->bridge.Send(kPlayerName, nb.b.data(), nb.b.size());
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SetSessionDesc(DpObject* o, LPDPSESSIONDESC2 sd, DWORD) {
    if (!o || !sd) return DPERR_INVALIDPARAM;
    DpLock lk(o); // v1.1.6 BUG-3
    o->session = *sd;
    if (sd->lpszSessionNameA) o->sessionName = sd->lpszSessionNameA;
    if (sd->dwMaxPlayers) o->maxPlayers = sd->dwMaxPlayers;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AddGroupToGroup(DpObject*, DPID, DPID) { return S_OK; }
HRESULT STDMETHODCALLTYPE CreateGroupInGroup(DpObject* o, DPID, LPDPID pid, LPDPNAME, LPVOID, DWORD, DWORD) {
    if (pid) *pid = 256;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE DeleteGroupFromGroup(DpObject*, DPID, DPID) { return S_OK; }

HRESULT STDMETHODCALLTYPE EnumConnections(DpObject*, LPCGUID, LPDPENUMCONNECTIONSCALLBACK cb, LPVOID ctx, DWORD) {
    if (!cb) return DPERR_INVALIDPARAM;
    DPNAME n{};
    n.dwSize = sizeof(n);
    n.lpszShortNameA = (LPSTR)"TCP/IP";
    n.lpszLongNameA = (LPSTR)"TCP/IP";
    GUID sp = DPSPGUID_TCPIP_;
    cb(&sp, nullptr, 0, &n, 0, ctx);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE EnumGroupsInGroup(DpObject*, DPID, LPGUID, LPDPENUMPLAYERSCALLBACK2, LPVOID, DWORD) {
    return S_OK;
}
HRESULT STDMETHODCALLTYPE GetGroupConnectionSettings(DpObject*, DWORD, DPID, LPVOID, LPDWORD size) {
    if (size) *size = 0;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE InitializeConnection(DpObject*, LPVOID, DWORD) { return S_OK; }
HRESULT STDMETHODCALLTYPE SecureOpen(DpObject* o, LPCDPSESSIONDESC2 sd, DWORD flags, LPVOID, LPVOID) {
    return Open(o, const_cast<LPDPSESSIONDESC2>(sd), flags);
}
HRESULT STDMETHODCALLTYPE SendChatMessage(DpObject*, DPID, DPID, DWORD, LPVOID) { return S_OK; }
HRESULT STDMETHODCALLTYPE SetGroupConnectionSettings(DpObject*, DWORD, DPID, LPVOID) { return S_OK; }
HRESULT STDMETHODCALLTYPE StartSession(DpObject* o, DWORD, DPID) {
    if (!o) return DPERR_INVALIDOBJECT;
    // BUG-4: a host also calls StartSession. Unconditionally overwriting the
    // state with Joined made GetCaps drop DPCAPS_ISHOST, so the game believed
    // it was a client and never offered its own session to other players.
    if (o->state != DpState::Hosting) o->state = DpState::Joined;
    Log("StartSession state=%d", (int)o->state);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE GetGroupFlags(DpObject*, DPID, LPDWORD flags) {
    if (flags) *flags = 0;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE GetGroupParent(DpObject*, DPID, LPDPID parent) {
    if (parent) *parent = 0;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE GetPlayerAccount(DpObject*, DPID, DWORD, LPVOID data, LPDWORD size) {
    if (size && !data) { *size = 1; return DPERR_BUFFERTOOSMALL; }
    if (size && data) { *(char*)data = 0; *size = 1; }
    return S_OK;
}
HRESULT STDMETHODCALLTYPE GetPlayerFlags(DpObject* o, DPID id, LPDWORD flags) {
    if (!flags) return DPERR_INVALIDPARAM;
    EnsurePoll(o);
    DpLock lk(o); // v1.1.6 BUG-3
    PlayerInfo* p = FindPlayer(o, id);
    if (!p) return DPERR_INVALIDPLAYER;
    DWORD f = 0;
    if (p->local) f |= DPPLAYER_LOCAL;
    if (p->host) f |= DPPLAYER_SERVERPLAYER;
    *flags = f;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE GetGroupOwner(DpObject*, DPID, LPDPID owner) {
    if (owner) *owner = 0;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE SetGroupOwner(DpObject*, DPID, DPID) { return S_OK; }
HRESULT STDMETHODCALLTYPE SendEx(DpObject* o, DPID from, DPID to, DWORD flags, LPVOID data,
                                DWORD size, DWORD, DWORD, LPVOID, LPDWORD) {
    return Send(o, from, to, flags, data, size);
}
HRESULT STDMETHODCALLTYPE GetMessageQueue(DpObject*, DPID, DPID, DWORD, LPDWORD msgs, LPDWORD bytes) {
    if (msgs) *msgs = 0;
    if (bytes) *bytes = 0;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE CancelMessage(DpObject*, DWORD, DWORD) { return S_OK; }
HRESULT STDMETHODCALLTYPE CancelPriority(DpObject*, DWORD, DWORD, DWORD) { return S_OK; }

// ---------------------------------------------------------------------------
// Vtable population
// ---------------------------------------------------------------------------
void BuildVtable() {
    g_vtbl = DpVtbl{
        QI, AddRef, Release,
        AddPlayerToGroup, Close, CreateGroup, CreatePlayer, DeletePlayerFromGroup,
        DestroyGroup, DestroyPlayer, EnumGroupPlayers, EnumGroups, EnumPlayers,
        EnumSessions, GetCaps, GetGroupData, GetGroupName, GetMessageCount,
        GetPlayerAddress, GetPlayerCaps, GetPlayerData, GetPlayerName,
        GetSessionDesc, Initialize, Open, Receive, Send, SetGroupData,
        SetGroupName, SetPlayerData, SetPlayerName, SetSessionDesc,
        AddGroupToGroup, CreateGroupInGroup, DeleteGroupFromGroup,
        EnumConnections, EnumGroupsInGroup, GetGroupConnectionSettings,
        InitializeConnection, SecureOpen, SendChatMessage,
        SetGroupConnectionSettings, StartSession, GetGroupFlags, GetGroupParent,
        GetPlayerAccount, GetPlayerFlags, GetGroupOwner, SetGroupOwner, SendEx,
        GetMessageQueue, CancelMessage, CancelPriority};
    g_vtblInit = true;
}

// ---------------------------------------------------------------------------
// Object lifecycle
// ---------------------------------------------------------------------------
DpObject* CreateObject() {
    // One COM object per process: every DirectPlayCreate/class-factory call
    // hands back the same object, so there is exactly one bridge listener (B-09).
    if (g_obj) { InterlockedIncrement(&g_obj->ref); return g_obj; }
    DpObject* o = new (std::nothrow) DpObject();
    if (!o) return nullptr;
    o->vtbl = &g_vtbl;
    // Recursive: an entry point holding the lock may call EnsurePoll, which
    // pumps events that themselves touch the same state (BUG-9).
    InitializeCriticalSectionAndSpinCount(&o->cs, 0x400);
    o->csInit = true;
    wchar_t cfgW[MAX_PATH];
    swprintf_s(cfgW, L"%s\\dplayx.cfg", g_moduleDirW);
    o->bridge.m_outPort = (uint16_t)GetPrivateProfileIntW(L"bridge", L"out_port", kDefaultOutPort, cfgW);
    o->bridge.m_inPort = (uint16_t)GetPrivateProfileIntW(L"bridge", L"in_port", kDefaultInPort, cfgW);
    o->bridgeStarted = o->bridge.Start(true);
    Log("object created (bridge=%s) module=%s", o->bridgeStarted ? "up" : "down", g_moduleDir);
    g_obj = o;
    return o;
}

void DestroyObject(DpObject*) {
    // Objects intentionally leak (constraint C5). We still stop the bridge when
    // the DLL unloads.
}

// ---------------------------------------------------------------------------
// Class factory
// ---------------------------------------------------------------------------
struct FactoryVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(IClassFactory*, REFIID, void**);
    ULONG(STDMETHODCALLTYPE* AddRef)(IClassFactory*);
    ULONG(STDMETHODCALLTYPE* Release)(IClassFactory*);
    HRESULT(STDMETHODCALLTYPE* CreateInstance)(IClassFactory*, IUnknown*, REFIID, void**);
    HRESULT(STDMETHODCALLTYPE* LockServer)(IClassFactory*, BOOL);
};

struct Factory {
    FactoryVtbl* lpVtbl;
    LONG ref = 1;
};
FactoryVtbl g_factoryVtbl;

HRESULT STDMETHODCALLTYPE FactoryQI(IClassFactory* self, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (GuidEq(riid, IID_IUnknown) || GuidEq(riid, IID_IClassFactory)) { *ppv = self; self->AddRef(); return S_OK; }
    return E_NOINTERFACE;
}
ULONG STDMETHODCALLTYPE FactoryAddRef(IClassFactory* self) {
    return (ULONG)InterlockedIncrement(&((Factory*)self)->ref);
}
ULONG STDMETHODCALLTYPE FactoryRelease(IClassFactory* self) {
    LONG v = InterlockedDecrement(&((Factory*)self)->ref);
    if (v < 1) return 1;
    return (ULONG)v;
}
HRESULT STDMETHODCALLTYPE FactoryCreate(IClassFactory*, IUnknown* outer, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (outer) return CLASS_E_NOAGGREGATION;
    DpObject* o = CreateObject();
    if (!o) return E_OUTOFMEMORY;
    return QI(o, riid, ppv);
}
HRESULT STDMETHODCALLTYPE FactoryLock(IClassFactory*, BOOL) { return S_OK; }

} // namespace

// ---------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------
extern "C" HRESULT WINAPI DirectPlayCreate(LPGUID lpGUID, void** lplpDP, IUnknown* pUnk) {
    (void)pUnk;
    __try {
        if (!lplpDP) return E_POINTER;
        *lplpDP = nullptr;
        if (!g_vtblInit) return E_UNEXPECTED;
        DpObject* o = CreateObject();
        if (!o) return E_OUTOFMEMORY;
        // Remember the provider the caller asked for so GetPlayerAddress can
        // echo it in the DPAID_ServiceProvider chunk. The game passes
        // DPSPGUID_MODEM; shipping TCP/IP there would be a visible mismatch.
        if (lpGUID && o) o->providerGuid = *lpGUID;
        return QI(o, IID_IDirectPlay4A_, (void**)lplpDP);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        LogWarn("DirectPlayCreate fault 0x%08lx", GetExceptionCode());
        return DPERR_EXCEPTION;
    }
}

extern "C" HRESULT WINAPI DirectPlayEnumerateA(LPDPENUMDPCALLBACKA cb, LPVOID ctx) {
    __try {
        if (!cb) return DPERR_INVALIDPARAM;
        GUID sp = DPSPGUID_TCPIP_;
        cb(&sp, (LPSTR)"TCP/IP", 0, 0, ctx);
        return S_OK;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return DPERR_EXCEPTION; }
}

extern "C" HRESULT WINAPI DirectPlayEnumerateW(LPDPENUMDPCALLBACKW cb, LPVOID ctx) {
    __try {
        if (!cb) return DPERR_INVALIDPARAM;
        GUID sp = DPSPGUID_TCPIP_;
        cb(&sp, (LPWSTR)L"TCP/IP", 0, 0, ctx);
        return S_OK;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return DPERR_EXCEPTION; }
}

extern "C" HRESULT WINAPI DirectPlayEnumerate(LPDPENUMDPCALLBACKA cb, LPVOID ctx) {
    return DirectPlayEnumerateA(cb, ctx);
}

extern "C" HRESULT WINAPI DirectPlayLobbyCreateA(LPGUID, void** lplpDPL, IUnknown*, LPVOID, DWORD) {
    if (lplpDPL) *lplpDPL = nullptr;
    return DPERR_UNSUPPORTED;
}
extern "C" HRESULT WINAPI DirectPlayLobbyCreateW(LPGUID, void** lplpDPL, IUnknown*, LPVOID, DWORD) {
    if (lplpDPL) *lplpDPL = nullptr;
    return DPERR_UNSUPPORTED;
}

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
    (void)clsid;
    __try {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (!GuidEq(riid, IID_IUnknown) && !GuidEq(riid, IID_IClassFactory))
            return E_NOINTERFACE;
        static Factory* f = nullptr;
        if (!f) {
            f = new (std::nothrow) Factory();
            if (!f) return E_OUTOFMEMORY;
            f->lpVtbl = &g_factoryVtbl;
        }
        f->ref++;
        *ppv = f;
        return S_OK;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return E_UNEXPECTED; }
}

extern "C" HRESULT WINAPI DllCanUnloadNow() { return S_FALSE; }
extern "C" HRESULT WINAPI DllRegisterServer() { return S_OK; }
extern "C" HRESULT WINAPI DllUnregisterServer() { return S_OK; }

// ---------------------------------------------------------------------------
// DllMain
// ---------------------------------------------------------------------------
BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    switch (reason) {
    case DLL_PROCESS_ATTACH: {
        DisableThreadLibraryCalls(hModule);
        g_pid = GetCurrentProcessId();
        GetModuleFileNameW(hModule, g_moduleDirW, MAX_PATH);
        wchar_t* wslash = wcsrchr(g_moduleDirW, L'\\');
        if (wslash) *wslash = 0;
        WideCharToMultiByte(CP_ACP, 0, g_moduleDirW, -1, g_moduleDir, MAX_PATH, nullptr, nullptr);
        InitializeCriticalSection(&g_logCs);
        g_logCsInit = true;
        OpenLogFile();
        BuildVtable();
        g_factoryVtbl.QueryInterface = FactoryQI;
        g_factoryVtbl.AddRef = FactoryAddRef;
        g_factoryVtbl.Release = FactoryRelease;
        g_factoryVtbl.CreateInstance = FactoryCreate;
        g_factoryVtbl.LockServer = FactoryLock;
        Log("dplayx.dll attached: %s", g_moduleDir);
        break;
    }
    case DLL_PROCESS_DETACH:
        // BUG-10: DllMain runs under the loader lock, and Bridge::Stop waits
        // up to 2 s for the receive thread. If that thread ever touched a
        // loader-owned object (it does not today, but FreeLibrary on another
        // thread would deadlock) the process hangs. Only do the blocking
        // teardown when the DLL is being unloaded explicitly; on process
        // exit the OS reclaims the sockets anyway.
        if (g_obj) {
            g_obj->bridge.RequestStop();
            // reserved != nullptr means the process is exiting: the loader
            // lock is held and Bridge::Stop would wait on the receive thread.
            // Let the OS reclaim the sockets instead of risking a deadlock.
            if (reserved == nullptr) g_obj->bridge.Stop();
        }
        Log("dplayx.dll detached");
        CloseLogFile();
        break;
    }
    return TRUE;
}























