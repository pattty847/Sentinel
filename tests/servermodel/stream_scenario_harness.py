#!/usr/bin/env python3
"""Native, opt-in TLS/WebSocket scenario trace for candle_fixture_server.

Run from a built worktree. Each run owns a new scratch root; no live service,
provider, data directory, or deployment tool is consulted.
"""
import argparse
import base64
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import select
import socket
import socketserver
import ssl
import struct
import subprocess
import tempfile
import threading
import time
from urllib.parse import parse_qs, urlsplit

EPOCH = 1798761600000
LIVE_PORTS = {8080, 8090, 8091, 17100, 17190}


def checked_port(port):
    if port in LIVE_PORTS or not 1024 < port < 65536:
        raise ValueError(f"refused port {port}")
    return port


def inside(root, path):
    root, path = Path(root).resolve(), Path(path).resolve()
    if path != root and root not in path.parents:
        raise ValueError(f"outside scratch root: {path}")
    return path


def safe_scratch_parent(path):
    path = Path(path).resolve(strict=True)
    if {"data", "sentinel-data"} & set(path.parts):
        raise ValueError(f"refused data path: {path}")
    return path


def allocated_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return checked_port(sock.getsockname()[1])


def binary_commit(binary, override=None):
    if override:
        return override
    try:
        return subprocess.check_output(
            ["git", "-C", str(binary.parent), "rev-parse", "HEAD"],
            text=True, stderr=subprocess.PIPE).strip()
    except (OSError, subprocess.CalledProcessError) as error:
        raise ValueError("cannot identify binary worktree; pass --base-commit") from error


def decode(opcode, body):
    if opcode == 1:
        return json.loads(body)
    if body[:4] == b"SHE1":
        if len(body) < 24 or body[14:18] != b"SHC1":
            raise ValueError("invalid chunk envelope")
        offset = 21
        names = []
        for _ in range(2):
            length = body[offset]
            offset += 1
            names.append(body[offset:offset + length].decode())
            offset += length
        level, start = struct.unpack_from("<qq", body, offset)
        result = {"wire": "SHE1", "req": struct.unpack_from("<Q", body, 6)[0],
                  "chunk_kind": body[20], "symbol": names[0], "source": names[1],
                  "level_ms": level, "start_ms": start, "bytes": len(body),
                  "sha256": hashlib.sha256(body).hexdigest()}
        if body[20] == 4:
            offset += 16
            result["error_code"] = struct.unpack_from("<H", body, offset)[0]
            offset += 2
            length = body[offset]
            result["message"] = body[offset + 1:offset + 1 + length].decode()
        return result
    if body[:4] in (b"FHE1", b"TRD1", b"TCH1", b"SCK1", b"HMC1"):
        length = struct.unpack_from("<I", body, 4)[0]
        if length > 16384 or 8 + length > len(body):
            raise ValueError("invalid binary header")
        return {"wire": body[:4].decode(), "bytes": len(body),
                "sha256": hashlib.sha256(body).hexdigest(),
                "header": json.loads(body[8:8 + length])}
    return {"wire": body[:4].hex(), "bytes": len(body)}


def read_message(exact):
    """Read one WebSocket message. Beast auto-fragments large writes, so a
    binary message arrives as opcode 2 followed by continuation frames
    (opcode 0); the message type is the first fragment's opcode."""
    parts = []
    message_opcode = None
    while True:
        a, b = exact(2)
        n = b & 127
        if n == 126:
            n = struct.unpack("!H", exact(2))[0]
        elif n == 127:
            n = struct.unpack("!Q", exact(8))[0]
        if b & 128 or n > 64 * 1024 * 1024:
            raise ValueError("bad server WebSocket frame")
        payload = exact(n)
        opcode = a & 15
        if opcode == 8:
            return {"close": payload.hex()}
        if opcode in (9, 10):
            continue  # control frames may interleave with fragments
        if opcode == 0:
            if message_opcode is None:
                raise ValueError("continuation frame without a message start")
        elif opcode in (1, 2):
            if message_opcode is not None:
                raise ValueError("new message inside a fragmented message")
            message_opcode = opcode
        else:
            raise ValueError(f"unexpected WebSocket opcode {opcode}")
        parts.append(payload)
        if a & 128:
            return decode(message_opcode, b"".join(parts))


