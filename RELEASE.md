# SHC-P2P v1.1.6 - release notes

**Date:** 2026-11-17
**License:** MIT
**Baseline:** v1.1.5 (2026-11-17).

## v1.1.6 - the 1.1.5 audit

The v1.1.5 review found two defects in the `pe_file_version` fix itself and two
remaining gaps. All four are fixed; the v1.1.4 crash fix and the v1.1.5 review
pass are unchanged and still covered by their tests.

**BUG-1 - `pe_file_version` bounds-checked the RVA against file size.**
`if res_rva >= data.len()` compared a *Relative Virtual Address* (memory) with
the *on-disk* size, and it ran **before** the section table mapped the RVA to a
raw file offset. Any PE32 whose `.rsrc` virtual address sits above the file
size - the normal case when `SectionAlignment > FileAlignment`, or when a
trailing `.bss` inflates virtual size - was rejected outright. The v1.1.5 test
fixture (`img` = `0x800` bytes, `res_rva` = `0x1000`) tripped it exactly. The
check now runs on the *mapped* offset after the section walk, and the section
table read itself is bounds-checked against a truncated header.

**BUG-2 - `pe_file_version_reads_this_executable` had no `#[test]`.**
The attribute was lost when the test body was rewritten in v1.1.5, so the
function was never compiled into the test binary or run. That is precisely how
BUG-1 shipped: the test existed, looked right, and was dead code. Restored, and
it is the test that proves BUG-1 (it failed with `got None` before the fix).

**BUG-3 - `DpLock` / SEH coverage was incomplete.**
`GetMessageCount`, `GetPlayerName`, `SetPlayerName`, `GetSessionDesc`,
`SetSessionDesc`, `GetPlayerFlags` and `EnumSessions` all read or mutate
`o->players`, `o->inbox` or `o->sessions` without the lock. All are now guarded.

Locking the entry points was still not sufficient, and this was the more
important half of the finding: every one of them calls `EnsurePoll(o)` first,
and `EnsurePoll` -> `HandleEvent` is the single funnel that appends to
`o->inbox`, `o->players`, `o->sessions` and `o->maxPlayers`. Taking the lock
after the poll therefore left the actual mutation unguarded. The lock is now
taken inside `EnsurePoll`, covering `AddOrUpdatePlayer`, `PushSystemCreate` and
`PushSystemDestroy` with it - they are reachable only through `HandleEvent`.
`CRITICAL_SECTION` is recursive, so callers that already hold it are unaffected.
`EnumSessions` takes the lock only in short critical sections - never across the
`Sleep` in its poll loop, which would stall the game thread - and snapshots
`o->sessions` under the lock so a callback that pumps events (N-02) cannot
mutate the vector mid-iteration. `GetPlayerName` and `GetSessionDesc` no longer
`memcpy` through the caller's pointer: they build the header locally and copy it
out with `SafeCopyOut`, so a misreported buffer size faults in the guard rather
than inside the DLL.

**BUG-4 - remaining `.lock().unwrap()` calls.**
`lock_or_recover` existed but only four call sites used it; 25 others still
`unwrap()`ed, so one unrelated panic elsewhere poisoned a mutex and took down
the sidecar on the next read. All 25 now route through `lock_or_recover`.

**IMPROVEMENT - deterministic shutdown.**
`main.rs` waited a fixed 300 ms after `Cmd::Stop` hoping `F_SESSION_CLOSED` had
flushed. That was simultaneously too short (a slow peer queue let `ep.close()`
win the race, so peers sat out the full 6 s heartbeat) and too long (every idle
exit paid it). `stop()` now fires a `oneshot` after the broadcast and the peer
connections are closed; `main.rs` awaits that, with a 2 s backstop for a wedged
command loop.

## v1.1.5 - the 1.1.4 review pass

All ten bugs and six improvements from the v1.1.4 review report, fixed and
covered by tests. The v1.1.4 crash fix (slot 18 returning a `DPADDRESS` list)
is unchanged and still verified.

**BUG-1 - `pe_file_version` read the wrong PE data-directory entry.**
It fetched the Resource Table RVA from `opt + 0x64`, which is the Export
*size*, not the Resource RVA (`opt + 0x70`). Export size is 0 for these
binaries, so the function always returned `None` and every peer version fell
back to `build-...`. Version-mismatch highlighting could never have worked.

