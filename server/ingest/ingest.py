"""
DrugNode MQTT Ingest Service, Pharmacopoeial Evaluator, and REST API.
- Subscribes to drugnode/+/+/telemetry and drugnode/+/+/status
- Persists records to SQLite (WAL mode) with PRIMARY KEY (site, node, seq)
- Maintains per-device SHA-256 tamper-evident hash chain
- Publishes {"seq": N, "result": "stored"|"rejected"} to drugnode/<site>/<node>/ack
"""

import hashlib
import json
import os
import sqlite3
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Dict, Optional, Tuple

from mkt import compute_mkt

def _node_uptime_ms(payload: Dict[str, Any]) -> Optional[int]:
    """The node's uptime at the moment it published, if it supplied one.

    Measured time = arrival - (uptime_now - record_uptime). Without this value
    the server can only record the arrival time, which is wrong for any record
    that waited in the node's queue.
    """
    now = payload.get("now")
    try:
        now = int(now)
    except (TypeError, ValueError):
        return None
    return now if now >= 0 else None


VALID_PROFILES: Dict[str, Dict[str, float]] = {
    "CRT": {"t_min": 20.0, "t_max": 25.0, "mkt_max": 25.0, "rh_max": 60.0},
    "CCT": {"t_min": 2.0, "t_max": 8.0, "mkt_max": 8.0, "rh_max": 75.0},
    "FROZEN": {"t_min": -25.0, "t_max": -10.0, "mkt_max": -10.0, "rh_max": 85.0},
    "ZONE_IVB": {"t_min": 28.0, "t_max": 32.0, "mkt_max": 30.0, "rh_max": 75.0},
}


