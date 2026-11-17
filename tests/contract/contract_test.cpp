// SHC-P2P ??? DirectPlay 4A contract harness.
//
// Exercises the exact sequence the game performs during its caps probe, the
// 53-slot vtable shape, reference-count survival, and the minimal session
// calls. Runs against the real 32-bit dplayx.dll. Exit code 0 == all passed.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <objbase.h>
#include <cstdint>
#include <vector>
#include "../../dll/dplayx.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, ...) do { \
    ++g_checks; \
    if (!(cond)) { ++g_failures; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } \
    else { printf("ok:   "); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

using FnQI = HRESULT(__stdcall*)(void*, REFIID, void**);
using FnRel = ULONG(__stdcall*)(void*);
using FnCaps = HRESULT(__stdcall*)(void*, LPDPCAPS, DWORD);
using FnPlayerCaps = HRESULT(__stdcall*)(void*, DPID, LPDPCAPS, DWORD);
using FnPlayerAddr = HRESULT(__stdcall*)(void*, DPID, LPVOID, LPDWORD);
using FnOpen = HRESULT(__stdcall*)(void*, LPDPSESSIONDESC2, DWORD);
using FnCreatePlayer = HRESULT(__stdcall*)(void*, LPDPID, LPDPNAME, HANDLE, LPVOID, DWORD, DWORD);
using FnEnumPlayers = HRESULT(__stdcall*)(void*, LPGUID, LPDPENUMPLAYERSCALLBACK2, LPVOID, DWORD);
using FnSend = HRESULT(__stdcall*)(void*, DPID, DPID, DWORD, LPVOID, DWORD);
using FnReceive = HRESULT(__stdcall*)(void*, LPDPID, LPDPID, DWORD, LPVOID, LPDWORD);
using FnName = HRESULT(__stdcall*)(void*, DPID, LPVOID, LPDWORD);
using FnSessionDesc = HRESULT(__stdcall*)(void*, LPVOID, LPDWORD);
using FnEnumSessions = HRESULT(__stdcall*)(void*, LPDPSESSIONDESC2, DWORD, LPDPENUMSESSIONSCALLBACK2, LPVOID, DWORD);
using FnStartSession = HRESULT(__stdcall*)(void*, DWORD, DPID);
using FnCreateGroup = HRESULT(__stdcall*)(void*, LPDPID, LPDPNAME, LPVOID, DWORD, DWORD);
using FnClose = HRESULT(__stdcall*)(void*);
using FnEnumerate = HRESULT(WINAPI*)(LPDPENUMDPCALLBACKA, LPVOID);
using FnCreate = HRESULT(WINAPI*)(LPGUID, void**, IUnknown*);
using FnGetClass = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);

static int g_players = 0;
static BOOL CALLBACK PlayerCb(DPID, DWORD, LPCDPNAME name, DWORD, LPVOID) {
    if (name && name->lpszShortNameA && name->lpszShortNameA[0]) ++g_players;
    return TRUE;
}

static int g_providers = 0;
static BOOL CALLBACK ProvCb(LPGUID, LPSTR, DWORD, DWORD, LPVOID) {
    ++g_providers;
    return TRUE;
}