**BUG-2 - version-mismatch highlighting was dead on both sides.**
`start_host` never set `host_version`, so the GUI's `!host_version.is_empty()`
guard never passed; `connect` initialised every peer's version to an empty
string, so the client only ever drew `?`; and `stop()` never cleared the field,
leaking one host's version into the next session. All three set.

**BUG-3 - `kJoined` could hijack the host's player slot.**
Before `Open(DPOPEN_JOIN)` the self index defaults to 0, so `SelfId()` is 1 -
the host's DPID. If the game created its local player first, that entry carried
`id = 1, local = true`, and the merge tagged the *host* as us with the joiner's
name. `Send()` then looped host-bound traffic back into our own inbox. The old
entry is now only trusted once a JOIN reply has actually assigned an index, and
its name is re-mapped onto the real slot.

**BUG-4 - `StartSession` cleared `DPCAPS_ISHOST`.**
A host calls `StartSession` too. Unconditionally setting `DpState::Joined` made
`GetCaps` drop `DPCAPS_ISHOST`, so the game believed it was a client. The
transition now leaves a hosting object alone. Covered by a contract test that
actually opens a hosted session and asserts the flag survives.

**BUG-5 - stale `EnumSessions` results.**
The early-exit test was `waited >= 100 && !o->sessions.empty()`, and `sessions`
is a cache that was never invalidated. A scan could return a host that had
already gone. A `sessionsUpdated` flag is cleared before each request and set
only when a `kSessions` reply arrives.

**BUG-6 - session/epoch races.**
`serve_peer` could insert a peer after `stop()` had cleared the roster, because
nothing re-checked the epoch across `accept_bi`/`read_frame`; its datagram task
kept routing traffic from a dead session; and `connect` could commit a
handshake over a newer join. All three await points now verify `epoch() == ep`.

**BUG-7 - a bad endpoint id stalled `Open(DPOPEN_JOIN)` silently.**
`start_join_guid` returned without sending `joined`/`error`, so the DLL sat in
`Open` for its full 3.5 s timeout and reported a bogus `NOCONNECTION` with no
explanation. It now answers immediately and logs the reason. `join_addrs` is
also applied when joining by endpoint id, so a LAN session's direct address is
no longer discarded.

**BUG-8 - display-name sync gaps.**
The normal `Name:` field only committed on the Save button, unlike the first-run
prompt which commits on Enter or focus loss. And `Cmd::SetDisplayName` only
broadcast when hosting - a client renaming itself left every other player
showing the old name. Both now delegate to the shared path.

**BUG-9 - unsynchronised `DpObject` state and unguarded `Receive`.**
`o->cs` was initialised but never taken, so game worker threads raced on
`players`, `inbox` and `sessions`. A scoped `DpLock` now covers every entry
point that touches that state (`GetCaps` is exempt: MSVC forbids `__try` in a
function with a destructor - C2712 - and its SEH blocks already contain faults).
`Receive` uses `SafeReadSize`/`SafeCopyOut` instead of trusting `*size`.
`Buf::str16` clamps to `UINT16_MAX` on a UTF-8 boundary.

**BUG-10 - five smaller fixes.**
`Open logs folder` passed the `.log` file to explorer, launching the file's
handler instead of the folder. Clean exit closed the endpoint before `Stop`
finished broadcasting, so peers waited out the 6 s heartbeat. `CreateGroup`
used `256 + players.size()`, which reuses an id as soon as a player leaves; it
now increments `lastGroupId`. `parse_announce` accepted all-zero GUIDs (every
anonymous host collided on one map key) and truncated session names to 31 chars
instead of 63. `DllMain` blocked for up to 2 s under the loader lock.

**Improvements 1-6.** LAN beacons no longer re-push an identical session list
every second; inbound peer chat obeys the same 5-per-2 s limit and 500-char cap
as the local sender; both queues are `std::deque` so draining the front is O(1);
the hot state locks recover from poisoning instead of cascading a panic; the log
writer keeps its handle open; and the stale `(9000 out, 9001 in)` comment now
reads `(47631 out, 47632 in)`.

**Tests: 50 contract checks** (was 46; BUG-4 and BUG-10 each gained real
assertions), 7 wire codec, 46 bridge, 9 E2E stages.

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


