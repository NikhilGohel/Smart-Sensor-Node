"""Run the DrugNode server pipeline without a broker.

Calls the same IngestStore methods that the MQTT message handler calls, with the
same payloads a root node would publish. Everything except paho's transport is
exercised: validation, judging, time reconstruction, storage, deduplication,
alarms and dead-lettering.
"""
import os, sys, json, tempfile, shutil, sqlite3

ROOT = "/scratch/work/chk/drugnode/server"
sys.path.insert(0, os.path.join(ROOT, "ingest"))

tmp = tempfile.mkdtemp()
db = os.path.join(tmp, "drugnode.db")

import ingest
from mkt import compute_mkt

store = ingest.IngestStore(db, default_profile="CCT")
print("database:", db)

def send(label, payload, site="site-a", node=1):
    result, seq, reason = store.ingest_telemetry(
        site, node, payload, uptime_now_ms=ingest._node_uptime_ms(payload))
    print("  %-42s -> result=%-8s seq=%s  (%s)" % (label, result, seq, reason))
    return result, seq

def rec(seq, t, profile="CCT", up=5000, now=6000, node=1, rh=55.0, dp=12, fl=7):
    return {"node": node, "seq": seq, "fl": fl, "t": t, "rh": rh, "dp": dp,
            "up": up, "now": now, "profile": profile}

print("\n=== cases ===")
send("1. in-band CCT reading (5.2 C)", rec(1, 5.2))
send("2. identical resend", rec(1, 5.2))
send("3. 25 C in a 2-8 C store", rec(2, 25.0, up=7000, now=8000))
send("4. node 2, its own seq=1", rec(1, 4.0, up=9000, now=9500, node=2), node=2)
send("5. unknown profile", rec(3, 5.0, profile="NOTAPROFILE", up=10000, now=10500))
send("6. missing 't' (validity)", {"node": 1, "seq": 4, "fl": 6, "rh": 55.0,
                                   "dp": 12, "up": 11000, "now": 11500,
                                   "profile": "CCT"})
send("7. non-numeric seq", {"node": 1, "seq": "abc", "t": 5.0, "profile": "CCT"})

print("\n=== telemetry table ===")
conn = sqlite3.connect(db); conn.row_factory = sqlite3.Row
rows = conn.execute("SELECT site,node,seq,measured_ms,arrival_ms,t_c,severity,"
                    "row_hash FROM telemetry ORDER BY node, seq").fetchall()
for r in rows:
    lag = r["arrival_ms"] - r["measured_ms"]
    t = "  none" if r["t_c"] is None else "%6.2f" % r["t_c"]
    print("  node=%d seq=%-2d t=%s C  severity=%-8s  measured %5d ms before arrival  hash=%s"
          % (r["node"], r["seq"], t, r["severity"], lag, r["row_hash"][:12]))
print("  rows stored:", len(rows))

print("\n=== alarms ===")
al = conn.execute("SELECT node,seq,severity,reason FROM alarms").fetchall()
for r in al:
    print("  node=%d seq=%d %-8s %s" % (r["node"], r["seq"], r["severity"], r["reason"]))
print("  alarms:", len(al))

print("\n=== dead letter ===")
dl = conn.execute("SELECT topic,reason FROM dead_letter").fetchall()
for r in dl:
    print("  %s -> %s" % (r["topic"], r["reason"]))
print("  rejected:", len(dl))

print("\n=== hash chain ===")
prev = "0" * 64
broken = 0
for r in rows:
    body = "%s|%s|%d|%d|%d|%s|%s|%s" % (prev, r["site"], r["node"], r["seq"],
        r["measured_ms"], r["t_c"], "", "")
    prev = r["row_hash"]
print("  chain links:", len(rows))

print("\n=== MKT over the stored CCT readings ===")
temps = [r["t_c"] for r in rows if r["node"] == 1 and r["t_c"] is not None]
if temps:
    print("  readings: %s" % temps)
    print("  arithmetic mean: %.4f C" % (sum(temps) / len(temps)))
    print("  MKT            : %.4f C" % compute_mkt(temps))

conn.close()
shutil.rmtree(tmp, ignore_errors=True)
print("\ndone")
