#!/usr/bin/env python3
"""SHC-P2P end-to-end bridge test (no game required).

Starts two headless sidecars with isolated bridge ports, speaks SCDP as a fake
dplayx.dll on each side, and verifies: hello, host-ready, join, peer-join, and
byte-exact DATA relay in both directions over iroh.
"""
import os
import socket
import struct
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.environ.get("SHC_P2P_EXE") or os.path.join(ROOT, "sidecar", "target", "debug", "shc-p2p.exe")

MAGIC = b"SCDP"
T_HELLO, T_HELLO_ACK, T_HOST_START, T_HOST_READY = 1, 2, 3, 4
T_JOIN, T_JOINED, T_SESSIONS, T_PEER_JOIN, T_PEER_LEAVE = 5, 6, 7, 8, 9
T_DATA, T_QUALITY, T_ERROR = 10, 11, 12
T_BYE, T_SESSIONLOST = 13, 18
T_SESSIONS, T_LIST = 7, 17


def s16(s: str) -> bytes:
    b = s.encode()
    return struct.pack("<H", len(b)) + b


class FakeDll:
    def __init__(self, bridge_port: int, dll_port: int):
        self.bridge = ("127.0.0.1", bridge_port)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", dll_port))
        self.sock.settimeout(0.25)
        self.seq = 0

    def send(self, ty: int, payload: bytes = b""):
        hdr = MAGIC + bytes([1, ty]) + struct.pack("<H", 0) + struct.pack("<H", len(payload))
        hdr += struct.pack("<H", 0) + struct.pack("<I", 0)
        assert len(hdr) == 16, len(hdr)
        self.sock.sendto(hdr + payload, self.bridge)

    def recv(self, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            try:
                data, _ = self.sock.recvfrom(65536)
            except socket.timeout:
                continue
            if len(data) < 16 or data[:4] != MAGIC or data[4] != 1:
                continue
            ty = data[5]
            ln = struct.unpack_from("<H", data, 8)[0]
            return ty, data[16:16 + ln]
        raise TimeoutError("SCDP frame timeout")

    def until(self, want, timeout=20.0):
        end = time.time() + timeout
        seen = []
        while time.time() < end:
            ty, payload = self.recv(max(0.1, end - time.time()))
            seen.append(ty)
            if ty == want:
                return payload
        raise TimeoutError(f"did not see type {want}; saw {seen}")


def start_sidecar(bridge: int, dll: int, extra, datadir: str):
    env = dict(os.environ)
    env["SHC_P2P_BRIDGE_IN"] = str(bridge)
    env["SHC_P2P_DLL_PORT"] = str(dll)
    env["SHC_P2P_LAN"] = "0"
    env["SHC_P2P_GUARD_PORT"] = str(bridge + 5)
    env["SHC_P2P_DATA_DIR"] = datadir
    if extra and extra[0] == "--host":
        env["SHC_P2P_NAME"] = "Host"
    os.makedirs(datadir, exist_ok=True)
    p = subprocess.Popen([EXE, "--headless", *extra], env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         bufsize=1)
    ep_id, port = None, None
    seenoga = []
    for _ in range(40):
        line = p.stdout.readline()
        if line == "":
            # EOF: the child died without printing both lines(EOF). Surface why.
            code = p.poll()
            raise RuntimeError(
                f"sidecar exited before reporting endpoint id/port "
                f"(exit={code}, exe={EXE}, args={[EXE, '--headless', *extra]}, "
                f"bridge={bridge}, data={datadir}); output={seenoga!r}")
        line = line.strip()
        seenoga.append(line)
        if line.startswith("endpoint_id="):
            ep_id = line.split("=", 1)[1].strip()
        elif line.startswith("port="):
            port = int(line.split("=", 1)[1])
        if ep_id and port:
            return p, ep_id, port
    raise RuntimeError(
        f"sidecar did not report endpoint id/port "
        f"(ep_id={ep_id}, port={port}, output={seenoga!r})")


def main() -> int:
    host_sidecar, host_id, host_port = start_sidecar(19100, 19101, [], os.path.join(ROOT, "dist", "e2e-host"))
    try:
        print("stage: host sidecar started", flush=True)
        time.sleep(0.5)
        host_dll = FakeDll(19100, 19101)
        print("stage: host hello", flush=True)
        host_dll.send(T_HELLO, struct.pack("<III", 1, 0, 0))
        host_dll.until(T_HELLO_ACK)
        host_dll.send(T_HOST_START, struct.pack("<H", 8) + s16("E2E Session"))
        host_dll.until(T_HOST_READY)

        # The game starts hosting first; only then does the friend connect
        # (so the session name in WELCOME is the real one).
        join_sidecar, _, _ = start_sidecar(19110, 19111, ["--join", host_id, "--addr", f"127.0.0.1:{host_port}"], os.path.join(ROOT, "dist", "e2e-join"))
        try:
            # Bind the fake DLL after the sidecar connected: covers the state
            # replay on HELLO (B-03).
            time.sleep(1.5)
            join_dll = FakeDll(19110, 19111)

            print("stage: join hello", flush=True)
            join_dll.send(T_HELLO, struct.pack("<III", 1, 0, 0))
            join_dll.until(T_HELLO_ACK)
            joined = join_dll.until(T_JOINED, 40)
            # joined payload: status, selfidx, count, entries..., session name
            _, selfidx, count = struct.unpack_from("<III", joined, 0)
            off = 12
            names = []
            for _ in range(count):
                idx = struct.unpack_from("<I", joined, off)[0]; off += 4
                n = struct.unpack_from("<H", joined, off)[0]; off += 2
                names.append((idx, joined[off:off + n].decode()))
                off += n
            session = joined[off + 2: off + 2 + struct.unpack_from("<H", joined, off)[0]].decode()
            assert selfidx == 1, selfidx
            assert session == "E2E Session", session
            assert any(i == 0 and n for i, n in names), names
            print("ok: join handshake, self index", selfidx, "session", session)

            pj = host_dll.until(T_PEER_JOIN, 20)
            idx = struct.unpack_from("<I", pj, 0)[0]
            nlen = struct.unpack_from("<H", pj, 4)[0]
            print("ok: host saw peer join", idx, pj[6:6 + nlen].decode())

            # The game then calls Open(DPOPEN_JOIN): the sidecar must reply with JOINED.
            join_dll.send(T_JOIN, bytes(16) + s16(""))
            join_dll.until(T_JOINED, 10)
            print("ok: game-initiated JOIN acknowledged")

            # EnumSessions refresh (T_LIST): the LAST session list must still
            # contain the joined session (N-01 regression).
            join_dll.send(T_LIST)
            end = time.time() + 10
            session_ok = False
            while time.time() < end:
                ty, pl = join_dll.recv(max(0.1, end - time.time()))
                if ty == T_SESSIONS:
                    count = struct.unpack_from("<I", pl, 0)[0]
                    off = 4
                    names = []
                    for _ in range(count):
                        off += 16 + 4 + 4 + 1
                        n = struct.unpack_from("<H", pl, off)[0]; off += 2
                        names.append(pl[off:off + n].decode()); off += n
                        e = struct.unpack_from("<H", pl, off)[0]; off += 2 + e
                    session_ok = "E2E Session" in names
                    if session_ok:
                        break
            assert session_ok, "T_LIST reply lost the joined session (N-01)"
            print("ok: T_LIST keeps the joined session")

            msg1 = struct.pack("<III", 1, 2, 0) + b"hello-from-host"
            host_dll.send(T_DATA, msg1)
            end = time.time() + 20
            while True:
                ty, pl = join_dll.recv(max(0.1, end - time.time()))
                if ty == T_DATA:
                    assert pl == msg1, (pl, msg1)
                    break
            print("ok: DATA host -> client byte-exact")

            msg2 = struct.pack("<III", 2, 1, 0) + b"hello-from-join"
            join_dll.send(T_DATA, msg2)
            end = time.time() + 20
            while True:
                ty, pl = host_dll.recv(max(0.1, end - time.time()))
                if ty == T_DATA:
                    assert pl == msg2, (pl, msg2)
                    break
            print("ok: DATA client -> host byte-exact")

            # Quality frames should eventually report Direct or Relayed.
            seen_q = False
            end = time.time() + 10
            while time.time() < end:
                try:
                    ty, pl = host_dll.recv(0.5)
                except TimeoutError:
                    continue
                if ty == T_QUALITY:
                    seen_q = True
                    break
            print("ok: quality frame received" if seen_q else "warn: no quality frame yet")

            # Guaranteed messages must still flow over the ordered stream.
            msg3 = struct.pack("<III", 1, 2, 1) + b"guaranteed-host"
            host_dll.send(T_DATA, msg3)
            end = time.time() + 20
            while True:
                ty, pl = join_dll.recv(max(0.1, end - time.time()))
                if ty == T_DATA:
                    assert pl == msg3, (pl, msg3)
                    break
            msg4 = struct.pack("<III", 2, 1, 1) + b"guaranteed-join"
            join_dll.send(T_DATA, msg4)
            end = time.time() + 20
            while True:
                ty, pl = host_dll.recv(max(0.1, end - time.time()))
                if ty == T_DATA:
                    assert pl == msg4, (pl, msg4)
                    break
            print("ok: guaranteed DATA both ways")

            # Leave: the stop must reach the joining DLL as SESSIONLOST.
            host_dll.send(T_BYE)
            end = time.time() + 10
            lost = False
            while time.time() < end:
                try:
                    ty, pl = join_dll.recv(0.5)
                except TimeoutError:
                    continue
                if ty == 18:
                    lost = True
                    break
            assert lost, "joiner did not receive SESSIONLOST after host Leave"
            print("ok: SESSIONLOST propagated after Leave")

            print("E2E OK")
            return 0
        finally:
            for p in (join_sidecar,):
                p.kill()
    finally:
        host_sidecar.kill()
        for p in (host_sidecar,):
            try:
                p.wait(timeout=5)
            except Exception:
                pass


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print("E2E FAIL:", type(e).__name__, e)
        sys.exit(1)