class Peer:
    def __init__(self, port, certificate):
        context = ssl.create_default_context(cafile=str(certificate))
        self.sock = context.wrap_socket(socket.create_connection(("127.0.0.1", port), 3),
                                        server_hostname="localhost")
        self.sock.settimeout(3)
        nonce = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall((f"GET / HTTP/1.1\r\nHost: localhost:{port}\r\nUpgrade: websocket\r\n"
                           f"Connection: Upgrade\r\nSec-WebSocket-Key: {nonce}\r\n"
                           "Sec-WebSocket-Version: 13\r\n\r\n").encode())
        header = b""
        while not header.endswith(b"\r\n\r\n"):
            header += self.exact(1)
            if len(header) > 8192:
                raise ValueError("oversize WebSocket handshake")
        if b" 101 " not in header:
            raise ValueError(header.decode(errors="replace"))

    def exact(self, count):
        result = b""
        while len(result) < count:
            part = self.sock.recv(count - len(result))
            if not part:
                raise EOFError("socket closed")
            result += part
        return result

    def send(self, item):
        payload = json.dumps(item, separators=(",", ":")).encode()
        mask = os.urandom(4)
        prefix = bytes([0x81])
        if len(payload) < 126:
            prefix += bytes([0x80 | len(payload)])
        else:
            prefix += bytes([0xfe]) + struct.pack("!H", len(payload))
        self.sock.sendall(prefix + mask + bytes(v ^ mask[i % 4] for i, v in enumerate(payload)))

    def receive(self, timeout=3):
        self.sock.settimeout(timeout)
        return read_message(self.exact)

    def close(self):
        self.sock.close()


class Fixture:
    def __init__(self, binary, root, port, rest_port, reuse=None):
        command = [str(binary), "--controlled", "--scratch-root", str(root),
                   "--port", str(port), "--rest-port", str(rest_port)]
        if reuse:
            command += ["--reuse-cert", str(inside(root, reuse))]
        log_dir = inside(root, root / f"logs-{time.time_ns()}")
        log_dir.mkdir()
        self.log_dir = log_dir
        env = {key: value for key, value in os.environ.items() if not key.startswith("SENTINEL_")}
        env["SENTINEL_LOG_DIR"] = str(log_dir)
        self.stderr_path = inside(root, root / f"fixture-{time.time_ns()}.stderr")
        self.proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=self.stderr_path.open("wb"),
                                     cwd=root, env=env, text=True, bufsize=1)
        self.ready = self.line()
        if not self.ready.get("ready") or self.ready["port"] != port:
            raise RuntimeError(self.ready)
        self.cert = inside(root, self.ready["cert"])
        self.home = inside(root, self.ready["root"])

    def line(self, timeout=10):
        ready, _, _ = select.select([self.proc.stdout], [], [], timeout)
        if not ready:
            raise TimeoutError(f"fixture output timeout; exit={self.proc.poll()}")
        line = self.proc.stdout.readline()
        if not line:
            raise RuntimeError(f"fixture exited {self.proc.poll()}")
        return json.loads(line)

    def command(self, name, **fields):
        self.proc.stdin.write(json.dumps({"command": name, **fields}) + "\n")
        self.proc.stdin.flush()
        reply = self.line(20)
        if not reply.get("ok") or reply.get("command") != name:
            raise RuntimeError(reply)
        return reply

    def close(self):
        if self.proc.poll() is None:
            try:
                self.command("quit")
                self.proc.wait(timeout=15)
            except (TimeoutError, subprocess.TimeoutExpired, OSError, RuntimeError):
                self.proc.terminate()
                self.proc.wait(timeout=15)
        return self.proc.returncode


class RestStub(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, port, cert_dir):
        super().__init__(("127.0.0.1", port), RestHandler)
        self.mode = "stall"
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(str(cert_dir / "fixture.crt"), str(cert_dir / "fixture.key"))
        self.socket = context.wrap_socket(self.socket, server_side=True)
        self.thread = threading.Thread(target=self.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        self.shutdown()
        self.server_close()
        self.thread.join(timeout=2)


class RestHandler(socketserver.StreamRequestHandler):
    def handle(self):
        self.request.settimeout(2)
        line = self.rfile.readline().decode()
        while self.rfile.readline() not in (b"\r\n", b"\n", b""):
            pass
        if self.server.mode == "stall":
            time.sleep(.5)
            return
        query = parse_qs(urlsplit(line.split()[1]).query)
        start = int(query.get("start", ["0"])[0])
        end = int(query.get("end", ["0"])[0])
        bars = [{"start": str(at), "open": "100", "high": "101", "low": "99",
                 "close": "100", "volume": "1"} for at in range(start, end + 1, 60)]
        body = json.dumps({"candles": bars}).encode()
        self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                         + f"Content-Length: {len(body)}\r\nConnection: close\r\n\r\n".encode() + body)


