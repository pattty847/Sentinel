#!/usr/bin/env python3
"""Native, opt-in TLS/WebSocket scenario trace for candle_fixture_server.

Run from a built worktree. Each run owns a new scratch root; no live service,
provider, data directory, or deployment tool is consulted.

Plan W-0338 section 6 rows: what a real process asserts here, and the
in-process test that holds each stronger guarantee.
- On-strand text vs chunk order (the landing-8 change): `mixed` sends text and
  chunk requests back to back; compare() reports text/chunk moves and checks
  each class's own order. Same-turn order: section 6 new test 1 (in-process).
- Flow batch results and refusals in `starts` order: `mixed` chunk_request
  (7 starts, chunk first, Busy refusals 4..6). A separate refused request
  passing a blocked worker: FlowChunkWire.OrderedRepliesIncludeBudgetRefusalsAndRunOffExecutor.
- Raw live: `queue_drop` sees the queued raw frames contiguous directly behind
  the in-flight front in a stalled real queue; `mixed` sees one column per
  publish. FIFO among raw siblings queued together and front preservation:
  RecordingServerStop.MixedWritesKeepFrontAndReleaseEachReservationOnce.
- Flow availability: `mixed` sees no flow_bar between the subscribe and the
  availability notice. Availability before adoption-triggered traffic:
  FlowChunkWire.AvailabilityPrecedesSealAdoptionAndLiveFrame.
- Replay: `mixed` sees replay bars, then flow_live_ready (one bar per bucket),
  then a live bar; replay bytes are zero at rest. Updates coalesced during a
  replay: FlowLive.ReplayCoalescesUpdatesBehindBarrierAndUnsubscribeCancelsQueue.
- Unsubscribe and replacement: `queue_drop` never receives the queued frames
  of an unsubscribed or replaced flow view, nor queued raw frames still queued
  when the raw unsubscribe lands, and does receive the in-flight front. Raw
  unsubscribe in every case: ChunkWire.LiveMultiSymbolReplaceUnsubscribeCapAndTeardown.
- Budgets: `mixed` and `queue_drop` read zero chunk jobs/bytes, raw bytes and
  pending bytes at rest. Each reservation released exactly once:
  RecordingServerStop.MixedWritesKeepFrontAndReleaseEachReservationOnce,
  FlowChunkWire.FailedAdmissionRefundsOnlyItsOwnReservation.
- Close at 16 MiB ordinary bytes: `slow_reader` (and
  CandleWireLimits.StalledReaderHitsWriteBytesWithExecutorDraining). The 2049th
  queued model event: CandleWire.ModelEventLimitClosesOn2049thPost.
- Close keeps the in-flight buffer, releases the tail, late callbacks cannot
  restart delivery: FlowChunkWire.FailedAdmissionRefundsOnlyItsOwnReservation,
  RecordingServerStop.SessionPrioritizesRawLiveAndReleasesSlotOnBeginClose.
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
HOUR = 3600000
HMC2_MIN = 946684800000  # recording::kHmc2MinMs, the seeded HMC2 minutes
LIVE_PORTS = {8080, 8090, 8091, 17100, 17190}
SCENARIOS = ("mixed", "slow_reader", "queue_drop", "disconnect_history", "rest_recovery", "restart")
CHUNK_KINDS = {"flow_history_chunk", "trade_history_chunk", "SHE1", "SCK1"}
RAW_KINDS = {"SHE1-live"}


def checked_port(port):
    if port in LIVE_PORTS or not 1024 < port < 65536:
        raise ValueError(f"refused port {port}")
    return port


def inside(root, path):
    root, path = Path(root).resolve(), Path(path).resolve()
    if path != root and root not in path.parents:
        raise ValueError(f"outside scratch root: {path}")
    return path


def reusable_tls(root, directory):
    directory = inside(root, directory)
    for name in ("fixture.crt", "fixture.key"):
        if (directory / name).is_symlink() or not (directory / name).is_file():
            raise ValueError(f"unsafe reused certificate file: {name}")
        inside(root, directory / name)
    return directory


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


def names(body, offset, count):
    result = []
    for _ in range(count):
        length = body[offset]
        result.append(body[offset + 1:offset + 1 + length].decode())
        offset += 1 + length
    return result, offset


def decode(opcode, body):
    if opcode == 1:
        return json.loads(body)
    digest = hashlib.sha256(body).hexdigest()
    if body[:4] == b"SHE1":
        req = struct.unpack_from("<Q", body, 6)[0]
        if body[14:18] == b"SCK1":  # sealed flow chunk (protocol/ChunkFrame.cpp)
            kind = body[20]
            (instrument, channel), offset = names(body, 22, 2)
            level, step, start = struct.unpack_from("<qQq", body, offset)
            result = {"wire": "SCK1", "req": req, "chunk_kind": kind, "instrument": instrument,
                      "channel": channel, "level_ms": level, "start_ms": start}
            offset += 24
        elif body[14:18] == b"SHC1":  # heatmap chunk or raw live column
            kind = body[20]  # error frames carry no sealed byte (heatmap/ChunkCodec.cpp)
            (symbol, source), offset = names(body, 21 if kind == 4 else 22, 2)
            level, start = struct.unpack_from("<qq", body, offset)
            result = {"wire": "SHE1-live" if kind == 2 else "SHE1", "req": req, "chunk_kind": kind,
                      "symbol": symbol, "source": source, "level_ms": level, "start_ms": start}
            offset += 16
        else:
            raise ValueError("invalid chunk envelope")
        if kind == 4:
            result["error_code"] = struct.unpack_from("<H", body, offset)[0]
            result["message"] = names(body, offset + 2, 1)[0][0]
        result.update(bytes=len(body), sha256=digest)
        return result
    if body[:4] in (b"FHE1", b"TRD1", b"TCH1", b"HMC1"):
        length = struct.unpack_from("<I", body, 4)[0]
        if length > 16384 or 8 + length > len(body):
            raise ValueError("invalid binary header")
        return {"wire": body[:4].decode(), "bytes": len(body), "sha256": digest,
                "header": json.loads(body[8:8 + length])}
    return {"wire": body[:4].hex(), "bytes": len(body), "sha256": digest}


class FrameParser:
    """Incremental server-to-client WebSocket parser. Bytes stay buffered across
    read timeouts. Beast auto-fragments large writes, so a message's type is its
    first fragment's opcode. Pings are answered by the caller (pongs list)."""

    def __init__(self):
        self.buffer = b""
        self.parts = []
        self.opcode = None
        self.pongs = []

    def feed(self, data):
        self.buffer += data

    def next(self):
        """Return (opcode, payload) for one complete message, or None."""
        while True:
            if len(self.buffer) < 2:
                return None
            a, b = self.buffer[0], self.buffer[1]
            n, at = b & 127, 2
            if n == 126:
                if len(self.buffer) < 4:
                    return None
                n, at = struct.unpack_from("!H", self.buffer, 2)[0], 4
            elif n == 127:
                if len(self.buffer) < 10:
                    return None
                n, at = struct.unpack_from("!Q", self.buffer, 2)[0], 10
            if b & 128 or a & 0x70 or n > 64 * 1024 * 1024:
                raise ValueError("bad server WebSocket frame")
            if len(self.buffer) < at + n:
                return None
            payload, self.buffer = self.buffer[at:at + n], self.buffer[at + n:]
            fin, opcode = a & 128, a & 15
            if opcode >= 8:
                if not fin or n > 125:
                    raise ValueError("fragmented or oversize control frame")
                if opcode == 8:
                    if n == 1:
                        raise ValueError("invalid close payload")
                    code = struct.unpack("!H", payload[:2])[0] if n else 1005
                    if n and not (1000 <= code <= 4999) or code in (1004, 1005, 1006, 1015) and n:
                        raise ValueError(f"invalid close code {code}")
                    return 8, {"close": code, "reason": payload[2:].decode()}
                if opcode == 9:
                    self.pongs.append(payload)
                elif opcode != 10:
                    raise ValueError(f"unexpected WebSocket opcode {opcode}")
                continue
            if opcode == 0:
                if self.opcode is None:
                    raise ValueError("continuation frame without a message start")
            elif opcode in (1, 2):
                if self.opcode is not None:
                    raise ValueError("new message inside a fragmented message")
                self.opcode = opcode
            else:
                raise ValueError(f"unexpected WebSocket opcode {opcode}")
            self.parts.append(payload)
            if fin:
                message, self.parts, kind, self.opcode = b"".join(self.parts), [], self.opcode, None
                return kind, message