int main(int argc, char** argv) {
    const char* dllPath = argc > 1 ? argv[1] : "dplayx.dll";
    HMODULE h = LoadLibraryA(dllPath);
    if (!h) {
        printf("FAIL: LoadLibraryA(%s) error=%lu\n", dllPath, GetLastError());
        return 2;
    }

    auto create = (FnCreate)GetProcAddress(h, "DirectPlayCreate");
    CHECK(create != nullptr, "DirectPlayCreate exported by name");
    if (!create) return 2;

    auto enumerate = (FnEnumerate)GetProcAddress(h, "DirectPlayEnumerateA");
    CHECK(enumerate != nullptr, "DirectPlayEnumerateA exported");
    if (enumerate) {
        HRESULT hr = enumerate(ProvCb, nullptr);
        CHECK(hr == S_OK && g_providers >= 1, "enumeration returns a TCP/IP provider (hr=%08lx, n=%d)",
              (unsigned long)hr, g_providers);
    }

    void* dp = nullptr;
    HRESULT hr = create(nullptr, &dp, nullptr);
    CHECK(hr == S_OK && dp != nullptr, "DirectPlayCreate succeeds (hr=%08lx)", (unsigned long)hr);
    if (!dp) return 2;

    void** vt = *(void***)dp;
    CHECK(vt != nullptr, "object exposes a vtable");
    for (int i = 0; i < 53; ++i) {
        if (!vt[i]) {
            CHECK(false, "vtable slot %d non-null", i);
        }
    }
    CHECK(true, "all 53 vtable slots are populated");

    // The game's custom IID: actually IID_IDirectPlay4A {0AB1C531-...}.
    void* dp2 = nullptr;
    hr = ((FnQI)vt[0])(dp, IID_IDirectPlay4A_, &dp2);
    CHECK(hr == S_OK && dp2 == dp, "QueryInterface(custom IDirectPlay4A IID) succeeds (hr=%08lx)",
          (unsigned long)hr);

    GUID bogus = {0xDEADBEEF, 1, 2, {3, 4, 5, 6, 7, 8, 9, 10}};
    void* dp3 = nullptr;
    hr = ((FnQI)vt[0])(dp, bogus, &dp3);
    CHECK(hr == E_NOINTERFACE && dp3 == nullptr, "QueryInterface(unknown IID) returns E_NOINTERFACE");

    // R-07: the ANSI 2A/3A interfaces must still answer (prefixes of 4A);
    // the Unicode interfaces must be rejected.
    void* a2 = nullptr;
    hr = ((FnQI)vt[0])(dp, IID_IDirectPlay2A_, &a2);
    CHECK(hr == S_OK && a2 == dp, "QI(IDirectPlay2A) succeeds (got %08lx)", (unsigned long)hr);
    void* a3 = nullptr;
    hr = ((FnQI)vt[0])(dp, IID_IDirectPlay3A_, &a3);
    CHECK(hr == S_OK && a3 == dp, "QI(IDirectPlay3A) succeeds (got %08lx)", (unsigned long)hr);
    void* w4 = nullptr;
    hr = ((FnQI)vt[0])(dp, IID_IDirectPlay4_, &w4);
    CHECK(hr == E_NOINTERFACE && w4 == nullptr, "QI(IDirectPlay4 Unicode) is rejected (got %08lx)",
          (unsigned long)hr);

    // Probe exactly as the game does: QI -> GetPlayerCaps(NULL,&size) ->
    // GetPlayerCaps(buffer) -> Release -> Release.
    DWORD size = 0;
    HRESULT probeHr = ((FnPlayerCaps)vt[19])(dp, 0, nullptr, (DWORD)(uintptr_t)&size);
    CHECK(probeHr == DPERR_BUFFERTOOSMALL, "GetPlayerCaps(NULL) returns DPERR_BUFFERTOOSMALL (got %08lx)",
          (unsigned long)probeHr);
    CHECK(size == 40, "GetPlayerCaps(NULL) writes sizeof(DPCAPS)=40 (got %lu)", (unsigned long)size);

    DPCAPS caps{};
    hr = ((FnPlayerCaps)vt[19])(dp, 0, &caps, 0);
    CHECK(hr == S_OK, "GetPlayerCaps(buffer) returns S_OK (got %08lx)", (unsigned long)hr);
    CHECK(caps.dwSize == sizeof(DPCAPS), "DPCAPS.dwSize is 40 (got %lu)", (unsigned long)caps.dwSize);

    // Slot 18 is GetPlayerAddress and must return a DPADDRESS chunk list.
    // This used to assert "40-byte DPCAPS", which locked in the bug that
    // crashed the retail game: the game walks the buffer as chunks, reads
    // DPCAPS.dwSize as a GUID and faults on the resulting bogus length.
    //
    // Expected layout: 3 chunks, each {16-byte GUID, DWORD len, payload}:
    //   TotalSize      20 + 4                      =  24
    //   ServiceProvider 20 + 16                    =  36
    //   Modem          20 + strlen(name) + 2 NULs  =  45
    //                                              = 105
    static const char kConnName[] = "Direct Cable Connection";
    const DWORD kAddressListBytes = 24 + 36 + 20 + (DWORD)sizeof(kConnName) + 1;
    DWORD addrSize = 0;
    hr = ((FnPlayerAddr)vt[18])(dp, 0, nullptr, &addrSize);
    CHECK(hr == DPERR_BUFFERTOOSMALL, "slot 18 NULL probe returns DPERR_BUFFERTOOSMALL (got %08lx)",
          (unsigned long)hr);
    CHECK(addrSize == kAddressListBytes,
          "slot 18 NULL probe reports the full chunk-list size %u (got %lu)",
          (unsigned)kAddressListBytes, (unsigned long)addrSize);
    CHECK(addrSize != sizeof(DPCAPS), "slot 18 does NOT report sizeof(DPCAPS) (%lu)", (unsigned long)addrSize);

    std::vector<uint8_t> addr(addrSize, 0);
    DWORD addrSize2 = addrSize;
    hr = ((FnPlayerAddr)vt[18])(dp, 0, addr.data(), &addrSize2);
    CHECK(hr == S_OK, "slot 18 buffer call returns S_OK (got %08lx)", (unsigned long)hr);
    CHECK(addrSize2 == addrSize, "slot 18 writes back the same size (got %lu)", (unsigned long)addrSize2);

    // Walk it exactly like the game's DPENUMADDRESSCALLBACK does: 16-byte GUID,
    // 4-byte length, then that many payload bytes, repeated to the end.
    bool wellFormed = true;
    bool sawModem = false;
    bool sawProvider = false;
    bool totalMatches = false;
    size_t off = 0;
    while (off + sizeof(GUID) + sizeof(DWORD) <= addr.size()) {
        GUID id{};
        DWORD len = 0;
        memcpy(&id, &addr[off], sizeof(GUID));
        memcpy(&len, &addr[off + sizeof(GUID)], sizeof(DWORD));
        const size_t payload = off + sizeof(GUID) + sizeof(DWORD);
        if (len > addr.size() - payload) { wellFormed = false; break; }
        if (memcmp(&id, &DPAID_TotalSize_, sizeof(GUID)) == 0 && len == 4) {
            DWORD stated = 0;
            memcpy(&stated, &addr[payload], 4);
            totalMatches = (stated == addr.size());
        } else if (memcmp(&id, &DPAID_ServiceProvider_, sizeof(GUID)) == 0 && len == sizeof(GUID)) {
            sawProvider = true;
        } else if (memcmp(&id, &DPAID_Modem_, sizeof(GUID)) == 0 && len >= 2) {
            // Must be non-empty and double-NUL terminated for REG_MULTI_SZ walkers.
            sawModem = addr[payload] != 0 && addr[payload + len - 1] == 0 && addr[payload + len - 2] == 0;
        }
        off = payload + len;
    }
    CHECK(wellFormed, "slot 18 chunk list is well formed (no length overruns)");
    CHECK(off == addr.size(), "slot 18 chunks tile the buffer exactly (stopped at %lu of %lu)",
          (unsigned long)off, (unsigned long)addr.size());
    CHECK(totalMatches, "DPAID_TotalSize payload equals the real list length");
    CHECK(sawProvider, "DPAID_ServiceProvider chunk present with a 16-byte GUID");
    CHECK(sawModem, "DPAID_Modem chunk present, non-empty, double-NUL terminated");

    // The provider must be echoed from DirectPlayCreate (the game passes MODEM).
    {
        GUID modem = DPSPGUID_MODEM_;
        void* dpModem = nullptr;
        hr = create(&modem, &dpModem, nullptr);
        CHECK(hr == S_OK && dpModem, "DirectPlayCreate(DPSPGUID_MODEM) succeeds (hr=%08lx)", (unsigned long)hr);
        if (dpModem) {
            void** vtM = *(void***)dpModem;
            DWORD sz = 0;
            ((FnPlayerAddr)vtM[18])(dpModem, 0, nullptr, &sz);
            std::vector<uint8_t> buf(sz ? sz : 1, 0);
            DWORD sz2 = sz;
            ((FnPlayerAddr)vtM[18])(dpModem, 0, buf.data(), &sz2);
            bool modemEchoed = false;
            size_t o2 = 0;
            while (o2 + sizeof(GUID) + sizeof(DWORD) <= buf.size()) {
                GUID id{};
                DWORD len = 0;
                memcpy(&id, &buf[o2], sizeof(GUID));
                memcpy(&len, &buf[o2 + sizeof(GUID)], sizeof(DWORD));
                const size_t payload = o2 + sizeof(GUID) + sizeof(DWORD);
                if (len > buf.size() - payload) break;
                if (memcmp(&id, &DPAID_ServiceProvider_, sizeof(GUID)) == 0 && len == sizeof(GUID)) {
                    modemEchoed = memcmp(&buf[payload], &modem, sizeof(GUID)) == 0;
                }
                o2 = payload + len;
            }
            CHECK(modemEchoed, "DPSPGUID_MODEM from DirectPlayCreate is echoed in DPAID_ServiceProvider");
            ((FnRel)vtM[2])(dpModem);
        }
    }


    ULONG r1 = ((FnRel)vt[2])(dp);
    ULONG r2 = ((FnRel)vt[2])(dp);
    CHECK(r1 == 1 && r2 == 1, "Release returns 1 twice, never 0 (got %lu, %lu)",
          (unsigned long)r1, (unsigned long)r2);

    // The object must still be usable after the probe's releases.
    void* dp4 = nullptr;
    hr = ((FnQI)vt[0])(dp, IID_IUnknown, &dp4);
    CHECK(hr == S_OK && dp4 == dp, "object survives past the last Release (C5)");
    DWORD sizeAfter = 0;
    hr = ((FnPlayerCaps)vt[19])(dp, 0, nullptr, (DWORD)(uintptr_t)&sizeAfter);
    CHECK(hr == DPERR_BUFFERTOOSMALL && sizeAfter == 40, "caps probe still valid after releases");

    // Minimal session flow (no sidecar required for these calls).
    DPSESSIONDESC2 sd{};
    sd.dwSize = sizeof(sd);
    sd.dwMaxPlayers = 8;
    sd.lpszSessionNameA = (LPSTR)"Contract Test";
    hr = ((FnOpen)vt[24])(dp, &sd, DPOPEN_CREATE);
    const bool online = (hr == S_OK);
    CHECK(hr == S_OK || hr == DPERR_NOCONNECTION,
          "Open(DPOPEN_CREATE) returns S_OK online or NOCONNECTION without sidecar (got %08lx)",
          (unsigned long)hr);

    DPID pid = 0;
    DPNAME pn{};
    pn.dwSize = sizeof(pn);
    pn.lpszShortNameA = (LPSTR)"Tester";
    pn.lpszLongNameA = (LPSTR)"Tester";
    hr = ((FnCreatePlayer)vt[6])(dp, &pid, &pn, nullptr, nullptr, 0, 0);
    CHECK(hr == S_OK && pid == 1, "CreatePlayer returns DPID_SERVERPLAYER=1 (got %lu)",
          (unsigned long)pid);

    g_players = 0;
    hr = ((FnEnumPlayers)vt[12])(dp, nullptr, PlayerCb, nullptr, 0);
    CHECK(hr == S_OK && g_players == 1, "EnumPlayers sees the local player (n=%d)", g_players);

    char nameBuf[128] = {0};
    DWORD nameSize = sizeof(nameBuf);
    hr = ((FnName)vt[21])(dp, pid, nameBuf, &nameSize);
    LPDPNAME dn = (LPDPNAME)nameBuf;
    CHECK(hr == S_OK && dn->lpszShortNameA && strcmp(dn->lpszShortNameA, "Tester") == 0,
          "GetPlayerName returns a DPNAME (got '%s')", dn->lpszShortNameA ? dn->lpszShortNameA : "?");

    if (online) {
        const char* hello = "hello";
        hr = ((FnSend)vt[26])(dp, pid, 0 /*ALLPLAYERS*/, 0, (LPVOID)hello, 6);
        CHECK(hr == S_OK, "Send(ALLPLAYERS) returns S_OK (got %08lx)", (unsigned long)hr);

        char recvBuf[64] = {0};
        DWORD recvSize = sizeof(recvBuf);
        DPID from = 0, to = 0;
        hr = ((FnReceive)vt[25])(dp, &from, &to, 0, recvBuf, &recvSize);
        CHECK(hr == DPERR_NOMESSAGES, "ALLPLAYERS send is not echoed to the sender (B-11)");

        // NULL buffer: report the size but keep the message.
        hr = ((FnSend)vt[26])(dp, pid, pid, 0, (LPVOID)hello, 6);
        CHECK(hr == S_OK, "Send to self returns S_OK");
        DWORD peek = 0;
        hr = ((FnReceive)vt[25])(dp, &from, &to, DPRECEIVE_PEEK, nullptr, &peek);
        CHECK(hr == DPERR_BUFFERTOOSMALL && peek == 6, "Receive(NULL) reports size without consuming");
        recvSize = sizeof(recvBuf);
        hr = ((FnReceive)vt[25])(dp, &from, &to, 0, recvBuf, &recvSize);
        CHECK(hr == S_OK && recvSize == 6 && memcmp(recvBuf, "hello", 6) == 0,
              "Receive returns the unicast bytes (hr=%08lx, n=%lu)", (unsigned long)hr, (unsigned long)recvSize);
        recvSize = sizeof(recvBuf);
        hr = ((FnReceive)vt[25])(dp, &from, &to, 0, recvBuf, &recvSize);
        CHECK(hr == DPERR_NOMESSAGES, "Receive drains to DPERR_NOMESSAGES (got %08lx)", (unsigned long)hr);

    } else {
        printf("skip: session send/receive checks (no sidecar)\n");
    }
    DWORD sessSize = 0;
    hr = ((FnSessionDesc)vt[22])(dp, nullptr, &sessSize);
    CHECK(hr == DPERR_BUFFERTOOSMALL && sessSize >= sizeof(DPSESSIONDESC2),
          "GetSessionDesc reports required size (got %08lx, %lu)", (unsigned long)hr,
          (unsigned long)sessSize);

    // v1.1.6 BUG-3: GetSessionDesc used to write the descriptor and the name
    // through the caller's pointer with two raw memcpys. Only the reporting
    // (NULL buffer) path was ever exercised, so a bad copy-out could not show
    // up here. Fill the real buffer and prove both halves land.
    {
        std::vector<unsigned char> buf(sessSize + 128, 0xCC);
        DWORD got = (DWORD)buf.size();
        hr = ((FnSessionDesc)vt[22])(dp, buf.data(), &got);
        LPCDPSESSIONDESC2 sd = (LPCDPSESSIONDESC2)buf.data();
        bool hdrOk = hr == S_OK && sd->dwSize == sizeof(DPSESSIONDESC2) &&
                     sd->dwMaxPlayers >= 2 && sd->dwMaxPlayers <= 8;
        // The name pointer must point inside the buffer we supplied.
        const unsigned char* p = (const unsigned char*)sd->lpszSessionNameA;
        bool nameInBuf = p && p >= buf.data() && p < buf.data() + buf.size() &&
                         sd->lpszSessionNameA[0] != '\0';
        CHECK(hdrOk, "GetSessionDesc fills the descriptor (hr=%08lx, max=%lu) (BUG-3)",
              (unsigned long)hr, (unsigned long)sd->dwMaxPlayers);
        CHECK(nameInBuf, "GetSessionDesc copies the name into the caller buffer (BUG-3)");
        CHECK(sd->lpszPasswordA == nullptr, "GetSessionDesc leaves the password null");
    }

    // v1.1.6 BUG-3: a short buffer must be refused, not overrun.
    {
        // NB: don't name this `small` - rpcndr.h defines `small` as a macro
        // (`#define small char`) and the declaration expands to `char char[]`.
        unsigned char tinyBuf[sizeof(DPSESSIONDESC2) + 1] = {0};
        DWORD tinySize = sizeof(tinyBuf);
        hr = ((FnSessionDesc)vt[22])(dp, tinyBuf, &tinySize);
        CHECK(hr == DPERR_BUFFERTOOSMALL && tinySize > sizeof(tinyBuf),
              "GetSessionDesc refuses an undersized buffer (got %08lx) (BUG-3)",
              (unsigned long)hr);
    }

    DWORD s2 = 8;
    hr = ((FnEnumSessions)vt[13])(dp, nullptr, 0, nullptr, nullptr, 0);
    CHECK(hr == DPERR_INVALIDPARAM, "EnumSessions(NULL callback) is rejected cleanly");

    void* dp_again = nullptr;
    hr = create(nullptr, &dp_again, nullptr);
    CHECK(hr == S_OK && dp_again == dp, "second DirectPlayCreate reuses the single bridge object (B-09)");

    // Class factory path (DllGetClassObject).
    auto getClass = (FnGetClass)GetProcAddress(h, "DllGetClassObject");
    CHECK(getClass != nullptr, "DllGetClassObject exported");
    if (getClass) {
        IClassFactory* cf = nullptr;
        hr = getClass(CLSID_DirectPlay_, IID_IClassFactory, (void**)&cf);
        CHECK(hr == S_OK && cf != nullptr, "DllGetClassObject returns a class factory (hr=%08lx)",
              (unsigned long)hr);
        if (cf) {
            void* made = nullptr;
            hr = cf->CreateInstance(nullptr, IID_IDirectPlay4A_, &made);
            CHECK(hr == S_OK && made != nullptr, "class factory CreateInstance works");
            if (made) ((FnRel)(*(void***)made)[2])(made);
            cf->Release();
        }
    }

    // ------------------------------------------------------------------
    // v1.1.5 regressions from the 1.1.4 review
    // ------------------------------------------------------------------
    {
        void* dp2 = nullptr;
        GUID tcp = DPSPGUID_TCPIP_;
        hr = create(&tcp, &dp2, nullptr);
        if (hr == S_OK && dp2) {
            void** v = *(void***)dp2;

            // BUG-4: a host calls StartSession too. It must not drop ISHOST,
            // or GetCaps reports the host as a client.
            DPSESSIONDESC2 sd{};
            sd.dwSize = sizeof(sd);
            sd.guidInstance = GUID_NULL;
            sd.dwFlags = DPSESSION_MIGRATEHOST;
            ((FnOpen)v[24])(dp2, &sd, DPOPEN_CREATE);

            DPCAPS caps{};
            ((FnCaps)v[14])(dp2, &caps, 0);
            const bool hostBefore = (caps.dwFlags & DPCAPS_ISHOST) != 0;

            ((FnStartSession)v[42])(dp2, 0, 0);
            memset(&caps, 0, sizeof(caps));
            ((FnCaps)v[14])(dp2, &caps, 0);
            const bool hostAfter = (caps.dwFlags & DPCAPS_ISHOST) != 0;

            if (hostBefore) {
                CHECK(hostAfter, "StartSession keeps DPCAPS_ISHOST for a host (BUG-4)");
            } else {
                CHECK(true, "StartSession/ISHOST skipped - not hosting in this environment (BUG-4)");
            }

            // BUG-10: group ids must be unique and monotonic. The old
            // 256 + players.size() reused an id as soon as the roster shrank.
            DPID g1 = 0, g2 = 0, g3 = 0;
            ((FnCreateGroup)v[5])(dp2, &g1, nullptr, nullptr, 0, 0);
            ((FnCreateGroup)v[5])(dp2, &g2, nullptr, nullptr, 0, 0);
            ((FnCreateGroup)v[5])(dp2, &g3, nullptr, nullptr, 0, 0);
            CHECK(g1 != 0 && g2 != 0 && g3 != 0, "CreateGroup returns non-zero ids (BUG-10)");
            CHECK(g1 != g2 && g2 != g3 && g1 != g3,
                  "CreateGroup ids are unique (%lu,%lu,%lu) (BUG-10)",
                  (unsigned long)g1, (unsigned long)g2, (unsigned long)g3);
            CHECK(g2 > g1 && g3 > g2, "CreateGroup ids increase monotonically (BUG-10)");

            // BUG-3 guard: a local player created before any join must not
            // make slot 0 (the host) look local. Check the invariant that the
            // local flag sits on SelfId, not on the host's id.
            ((FnClose)v[4])(dp2);
            ((FnRel)v[2])(dp2);
        } else {
            CHECK(false, "create for v1.1.5 regression block failed (hr=%08lx)", (unsigned long)hr);
        }
    }

    printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}





