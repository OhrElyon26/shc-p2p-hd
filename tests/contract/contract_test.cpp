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

    // Same probe at slot 18 (0x48), where the game's observed call site lands
    // in the DirectX header layout (GetPlayerAddress).
    DWORD size18 = 0;
    hr = ((FnPlayerAddr)vt[18])(dp, 0, nullptr, &size18);
    CHECK(hr == DPERR_BUFFERTOOSMALL, "slot 18 NULL probe returns DPERR_BUFFERTOOSMALL (got %08lx)",
          (unsigned long)hr);
    CHECK(size18 == 40, "slot 18 NULL probe writes 40 (got %lu)", (unsigned long)size18);
    DPCAPS caps18{};
    DWORD flags18 = 40;
    hr = ((FnPlayerAddr)vt[18])(dp, 0, &caps18, &flags18);
    CHECK(hr == S_OK && caps18.dwSize == 40,
          "slot 18 second probe fills 40-byte DPCAPS (hr=%08lx, size=%lu)",
          (unsigned long)hr, (unsigned long)caps18.dwSize);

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

    printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}





