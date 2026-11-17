// SHC-P2P dplayx proxy ??? self-contained DirectPlay 4A type definitions.
// Only the subset the Stronghold Crusader family touches is declared, but the
// vtable layout is the full 53-slot IDirectPlay4A interface.
#pragma once

#include <windows.h>

// ---------------------------------------------------------------------------
// GUIDs
// ---------------------------------------------------------------------------
// {AB1C531-4745-11D1-A7A1-0000F803ABFC}  IID_IDirectPlay4A
static const GUID IID_IDirectPlay4A_ =
    {0x0AB1C531, 0x4745, 0x11D1, {0xA7, 0xA1, 0x00, 0x00, 0xF8, 0x03, 0xAB, 0xFC}};
// {AB1C530-4745-11D1-A7A1-0000F803ABFC}  IID_IDirectPlay4
static const GUID IID_IDirectPlay4_ =
    {0x0AB1C530, 0x4745, 0x11D1, {0xA7, 0xA1, 0x00, 0x00, 0xF8, 0x03, 0xAB, 0xFC}};
// {133EFE41-32DC-11D0-9CFB-00A0C90A43CB} IID_IDirectPlay3A
static const GUID IID_IDirectPlay3A_ =
    {0x133EFE41, 0x32DC, 0x11D0, {0x9C, 0xFB, 0x00, 0xA0, 0xC9, 0x0A, 0x43, 0xCB}};
// {133EFE40-32DC-11D0-9CFB-00A0C90A43CB} IID_IDirectPlay3
static const GUID IID_IDirectPlay3_ =
    {0x133EFE40, 0x32DC, 0x11D0, {0x9C, 0xFB, 0x00, 0xA0, 0xC9, 0x0A, 0x43, 0xCB}};
// {9D460580-A822-11CF-960C-0080C7534E82} IID_IDirectPlay2A
static const GUID IID_IDirectPlay2A_ =
    {0x9D460580, 0xA822, 0x11CF, {0x96, 0x0C, 0x00, 0x80, 0xC7, 0x53, 0x4E, 0x82}};
// {2B74F7C0-9154-11CF-A9CD-00AA006886E3} IID_IDirectPlay2
static const GUID IID_IDirectPlay2_ =
    {0x2B74F7C0, 0x9154, 0x11CF, {0xA9, 0xCD, 0x00, 0xAA, 0x00, 0x68, 0x86, 0xE3}};
// {D1EB6D20-8923-11D0-9D97-00A0C90A43CB} CLSID_DirectPlay
static const GUID CLSID_DirectPlay_ =
    {0xD1EB6D20, 0x8923, 0x11D0, {0x9D, 0x97, 0x00, 0xA0, 0xC9, 0x0A, 0x43, 0xCB}};
// {36E95EE0-8577-11CF-960C-0080C7534E82} DPSPGUID_TCPIP
static const GUID DPSPGUID_TCPIP_ =
    {0x36E95EE0, 0x8577, 0x11CF, {0x96, 0x0C, 0x00, 0x80, 0xC7, 0x53, 0x4E, 0x82}};
// {44EAA760-CB68-11CF-9C4E-00A0C905425E} DPSPGUID_MODEM
static const GUID DPSPGUID_MODEM_ =
    {0x44EAA760, 0xCB68, 0x11CF, {0x9C, 0x4E, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E}};

// ---------------------------------------------------------------------------
// DPAID_* chunk identifiers (dplobby.h)
//
// GetPlayerAddress (slot 18) must return a flat DPADDRESS chunk list, NOT a
// DPCAPS. Each chunk is {GUID id; DWORD dwDataSize; BYTE data[dwDataSize]}.
// The game walks that list, matches guidDataType against DPAID_Modem, and
// copies the payload as a NUL-terminated ANSI string. Returning a DPCAPS here
// instead makes it read DPCAPS.dwSize (40) as the first chunk's GUID and then
// walk off into garbage lengths - observed as c0000005 in DPLAYX.dll.
// ---------------------------------------------------------------------------
// {1318F560-912C-11D0-9DAA-00A0C90A43CB} DPAID_TotalSize
static const GUID DPAID_TotalSize_ =
    {0x1318F560, 0x912C, 0x11D0, {0x9D, 0xAA, 0x00, 0xA0, 0xC9, 0x0A, 0x43, 0xCB}};
// {07D916C0-E0AF-11CF-9C4E-00A0C905425E} DPAID_ServiceProvider
static const GUID DPAID_ServiceProvider_ =
    {0x07D916C0, 0xE0AF, 0x11CF, {0x9C, 0x4E, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E}};