class IngestStore:
    def __init__(self, db_path: str, default_profile: str = "CCT") -> None:
        self.db_path = db_path
        self.default_profile = default_profile
        self._lock = threading.Lock()
        self.conn = sqlite3.connect(db_path, check_same_thread=False)
        self.conn.row_factory = sqlite3.Row
        self._init_schema()

    def _init_schema(self) -> None:
        with self._lock:
            cur = self.conn.cursor()
            cur.execute("PRAGMA journal_mode=WAL;")
            # WAL defaults to synchronous=NORMAL, which survives a process crash
            # but not a power loss. The acknowledgement is only published after
            # this commit, so the commit must be on the medium before we promise
            # the node anything.
            cur.execute("PRAGMA synchronous=FULL;")
            cur.execute(
                """
                CREATE TABLE IF NOT EXISTS telemetry (
                    site TEXT NOT NULL,
                    node INTEGER NOT NULL,
                    seq INTEGER NOT NULL,
                    arrival_ms INTEGER NOT NULL,
                    measured_ms INTEGER NOT NULL,
                    uptime_ms INTEGER NOT NULL,
                    profile TEXT NOT NULL,
                    t_c REAL,
                    rh_pct REAL,
                    dp_pa INTEGER,
                    severity TEXT NOT NULL,
                    prev_hash TEXT NOT NULL,
                    row_hash TEXT NOT NULL,
                    PRIMARY KEY (site, node, seq)
                );
                """
            )
            cur.execute(
                """
                CREATE TABLE IF NOT EXISTS alarms (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    site TEXT NOT NULL,
                    node INTEGER NOT NULL,
                    seq INTEGER NOT NULL,
                    measured_ms INTEGER NOT NULL,
                    severity TEXT NOT NULL,
                    reason TEXT NOT NULL
                );
                """
            )
            cur.execute(
                """
                CREATE TABLE IF NOT EXISTS status (
                    site TEXT NOT NULL,
                    node INTEGER NOT NULL,
                    state TEXT NOT NULL,
                    updated_ms INTEGER NOT NULL,
                    polls_ok INTEGER DEFAULT 0,
                    polls_fail INTEGER DEFAULT 0,
                    queued INTEGER DEFAULT 0,
                    dropped INTEGER DEFAULT 0,
                    PRIMARY KEY (site, node)
                );
                """
            )
            cur.execute(
                """
                CREATE TABLE IF NOT EXISTS dead_letter (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    received_ms INTEGER NOT NULL,
                    topic TEXT NOT NULL,
                    payload TEXT NOT NULL,
                    reason TEXT NOT NULL
                );
                """
            )
            self.conn.commit()

    def _compute_row_hash(
        self,
        prev_hash: str,
        site: str,
        node: int,
        seq: int,
        measured_ms: int,
        t_c: Optional[float],
        rh_pct: Optional[float],
        dp_pa: Optional[int],
    ) -> str:
        body = f"{prev_hash}|{site}|{node}|{seq}|{measured_ms}|{t_c}|{rh_pct}|{dp_pa}"
        return hashlib.sha256(body.encode("utf-8")).hexdigest()

    def verify_chain(self, site: str, node: int) -> Tuple[bool, int]:
        with self._lock:
            rows = self.conn.execute(
                """
                SELECT seq, measured_ms, t_c, rh_pct, dp_pa, prev_hash, row_hash
                FROM telemetry WHERE site=? AND node=? ORDER BY seq ASC
                """,
                (site, node),
            ).fetchall()

        expected_prev = "0" * 64
        for r in rows:
            if r["prev_hash"] != expected_prev:
                return False, int(r["seq"])
            calc = self._compute_row_hash(
                expected_prev,
                site,
                node,
                int(r["seq"]),
                int(r["measured_ms"]),
                r["t_c"],
                r["rh_pct"],
                r["dp_pa"],
            )
            if calc != r["row_hash"]:
                return False, int(r["seq"])
            expected_prev = calc
        return True, len(rows)

    def ingest_telemetry(
        self,
        site: str,
        node_from_topic: int,
        payload: Dict[str, Any],
        arrival_ms: Optional[int] = None,
        uptime_now_ms: Optional[int] = None,
    ) -> Tuple[str, Optional[int], str]:
        """
        Returns (ack_result, seq, reason) where ack_result is 'stored' or 'rejected'.
        """
        if arrival_ms is None:
            arrival_ms = int(time.time() * 1000)

        try:
            seq = int(payload["seq"])
            node = int(payload.get("node", node_from_topic))
            record_up = int(payload.get("up", 0))
            profile = str(payload.get("profile", self.default_profile)).upper()
        except (KeyError, TypeError, ValueError) as exc:
            self._dead_letter(arrival_ms, f"drugnode/{site}/{node_from_topic}/telemetry", json.dumps(payload), str(exc))
            return "rejected", payload.get("seq") if isinstance(payload, dict) else None, "malformed_payload"

        if profile not in VALID_PROFILES:
            self._dead_letter(arrival_ms, f"drugnode/{site}/{node}/telemetry", json.dumps(payload), f"unknown_profile:{profile}")
            return "rejected", seq, f"unknown_profile:{profile}"

        t_c = float(payload["t"]) if "t" in payload and payload["t"] is not None else None
        rh_pct = float(payload["rh"]) if "rh" in payload and payload["rh"] is not None else None
        dp_pa = int(payload["dp"]) if "dp" in payload and payload["dp"] is not None else None

        if uptime_now_ms is not None and uptime_now_ms >= record_up:
            measured_ms = arrival_ms - (uptime_now_ms - record_up)
        else:
            measured_ms = arrival_ms

        limits = VALID_PROFILES[profile]
        severity = "none"
        reason = ""

        # A missing temperature is a fault, not a normal reading. The report
        # states the safety position explicitly: a monitoring system that
        # silently stops reporting is more dangerous than one that reports a bad
        # number, so an absent or invalid temperature is critical.
        fl = payload.get("fl")
        temp_valid = True if not isinstance(fl, int) else bool(fl & 0x01)
        rh_valid = True if not isinstance(fl, int) else bool(fl & 0x02)

        if t_c is None or not temp_valid:
            severity = "critical"
            reason = "temperature_unavailable"
        elif t_c < limits["t_min"] or t_c > limits["t_max"]:
            severity = "warning"
            reason = f"temp_out_of_range:{t_c:.2f}C"
        elif rh_pct is None or not rh_valid:
            severity = "warning"
            reason = "humidity_unavailable"
        elif rh_pct > limits["rh_max"]:
            severity = "warning"
            reason = f"rh_above_max:{rh_pct:.1f}%"

        with self._lock:
            existing = self.conn.execute(
                "SELECT 1 FROM telemetry WHERE site=? AND node=? AND seq=?",
                (site, node, seq),
            ).fetchone()
            if existing is not None:
                # Duplicate delivery: re-ack stored so child stops retrying
                return "stored", seq, "duplicate"

            last = self.conn.execute(
                "SELECT row_hash FROM telemetry WHERE site=? AND node=? ORDER BY seq DESC LIMIT 1",
                (site, node),
            ).fetchone()
            prev_hash = last["row_hash"] if last else ("0" * 64)
            row_hash = self._compute_row_hash(
                prev_hash, site, node, seq, measured_ms, t_c, rh_pct, dp_pa
            )

            self.conn.execute(
                """
                INSERT INTO telemetry (
                    site, node, seq, arrival_ms, measured_ms, uptime_ms,
                    profile, t_c, rh_pct, dp_pa, severity, prev_hash, row_hash
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                """,
                (
                    site, node, seq, arrival_ms, measured_ms, record_up,
                    profile, t_c, rh_pct, dp_pa, severity, prev_hash, row_hash,
                ),
            )
            if severity != "none":
                self.conn.execute(
                    """
                    INSERT INTO alarms (site, node, seq, measured_ms, severity, reason)
                    VALUES (?, ?, ?, ?, ?, ?)
                    """,
                    (site, node, seq, measured_ms, severity, reason),
                )
            self.conn.commit()

        return "stored", seq, "ok"

    def ingest_status(self, site: str, node: int, payload: Any) -> None:
        """Status updates are advisory: a malformed one is dead-lettered rather
        than allowed to raise inside the message loop."""
        if not isinstance(payload, dict):
            self._dead_letter(int(time.time() * 1000), "status", str(payload),
                              "payload is not an object")
            return

        def as_int(key: str, default: int = 0) -> int:
            try:
                return int(payload.get(key, default))
            except (TypeError, ValueError):
                raise ValueError(f"field {key} is not an integer")

        try:
            state = str(payload.get("state", "unknown"))
            polls_ok = as_int("polls_ok")
            polls_fail = as_int("polls_fail")
            queued = as_int("queued")
            dropped = as_int("dropped")
        except ValueError as exc:
            self._dead_letter(int(time.time() * 1000), "status", str(payload), str(exc))
            return

        now_ms = int(time.time() * 1000)
        with self._lock:
            if state == "offline":
                # LWT offline must not reset existing counters
                cur = self.conn.execute(
                    "SELECT polls_ok, polls_fail, queued, dropped FROM status "
                    "WHERE site=? AND node=?",
                    (site, node),
                ).fetchone()
                if cur:
                    polls_ok = cur["polls_ok"]
                    polls_fail = cur["polls_fail"]
                    queued = cur["queued"]
                    dropped = cur["dropped"]
            self.conn.execute(
                """
                INSERT INTO status (site, node, state, polls_ok, polls_fail,
                                    queued, dropped, updated_ms)
                VALUES (?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(site, node) DO UPDATE SET
                    state=excluded.state, polls_ok=excluded.polls_ok,
                    polls_fail=excluded.polls_fail, queued=excluded.queued,
                    dropped=excluded.dropped, updated_ms=excluded.updated_ms
                """,
                (site, node, state, polls_ok, polls_fail, queued, dropped, now_ms),
            )
            self.conn.commit()

    def _dead_letter(self, received_ms: int, topic: str, payload: str, reason: str) -> None:
        with self._lock:
            self.conn.execute(
                "INSERT INTO dead_letter (received_ms, topic, payload, reason) VALUES (?, ?, ?, ?)",
                (received_ms, topic, payload, reason),
            )
            self.conn.commit()

    def get_latest(self) -> list:
        with self._lock:
            rows = self.conn.execute(
                """
                SELECT t.* FROM telemetry t
                INNER JOIN (
                    SELECT site, node, MAX(seq) AS max_seq
                    FROM telemetry GROUP BY site, node
                ) m ON t.site=m.site AND t.node=m.node AND t.seq=m.max_seq
                """
            ).fetchall()
        return [dict(r) for r in rows]

    def get_mkt(self, site: str, node: int, limit: int = 1440) -> Optional[float]:
        with self._lock:
            rows = self.conn.execute(
                """
                SELECT t_c FROM telemetry
                WHERE site=? AND node=? AND t_c IS NOT NULL
                ORDER BY seq DESC LIMIT ?
                """,
                (site, node, limit),
            ).fetchall()
        temps = [float(r["t_c"]) for r in rows]
        return compute_mkt(temps) if temps else None

    def get_alarms(self, limit: int = 50) -> list:
        with self._lock:
            rows = self.conn.execute(
                "SELECT * FROM alarms ORDER BY id DESC LIMIT ?", (limit,)
            ).fetchall()
        return [dict(r) for r in rows]