def masked(opcode, payload):
    mask = os.urandom(4)
    prefix = bytes([0x80 | opcode])
    if len(payload) < 126:
        prefix += bytes([0x80 | len(payload)])
    else:
        prefix += bytes([0xfe]) + struct.pack("!H", len(payload))
    return prefix + mask + bytes(v ^ mask[i % 4] for i, v in enumerate(payload))


class Peer:
    def __init__(self, port, certificate):
        context = ssl.create_default_context(cafile=str(certificate))
        self.sock = context.wrap_socket(socket.create_connection(("127.0.0.1", port), 3),
                                        server_hostname="localhost")
        self.sock.settimeout(3)
        self.parser = FrameParser()
        self.hashes = []  # sha256 of every message payload, in arrival order
        nonce = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall((f"GET / HTTP/1.1\r\nHost: localhost:{port}\r\nUpgrade: websocket\r\n"
                           f"Connection: Upgrade\r\nSec-WebSocket-Key: {nonce}\r\n"
                           "Sec-WebSocket-Version: 13\r\n\r\n").encode())
        header = b""
        while b"\r\n\r\n" not in header:
            part = self.sock.recv(1)
            if not part:
                raise EOFError("socket closed during handshake")
            header += part
            if len(header) > 8192:
                raise ValueError("oversize WebSocket handshake")
        if b" 101 " not in header:
            raise ValueError(header.decode(errors="replace"))
        self.port = self.sock.getsockname()[1]

    def send(self, item):
        self.sock.sendall(masked(1, json.dumps(item, separators=(",", ":")).encode()))

    def receive(self, timeout=3):
        deadline = time.monotonic() + timeout
        while True:
            message = self.parser.next()
            while self.parser.pongs:
                self.sock.sendall(masked(10, self.parser.pongs.pop(0)))
            if message:
                opcode, payload = message
                if opcode == 8:
                    return payload
                self.hashes.append(hashlib.sha256(payload).hexdigest())
                return decode(opcode, payload)
            self.sock.settimeout(max(.001, deadline - time.monotonic()))
            data = self.sock.recv(65536)  # socket.timeout keeps parser state
            if not data:
                raise EOFError("socket closed")
            self.parser.feed(data)

    def close(self):
        self.sock.close()


class Fixture:
    def __init__(self, binary, root, port, rest_port, reuse=None):
        command = [str(binary), "--controlled", "--scratch-root", str(root),
                   "--port", str(port), "--rest-port", str(rest_port)]
        if reuse:
            command += ["--reuse-cert", str(reusable_tls(root, reuse))]
        log_dir = inside(root, root / f"logs-{time.time_ns()}")
        log_dir.mkdir()
        self.log_dir = log_dir
        env = {key: value for key, value in os.environ.items() if not key.startswith("SENTINEL_")}
        env["SENTINEL_LOG_DIR"] = str(log_dir)
        self.stderr_path = inside(root, root / f"fixture-{time.time_ns()}.stderr")
        self.proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=self.stderr_path.open("wb"),
                                     cwd=root, env=env, text=True, bufsize=1)
        self.ready = self.line(30)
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

    def queue(self, peer):
        return self.command("queue", peer_port=peer.port)["queue"]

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


def kind(frame):
    return frame.get("type") or frame.get("header", {}).get("type") or frame.get("wire")


def frame_counts(frames):
    return dict(sorted(Counter(kind(frame) for frame in frames).items()))