// {F6DCC200-A2FE-11D0-9C4F-00A0C905425E} DPAID_Modem
static const GUID DPAID_Modem_ =
    {0xF6DCC200, 0xA2FE, 0x11D0, {0x9C, 0x4F, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E}};
// {C4A54DA0-E0AF-11CF-9C4E-00A0C905425E} DPAID_INet
static const GUID DPAID_INet_ =
    {0xC4A54DA0, 0xE0AF, 0x11CF, {0x9C, 0x4E, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E}};

// ---------------------------------------------------------------------------
// Error codes (dplay.h)
// ---------------------------------------------------------------------------
#define _FACDP 0x877
#define MAKE_DPHRESULT(code) MAKE_HRESULT(1, _FACDP, code)
#define DP_OK S_OK
#define DPERR_ALREADYINITIALIZED MAKE_DPHRESULT(5)
#define DPERR_BUFFERTOOSMALL MAKE_DPHRESULT(30)
#define DPERR_CAPSNOTAVAILABLEYET MAKE_DPHRESULT(80)
#define DPERR_EXCEPTION MAKE_DPHRESULT(90)
#define DPERR_GENERIC E_FAIL
#define DPERR_INVALIDFLAGS MAKE_DPHRESULT(120)
#define DPERR_INVALIDOBJECT MAKE_DPHRESULT(130)
#define DPERR_INVALIDPARAM E_INVALIDARG
#define DPERR_INVALIDPLAYER MAKE_DPHRESULT(150)
#define DPERR_INVALIDGROUP MAKE_DPHRESULT(155)
#define DPERR_NOCAPS MAKE_DPHRESULT(160)
#define DPERR_NOCONNECTION MAKE_DPHRESULT(170)
#define DPERR_NOMEMORY E_OUTOFMEMORY
#define DPERR_NOMESSAGES MAKE_DPHRESULT(190)
#define DPERR_NONAMESERVERFOUND MAKE_DPHRESULT(200)
#define DPERR_NOPLAYERS MAKE_DPHRESULT(210)
#define DPERR_NOSESSIONS MAKE_DPHRESULT(220)
#define DPERR_PENDING E_PENDING
#define DPERR_SENDTOOBIG MAKE_DPHRESULT(230)
#define DPERR_TIMEOUT MAKE_DPHRESULT(240)
#define DPERR_UNAVAILABLE MAKE_DPHRESULT(250)
#define DPERR_UNSUPPORTED E_NOTIMPL
#define DPERR_BUSY MAKE_DPHRESULT(270)
#define DPERR_USERCANCEL MAKE_DPHRESULT(280)
#define DPERR_SESSIONLOST MAKE_DPHRESULT(310)
#define DPERR_UNINITIALIZED MAKE_DPHRESULT(320)
#define DPERR_CONNECTIONLOST MAKE_DPHRESULT(360)

// ---------------------------------------------------------------------------
// DirectPlay flags and types
// ---------------------------------------------------------------------------
typedef DWORD DPID, *LPDPID;
#define DPID_SYSMSG 0
#define DPID_ALLPLAYERS 0
#define DPID_SERVERPLAYER 1
#define DPID_UNKNOWN 0xFFFFFFFF

typedef struct tagDPCAPS {
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwMaxBufferSize;
    DWORD dwMaxQueueSize;
    DWORD dwMaxPlayers;
    DWORD dwHundredBaud;
    DWORD dwLatency;
    DWORD dwMaxLocalPlayers;
    DWORD dwHeaderLength;
    DWORD dwTimeout;
} DPCAPS, *LPDPCAPS;

typedef struct tagDPNAME {
    DWORD dwSize;
    DWORD dwFlags;
    union { LPWSTR lpszShortName; LPSTR lpszShortNameA; };
    union { LPWSTR lpszLongName; LPSTR lpszLongNameA; };
} DPNAME, *LPDPNAME;
typedef const DPNAME* LPCDPNAME;

typedef struct tagDPSESSIONDESC2 {
    DWORD dwSize;
    DWORD dwFlags;
    GUID guidInstance;
    GUID guidApplication;
    DWORD dwMaxPlayers;
    DWORD dwCurrentPlayers;
    union { LPWSTR lpszSessionName; LPSTR lpszSessionNameA; };
    union { LPWSTR lpszPassword; LPSTR lpszPasswordA; };
    DWORD dwReserved1;
    DWORD dwReserved2;
    DWORD dwUser1;
    DWORD dwUser2;
    DWORD dwUser3;
    DWORD dwUser4;
} DPSESSIONDESC2, *LPDPSESSIONDESC2;
typedef const DPSESSIONDESC2* LPCDPSESSIONDESC2;