def frame_counts(frames):
    return dict(sorted(Counter(kind(frame) for frame in frames).items()))


def diagnostic(scenario, step, waited_for, trace, **state):
    return (f"scenario={scenario} step={step} waited_for={waited_for} "
            f"counts={frame_counts(trace)} state={state} last={trace[-3:]}")


def collect(peer, trace, until, *, scenario, step, waited_for, timeout=5):
    frames = []
    deadline = time.monotonic() + timeout
    failure = "timeout"
    while time.monotonic() < deadline:
        try:
            frame = peer.receive(max(.001, deadline - time.monotonic()))
        except socket.timeout:
            break
        except (EOFError, OSError, ValueError) as error:
            failure = f"read failed: {error}"
            break
        frames.append(frame)
        trace.append(frame)
        try:
            matched = until(frame)
        except Exception as error:
            raise AssertionError(diagnostic(scenario, step, waited_for, trace,
                                            reason=f"predicate failed: {error}")) from error
        if matched:
            return frames
    raise AssertionError(diagnostic(scenario, step, waited_for, trace, reason=failure,
                                    timeout_s=timeout, observed=len(frames),
                                    wait_counts=frame_counts(frames)))


def kind(frame):
    return frame.get("type") or frame.get("header", {}).get("type") or frame.get("wire")


def quiet(peer, trace, scenario, step):
    try:
        unexpected = peer.receive(.5)
    except socket.timeout:
        return
    trace.append(unexpected)
    raise AssertionError(diagnostic(scenario, step, "no_stale_traffic", trace,
                                    unexpected=unexpected))


def opening(peer, trace, scenario, step="opening"):
    frames = collect(peer, trace, lambda f: kind(f) == "trading_snapshot",
                     scenario=scenario, step=step, waited_for="trading_snapshot")
    assert any(kind(f) == "server_config" for f in frames), diagnostic(
        scenario, step, "server_config", trace)
    return frames