def diagnostic(scenario, step, waited_for, trace, **state):
    return (f"scenario={scenario} step={step} waited_for={waited_for} "
            f"counts={frame_counts(trace)} state={state} last={trace[-3:]}")


def check(condition, scenario, step, expected, trace, **state):
    if not condition:
        raise AssertionError(diagnostic(scenario, step, expected, trace, **state))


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


def poll(read, predicate, *, scenario, step, waited_for, trace, timeout=5, interval=.02):
    deadline = time.monotonic() + timeout
    while True:
        value = read()
        if predicate(value):
            return value
        if time.monotonic() > deadline:
            raise AssertionError(diagnostic(scenario, step, waited_for, trace, last_value=value))
        time.sleep(interval)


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
    check(any(kind(f) == "server_config" for f in frames), scenario, step, "server_config", trace)
    return frames


def at_rest(fixture, peer, trace, scenario, step, **expected):
    """Every per-session budget back to zero once the queue drains."""
    def drained(q):
        return (not q["items"] and q["pending_bytes"] == 0 and q["chunk_jobs"] == 0 and
                q["chunk_bytes"] == 0 and q["raw_bytes"] == 0 and
                not any(q["replay_bytes"].values()) and
                all(q[key] == value for key, value in expected.items()))
    return poll(lambda: fixture.queue(peer), drained, scenario=scenario, step=step,
                waited_for=f"empty queue, zero budgets {expected}", trace=trace)


def flow_sub(frame, sub):
    return frame.get("sub") == sub


def selected(frame, selection):
    return kind(frame) == "candle_live_selected" and frame["selection"] == selection


def mixed(fixture, port, trace):
    scenario = "mixed"
    peer = Peer(port, fixture.cert)
    def wait(until, step, waited_for, timeout=5):
        return collect(peer, trace, until, scenario=scenario, step=step, waited_for=waited_for,
                       timeout=timeout)
    try:
        opening(peer, trace, scenario)
        peer.send({"type": "subscribe", "symbol": "BTC-USD"})
        wait(lambda f: kind(f) == "ack", "subscribe", "ack")
        fixture.command("book")
        # Hour zero is sealed in the fixture. Populate the unsealed hour
        # with trades and their watermark in one turn for live replay.
        fixture.command("trade", count=3, start_ms=EPOCH + HOUR + 80000,
                        watermark_ms=EPOCH + HOUR + 90000)
        fixture.command("fence")
        wait(lambda _: sum(kind(f) == "trade" for f in trace) == 3, "model_events", "three trades")
        # Coarse live admission requires the first availability push to be adopted.
        mark = len(trace)
        peer.send({"type": "chunk_availability_subscribe", "instruments": ["coinbase:BTC-USD"]})
        wait(lambda f: kind(f) == "chunk_availability", "availability", "chunk_availability")
        peer.send({"type": "flow_live_subscribe", "sub": 1, "symbol": "BTC-USD", "timeframe_ms": 60000})
        frames = wait(lambda f: kind(f) == "flow_live_ready", "flow_replay", "flow_live_ready")
        ready = frames[-1]
        replay = [f for f in frames if kind(f) == "flow_bar" and flow_sub(f, 1)]
        check(ready["buckets"] >= 1 and len(replay) == ready["buckets"], scenario, "flow_replay",
              "replay bars (>=1) before flow_live_ready, one per bucket", trace, ready=ready,
              replay=len(replay))
        peer.send({"type": "candle_live_select", "symbol": "BTC-USD", "timeframe_ms": 60000,
                   "selection": 1})
        wait(lambda f: kind(f) == "candle_live_selected", "select_candle", "candle_live_selected")
        fixture.command("trade", count=2, start_ms=EPOCH + HOUR + 95000,
                        watermark_ms=EPOCH + HOUR + 100000)
        wait(lambda f: kind(f) == "flow_bar" and flow_sub(f, 1), "flow_live", "live flow_bar after ready")

        # Flow batch: 7 starts, 4 admitted (kMaxChunkJobs), 3 Busy; replies in starts order.
        starts = [EPOCH + n * HOUR for n in range(7)]
        peer.send({"type": "chunk_request", "req": 31, "instrument": "coinbase:BTC-USD",
                   "channel": "flow.rows", "level_ms": 60000, "price_step": 1, "starts": starts})
        wait(lambda _: sum(kind(f) == "SCK1" and f["req"] == 31 for f in trace) == 7,
             "flow_chunk_batch", "seven SCK1 req=31")
        batch = [f for f in trace if kind(f) == "SCK1" and f["req"] == 31]
        check([f["start_ms"] for f in batch] == starts and batch[0]["chunk_kind"] == 1 and
              all(f["chunk_kind"] == 4 and f["error_code"] == 3 for f in batch[4:]),
              scenario, "flow_chunk_batch", "starts order, chunk first, Busy refusals 4..6", trace,
              batch=[(f["start_ms"], f["chunk_kind"], f.get("error_code")) for f in batch])

        # Subsequent live frames follow the availability that established ownership.
        fixture.command("trade", count=1, start_ms=EPOCH + 2 * HOUR + 1000,
                        watermark_ms=EPOCH + 2 * HOUR + 5000)
        wait(lambda f: kind(f) == "flow_bar" and flow_sub(f, 1) and
             f["bucket_start_ms"] == EPOCH + 2 * HOUR, "availability", "flow_bar after availability")
        types = [kind(f) for f in trace[mark:]]
        check("flow_bar" not in types[:types.index("chunk_availability")], scenario, "availability",
              "no flow_bar between subscribe and availability", trace, types=types)

        # Served heatmap chunk (seeded HMC2), one start per request: the
        # heatmap path has no cross-start order.
        peer.send({"type": "heatmap_chunk_request", "req": 3, "symbol": "BTC-USD", "source": "hmc2.deep",
                   "level_ms": 60000, "starts": [HMC2_MIN]})
        served = wait(lambda f: kind(f) == "SHE1" and f["req"] == 3, "heatmap_chunk", "SHE1 req=3")[-1]
        check(served["chunk_kind"] == 1 and served["start_ms"] == HMC2_MIN, scenario, "heatmap_chunk",
              "served heatmap chunk", trace, reply=served)
        # Text/chunk contention: each pair is sent back to back. Their
        # relative order is the landing-8 change; compare() reports it.
        for n in range(3):
            peer.send({"type": "heatmap_chunk_request", "req": 50 + n, "symbol": "BTC-USD",
                       "source": "hmc2.near", "level_ms": 60000, "starts": [HMC2_MIN]})
            peer.send({"type": "candle_live_select", "symbol": "BTC-USD", "timeframe_ms": 60000,
                       "selection": 10 + n})
            wait(lambda _: any(kind(f) == "SHE1" and f["req"] == 50 + n for f in trace) and
                 any(selected(f, 10 + n) for f in trace), "contention", f"pair {n}")
        selections = [f["selection"] for f in trace if kind(f) == "candle_live_selected"]
        check(selections == [1, 10, 11, 12], scenario, "contention", "text replies in request order",
              trace, selections=selections)

        # Raw live: one LiveColumn per publish, in publish order.
        peer.send({"type": "heatmap_live_subscribe", "sub": 41, "symbol": "BTC-USD",
                   "sources": ["hmc2.near"], "since_ms": 0})
        for observed in (1000, 2000):
            fixture.command("raw_publish", minute=3, observed_ms=observed)
            wait(lambda _: sum(kind(f) == "SHE1-live" for f in trace) == observed // 1000,
                 "raw_live", f"raw frame {observed // 1000}")
        live = [f for f in trace if kind(f) == "SHE1-live"]
        check(all(f["req"] == 41 and f["source"] == "hmc2.near" for f in live) and
              live[0]["sha256"] != live[1]["sha256"], scenario, "raw_live", "two distinct sub 41 frames",
              trace, live=live)

        peer.send({"type": "flow_history_request", "req": 2, "symbol": "BTC-USD",
                   "timeframe_ms": 60000, "end_time_ms": EPOCH + 60000, "limit": 1})
        wait(lambda f: kind(f) == "flow_history_chunk", "flow_history_request", "flow_history_chunk", 10)
        peer.send({"type": "trade_history_request", "req": 4, "symbol": "BTC-USD",
                   "start_ms": EPOCH, "end_ms": EPOCH + 120000})
        wait(lambda f: kind(f) == "trade_history_chunk", "trade_history_request", "trade_history_chunk", 10)
        if not any(kind(f) == "heatmap_availability" for f in trace):
            wait(lambda f: kind(f) == "heatmap_availability", "heatmap_availability", "heatmap_availability")
        for notice in (f for f in trace if kind(f) == "heatmap_availability"):
            check(availability_stable(notice) == SEEDED_AVAILABILITY, scenario, "heatmap_availability",
                  "seeded coverage for both sources", trace, notice=availability_stable(notice))
        types = [kind(f) for f in trace]
        check(types.index("ack") < types.index("snapshot"), scenario, "subscribe_order",
              "ack before snapshot", trace)
        at_rest(fixture, peer, trace, scenario, "accounting", raw_views=1, flow_views=1)
        return {"frames": len(trace), "types": types, "replay_buckets": ready["buckets"],
                "flow_batch": [[f["start_ms"], f["chunk_kind"], f.get("error_code")] for f in batch]}
    finally:
        peer.close()