#define DPSESSION_NEWPLAYERSDISABLED 0x00000001
#define DPSESSION_MIGRATEHOST 0x00000004
#define DPSESSION_JOINDISABLED 0x00000020

#define DPOPEN_JOIN 0x00000001
#define DPOPEN_CREATE 0x00000002

#define DPCAPS_ISHOST 0x00000002
#define DPCAPS_GUARANTEEDSUPPORTED 0x00000040
#define DPCAPS_SIGNINGSUPPORTED 0x00000080
#define DPCAPS_ENCRYPTIONSUPPORTED 0x00000100
#define DPPLAYERCAPS_LOCAL 0x00000800

#define DPGETCAPS_GUARANTEED 0x00000001

#define DPENUMSESSIONS_AVAILABLE 0x00000001
#define DPENUMSESSIONS_ALL 0x00000002
#define DPENUMSESSIONS_ASYNC 0x00000010
#define DPENUMSESSIONS_RETURNSTATUS 0x00000080

#define DPENUMPLAYERS_ALL 0x00000000
#define DPENUMPLAYERS_LOCAL 0x00000008
#define DPENUMPLAYERS_REMOTE 0x00000010
#define DPENUMPLAYERS_GROUP 0x00000020
#define DPENUMPLAYERS_SESSION 0x00000080
#define DPENUMPLAYERS_SERVERPLAYER 0x00000100
#define DPPLAYER_LOCAL 0x00000008
#define DPPLAYER_SERVERPLAYER 0x00000100

#define DPPLAYERTYPE_GROUP 0x00000000
#define DPPLAYERTYPE_PLAYER 0x00000001

#define DPSEND_NONGUARANTEED 0x00000000
#define DPSEND_GUARANTEED 0x00000001
#define DPSEND_HIGHPRIORITY 0x00000002
#define DPSEND_ASYNC 0x00000200

#define DPRECEIVE_ALL 0x00000001
#define DPRECEIVE_TOPLAYER 0x00000002
#define DPRECEIVE_FROMPLAYER 0x00000004
#define DPRECEIVE_PEEK 0x00000008

#define DPSYS_CREATEPLAYERORGROUP 0x0003
#define DPSYS_DESTROYPLAYERORGROUP 0x0005
#define DPSYS_ADDPLAYERTOGROUP 0x0007
#define DPSYS_SESSIONLOST 0x0031
#define DPSYS_HOST 0x0101

// ---------------------------------------------------------------------------
// System message structures
// ---------------------------------------------------------------------------
typedef struct tagDPMSG_CREATEPLAYERORGROUP {
    DWORD dwType;
    DWORD dwPlayerType;
    DPID dpId;
    DWORD dwCurrentPlayers;
    LPVOID lpData;
    DWORD dwDataSize;
    DPNAME dpnName;
    DPID dpIdParent;
    DWORD dwFlags;
} DPMSG_CREATEPLAYERORGROUP, *LPDPMSG_CREATEPLAYERORGROUP;

typedef struct tagDPMSG_DESTROYPLAYERORGROUP {
    DWORD dwType;
    DWORD dwPlayerType;
    DPID dpId;
    LPVOID lpLocalData;
    DWORD dwLocalDataSize;
    LPVOID lpRemoteData;
    DWORD dwRemoteDataSize;
    DPNAME dpnName;
    DPID dpIdParent;
    DWORD dwFlags;
} DPMSG_DESTROYPLAYERORGROUP, *LPDPMSG_DESTROYPLAYERORGROUP;

typedef struct tagDPERRORMESSAGE {
    DWORD dwType;
    HRESULT hr;
} DPMSG_ERROR, *LPDPMSG_ERROR;

// ---------------------------------------------------------------------------
// Callback types
// ---------------------------------------------------------------------------
typedef BOOL(CALLBACK* LPDPENUMDPCALLBACKA)(LPGUID, LPSTR, DWORD, DWORD, LPVOID);
typedef BOOL(CALLBACK* LPDPENUMDPCALLBACKW)(LPGUID, LPWSTR, DWORD, DWORD, LPVOID);
typedef BOOL(CALLBACK* LPDPENUMPLAYERSCALLBACK2)(DPID, DWORD, LPCDPNAME, DWORD, LPVOID);
typedef BOOL(CALLBACK* LPDPENUMSESSIONSCALLBACK2)(LPCDPSESSIONDESC2, LPDWORD, DWORD, LPVOID);
typedef BOOL(CALLBACK* LPDPENUMCONNECTIONSCALLBACK)(LPCGUID, LPVOID, DWORD, LPCDPNAME, DWORD, LPVOID);