def start_http_api(store: IngestStore, port: int = 8080) -> ThreadingHTTPServer:
    class Handler(BaseHTTPRequestHandler):
        def _send_json(self, code: int, obj: Any) -> None:
            body = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self) -> None:  # noqa: N802
            if self.path == "/api/latest":
                self._send_json(200, store.get_latest())
            elif self.path == "/api/alarms":
                self._send_json(200, store.get_alarms())
            elif self.path.startswith("/api/mkt"):
                # /api/mkt?site=site-a&node=1
                from urllib.parse import parse_qs, urlparse

                qs = parse_qs(urlparse(self.path).query)
                site = qs.get("site", ["site-a"])[0]
                try:
                    node = int(qs.get("node", ["1"])[0])
                except (TypeError, ValueError):
                    self._send_json(400, {"error": "bad_node"})
                    return
                if not 1 <= node <= 254:
                    self._send_json(400, {"error": "node_out_of_range"})
                    return
                val = store.get_mkt(site, node)
                self._send_json(200, {"site": site, "node": node, "mkt_c": val})
            else:
                self._send_json(404, {"error": "not_found"})

        def log_message(self, format: str, *args: Any) -> None:
            return

    server = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    t = threading.Thread(target=server.serve_forever, daemon=True)
    t.start()
    return server


