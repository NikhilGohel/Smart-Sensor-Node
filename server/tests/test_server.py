import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "../ingest")))

from ingest import IngestStore
from mkt import RollingMKT, compute_mkt


class TestMKT(unittest.TestCase):
    def test_table_4_1_analytical_cases(self) -> None:
        self.assertAlmostEqual(compute_mkt([25.0] * 10), 25.0000, places=4)
        self.assertAlmostEqual(compute_mkt([5.0] * 10), 5.0000, places=4)
        self.assertAlmostEqual(compute_mkt([20.0, 25.0, 30.0]), 25.8582, places=4)
        self.assertAlmostEqual(compute_mkt([2.0, 8.0, 15.0]), 9.9507, places=4)
        self.assertAlmostEqual(compute_mkt([22.0] * 20 + [28.0] * 10), 24.4477, places=4)

        # Rolling window test: 8x20C then 8x40C over finite 8-sample window
        self.assertAlmostEqual(compute_mkt(([20.0] * 8 + [40.0] * 8)[-8:]), 40.0000, places=4)

        # Constant-memory RollingMKT sanity check
        rmkt = RollingMKT(window=8)
        for t in [25.0] * 8:
            val = rmkt.update(t)
        self.assertAlmostEqual(val, 25.0000, places=4)


class TestIngestStore(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.db_path = os.path.join(self.tmp.name, "test.db")
        self.store = IngestStore(self.db_path, default_profile="CCT")

    def tearDown(self) -> None:
        self.store.conn.close()
        self.tmp.cleanup()

    def test_dedup_and_chain_verification(self) -> None:
        p1 = {"node": 1, "seq": 1, "t": 4.5, "rh": 55.0, "dp": 12, "up": 5000, "profile": "CCT"}
        p2 = {"node": 1, "seq": 2, "t": 9.5, "rh": 56.0, "dp": 11, "up": 10000, "profile": "CCT"}

        res1, seq1, _ = self.store.ingest_telemetry("site-a", 1, p1, arrival_ms=100000)
        self.assertEqual((res1, seq1), ("stored", 1))

        # Duplicate seq=1 should return stored without failing primary key
        res_dup, seq_dup, reason = self.store.ingest_telemetry("site-a", 1, p1, arrival_ms=101000)
        self.assertEqual((res_dup, seq_dup, reason), ("stored", 1, "duplicate"))

        res2, seq2, _ = self.store.ingest_telemetry("site-a", 1, p2, arrival_ms=105000)
        self.assertEqual((res2, seq2), ("stored", 2))

        ok, count = self.store.verify_chain("site-a", 1)
        self.assertTrue(ok)
        self.assertEqual(count, 2)
        self.assertEqual(len(self.store.get_alarms()), 1)

    def test_zone_ivb_and_unknown_profile_rejected(self) -> None:
        p_ivb = {"node": 2, "seq": 1, "t": 30.0, "rh": 70.0, "dp": 10, "up": 5000, "profile": "ZONE_IVB"}
        res, seq, _ = self.store.ingest_telemetry("site-a", 2, p_ivb, arrival_ms=200000)
        self.assertEqual((res, seq), ("stored", 1))

        p_bad = {"node": 2, "seq": 2, "t": 25.0, "rh": 50.0, "dp": 10, "up": 10000, "profile": "UNKNOWN_XYZ"}
        res_bad, seq_bad, reason = self.store.ingest_telemetry("site-a", 2, p_bad, arrival_ms=205000)
        self.assertEqual(res_bad, "rejected")
        self.assertEqual(seq_bad, 2)
        self.assertIn("unknown_profile", reason)

    def test_lwt_offline_preserves_counters(self) -> None:
        self.store.ingest_status("site-a", 1, {"state": "online", "polls_ok": 42, "polls_fail": 1, "queued": 3, "dropped": 0})
        self.store.ingest_status("site-a", 1, {"state": "offline"})
        row = self.store.conn.execute("SELECT * FROM status WHERE site='site-a' AND node=1").fetchone()
        self.assertEqual(row["state"], "offline")
        self.assertEqual(row["polls_ok"], 42)
        self.assertEqual(row["queued"], 3)


if __name__ == "__main__":
    unittest.main(verbosity=2)