def mixed(fixture, port, trace):
    peer = Peer(port, fixture.cert)
    try:
        opening(peer, trace, "mixed")
        peer.send({"type": "subscribe", "symbol": "BTC-USD"})
        collect(peer, trace, lambda f: kind(f) == "ack", scenario="mixed",
                step="subscribe", waited_for="ack")
        assert kind(trace[-1]) == "ack", diagnostic("mixed", "subscribe", "ack", trace)
        # flow_live_ready follows a model-thread replay round trip, while
        # candle_live_selected is written straight from the strand; section 6
        # orders neither against the other. Await each reply before the next
        # request so the trace is comparable across runs.
        peer.send({"type": "flow_live_subscribe", "sub": 1, "symbol": "BTC-USD",
                   "timeframe_ms": 60000})
        collect(peer, trace, lambda f: kind(f) == "flow_live_ready",
                scenario="mixed", step="subscribe_flow", waited_for="flow_live_ready")
        peer.send({"type": "candle_live_select", "symbol": "BTC-USD",
                   "timeframe_ms": 60000, "selection": 1})
        collect(peer, trace, lambda f: kind(f) == "candle_live_selected",
                scenario="mixed", step="select_candle", waited_for="candle_live_selected")
        fixture.command("book")
        fixture.command("trade", count=3)
        fixture.command("watermark", at_ms=EPOCH + 90000)
        fixture.command("fence")
        peer.send({"type": "trade_history_request", "req": 1, "symbol": "BTC-USD",
                   "start_ms": EPOCH, "end_ms": EPOCH + 120000})
        collect(peer, trace, lambda f: kind(f) == "trade_history_chunk",
                scenario="mixed", step="trade_history_request", waited_for="trade_history_chunk", timeout=10)
        peer.send({"type": "heatmap_chunk_request", "req": 3, "symbol": "BTC-USD",
                   "source": "hmc2.near", "level_ms": 60000,
                   "starts": [EPOCH, EPOCH + 3600000]})
        collect(peer, trace, lambda f: kind(f) == "SHE1" and f["start_ms"] == EPOCH + 3600000,
                scenario="mixed", step="heatmap_chunk_request", waited_for="SHE1 second start")
        chunks = [f for f in trace if kind(f) == "SHE1" and f["req"] == 3]
        assert [f["start_ms"] for f in chunks] == [EPOCH, EPOCH + 3600000], diagnostic(
            "mixed", "heatmap_chunk_request", "two ordered SHE1 starts", trace, chunks=chunks)
        peer.send({"type": "flow_history_request", "req": 2, "symbol": "BTC-USD",
                   "timeframe_ms": 60000, "end_time_ms": EPOCH + 60000, "limit": 1})
        collect(peer, trace, lambda f: kind(f) == "flow_history_chunk",
                scenario="mixed", step="flow_history_request", waited_for="flow_history_chunk", timeout=10)
        if not {"trade", "snapshot"} <= {kind(f) for f in trace}:
            collect(peer, trace, lambda _: {"trade", "snapshot"} <= {kind(f) for f in trace},
                    scenario="mixed", step="model_events", waited_for="trade and snapshot", timeout=3)
        assert any(kind(f) == "trade" for f in trace), diagnostic(
            "mixed", "model_events", "trade", trace)
        assert any(kind(f) == "snapshot" for f in trace), diagnostic(
            "mixed", "model_events", "snapshot", trace)
        types = [kind(f) for f in trace]
        assert types.index("ack") < types.index("snapshot"), diagnostic(
            "mixed", "subscribe_order", "ack before snapshot", trace)
        ready = types.index("flow_live_ready")
        assert all(t != "flow_bar" for t in types[:ready]), diagnostic(
            "mixed", "flow_replay_order", "ready before live flow_bar", trace)
        return {"frames": len(trace), "types": types}
    finally:
        peer.close()


def slow_reader(fixture, port, trace):
    slow = Peer(port, fixture.cert)
    active = Peer(port, fixture.cert)
    frames = []
    stop = threading.Event()
    def drain():
        while not stop.is_set():
            try:
                frames.append(active.receive(.5))
            except socket.timeout:
                pass
            except (EOFError, OSError):
                break
    try:
        opening(slow, trace, "slow_reader", "slow_opening")
        opening(active, trace, "slow_reader", "active_opening")
        slow.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
        slow.send({"type": "subscribe", "symbol": "BTC-USD"})
        active.send({"type": "subscribe", "symbol": "BTC-USD"})
        collect(slow, trace, lambda f: kind(f) == "ack", scenario="slow_reader",
                step="slow_subscribe", waited_for="ack")
        collect(active, trace, lambda f: kind(f) == "ack", scenario="slow_reader",
                step="active_subscribe", waited_for="ack")
        assert len(fixture.command("status")["sessions"]) == 2, diagnostic(
            "slow_reader", "subscriptions", "two sessions", trace)
        reader = threading.Thread(target=drain, daemon=True)
        reader.start()
        fixture.command("flood", count=200000)
        deadline = time.monotonic() + 45
        peak = 0
        closed = False
        while time.monotonic() < deadline:
            status = fixture.command("status")
            sessions = status["sessions"]
            peak = max(peak, status["observed_peak_bytes"])
            closed = any(s["close_posted"] for s in sessions) or len(sessions) == 1
            if closed:
                break
            time.sleep(.1)
        fixture.command("flood_stop")
        stop.set()
        reader.join(timeout=2)
        trace.extend(frames[:50])
        assert closed and peak >= 16 * 1024 * 1024 - 512, diagnostic(
            "slow_reader", "write_limit", "16 MiB close", trace, closed=closed, peak_bytes=peak)
        assert sum(kind(f) == "trade" for f in frames) > 10, diagnostic(
            "slow_reader", "active_peer", "more than 10 trades", frames)
        time.sleep(.3)
        logs = list(fixture.log_dir.glob("*.log"))
        reasons = [line.split("reason=", 1)[1].split(" subscriptions=", 1)[0]
                   for path in [*logs, fixture.stderr_path]
                   for line in path.read_text(errors="replace").splitlines()
                   if "Sentinel client session closed:" in line and "reason=" in line]
        assert "write backlog exceeded" in reasons, diagnostic(
            "slow_reader", "close_reason", "write backlog exceeded", trace, reasons=reasons)
        return {"peak_bytes": peak, "active_frames": len(frames), "close_reasons": reasons}
    finally:
        try:
            fixture.command("flood_stop")
        except Exception:
            pass  # preserve the scenario failure while cleaning up
        stop.set()
        slow.close()
        active.close()