def slow_reader(fixture, port, trace):
    scenario = "slow_reader"
    slow = Peer(port, fixture.cert)
    active = Peer(port, fixture.cert)
    frames, failures = [], []
    stop = threading.Event()
    def drain():
        while not stop.is_set():
            try:
                frames.append(active.receive(.5))
            except socket.timeout:
                pass
            except Exception as error:  # surfaced after join
                failures.append(repr(error))
                break
    try:
        opening(slow, trace, scenario, "slow_opening")
        opening(active, trace, scenario, "active_opening")
        slow.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
        for peer in (slow, active):
            peer.send({"type": "subscribe", "symbol": "BTC-USD"})
            collect(peer, trace, lambda f: kind(f) == "ack", scenario=scenario,
                    step="subscribe", waited_for="ack")
        check(len(fixture.command("status")["sessions"]) == 2, scenario, "subscriptions",
              "two sessions", trace)
        reader = threading.Thread(target=drain, daemon=True)
        reader.start()
        fixture.command("flood", count=200000)
        status = poll(lambda: fixture.command("status"),
                      lambda s: any(x["close_posted"] for x in s["sessions"]) or len(s["sessions"]) == 1,
                      scenario=scenario, step="write_limit", waited_for="slow client close",
                      trace=trace, timeout=45, interval=.1)
        fixture.command("flood_stop")
        peak = status["observed_peak_bytes"]
        check(peak >= 16 * 1024 * 1024 - 512, scenario, "write_limit", "16 MiB close", trace,
              peak_bytes=peak)
        # The active client still receives after the slow client's close.
        fixture.command("trade", count=1, price=123456.0, start_ms=EPOCH + 10 * HOUR)
        poll(lambda: failures or [f for f in frames if f.get("price") == 123456.0], bool,
             scenario=scenario, step="active_after_close", waited_for="marker trade",
             trace=trace, timeout=5)
        stop.set()
        reader.join(timeout=2)
        check(not failures and not reader.is_alive(), scenario, "active_peer", "reader healthy",
              trace, failures=failures)
        check(sum(kind(f) == "trade" for f in frames) > 10, scenario, "active_peer",
              "more than 10 trades", frames)
        trace.extend(frames[:50])
        time.sleep(.3)
        reasons = close_reasons([*fixture.log_dir.glob("*.log"), fixture.stderr_path])
        check("write backlog exceeded" in reasons, scenario, "close_reason", "write backlog exceeded",
              trace, reasons=reasons)
        return {"peak_bytes": peak, "active_frames": len(frames), "close_reasons": reasons,
                "marker_after_close": True}
    finally:
        try:
            fixture.command("flood_stop")
        except Exception:
            pass  # preserve the scenario failure while cleaning up
        stop.set()
        slow.close()
        active.close()