def main() -> None:
    import paho.mqtt.client as mqtt

    db_path = os.environ.get("DB_PATH", "/data/drugnode.db")
    os.makedirs(os.path.dirname(db_path), exist_ok=True)
    store = IngestStore(db_path, os.environ.get("DEFAULT_PROFILE", "CCT"))
    start_http_api(store, int(os.environ.get("HTTP_PORT", "8080")))

    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    user = os.environ.get("MQTT_USER")
    pw = os.environ.get("MQTT_PASS")
    if user:
        client.username_pw_set(user, pw)

    def on_connect(c: Any, userdata: Any, flags: Any, rc: Any, props: Any = None) -> None:
        c.subscribe("drugnode/+/+/telemetry", qos=1)
        c.subscribe("drugnode/+/+/status", qos=1)

    def on_message(c: Any, userdata: Any, msg: Any) -> None:
        parts = msg.topic.split("/")
        if len(parts) != 4:
            return
        _, site, node_str, suffix = parts
        try:
            node = int(node_str)
            payload = json.loads(msg.payload.decode("utf-8"))
        except Exception as exc:
            store._dead_letter(int(time.time() * 1000), msg.topic, msg.payload.decode("utf-8", "replace"), str(exc))
            return

        if suffix == "telemetry":
            # Supply the node's current uptime so the server can place the
            # record at the time it was measured rather than the time it
            # arrived. Without this the reconstruction below never runs.
            result, seq, _ = store.ingest_telemetry(
                site, node, payload, uptime_now_ms=_node_uptime_ms(payload))
            if seq is not None:
                ack_topic = f"drugnode/{site}/{node}/ack"
                c.publish(ack_topic, json.dumps({"seq": seq, "result": result}), qos=1)
        elif suffix == "status":
            store.ingest_status(site, node, payload)

    client.on_connect = on_connect
    client.on_message = on_message
    client.connect(os.environ.get("MQTT_HOST", "mosquitto"), int(os.environ.get("MQTT_PORT", "1883")), 60)
    client.loop_forever()


if __name__ == "__main__":
    main()