def disconnect_history(fixture, port, trace):
    first = Peer(port, fixture.cert)
    second = None
    try:
        opening(first, trace, "disconnect_history", "first_opening")
        # Put the retained 1s seam after the journal window. The request below
        # must enter FlowStore::buildWindow and hold m_flowReplayBusy.
        fixture.command("trade", start_ms=EPOCH + 2 * 3600000)
        fixture.command("watermark", at_ms=EPOCH + 2 * 3600000 + 10000)
        fixture.command("history_hold", enabled=True)
        request = {"type": "flow_history_request", "symbol": "BTC-USD",
                   "timeframe_ms": 1000, "end_time_ms": EPOCH + 120000, "limit": 121}
        first.send({**request, "req": 21})
        deadline = time.monotonic() + 5
        while True:
            status = fixture.command("status")
            if status["history_entered"] and status["flow_replay_busy"]:
                break
            if time.monotonic() > deadline:
                raise AssertionError(diagnostic("disconnect_history", "first_job",
                                                "history_entered and flow_replay_busy", trace,
                                                fixture_status=status))
            time.sleep(.02)

        second = Peer(port, fixture.cert)
        opening(second, trace, "disconnect_history", "second_opening")
        second.send({**request, "req": 22})
        busy = collect(second, trace, lambda f: kind(f) == "error" and f.get("req") == 22,
                       scenario="disconnect_history", step="second_busy",
                       waited_for="error req=22 (1s journal replay busy)")[-1]
        assert busy.get("context") == "flow_history_request" and "busy" in busy.get("message", ""), diagnostic(
            "disconnect_history", "second_busy", "1s journal replay busy", trace, reply=busy)

        first.close()
        deadline = time.monotonic() + 5
        while True:
            status = fixture.command("status")
            if len(status["sessions"]) == 1:
                break
            if time.monotonic() > deadline:
                raise AssertionError(diagnostic("disconnect_history", "first_disconnect",
                                                "one registered session", trace, fixture_status=status))
            time.sleep(.02)
        fixture.command("history_hold", enabled=False)
        deadline = time.monotonic() + 5
        while True:
            status = fixture.command("status")
            if not status["flow_replay_busy"]:
                break
            if time.monotonic() > deadline:
                raise AssertionError(diagnostic("disconnect_history", "flight_release",
                                                "flow_replay_busy=false", trace, fixture_status=status))
            time.sleep(.02)
        second.send({**request, "req": 23})
        reply_frame = collect(second, trace,
                              lambda f: f.get("req", f.get("header", {}).get("req")) == 23 and
                              kind(f) in ("flow_history_chunk", "error"),
                              scenario="disconnect_history", step="second_flow_history_request",
                              waited_for="flow_history_chunk req=23", timeout=10)[-1]
        assert kind(reply_frame) == "flow_history_chunk", diagnostic(
            "disconnect_history", "second_reply", "flow_history_chunk req=23", trace,
            reply=reply_frame)
        reply = reply_frame["header"]
        assert reply["status"] != "refused", diagnostic(
            "disconnect_history", "second_reply", "non-refused req=23", trace, reply=reply)
        return {"second_status": reply["status"], "first_disconnected": True,
                "server_wide_busy_observed": True}
    finally:
        fixture.command("history_hold", enabled=False)
        first.close()
        if second is not None:
            second.close()