def queue_drop(fixture, port, trace):
    """Stall one real socket, then unsubscribe and replace with frames queued
    behind the in-flight write. The trace is flood-timed, so only the result
    (booleans) takes part in compare()."""
    scenario = "queue_drop"
    peer = Peer(port, fixture.cert)
    seen = []
    def wait(until, step, waited_for, timeout=5):
        return collect(peer, seen, until, scenario=scenario, step=step, waited_for=waited_for,
                       timeout=timeout)
    try:
        opening(peer, seen, scenario)
        peer.send({"type": "subscribe", "symbol": "BTC-USD"})
        wait(lambda f: kind(f) == "ack", "subscribe", "ack")
        peer.send({"type": "chunk_availability_subscribe", "instruments": ["coinbase:BTC-USD"]})
        wait(lambda f: kind(f) == "chunk_availability", "availability", "chunk_availability")
        for sub in (5, 6):
            peer.send({"type": "flow_live_subscribe", "sub": sub, "symbol": "BTC-USD", "timeframe_ms": 60000})
            wait(lambda f: kind(f) == "flow_live_ready" and flow_sub(f, sub), "flow_subscribe",
                 f"flow_live_ready sub {sub}")
        peer.send({"type": "heatmap_live_subscribe", "sub": 42, "symbol": "BTC-USD",
                   "sources": ["hmc2.near"], "since_ms": 0})
        peer.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
        # Inside the gridded day, with the feed clock advancing, so flow ticks
        # queue flow_bar frames for both views behind the stalled write.
        fixture.command("flood", count=200000, start_ms=EPOCH + 11 * HOUR, step_ms=1, watermark=True)
        published = [0]
        def stalled():
            published[0] += 1
            fixture.command("raw_publish", minute=4, observed_ms=1000 + published[0])
            q = fixture.queue(peer)
            queued = q["items"][1:]
            return q, {key: sum(1 for item in queued if test(item)) for key, test in (
                ("flow5", lambda i: i["flow_sub"] == 5), ("flow6", lambda i: i["flow_sub"] == 6),
                ("raw", lambda i: i["raw"]))}
        q, _ = poll(stalled, lambda r: r[0]["pending_bytes"] >= 512 * 1024 and min(r[1].values()) >= 1,
                         scenario=scenario, step="stall", waited_for="queued flow 5, flow 6 and raw frames",
                         trace=seen, timeout=30, interval=.2)
        fixture.command("flood_stop")
        # The stall snapshot holds at least one queued raw frame (poll above).
        items = q["items"]
        raw_at = [n for n, item in enumerate(items) if item["raw"] and n]
        check(raw_at and raw_at == list(range(1, len(raw_at) + 1)), scenario, "raw_position",
              "queued raw frames contiguous directly behind the in-flight front", seen, raw_at=raw_at)
        peer.send({"type": "flow_live_unsubscribe", "sub": 5})
        peer.send({"type": "flow_live_subscribe", "sub": 6, "symbol": "BTC-USD", "timeframe_ms": 300000})
        peer.send({"type": "heatmap_live_unsubscribe", "symbol": "BTC-USD"})
        peer.send({"type": "candle_live_select", "symbol": "BTC-USD", "timeframe_ms": 60000,
                   "selection": 99})
        # Still stalled, the cancellations are handled; the frames they cancel
        # stay in the queue until they reach the front, then are skipped.
        after = poll(lambda: fixture.queue(peer), lambda q: q["raw_views"] == 0 and q["flow_views"] == 1,
                     scenario=scenario, step="cancel", waited_for="cancellations handled", trace=seen)
        cancelled = {label: {item["sha256"] for item in after["items"][1:] if test(item)} for label, test in (
            ("unsubscribed", lambda i: i["flow_sub"] == 5),
            ("replaced", lambda i: i["flow_sub"] == 6 and i["flow_tf"] == 60000),
            ("raw", lambda i: i["raw"]))}
        # Raw frames sit directly behind the front, so the slow kernel drain
        # often sends them before the unsubscribe lands; they are checked only
        # when still queued (see the module docstring).
        check(cancelled["unsubscribed"] and cancelled["replaced"], scenario, "cancel",
              "queued frames for the unsubscribed and the replaced flow view", seen,
              counts={k: len(v) for k, v in cancelled.items()})
        dropped = set().union(*cancelled.values())
        start = len(peer.hashes)
        wait(lambda f: selected(f, 99), "resume", "fence reply", timeout=30)
        received = set(peer.hashes[start:])
        replaced = lambda f: kind(f) == "flow_live_ready" and flow_sub(f, 6)
        if sum(map(replaced, seen)) < 2:  # the first view's ready came before the stall
            wait(replaced, "replacement", "flow_live_ready for the replacement view")
        check(after["items"][0]["sha256"] in received, scenario, "in_flight", "in-flight front delivered", seen)
        check(not dropped & received, scenario, "dropped", "queued frames of cancelled views dropped",
              seen, delivered=[(n, i) for n, i in enumerate(after["items"]) if i["sha256"] in dropped & received])
        at_rest(fixture, peer, seen, scenario, "accounting", raw_views=0, flow_views=1)
        trace.extend(f for f in seen[:3] if kind(f) in ("server_config", "trading_snapshot", "ack"))
        return {"raw_behind_front": True, "in_flight_delivered": True, "cancelled_frames_dropped": True,
                "queued_dropped": len(dropped), "queued_items": len(items),
                "pending_bytes_at_stall": q["pending_bytes"]}
    finally:
        try:
            fixture.command("flood_stop")
        except Exception:
            pass
        peer.close()


