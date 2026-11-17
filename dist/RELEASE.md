# SHC-P2P v1.1.4 - release notes

**Date:** 2026-11-17
**License:** MIT
**Baseline:** v1.1.3 (2026-11-17).

## v1.1.4 - the Windows 10 x64 crash

**BUG-10 - the game crashed with c0000005 immediately after the slot-18 probe.**
`GetPlayerAddress` (IDirectPlay4A slot 18) was returning a 40-byte `DPCAPS`
struct. Slot 18 must return a **`DPADDRESS` chunk list**; `DPCAPS` belongs to
`GetPlayerCaps` (slot 19). The game walks the returned buffer as a run of
`{GUID guidDataType; DWORD dwDataSize; BYTE data[]}` chunks, so it read
`DPCAPS.dwSize` (40) as the first chunk's GUID, then read a length from
wherever the walk landed and faulted with `c0000005` inside `dplayx.dll`.

The old slot-18 code path carried a comment claiming the game "passes a
DPCAPS buffer and the stack address in `size`", and the offline contract
harness asserted that same 40-byte behaviour - so every test was green while
the retail game died. The harness now asserts the real contract instead:

- `{TotalSize}` chunk whose payload equals the real list length;
- `{ServiceProvider}` chunk echoing the GUID passed to `DirectPlayCreate`
  (the game passes `DPSPGUID_MODEM`, not TCP/IP);
- `{Modem}` chunk holding a non-empty, double-NUL terminated `REG_MULTI_SZ`
  connection name - a single NUL makes the consumer read past the chunk and
  print binary garbage as device names.

The list is 105 bytes total, which matches the reference implementation.
Every `*size` read, the size write-back and the payload copy are SEH-guarded,
so a bad caller pointer can no longer fault inside our DLL.

Contract harness: 37 -> 46 checks. `GetPlayerAddress` keeps its
"return `DPERR_BUFFERTOOSMALL` and write the required size" probe semantics for
both the `data == NULL` and `*size < needed` cases.

## v1.1.3 - two instances, log integrity, e2e gate green

**BUG-07 - a second sidecar could not start at all.** The v1.1.2 single-instance
guard used one fixed global mutex name, so any second sidecar died with exit 2
before printing `endpoint_id=`/`port=`. That broke far more than the test
harness: the e2e pair, a portable copy on a second profile, and every headless
run beside a running GUI. The guard is now scoped by `SHC_P2P_GUARD_PORT`:

- unset (normal double-click) -> global name, so the real double-launch is still
  rejected with exit 2 - BUG-01 does **not** regress;
- set -> `Local\SHC-P2P-SingleInstance-<port>`, so unrelated instances coexist;
- junk/empty values fall back to the global name instead of a bogus scope.

**BUG-07b - the refusal was silent in headless mode.** The message only went to
the GUI state and the log, both invisible to a harness that reads stdout. It is
now also written to stderr.

**BUG-08 - interleaved log lines.** `log_line` emitted prefix, timestamp and
message as separate writes, so concurrent tasks produced corrupted lines such
as `[[1794841798395] 1794841798395endpoint online] endpoint online`. One
`write_all` of a fully formatted line on an `O_APPEND` handle keeps every line
intact. The log is the main troubleshooting artifact in the README.

**BUG-09 - duplicated "endpoint online".** `main.rs` logged it from its own
task in addition to `relay_watch()`, which also clears the LAN warning. The
duplicate is removed; the surviving line is the one tied to the state update.

## Verification

- `cargo check --all-targets`: 0 warnings.
- `cargo test`: **14/14** (3 new: guard naming global/scoped, log-line
  integrity under 8 threads x 25 writes).
- `cargo build --release`: x86 Finished, x64 Finished.
- Contract harness: **31/31**.
- Bridge test (real DLL <-> real sidecar): **37/37**.
- E2E over real iroh on the **release** binary: E2E OK (join, T_LIST, datagram
  + guaranteed DATA, quality, Leave -> SESSIONLOST).
- Guard behaviour checked on the release binary: plain second launch exits 2
  with a visible message; scoped pair runs; log has one clean `endpoint online`.
- Sizes: DLL 152,064 B (148.5 KiB); x86 10,100,736 B (9.6 MiB);
  x64 12,265,984 B (11.7 MiB).

## Still open

Hardware verification only: retail-game Host/Join/match, the Win10/Win11 VM
matrix, and the two-machine LAN test.

**Artifacts:** `dplayx.dll` (PE32 x86), `shc-p2p.exe` (x86), `shc-p2p-x64.exe`,
`contract_test.exe`, `README.md`, `LICENSE`, `SHA256SUMS.txt`.

## v1.1.2 - AIO review fixes

BUG-01 real named single-instance mutex with a kept handle; BUG-02 read-only
endpoint ID field; BUG-03 display name auto-saves on Enter/focus loss; BUG-04
Join endpoint-ID format validation; BUG-05 single "Leave session & return home";
BUG-06 chat Enter via `key_pressed`. M1 `detect_game_version()` reads the real
game build (PE VS_FIXEDFILEINFO, then a size+mtime fingerprint, else the
sidecar version). The e2e harness was still red at this point - fixed in 1.1.3.

## v1.1.0 - all P0 TODO items complete

Chat (P0 #5):

- Text chat in the launcher, host-to-all (joiners also reach every other peer).
- Message list with UTC timestamps, sender names, capped at 200 lines.
- Unread badge while the session screen is not open.
- Rate limit 5 lines / 2 s per sender.
- Length cap 500 chars, with a notice when truncated.
- Mute per player (local only; muted sender shown italic).
- New `F_CHAT` peer frame; `T_CHAT` SCDP type mirrored into `dplayx.log`.

Game version (P0 #6):

- Version exchanged in `HELLO`, host version in `WELCOME`.
- Player grid shows Player / Version / Connection / RTT.
- Version mismatch against the host is red with an explanatory tooltip.

Privacy, host-leave, ping and top bar were completed in v1.0.5-v1.0.9 and are
unchanged here.

## Verification

- `cargo check`: 0 warnings.
- `cargo test`: 11/11 (2 new chat tests: payload round-trip, empty/Unicode).
- `cargo build --release`: x86 Finished, x64 Finished.
- Contract harness: 31/31.
- Bridge test (real DLL <-> real sidecar): 37/37.
- E2E over real iroh: E2E OK (join, T_LIST, datagram + guaranteed DATA,
  quality, Leave -> SESSIONLOST).
- Sizes: DLL 152,064 B (148.5 KiB); x86 10,101,760 B (9.6 MiB);
  x64 12,267,520 B (11.7 MiB).

## Still open

Hardware verification only: retail-game Host/Join/match, the Win10/Win11 VM
matrix, and the two-machine LAN test. All P0 TODO items are implemented and
gate-verified.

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

## Still open (from the 1.0.4 review, none fixed since)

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


