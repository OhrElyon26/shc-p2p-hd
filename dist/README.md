# SHC-P2P ? portable multiplayer for Stronghold Crusader HD

Restores LAN and internet multiplayer for **Stronghold Crusader HD** (GOG,
Steam) and the original 2002 release on Windows 10/11 (Windows 7 SP1/8.1 are
best effort - see Known limitations).

Current release: **v1.1.3** (2026-11-17).

No installer. No administrator rights. No registry. No system files touched.
Two files, both deletable.

| File | Where it goes |
|------|----------------|
| `dplayx.dll` | next to `Stronghold Crusader.exe` (the game folder) |
| `shc-p2p.exe` | anywhere (Desktop, USB stick, the game folder) |

## Quick start

**Host**
1. Copy `dplayx.dll` into the game folder.
2. Start `shc-p2p.exe`.
3. Click **Host a game**. Your endpoint ID is shown; send it to your friend.
4. Start the game ? Multiplayer ? **Host** ? create the session.

**Join**
1. Same DLL in the game folder, start `shc-p2p.exe`.
2. Paste your friend's endpoint ID and click **Join a game**.
3. Start the game ? Multiplayer ? the session appears in the list ? join.

If the internet path is unavailable, the app offers **LAN only** and a
**Retry** button. Nothing else to configure: no port forwarding, no UPnP, no
STUN/TURN, no IP addresses.

## Connection quality

The toolbar shows **Direct** (peer-to-peer, lowest latency) or **Relayed**
(public iroh relay, slightly higher latency). iroh switches from relay to
direct automatically when the networks allow it; no action is needed.

## Requirements

- Windows 10 (1809+) or Windows 11, 32- or 64-bit. Windows 7 SP1/8.1 start
  best effort only (Rust 1.78+ targets Windows 10 APIs).
- The game itself (32-bit).
- **GUI:** an OpenGL 3.3-capable driver. The transport and DLL work without a
  GUI (`shc-p2p.exe --headless`).
- No VC++ redistributable, no .NET, no Java.

## Install / uninstall

- **Install:** copy the two files as above. That is the whole install.
- **Uninstall:** delete `dplayx.dll` (and `dplayx.cfg` if present) from the game
  folder. Optionally delete `%LOCALAPPDATA%\SHC-P2P` and
  `%LOCALAPPDATA%\StrongholdCrusaderHD` (identity key and logs only).

## Logs and troubleshooting

| File | Purpose |
|------|---------|
| `%LOCALAPPDATA%\StrongholdCrusaderHD\dplayx.log` | COM probe, session, bridge traffic |
| `%LOCALAPPDATA%\SHC-P2P\sidecar.log` | endpoint, joins, relay/direct decisions |

Both roll at 5 MB. Attach both when reporting a problem. Common cases:

- **Join list stays empty** ? the sidecar is not running, or the DLL is not in
  the game folder. Check `dplayx.log` for `bridge: hello ack`.
- **"Another SHC-P2P instance is already running."** ? one sidecar is already
  up; close it (or use the running window) instead of starting a second one.
  Two *deliberately* separate sidecars can coexist when each gets its own
  `SHC_P2P_GUARD_PORT`.
- **"Connecting?" forever** ? corporate/university networks that block UDP can
  also block relay; switch to **LAN only** or try another network.
- **Everything is Relayed** ? symmetric NAT or a strict firewall; playable, but
  expect a little more latency.

## Limits

- DirectPlay lobby, IPX/modem/serial transports and DirectPlay Voice are out of
  scope; only TCP/IP sessions are emulated.
- 8 players maximum (the game's own limit).
- macOS/Linux/Wine are not supported.
- Unsigned binaries; verify with `SHA256SUMS.txt`.
- Windows 7 SP1 is not guaranteed: the sidecar is built with a toolchain whose
  minimum is Windows 10. It may start on patched Win7 systems, but a guaranteed
  Win7 build needs an older Rust/iroh toolchain (see `PROJECT.md` A-13).

## Building from source

Requirements: Visual Studio 2022 Build Tools (C++ x86), Rust 1.91+ with the
`i686-pc-windows-msvc` and `x86_64-pc-windows-msvc` targets.

```powershell
.\build.ps1 -Test        # DLL + harness + both sidecars, then run the COM contract checks (28 offline / 34 online)
.\release.ps1            # dist/ + SHA256SUMS.txt
```

End-to-end transport test (no game required):

```powershell
python tests\e2e_bridge.py
```

The harness starts a host and a join sidecar in one session, so it sets
`SHC_P2P_GUARD_PORT` (the single-instance scope) to a different value per
sidecar; without it a second launch is rejected by design.

License: MIT (see `LICENSE`).