def restart(fixture, binary, root, port, rest_port, trace):
    fixture.command("stop")
    fixture.command("start")
    peer = Peer(port, fixture.cert)
    try:
        opening(peer, trace, "restart", "listener_opening")
        quiet(peer, trace, "restart", "listener_quiet")
    finally:
        peer.close()
    cert_dir = fixture.home
    first_exit = fixture.close()
    assert first_exit == 0, diagnostic("restart", "first_process_exit", "exit=0", trace,
                                       exit_status=first_exit)
    other = Fixture(binary, root, port, rest_port, reuse=cert_dir)
    try:
        peer = Peer(port, other.cert)
        try:
            opening(peer, trace, "restart", "process_opening")
            quiet(peer, trace, "restart", "process_quiet")
            assert other.cert.read_bytes() == (cert_dir / "fixture.crt").read_bytes(), diagnostic(
                "restart", "certificate_reuse", "same certificate", trace)
        finally:
            peer.close()
        return other, {"listener_restarted": True, "process_restarted": True,
                       "first_exit_status": first_exit}
    except Exception:
        other.close()
        raise


def rest_recovery(fixture, port, rest_port, trace):
    peer = Peer(port, fixture.cert)
    try:
        opening(peer, trace, "rest_recovery")
        request = {"type": "candle_history_request", "symbol": "BTC-USD",
                   "timeframe_ms": 60000, "end_time_ms": 1730000040000, "limit": 1}
        peer.send(request)
        frames = collect(peer, trace, lambda f: kind(f) in ("candle_history_chunk", "error"),
                         scenario="rest_recovery", step="refusing_stub",
                         waited_for="candle_history_chunk or error")
        assert (kind(frames[-1]) == "error" and
                frames[-1].get("context") == "candle_history_request" and
                "fetch failed" in frames[-1].get("message", "")), diagnostic(
            "rest_recovery", "refusing_stub", "candle_history_request fetch error", trace,
            reply=frames[-1])
        stub = RestStub(rest_port, fixture.home)
        try:
            peer.send(request)
            stalled = collect(peer, trace, lambda f: kind(f) in ("candle_history_chunk", "error"),
                              scenario="rest_recovery", step="stalling_stub",
                              waited_for="candle_history_chunk or error")
            assert (kind(stalled[-1]) == "error" and
                    stalled[-1].get("context") == "candle_history_request" and
                    "fetch failed" in stalled[-1].get("message", "")), diagnostic(
                "rest_recovery", "stalling_stub", "candle_history_request fetch error", trace,
                reply=stalled[-1])
            stub.mode = "recover"
            peer.send(request)
            recovered = collect(peer, trace, lambda f: kind(f) in ("candle_history_chunk", "error"),
                                scenario="rest_recovery", step="recovered_stub",
                                waited_for="candle_history_chunk or error")
            assert kind(recovered[-1]) == "candle_history_chunk", diagnostic(
                "rest_recovery", "recovered_stub", "candle_history_chunk", trace)
            return {"initial": "refused", "stalled": "timeout", "recovered": True}
        finally:
            stub.close()
    finally:
        peer.close()


# Per-process identities that differ between any two runs, even of one build:
# trading_snapshot.epoch is a random instance id the client uses to detect a
# server restart. compare() masks these and nothing else.
PROCESS_IDENTITY = {"trading_snapshot": ("epoch",)}


def comparable(frame):
    fields = PROCESS_IDENTITY.get(kind(frame), ())
    return {key: ("<process>" if key in fields else value) for key, value in frame.items()}