def disconnect_history(fixture, port, trace):
    scenario = "disconnect_history"
    first = Peer(port, fixture.cert)
    second = None
    status = lambda: fixture.command("status")
    try:
        opening(first, trace, scenario, "first_opening")
        # Put the retained 1s seam after the journal window. The request below
        # must enter FlowStore::buildWindow and hold m_flowReplayBusy.
        fixture.command("trade", start_ms=EPOCH + 2 * HOUR)
        fixture.command("watermark", at_ms=EPOCH + 2 * HOUR + 10000)
        fixture.command("history_hold", enabled=True)
        request = {"type": "flow_history_request", "symbol": "BTC-USD",
                   "timeframe_ms": 1000, "end_time_ms": EPOCH + 120000, "limit": 121}
        first.send({**request, "req": 21})
        poll(status, lambda s: s["history_entered"] and s["flow_replay_busy"], scenario=scenario,
             step="first_job", waited_for="history_entered and flow_replay_busy", trace=trace)
        second = Peer(port, fixture.cert)
        opening(second, trace, scenario, "second_opening")
        second.send({**request, "req": 22})
        busy = collect(second, trace, lambda f: kind(f) == "error" and f.get("req") == 22,
                       scenario=scenario, step="second_busy",
                       waited_for="error req=22 (1s journal replay busy)")[-1]
        check(busy.get("context") == "flow_history_request" and "busy" in busy.get("message", ""),
              scenario, "second_busy", "1s journal replay busy", trace, reply=busy)
        first.close()
        poll(status, lambda s: len(s["sessions"]) == 1, scenario=scenario, step="first_disconnect",
             waited_for="one registered session", trace=trace)
        fixture.command("history_hold", enabled=False)
        poll(status, lambda s: not s["flow_replay_busy"], scenario=scenario, step="flight_release",
             waited_for="flow_replay_busy=false", trace=trace)
        second.send({**request, "req": 23})
        reply_frame = collect(second, trace,
                              lambda f: f.get("req", f.get("header", {}).get("req")) == 23 and
                              kind(f) in ("flow_history_chunk", "error"),
                              scenario=scenario, step="second_flow_history_request",
                              waited_for="flow_history_chunk req=23", timeout=10)[-1]
        check(kind(reply_frame) == "flow_history_chunk" and reply_frame["header"]["status"] != "refused",
              scenario, "second_reply", "non-refused flow_history_chunk req=23", trace, reply=reply_frame)
        return {"second_status": reply_frame["header"]["status"], "first_disconnected": True,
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
    check(first_exit == 0, "restart", "first_process_exit", "exit=0", trace, exit_status=first_exit)
    other = Fixture(binary, root, port, rest_port, reuse=cert_dir)
    try:
        peer = Peer(port, other.cert)
        try:
            opening(peer, trace, "restart", "process_opening")
            quiet(peer, trace, "restart", "process_quiet")
            check(other.cert.read_bytes() == (cert_dir / "fixture.crt").read_bytes(), "restart",
                  "certificate_reuse", "same certificate", trace)
        finally:
            peer.close()
        return other, {"listener_restarted": True, "process_restarted": True,
                       "first_exit_status": first_exit}
    except Exception:
        other.close()
        raise


def rest_recovery(fixture, port, rest_port, trace):
    scenario = "rest_recovery"
    peer = Peer(port, fixture.cert)
    request = {"type": "candle_history_request", "symbol": "BTC-USD",
               "timeframe_ms": 60000, "end_time_ms": 1730000040000, "limit": 1}
    def ask(step, expected_kind):
        peer.send(request)
        reply = collect(peer, trace, lambda f: kind(f) in ("candle_history_chunk", "error"),
                        scenario=scenario, step=step, waited_for="candle_history_chunk or error")[-1]
        check(kind(reply) == expected_kind and (expected_kind != "error" or (
            reply.get("context") == "candle_history_request" and "fetch failed" in reply.get("message", ""))),
            scenario, step, expected_kind, trace, reply=reply)
    try:
        opening(peer, trace, scenario)
        ask("refusing_stub", "error")
        stub = RestStub(rest_port, fixture.home)
        try:
            ask("stalling_stub", "error")
            stub.mode = "recover"
            ask("recovered_stub", "candle_history_chunk")
            return {"initial": "refused", "stalled": "timeout", "recovered": True}
        finally:
            stub.close()
    finally:
        peer.close()


def close_reasons(paths):
    return [line.split("reason=", 1)[1].split(" subscriptions=", 1)[0]
            for path in paths for line in Path(path).read_text(errors="replace").splitlines()
            if "Sentinel client session closed:" in line and "reason=" in line]


# Per-process identities that differ between any two runs, even of one build:
# trading_snapshot.epoch is a random instance id the client uses to detect a
# server restart. compare() masks these and nothing else.
PROCESS_IDENTITY = {"trading_snapshot": ("epoch",)}
# heatmap_availability varies between runs of one build in documented parts
# only: committed_through_ms comes from the server's wall clock, and rollup
# levels (level_ms above one minute, and the source latest_ms they extend)
# appear when the background rollup build lands, which also repeats the
# notice. compare() checks this projection, as a set, at least once each side.
def availability_stable(frame):
    return {"type": frame.get("type"), "symbol": frame.get("symbol"),
            "chunk_wire_version": frame.get("chunk_wire_version"),
            "sources": {name: {"grids": source.get("grids"), "oldest_ms": source.get("oldest_ms"),
                               "migration_only": source.get("migration_only"),
                               "minute": [{k: v for k, v in level.items() if k != "committed_through_ms"}
                                          for level in source.get("levels", []) if level.get("level_ms") == 60000]}
                        for name, source in (frame.get("sources") or {}).items()}}


_GRID = [{"codes_per_octave": 819.0, "config_hash": "0000000000000001", "price_scale": 100.0,
          "row_tick_units": 100, "size_floor": 1e-06}]
# The fixture seeds minutes 0..2 at kHmc2MinMs for both layers (chunk wire v3).
SEEDED_AVAILABILITY = {"type": "heatmap_availability", "symbol": "BTC-USD", "chunk_wire_version": 3,
                       "sources": {name: {"grids": _GRID, "oldest_ms": HMC2_MIN, "migration_only": True,
                                          "minute": [{"chunk_span_ms": HOUR, "latest_ms": HMC2_MIN + 120000,
                                                      "level_ms": 60000, "oldest_ms": HMC2_MIN}]}
                                   for name in ("hmc2.deep", "hmc2.near")}}
# Result keys measured against wall-clock flood timing; outcomes stay compared.
VARIABLE = {"frames", "types", "peak_bytes", "active_frames", "close_reasons", "queued_dropped",
            "queued_items", "pending_bytes_at_stall"}


def comparable(frame):
    fields = PROCESS_IDENTITY.get(kind(frame), ())
    return {key: ("<process>" if key in fields else value) for key, value in frame.items()}


def complete(summary, label):
    problems = []
    if summary.get("error") is not None:
        problems.append(f"error={summary['error']}")
    if tuple(summary.get("scenarios", {})) != SCENARIOS or set(summary.get("traces", {})) != set(SCENARIOS):
        problems.append(f"scenarios={list(summary.get('scenarios', {}))}")
    problems += [f"{name} failed" for name, result in summary.get("scenarios", {}).items() if "error" in result]
    if summary.get("exit_status") != 0 or summary.get("process_exits") != [0, 0]:
        problems.append(f"exits={summary.get('exit_status')} {summary.get('process_exits')}")
    if problems:
        raise AssertionError(f"{label} summary is not a complete passing run: {'; '.join(problems)}")


def compare(a, b):
    left, right = json.loads(Path(a).read_text()), json.loads(Path(b).read_text())
    complete(left, "first")
    complete(right, "second")
    differences = []
    for name in SCENARIOS:
        stable = lambda result: {key: value for key, value in result.items() if key not in VARIABLE}
        if stable(left["scenarios"][name]) != stable(right["scenarios"][name]):
            raise AssertionError(f"{name}: scenario outcome changed")
        notices = [{json.dumps(availability_stable(f), sort_keys=True) for f in side["traces"][name]
                    if kind(f) == "heatmap_availability"} for side in (left, right)]
        if notices[0] != notices[1]:
            raise AssertionError(f"{name}: heatmap_availability changed or missing")
        old = [comparable(f) for f in left["traces"][name] if kind(f) != "heatmap_availability"]
        new = [comparable(f) for f in right["traces"][name] if kind(f) != "heatmap_availability"]
        if old == new:
            continue
        # Text and chunk replies may trade places (landing 8). Raw live frames
        # belong to both views, so nothing may move relative to them, and each
        # class keeps its own order.
        for label, keep in (("text", lambda k: k not in CHUNK_KINDS),
                            ("chunk", lambda k: k in CHUNK_KINDS or k in RAW_KINDS)):
            if ([json.dumps(f, sort_keys=True) for f in old if keep(kind(f))] !=
                    [json.dumps(f, sort_keys=True) for f in new if keep(kind(f))]):
                raise AssertionError(f"{name}: decoded {label} frames changed")
        x, y = [kind(f) for f in old], [kind(f) for f in new]
        differences.append({"scenario": name,
                            "order": [(i, p, q) for i, (p, q) in enumerate(zip(x, y)) if p != q]})
    return {"comparison": "PASS", "order_differences": differences}


def self_test():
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

    def frame(fin, opcode, payload):
        return bytes([fin << 7 | opcode, len(payload)]) + payload
    def parse(*chunks):
        parser, out = FrameParser(), []
        for chunk in chunks:
            parser.feed(chunk)
            while (message := parser.next()) is not None:
                out.append(message)
        return parser, out
    def refused(*chunks):
        try:
            parse(*chunks)
        except ValueError:
            return True
        return False
    header = json.dumps({"type": "flow_history_chunk", "req": 23, "status": "complete"}).encode()
    fhe1 = b"FHE1" + struct.pack("<I", len(header)) + header + b"\xce\x01"
    wire = frame(0, 2, fhe1[:5]) + frame(1, 9, b"hi") + frame(0, 0, fhe1[5:40]) + frame(1, 0, fhe1[40:])
    # Fed one byte at a time: state survives every incomplete read (timeouts).
    parser, out = parse(*[wire[i:i + 1] for i in range(len(wire))])
    assert parser.pongs == [b"hi"] and len(out) == 1, out
    message = decode(*out[0])
    assert kind(message) == "flow_history_chunk" and message["header"]["req"] == 23, message
    _, out = parse(frame(0, 1, b'{"type":') + frame(1, 0, b'"ack"}'))
    assert kind(decode(*out[0])) == "ack"
    _, out = parse(frame(1, 8, struct.pack("!H", 1000) + b"bye"))
    assert out == [(8, {"close": 1000, "reason": "bye"})], out
    assert refused(frame(1, 0, b"orphan"))
    assert refused(frame(0, 9, b"split ping"))
    assert refused(bytes([0x89, 126]) + struct.pack("!H", 126) + bytes(126))
    assert refused(frame(1, 8, b"x"))
    assert refused(frame(1, 8, struct.pack("!H", 999)))
    sck1 = (b"SHE1" + struct.pack("<HQ", 1, 31) + b"SCK1" + struct.pack("<HBB", 1, 4, 1) +
            b"\x10coinbase:BTC-USD\x09flow.rows" + struct.pack("<qQqH", 60000, 1, EPOCH, 3) + b"\x04busy")
    assert decode(2, sck1)["error_code"] == 3 and decode(2, sck1)["start_ms"] == EPOCH
    unknown = decode(2, b"ZZZZ" + bytes(8))
    assert unknown["sha256"] != decode(2, b"ZZZZ" + bytes(7) + b"\x01")["sha256"]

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
    with tempfile.TemporaryDirectory() as root, tempfile.TemporaryDirectory() as outside:
        root = Path(root).resolve()
        for bad in (root.parent, root / "data"):
            try:
                (inside(root, bad) if bad == root.parent else safe_scratch_parent(bad.mkdir() or bad))
            except ValueError:
                pass
            else:
                raise AssertionError(f"accepted {bad}")
        tls = root / "tls"
        tls.mkdir()
        (tls / "fixture.crt").write_text("crt")
        (Path(outside) / "secret.key").write_text("key")
        (tls / "fixture.key").symlink_to(Path(outside) / "secret.key")
        try:
            reusable_tls(root, tls)
        except ValueError:
            pass
        else:
            raise AssertionError("symlinked key accepted")
        (tls / "fixture.key").unlink()
        (tls / "fixture.key").write_text("key")
        assert reusable_tls(root, tls) == tls

        def summary(traces, **extra):
            result = {"error": None, "exit_status": 0, "process_exits": [0, 0],
                      "scenarios": {name: {} for name in SCENARIOS},
                      "traces": {name: traces.get(name, []) for name in SCENARIOS}}
            result.update(extra)
            return result
        def compared(left, right):
            a, b = root / "a.json", root / "b.json"
            a.write_text(json.dumps(left))
            b.write_text(json.dumps(right))
            try:
                return compare(a, b)
            except AssertionError:
                return None
        text, chunk = {"type": "ack"}, {"header": {"type": "trade_history_chunk"}}
        live = {"wire": "SHE1-live", "req": 41}
        assert len(compared(summary({"mixed": [text, chunk]}),
                            summary({"mixed": [chunk, text]}))["order_differences"]) == 1
        assert compared(summary({"mixed": [text, live]}), summary({"mixed": [live, text]})) is None
        assert compared(summary({"mixed": [chunk, live]}), summary({"mixed": [live, chunk]})) is None
        assert compared(summary({"mixed": [text, chunk]}), summary({"mixed": [{"type": "error"}, chunk]})) is None
        snapshot = {"type": "trading_snapshot", "epoch": "aa", "reason": "connect"}
        assert compared(summary({"mixed": [snapshot]}),
                        summary({"mixed": [{**snapshot, "epoch": "bb"}]}))["order_differences"] == []
        assert compared(summary({"mixed": [snapshot]}),
                        summary({"mixed": [{**snapshot, "epoch": "bb", "reason": "restart"}]})) is None
        notice = {"type": "heatmap_availability", "symbol": "BTC-USD", "chunk_wire_version": 3,
                  "sources": {"hmc2.near": {"latest_ms": 5, "oldest_ms": 1, "levels": [
                      {"level_ms": 60000, "committed_through_ms": 7, "latest_ms": 2, "oldest_ms": 1}]}}}
        later = json.loads(json.dumps(notice))
        later["sources"]["hmc2.near"]["latest_ms"] = 9
        later["sources"]["hmc2.near"]["levels"][0]["committed_through_ms"] = 8
        later["sources"]["hmc2.near"]["levels"].append({"level_ms": 3600000, "oldest_ms": 0})
        assert compared(summary({"mixed": [text, notice]}),
                        summary({"mixed": [notice, text, later]}))["order_differences"] == []
        for broken in ([text], [text, {**notice, "symbol": "ETH-USD"}], [text, {**notice, "chunk_wire_version": 4}],
                       [text, {**notice, "sources": {}}]):
            assert compared(summary({"mixed": [text, notice]}), summary({"mixed": broken})) is None, broken
        good = summary({})
        assert compared(good, good) is not None
        for bad in (summary({}, error="RuntimeError('x')"), summary({}, exit_status=1),
                    summary({}, process_exits=[0, -6]), {**good, "scenarios": {}, "traces": {}},
                    summary({}, scenarios={**good["scenarios"], "mixed": {"error": "x"}})):
            assert compared(good, bad) is None and compared(bad, good) is None, bad
    print("isolation guards PASS")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("mode", choices=("run", "compare", "self-test"))
    parser.add_argument("files", nargs="*")
    parser.add_argument("--binary", type=Path)
    parser.add_argument("--base-commit", help="Revision used to build a binary outside a Git worktree")
    parser.add_argument("--port", type=int)
    parser.add_argument("--scratch-parent", type=Path, default=Path(tempfile.gettempdir()))
    args = parser.parse_args()
    if args.mode == "self-test":
        return self_test()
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
               "traces": {}, "exit_status": None}
    try:
        fixture = Fixture(binary, root, port, rest_port)
        runs = {"mixed": lambda t: mixed(fixture, port, t),
                "slow_reader": lambda t: slow_reader(fixture, port, t),
                "queue_drop": lambda t: queue_drop(fixture, port, t),
                "disconnect_history": lambda t: disconnect_history(fixture, port, t),
                "rest_recovery": lambda t: rest_recovery(fixture, port, rest_port, t)}
        for name in SCENARIOS:
            trace = summary["traces"][name] = []
            try:
                if name == "restart":
                    fixture, summary["scenarios"][name] = restart(fixture, binary, root, port, rest_port, trace)
                else:
                    summary["scenarios"][name] = runs[name](trace)
            except Exception as error:
                summary["scenarios"][name] = {"error": str(error), "counts": frame_counts(trace)}
                raise RuntimeError(f"scenario={name} {error}") from error
        summary["exit_status"] = fixture.close()
        summary["process_exits"] = [summary["scenarios"]["restart"]["first_exit_status"], summary["exit_status"]]
        fixture = None
        assert summary["exit_status"] == 0
        summary["error"] = None
    except Exception as exc:
        summary["error"] = repr(exc)
        raise
    finally:
        if fixture is not None:
            summary["exit_status"] = fixture.close()
        summary["logs"] = [str(path) for path in sorted(root.glob("logs-*/*.log"))]
        summary["logs"] += [str(path) for path in sorted(root.glob("fixture-*.stderr"))]
        summary["close_reasons"] = {path: close_reasons([path]) for path in summary["logs"]}
        destination = inside(root, root / "summary.json")
        destination.write_text(json.dumps(summary, indent=2) + "\n")
        print(json.dumps({"summary": str(destination), "scenarios": summary["scenarios"],
                          "error": summary.get("error")}, indent=2), flush=True)


if __name__ == "__main__":
    main()
