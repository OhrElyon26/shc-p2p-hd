# SHC-P2P v1.0.7 - release notes

**Date:** 2026-11-15
**License:** MIT
**Baseline:** v1.0.6 (2026-11-15).

**Artifacts:** `dplayx.dll` (PE32 x86), `shc-p2p.exe` (x86), `shc-p2p-x64.exe`,
`contract_test.exe`, `README.md`, `LICENSE`, `SHA256SUMS.txt`.

## Fixed in 1.0.4 (review #3, R-01..R-11)

- **R-01**  the DLL now updates an existing player's name on `PEER_JOIN`, so
  the host shows the joiner's in-game name instead of the OS username.
- **R-02**  the joiner keeps the host's `max` players (via WELCOME /
  `ClientHandle` / `current_sessions`) and `JOINED` carries `max` so the DLL's
  `GetSessionDesc.dwMaxPlayers` is correct.
- **R-03**  send and bridge size limits are aligned (<= 59,988 bytes); no more
  `S_OK`-then-silently-dropped payloads near the 60,000-byte cap.
- **R-04**  non-guaranteed traffic is **reliable-only by default**. QUIC
  datagrams are used only under `SHC_P2P_RELIABLE_ONLY=0` *and* an explicit
  `DPSEND_NONGUARANTEED`. A flag-use histogram is logged on join so the first
  hardware run answers which flag the retail game uses.
- **R-05**  single-instance uses a named kernel mutex; a second instance
  exits(2) instead of running a dead bridge.
- **R-06**  warnings are cleared on Host / Join / connect / Stop.
- **R-07**  `QueryInterface` serves `IDirectPlay2A`/`3A` again (prefixes of the
  4A vtable); only the Unicode IIDs are rejected. Contract test asserts 3A/2A
  succeed and 4 (W) fails.
- **R-08**  SCDP `encode` returns `Option` (drops oversize instead of a u16
  wrap); the joiner sanitizes host-supplied session/peer names and caps the
  roster count.
- **R-09**  join-while-hosting now replies to the DLL instead of silently
  ignoring (no 3.5 s wait with no explanation).
- **R-10**  peers are marked ready only after WELCOME is written; session
  counts and broadcast targets skip not-ready peers; failure removal uses the
  connection stable-id check.
- **R-11**  the LAN announce loop caches the interface list for ~10 s.
- **N-15**  graceful QUIC close (`endpoint.close`) on GUI and headless exit.

## v1.0.5 - clipboard fix

- **Copy button now writes the OS clipboard directly with `arboard`**, instead
  of relying on egui's deferred `OutputCommand::CopyText` which could be dropped
  before the frame flushed. The endpoint ID copies to the clipboard reliably.


## v1.0.6 - GUI fixes (user-reported)

- **Join field paste:** added a Paste button that reads the OS clipboard directly
  into the Join field (Ctrl+V could be swallowed when the egui window lacked
  focus). Join now shows a clear error if clicked with an empty field.

- **Host/Join buttons doing nothing:** the GUI command loop now starts
  unconditionally before the bridge bind, so Host/Join/Stop/Retry always work
  even when the bridge port is in use. A bridge failure now reports a visible
  error instead of silently disabling every button.


## v1.0.7 - caps-probe crash fix (Win11)

Real-game finding (GOG Extreme HD, crash at 0x004875ed in Stronghold Crusader.exe):
the game's caps probe can pass a stack address in the dwFlags parameter, and the
>0x10000 heuristic could skip writing the required DPCAPS size. The game then read
an uninitialized size, did a bad allocation and crashed (access violation).

- GetCaps and GetPlayerCaps now ALWAYS write sizeof(DPCAPS)=40 through the
  size pointer, SEH-guarded so a bad pointer can never take the game down.
- Verified: 31/31 contract checks, deployed to the GOG game folder.

## Verification

- Contract harness, no sidecar: **31/31** (added R-07 QI checks).
- Contract harness with real sidecar / bridge test: **37/37**.
- Rust unit tests: **8/8**.
- E2E: join, T_LIST keeps the joined session, datagram + guaranteed DATA,
  quality, Leave -> SESSIONLOST.
- Real DLL <-> sidecar: 37/37.
- DLL version resource: 1.0.4.0, product SHC-P2P.

## Sizes

| Artifact | Bytes |
|----------|-------|
| `dplayx.dll` | 151,552 (148.0 KiB) |
| `shc-p2p.exe` | 10,015,232 (9.6 MiB) |
| `shc-p2p-x64.exe` | 12,148,224 (11.6 MiB) |

## Still open (tracked in STATUS.md)

N-03 (loopback bridge is still UDP; guaranteed traffic can drop silently under
burst), N-11 (ANSI/UTF-8 name conversion), N-16 (EnumSessions 300 ms wait /
terminal callback), N-18 (session password / handshake cap), N-19 (LAN GUID
validation), N-20 (COM threading lock), N-26 (detach join), N-27 (Start
cleanup), N-28 (`/GS-`, no ASLR), N-30 (`snapshot().unwrap`), N-32 (O(n)
queue), N-35 (stale accepts), N-36 (unused header fields), N-38 (group IDs),
B-26 (per-slot SEH).

## SHA-256 (binaries)

```
2e1352a57531bbdcf57a7af088eaa5eb22321ff7342324b5dca964566da4cc1d  dplayx.dll
6b7c3017fb11d963f1af0ac1792a025d6f9d20c09ed2aaf759fd3caa8db74c30  shc-p2p.exe
15e96a49c080feb3ab46059ba4bc26f491efc5d4641554836692b96e2a7e71a7  shc-p2p-x64.exe
```

`SHA256SUMS.txt` covers the docs and harness too. Windows 10 1809+/11 are
supported; Win7 remains best effort (A-13).