def compare(a, b):
    left, right = json.loads(Path(a).read_text()), json.loads(Path(b).read_text())
    if set(left["scenarios"]) != set(right["scenarios"]):
        raise AssertionError("scenario sets differ")
    differences = []
    for name in left["scenarios"]:
        variable = {"frames", "types", "peak_bytes", "active_frames", "close_reasons"}
        stable = lambda result: {key: value for key, value in result.items() if key not in variable}
        if stable(left["scenarios"][name]) != stable(right["scenarios"][name]):
            raise AssertionError(f"{name}: scenario outcome changed")
        old = [comparable(f) for f in left["traces"][name]]
        new = [comparable(f) for f in right["traces"][name]]
        x, y = [kind(f) for f in old], [kind(f) for f in new]
        if x == y:
            if old != new:
                raise AssertionError(f"{name}: decoded frames changed")
            continue
        chunks = {"flow_history_chunk", "trade_history_chunk", "SHE1"}
        canonical = lambda frames: [json.dumps(f, sort_keys=True) for f in frames]
        for chunk in (False, True):
            before = canonical([f for f in old if (kind(f) in chunks) == chunk])
            after = canonical([f for f in new if (kind(f) in chunks) == chunk])
            if before != after:
                raise AssertionError(f"{name}: decoded {'chunk' if chunk else 'text'} frames changed")
        changed = [(i, a, b) for i, (a, b) in enumerate(zip(x, y)) if a != b]
        if len(x) != len(y):
            raise AssertionError(f"{name}: frame count changed")
        differences.append({"scenario": name, "order": changed})
    return {"comparison": "PASS", "order_differences": differences}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("run", "compare", "self-test"))
    parser.add_argument("files", nargs="*")
    parser.add_argument("--binary", type=Path)
    parser.add_argument("--base-commit", help="Revision used to build a binary outside a Git worktree")
    parser.add_argument("--port", type=int)
    parser.add_argument("--scratch-parent", type=Path, default=Path(tempfile.gettempdir()))
    args = parser.parse_args()
    if args.mode == "self-test":
        class FakePeer:
            def __init__(self, frames):
                self.frames = iter(frames)

            def receive(self, _timeout):
                try:
                    return next(self.frames)
                except StopIteration:
                    raise socket.timeout() from None

        bars = [{"type": "candle_bar_closed"} for _ in range(150)]
        trace = []
        collect(FakePeer([*bars, {"type": "trade_history_chunk"}]), trace,
                lambda frame: kind(frame) == "trade_history_chunk", scenario="self_test",
                step="more_than_100_live_frames", waited_for="trade_history_chunk", timeout=1)
        assert len(trace) == 151 and frame_counts(trace)["candle_bar_closed"] == 150
        trace = []
        try:
            collect(FakePeer(bars[:3]), trace, lambda _: False, scenario="self_test",
                    step="missing_reply", waited_for="trade_history_chunk", timeout=1)
        except AssertionError as error:
            message = str(error)
            assert all(part in message for part in ("scenario=self_test", "step=missing_reply",
                                                    "waited_for=trade_history_chunk",
                                                    "'candle_bar_closed': 3")), message
            assert len(trace) == 3
        else:
            raise AssertionError("missing reply accepted")
        def wire(chunks):
            data = b"".join(bytes([fin << 7 | opcode, len(part)]) + part
                            for fin, opcode, part in chunks)
            view = memoryview(data)
            def exact(count):
                nonlocal view
                part, view = bytes(view[:count]), view[count:]
                return part
            return exact
        header = json.dumps({"type": "flow_history_chunk", "req": 23, "status": "complete"}).encode()
        fhe1 = b"FHE1" + struct.pack("<I", len(header)) + header + b"\xce\x01"
        frame = read_message(wire([(0, 2, fhe1[:5]), (0, 9, b""), (0, 0, fhe1[5:40]),
                                   (1, 0, fhe1[40:])]))
        assert kind(frame) == "flow_history_chunk" and frame["header"]["req"] == 23, frame
        frame = read_message(wire([(0, 1, b'{"type":'), (1, 0, b'"ack"}')]))
        assert kind(frame) == "ack", frame
        try:
            read_message(wire([(1, 0, b"orphan")]))
        except ValueError:
            pass
        else:
            raise AssertionError("orphan continuation accepted")
        assert binary_commit(Path(__file__)) == subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=Path(__file__).resolve().parents[2], text=True).strip()
        assert binary_commit(Path(__file__), "explicit-revision") == "explicit-revision"
        for port in LIVE_PORTS:
            try:
                checked_port(port)
            except ValueError:
                pass
            else:
                raise AssertionError(port)
        with tempfile.TemporaryDirectory() as root:
            try:
                inside(root, Path(root).parent)
            except ValueError:
                pass
            else:
                raise AssertionError("outside path accepted")
            data = Path(root) / "data"
            data.mkdir()
            try:
                safe_scratch_parent(data)
            except ValueError:
                pass
            else:
                raise AssertionError("data parent accepted")
            a, b = Path(root) / "a.json", Path(root) / "b.json"
            text, chunk = {"type": "ack"}, {"header": {"type": "trade_history_chunk"}}
            a.write_text(json.dumps({"scenarios": {"mixed": {}}, "traces": {"mixed": [text, chunk]}}))
            b.write_text(json.dumps({"scenarios": {"mixed": {}}, "traces": {"mixed": [chunk, text]}}))
            assert len(compare(a, b)["order_differences"]) == 1
            snapshot = {"type": "trading_snapshot", "epoch": "aa", "reason": "connect"}
            a.write_text(json.dumps({"scenarios": {"mixed": {}}, "traces": {"mixed": [snapshot]}}))
            b.write_text(json.dumps({"scenarios": {"mixed": {}}, "traces": {"mixed": [
                {**snapshot, "epoch": "bb"}]}}))
            assert compare(a, b)["order_differences"] == []
            b.write_text(json.dumps({"scenarios": {"mixed": {}}, "traces": {"mixed": [
                {**snapshot, "epoch": "bb", "reason": "restart"}]}}))
            try:
                compare(a, b)
            except AssertionError:
                pass
            else:
                raise AssertionError("changed trading_snapshot reason accepted")
            b.write_text(json.dumps({"scenarios": {"mixed": {}}, "traces": {"mixed": [
                {"type": "error"}, chunk]}}))
            try:
                compare(a, b)
            except AssertionError:
                pass
            else:
                raise AssertionError("changed decoded frame accepted")
        print("isolation guards PASS")
        return
    if args.mode == "compare":
        if len(args.files) != 2:
            parser.error("compare needs two summary files")
        print(json.dumps(compare(*args.files), indent=2))
        return
    binary = args.binary
    if binary is None:
        binary = Path(__file__).resolve().parents[2] / "build/mac-clang/tests/servermodel/candle_fixture_server"
    binary = binary.resolve(strict=True)
    revision = binary_commit(binary, args.base_commit)
    port = checked_port(args.port) if args.port else allocated_port()
    rest_port = allocated_port()
    while rest_port == port:
        rest_port = allocated_port()
    root = Path(tempfile.mkdtemp(prefix="sentinel-stream-scenario-",
                                dir=safe_scratch_parent(args.scratch_parent))).resolve()
    fixture = None
    summary = {"base_commit": revision, "binary": str(binary), "scratch": str(root),
               "ports": {"stream": port, "rest": rest_port}, "scenarios": {},
               "traces": {}, "counters": {}, "exit_status": None}
    try:
        fixture = Fixture(binary, root, port, rest_port)
        for name, run in (("mixed", lambda t: mixed(fixture, port, t)),
                          ("slow_reader", lambda t: slow_reader(fixture, port, t)),
                          ("disconnect_history", lambda t: disconnect_history(fixture, port, t)),
                          ("rest_recovery", lambda t: rest_recovery(fixture, port, rest_port, t))):
            trace = []
            summary["traces"][name] = trace
            try:
                summary["scenarios"][name] = run(trace)
            except Exception as error:
                summary["scenarios"][name] = {"error": str(error), "counts": frame_counts(trace)}
                raise RuntimeError(f"scenario={name} {error}") from error
            summary["counters"][name] = {key: value for key, value in summary["scenarios"][name].items()
                                          if isinstance(value, (int, float)) and not isinstance(value, bool)}
        trace = []
        summary["traces"]["restart"] = trace
        try:
            fixture, result = restart(fixture, binary, root, port, rest_port, trace)
        except Exception as error:
            summary["scenarios"]["restart"] = {"error": str(error), "counts": frame_counts(trace)}
            raise RuntimeError(f"scenario=restart {error}") from error
        summary["scenarios"]["restart"] = result
        summary["traces"]["restart"] = trace
        summary["exit_status"] = fixture.close()
        summary["process_exits"] = [result["first_exit_status"], summary["exit_status"]]
        fixture = None
        assert summary["exit_status"] == 0
    except Exception as exc:
        summary["error"] = repr(exc)
        raise
    finally:
        if fixture is not None:
            summary["exit_status"] = fixture.close()
        summary["logs"] = [str(path) for path in sorted(root.glob("logs-*/*.log"))]
        summary["logs"] += [str(path) for path in sorted(root.glob("fixture-*.stderr"))]
        summary["close_reasons"] = {
            str(path): [line.split("reason=", 1)[1].split(" subscriptions=", 1)[0]
                        for line in Path(path).read_text(errors="replace").splitlines()
                        if "Sentinel client session closed:" in line and "reason=" in line]
            for path in summary["logs"]}
        destination = inside(root, root / "summary.json")
        destination.write_text(json.dumps(summary, indent=2) + "\n")
        print(json.dumps({"summary": str(destination), "scenarios": summary["scenarios"],
                          "error": summary.get("error")}, indent=2), flush=True)


if __name__ == "__main__":
    main()
