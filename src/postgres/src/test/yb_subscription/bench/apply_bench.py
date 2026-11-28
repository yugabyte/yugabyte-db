#!/usr/bin/env python3
"""Drain benchmark for the logical replication apply worker on a YugabyteDB subscriber.

Each run builds a backlog on the publisher while the subscription is disabled,
enables the subscription and times the drain.  The drain window is taken from
marker rows: the subscriber's bench_marker.applied_at defaults to
clock_timestamp(), so the gap between two markers is the time the apply worker
spent on the transactions committed between them.  RPC counts are the delta of
the subscriber tservers' handler metrics over the drain, less the measured cost
of an idle subscriber and of this script's own polling.

The clusters come from clusters.sh.  See README for the workloads.
"""

import argparse
import json
import os
import subprocess
import sys
import tempfile
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_SRC = os.path.abspath(os.path.join(HERE, *[".."] * 6))

# A Perform normally reaches the tserver over the shared memory exchange, which
# the RPC handler metric does not see; the exchange also carries the object
# lock requests that miss the lock fast path.
METRICS = {
    "perform": ("handler_latency_yb_tserver_PgClientService_Perform_count",
                "pg_client_exchange_response_size_count"),
    "finish_txn": ("handler_latency_yb_tserver_PgClientService_FinishTransaction_count",),
    "tablet_write": ("handler_latency_yb_tserver_TabletServerService_Write_count",),
    "tablet_read": ("handler_latency_yb_tserver_TabletServerService_Read_count",),
}

INSERT_ID_BASE = 1000000000


# Nothing here should take long; anything that does is stuck.
SQL_TIMEOUT = 120
PGBENCH_TIMEOUT = 900
STALL_SECONDS = 60


class Node:
    def __init__(self, psql, bench, host, port, user, db="bench"):
        self.psql, self.bench = psql, bench
        self.host, self.port, self.user, self.db = host, port, user, db

    def conninfo(self):
        return f"host={self.host} port={self.port} user={self.user} dbname={self.db}"

    def sql(self, sql, check=True, timeout=SQL_TIMEOUT):
        """Run statements from stdin, so each one is its own transaction.

        A statement that blocks is a bug to report, not to wait out."""
        try:
            r = subprocess.run(
                [self.psql, "-X", "-q", "-t", "-A", "-v", "ON_ERROR_STOP=1",
                 "-d", self.conninfo(), "-f", "-"],
                input=sql, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            raise RuntimeError(f"{self.host}:{self.port}: blocked over {timeout}s: {sql}")
        if check and r.returncode != 0:
            raise RuntimeError(f"{self.host}:{self.port}: {sql}\n{r.stderr}")
        return r.stdout.strip()

    def pgbench(self, script, clients, txns, defines):
        with tempfile.NamedTemporaryFile("w", suffix=".sql", delete=False) as f:
            f.write(script)
        cmd = [self.bench, "-n", "-f", f.name, "-c", str(clients), "-j", str(clients),
               "-t", str(txns), "-h", self.host, "-p", str(self.port), "-U", self.user]
        for k, v in defines.items():
            cmd += ["-D", f"{k}={v}"]
        cmd.append(self.db)
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=PGBENCH_TIMEOUT)
        except subprocess.TimeoutExpired:
            raise RuntimeError(f"pgbench on {self.host}:{self.port} blocked over "
                               f"{PGBENCH_TIMEOUT}s")
        finally:
            os.unlink(f.name)
        done = None
        for line in r.stdout.splitlines():
            if line.startswith("number of transactions actually processed:"):
                done = int(line.split(":")[1].split("/")[0])
        if r.returncode != 0 or done != clients * txns:
            raise RuntimeError(f"pgbench: {done} of {clients * txns} transactions\n"
                               f"{r.stdout}\n{r.stderr}")


class Session:
    """One long-lived connection, so a poll costs a query and not a catalog load."""

    def __init__(self, node):
        self.p = subprocess.Popen(
            [node.psql, "-X", "-q", "-t", "-A", "-d", node.conninfo()],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        # A poll that blocks would hang the run; let the server cancel it.
        self.sql(f"SET statement_timeout = '{SQL_TIMEOUT}s'")

    def sql(self, sql):
        self.p.stdin.write(sql + ";\n\\echo __done__\n")
        self.p.stdin.flush()
        lines = []
        for line in self.p.stdout:
            if line.strip() == "__done__":
                return lines
            lines.append(line.strip())
        raise RuntimeError("polling session closed")


def read_metrics(tservers):
    total = dict.fromkeys(METRICS, 0)
    for hostport in tservers:
        with urllib.request.urlopen(f"http://{hostport}/prometheus-metrics", timeout=30) as f:
            for line in f.read().decode().splitlines():
                name = line.split("{", 1)[0]
                for key, metrics in METRICS.items():
                    if name in metrics:
                        total[key] += int(line.rsplit("}", 1)[1].split()[0])
    return total


def delta(after, before):
    return {k: after[k] - before[k] for k in after}


# One transaction of 1 to 5 changes, the size cycling with the client's own
# counter so the number of changes is exact.  Updates hit rows 1..hot, deletes
# take a preloaded row no other transaction touches, inserts use fresh ids.
def oltp_script(table, indexed):
    upd2 = "k = :cnt" if indexed else "v = v + 1"
    ins = ("(id, u, k, v, pad) VALUES (:ins + {j}, :ins + {j}, :cnt, 0, 'inserted')" if indexed
           else "(id, v, pad) VALUES (:ins + {j}, 0, 'inserted')")
    return f"""\\set cnt :cnt + 1
\\set n 1 + mod(:cnt, 5)
\\set u1 random(1, :hot)
\\set u2 random(1, :hot)
\\set ins {INSERT_ID_BASE} + :client_id * 10000000 + :cnt * 10
\\set del :hot + :client_id * :per_client + :cnt
BEGIN;
UPDATE {table} SET v = v + 1 WHERE id = :u1;
\\if :n >= 2
INSERT INTO {table} {ins.format(j=0)};
\\endif
\\if :n >= 3
UPDATE {table} SET {upd2} WHERE id = :u2;
\\endif
\\if :n >= 4
DELETE FROM {table} WHERE id = :del;
\\endif
\\if :n >= 5
INSERT INTO {table} {ins.format(j=1)};
\\endif
COMMIT;
"""


def oltp_changes(clients, txns):
    return clients * sum(1 + c % 5 for c in range(1, txns + 1))


COPY_WRITER = f"""\\set cnt :cnt + 1
\\set ins {INSERT_ID_BASE} + :client_id * 10000000 + :cnt * 10
BEGIN;
INSERT INTO bench_copy (id, v, pad) VALUES (:ins, 0, 'w'), (:ins + 1, 0, 'w'), (:ins + 2, 0, 'w');
COMMIT;
"""

PAD = "repeat('x', 100)"

TABLES = {
    "bench_marker": ("id int PRIMARY KEY",
                     "id int PRIMARY KEY, applied_at timestamptz DEFAULT clock_timestamp()"),
    "bench_oltp": ("id bigint PRIMARY KEY, v int, pad text",) * 2,
    "bench_idx": ("id bigint PRIMARY KEY, u bigint NOT NULL, k int, v int, pad text",) * 2,
    "bench_large": ("id bigint PRIMARY KEY, v int, pad text",) * 2,
    "bench_copy": ("id bigint PRIMARY KEY, v int, pad text",
                   "id bigint PRIMARY KEY, v int, pad text, "
                   "applied_at timestamptz DEFAULT clock_timestamp(), "
                   "applied_pid int DEFAULT pg_backend_pid()"),
}
INDEXES = {"bench_idx": ["CREATE UNIQUE INDEX bench_idx_u ON bench_idx (u)",
                         "CREATE INDEX bench_idx_k ON bench_idx (k)"]}
COLUMNS = {"bench_oltp": "id, v, pad", "bench_idx": "id, u, k, v, pad",
           "bench_large": "id, v, pad", "bench_copy": "id, v, pad"}


def preload_sql(table, rows):
    if table == "bench_idx":
        return (f"INSERT INTO {table} (id, u, k, v, pad) "
                f"SELECT g, g, g % 1000, 0, {PAD} FROM generate_series(1, {rows}) g")
    return (f"INSERT INTO {table} (id, v, pad) "
            f"SELECT g, 0, {PAD} FROM generate_series(1, {rows}) g")


class Bench:
    def __init__(self, args):
        self.a = args
        src = args.sub_src
        ysqlsh = os.path.join(src, "build/latest/postgres/bin/ysqlsh")
        self.sub = Node(ysqlsh, None, args.sub_host, 5433, "yugabyte")
        if args.publisher == "yb":
            pub_bin = os.path.join(args.pub_src, "build/latest/postgres/bin")
            self.pub = Node(os.path.join(pub_bin, "ysqlsh"),
                            os.path.join(pub_bin, "ysql_bench"),
                            args.ybpub_host, 5433, "yugabyte")
        else:
            self.pub = Node(os.path.join(args.pg_bin, "psql"),
                            os.path.join(args.pg_bin, "pgbench"),
                            "127.0.0.1", args.pg_port, "postgres")
        self.tservers = [f"{h}:9000" for h in args.sub_tservers.split(",")]
        self.sub_nodes = [Node(ysqlsh, None, h, 5433, "yugabyte")
                          for h in args.sub_tservers.split(",")]
        self.poller = None
        self.polls = 0
        self.next_marker = 0
        self.worker_errors = 0

    def log(self, msg):
        print(f"[{time.strftime('%H:%M:%S')}] {msg}", flush=True)

    # --- setup -----------------------------------------------------------

    def cleanup(self):
        sub, pub = self.sub, self.pub
        if sub.sql("SELECT 1 FROM pg_subscription WHERE subname = 'bench_sub'"):
            sub.sql("ALTER SUBSCRIPTION bench_sub DISABLE")
            # DROP SUBSCRIPTION stops only this node's workers, and waits for
            # the slot that a worker on another node still holds.
            deadline = time.time() + 120
            while any(self.sub_all("SELECT 1 FROM pg_stat_subscription "
                                   "WHERE subname = 'bench_sub' AND pid IS NOT NULL")):
                if time.time() > deadline:
                    raise RuntimeError("bench_sub still has workers after DISABLE")
                time.sleep(1)
            sub.sql("DROP SUBSCRIPTION bench_sub", check=False)
        if sub.sql("SELECT 1 FROM pg_subscription WHERE subname = 'bench_sub'"):
            # The publisher the last run used is gone; drop without it.
            sub.sql("ALTER SUBSCRIPTION bench_sub SET (slot_name = NONE)")
            sub.sql("DROP SUBSCRIPTION bench_sub")
        deadline = time.time() + 120
        while True:
            slots = pub.sql("SELECT slot_name FROM pg_replication_slots "
                            "WHERE slot_name = 'bench_sub' OR slot_name LIKE 'pg\\_%\\_sync\\_%'")
            if not slots:
                break
            for slot in slots.splitlines():
                pub.sql(f"SELECT pg_drop_replication_slot('{slot}')", check=False)
            if time.time() > deadline:
                raise RuntimeError(f"cannot drop publisher slots: {slots}")
            time.sleep(2)
        pub.sql("DROP PUBLICATION IF EXISTS bench_pub")
        for node in (pub, sub):
            for table in TABLES:
                node.sql(f"DROP TABLE IF EXISTS {table}")
        leftovers = sub.sql("SELECT (SELECT count(*) FROM pg_subscription) + "
                            "(SELECT count(*) FROM pg_replication_origin)")
        if leftovers != "0":
            raise RuntimeError("subscriber has leftover subscriptions or origins")

    def create_tables(self, preload):
        """preload maps table -> (publisher rows, subscriber rows)."""
        for table in ["bench_marker"] + list(preload):
            self.pub.sql(f"CREATE TABLE {table} ({TABLES[table][0]})")
            self.sub.sql(f"CREATE TABLE {table} ({TABLES[table][1]})")
            for node in (self.pub, self.sub):
                for index in INDEXES.get(table, []):
                    node.sql(index)
        for table, (pub_rows, sub_rows) in preload.items():
            if pub_rows:
                self.pub.sql(preload_sql(table, pub_rows))
            if sub_rows:
                self.sub.sql(preload_sql(table, sub_rows))

    def subscribe(self, tables, enabled):
        self.pub.sql(f"CREATE PUBLICATION bench_pub FOR TABLE {', '.join(tables)}")
        # The walsender sends a backlog faster than it is applied, and the
        # worker answers a keepalive only when it reaches it in the stream: a
        # drain longer than wal_sender_timeout would lose its connection.  Set
        # for the role, because the worker overrides "options" in its conninfo.
        self.pub.sql(f"ALTER ROLE {self.pub.user} SET wal_sender_timeout = 0")
        self.sub.sql(f"CREATE SUBSCRIPTION bench_sub CONNECTION '{self.pub.conninfo()}' "
                     f"PUBLICATION bench_pub WITH (copy_data = false, "
                     f"enabled = {'true' if enabled else 'false'})")
        # A YugabyteDB slot streams from its consistent point; stay clear of it.
        time.sleep(5)

    def sub_all(self, sql):
        """Lines from every subscriber node, for views that are per node."""
        return [l for n in self.sub_nodes for l in n.sql(sql).splitlines()]

    def marker(self):
        self.pub.sql(f"INSERT INTO bench_marker VALUES ({self.next_marker})")
        self.next_marker += 1

    # --- measurement -----------------------------------------------------

    MARKERS = "SELECT id, extract(epoch FROM applied_at) FROM bench_marker ORDER BY id"

    def markers(self):
        if not self.poller:
            self.poller = Session(self.sub)
            self.poller.sql(self.MARKERS)
        self.polls += 1
        return {int(l.split("|")[0]): float(l.split("|")[1])
                for l in self.poller.sql(self.MARKERS)}

    def wait_marker(self, marker_id, on_poll=None):
        """Fails as soon as the subscriber stops writing, not at the deadline."""
        deadline = time.time() + self.a.timeout
        last_writes, last_change = None, time.time()
        while time.time() < deadline:
            if on_poll:
                on_poll()
            seen = self.markers()
            if marker_id in seen:
                return seen
            writes = read_metrics(self.tservers)["tablet_write"]
            if writes != last_writes:
                last_writes, last_change = writes, time.time()
            elif time.time() - last_change > STALL_SECONDS:
                raise RuntimeError(
                    f"stalled: no tablet writes on the subscriber for {STALL_SECONDS}s "
                    f"before marker {marker_id}; errors: {self.recent_errors()}")
            time.sleep(self.a.poll_interval)
        raise RuntimeError(f"marker {marker_id} not applied after {self.a.timeout}s")

    def recent_errors(self):
        return self.sub_all("SELECT subname || ': apply ' || apply_error_count || ', sync ' "
                            "|| sync_table_error_count FROM pg_stat_subscription_stats")

    def noise(self):
        """Idle subscriber RPCs per second and the RPC cost of one poll."""
        time.sleep(2)
        m0 = read_metrics(self.tservers)
        time.sleep(20)
        m1 = read_metrics(self.tservers)
        idle = {k: v / 20.0 for k, v in delta(m1, m0).items()}
        t0 = time.time()
        for _ in range(20):
            self.poller.sql(self.MARKERS)
        m2 = read_metrics(self.tservers)
        took = time.time() - t0
        poll = {k: max(0.0, (v - idle[k] * took) / 20.0) for k, v in delta(m2, m1).items()}
        return idle, poll

    def drain(self, before_enable=None, after_enable=None, on_poll=None, rpcs=True):
        """Enable the subscription, wait for the last marker, return timings and RPCs."""
        last = self.next_marker - 1
        if before_enable:
            before_enable()
        self.markers()
        self.polls = 0
        m0 = read_metrics(self.tservers)
        t0 = time.time()
        self.sub.sql("ALTER SUBSCRIPTION bench_sub ENABLE")
        if after_enable:
            after_enable()
        seen = self.wait_marker(last, on_poll)
        m1 = read_metrics(self.tservers)
        wall = time.time() - t0
        polls = self.polls
        if not rpcs:
            return {"markers": seen, "wall_s": wall}
        idle, poll = self.noise()
        raw = delta(m1, m0)
        rpcs = {k: raw[k] - idle[k] * wall - poll[k] * polls for k in raw}
        return {"markers": seen, "wall_s": wall, "polls": polls, "rpc_raw": raw,
                "rpc": rpcs, "idle_rpc_per_s": idle, "poll_rpc": poll}

    def wait_ready(self, table, on_poll=None):
        deadline = time.time() + self.a.timeout
        while self.rel_states().get(table) != "r":
            if time.time() > deadline:
                raise RuntimeError(f"{table} not READY after {self.a.timeout}s")
            errors = self.recent_errors()
            if any(not e.endswith(", sync 0") for e in errors):
                raise RuntimeError(f"{table}: tablesync worker failing: {errors}")
            if on_poll:
                on_poll()
            time.sleep(1)

    def verify(self, tables):
        for table in tables:
            q = (f"SELECT count(*), coalesce(sum(('x' || substr(md5(ROW({COLUMNS[table]})::text), "
                 f"1, 8))::bit(32)::int::bigint), 0) FROM {table}")
            p, s = self.pub.sql(q), self.sub.sql(q)
            if p != s:
                raise RuntimeError(f"{table} differs: publisher {p}, subscriber {s}")
        errors = self.sub_all("SELECT apply_error_count + sync_table_error_count "
                              "FROM pg_stat_subscription_stats WHERE subname = 'bench_sub'")
        # A worker that failed and restarted still converges, but its restart
        # is inside the measured time; the result says so.
        self.worker_errors = sum(int(e) for e in errors)
        if self.worker_errors:
            self.log(f"WARNING: {self.worker_errors} worker error(s) during the run")

    def segment(self, d, first, name, txns, changes):
        secs = d["markers"][first + 1] - d["markers"][first]
        return {"name": name, "txns": txns, "changes": changes, "seconds": round(secs, 3),
                "txns_per_s": round(txns / secs, 1), "changes_per_s": round(changes / secs, 1)}

    def result(self, d, segments, txns, extra=None):
        res = {"workload": self.a.workload, "publisher": self.a.publisher,
               "label": self.a.label, "time": time.strftime("%Y-%m-%d %H:%M:%S"),
               "segments": segments, "wall_s": round(d["wall_s"], 1),
               "loadavg_1m": round(os.getloadavg()[0], 1),
               "worker_errors": self.worker_errors}
        if "rpc" in d:
            res.update({
                "rpc_per_txn": {k: round(v / txns, 3) for k, v in d["rpc"].items()},
                "rpc_raw": d["rpc_raw"], "polls": d["polls"],
                "idle_rpc_per_s": {k: round(v, 2) for k, v in d["idle_rpc_per_s"].items()},
                "poll_rpc": {k: round(v, 2) for k, v in d["poll_rpc"].items()}})
        res.update(extra or {})
        return res

    # --- workloads -------------------------------------------------------

    def run_empty(self):
        """Markers only: what enabling the subscription costs by itself."""
        self.create_tables({})
        self.subscribe(["bench_marker"], enabled=False)
        self.marker()
        self.marker()
        d = self.drain()
        return self.result(d, [self.segment(d, 0, "empty", 1, 1)], 1)

    def run_oltp(self, indexed=False):
        a = self.a
        table = "bench_idx" if indexed else "bench_oltp"
        rows = a.hot + (a.clients + 1) * a.txns
        self.create_tables({table: (rows, rows)})
        self.subscribe(["bench_marker", table], enabled=False)
        self.marker()
        self.log(f"building backlog: {a.clients} x {a.txns} transactions")
        self.pub.pgbench(oltp_script(table, indexed), a.clients, a.txns,
                         {"cnt": 0, "hot": a.hot, "per_client": a.txns})
        self.marker()
        d = self.drain()
        self.verify([table])
        txns = a.clients * a.txns
        return self.result(d, [self.segment(d, 0, "oltp", txns,
                                            oltp_changes(a.clients, a.txns))], txns)

    def run_large(self, op):
        n = self.a.large_rows
        preload = 0 if op == "insert" else 2 * n
        self.create_tables({"bench_large": (preload, preload)})
        self.subscribe(["bench_marker", "bench_large"], enabled=False)
        self.marker()
        for i in range(2):
            lo, hi = i * n + 1, (i + 1) * n
            if op == "insert":
                self.pub.sql(f"INSERT INTO bench_large (id, v, pad) "
                             f"SELECT g, 0, {PAD} FROM generate_series({lo}, {hi}) g")
            elif op == "update":
                self.pub.sql(f"UPDATE bench_large SET v = v + 1 WHERE id BETWEEN {lo} AND {hi}")
            else:
                self.pub.sql(f"DELETE FROM bench_large WHERE id BETWEEN {lo} AND {hi}")
            self.marker()
        d = self.drain()
        self.verify(["bench_large"])
        # Each segment also holds the marker transaction that ends it.
        segs = [self.segment(d, i, f"{op} {n} rows", 1, n) for i in range(2)]
        return self.result(d, segs, 2)

    def rel_states(self):
        out = self.sub.sql("SELECT c.relname, r.srsubstate FROM pg_subscription_rel r "
                           "JOIN pg_class c ON c.oid = r.srrelid")
        return dict(l.split("|") for l in out.splitlines())

    def run_copy_drain(self):
        """The OLTP drain on a READY table while another table is being copied."""
        a = self.a
        rows = a.hot + (a.clients + 1) * a.txns
        self.create_tables({"bench_oltp": (rows, rows), "bench_copy": (a.copy_rows, 0)})
        self.subscribe(["bench_marker", "bench_oltp"], enabled=False)
        self.marker()
        self.log(f"building backlog: {a.clients} x {a.txns} transactions")
        self.pub.pgbench(oltp_script("bench_oltp", False), a.clients, a.txns,
                         {"cnt": 0, "hot": a.hot, "per_client": a.txns})
        self.marker()
        self.pub.sql("ALTER PUBLICATION bench_pub ADD TABLE bench_copy")
        timeline = []

        def watch():
            state = self.rel_states().get("bench_copy")
            if not timeline or timeline[-1][1] != state:
                timeline.append((time.time(), state))

        # No RPC counts: the copy's own writes cannot be told from the drain's.
        d = self.drain(after_enable=lambda: self.sub.sql(
            "ALTER SUBSCRIPTION bench_sub REFRESH PUBLICATION"), on_poll=watch, rpcs=False)
        drained_at = d["markers"][1]
        self.wait_ready("bench_copy", watch)
        watch()
        self.verify(["bench_oltp", "bench_copy"])
        copy = self.sub.sql("SELECT extract(epoch FROM min(applied_at)), "
                            "extract(epoch FROM max(applied_at)) FROM bench_copy").split("|")
        c0, c1 = float(copy[0]), float(copy[1])
        overlap = max(0.0, min(c1, drained_at) - max(c0, d["markers"][0]))
        txns = a.clients * a.txns
        seg = self.segment(d, 0, "oltp during copy", txns, oltp_changes(a.clients, a.txns))
        return self.result(d, [seg], txns, {
            "copy_rows": a.copy_rows, "copy_seconds": round(c1 - c0, 1),
            "copy_rows_per_s": round(a.copy_rows / (c1 - c0), 1),
            "drain_overlapped_by_copy": round(overlap / seg["seconds"], 2),
            "copy_states": [(round(t - timeline[0][0], 1), s) for t, s in timeline]})

    def run_copy_catchup(self):
        """A table's own catch-up: transactions committed to it while it was copied."""
        a = self.a
        self.create_tables({"bench_copy": (a.copy_rows, 0)})
        self.subscribe(["bench_marker"], enabled=True)
        self.marker()
        self.wait_marker(0)
        self.pub.sql("ALTER PUBLICATION bench_pub ADD TABLE bench_copy")
        self.sub.sql("ALTER SUBSCRIPTION bench_sub REFRESH PUBLICATION")
        self.log("waiting for the tablesync slot")
        deadline = time.time() + STALL_SECONDS
        while not self.pub.sql("SELECT 1 FROM pg_replication_slots "
                               "WHERE slot_name LIKE 'pg\\_%\\_sync\\_%'"):
            if time.time() > deadline:
                raise RuntimeError(f"no tablesync slot after {STALL_SECONDS}s")
            time.sleep(0.5)
        time.sleep(2)
        sync_pids = self.sub_all("SELECT pid FROM pg_stat_subscription WHERE relid IS NOT NULL")
        clients = 4
        per_client = a.catchup_txns // clients
        self.log(f"writing {clients} x {per_client} transactions during the copy")
        self.pub.pgbench(COPY_WRITER, clients, per_client, {"cnt": 0})
        written_state = self.rel_states().get("bench_copy")
        self.marker()
        self.wait_marker(1)
        self.wait_ready("bench_copy")
        want = clients * per_client * 3
        deadline = time.time() + STALL_SECONDS
        while self.sub.sql(f"SELECT count(*) FROM bench_copy WHERE id >= {INSERT_ID_BASE}") \
                != str(want):
            if time.time() > deadline:
                raise RuntimeError(f"catch-up rows still missing after READY + {STALL_SECONDS}s")
            time.sleep(1)
        self.verify(["bench_copy"])
        copy = self.sub.sql(
            f"SELECT extract(epoch FROM min(applied_at)), extract(epoch FROM max(applied_at)) "
            f"FROM bench_copy WHERE id < {INSERT_ID_BASE}").split("|")
        c0, c1 = float(copy[0]), float(copy[1])
        out = self.sub.sql(
            f"SELECT applied_pid, count(*), extract(epoch FROM min(applied_at)), "
            f"extract(epoch FROM max(applied_at)) FROM bench_copy "
            f"WHERE id >= {INSERT_ID_BASE} AND applied_at > to_timestamp({c1}) "
            f"GROUP BY applied_pid ORDER BY 3")
        segs = []
        for line in out.splitlines():
            pid, rows, t0, t1 = line.split("|")
            secs = max(float(t1) - float(t0), 1e-3)
            who = "tablesync" if pid in sync_pids else "apply"
            segs.append({"name": f"catch-up by {who} worker", "txns": int(rows) // 3,
                         "changes": int(rows), "seconds": round(secs, 3),
                         "txns_per_s": round(int(rows) / 3 / secs, 1),
                         "changes_per_s": round(int(rows) / secs, 1)})
        in_copy = self.sub.sql(f"SELECT count(*) FROM bench_copy WHERE id >= {INSERT_ID_BASE} "
                               f"AND applied_at <= to_timestamp({c1})")
        return {"workload": a.workload, "publisher": a.publisher, "label": a.label,
                "time": time.strftime("%Y-%m-%d %H:%M:%S"), "segments": segs,
                "copy_rows": a.copy_rows, "copy_seconds": round(c1 - c0, 1),
                "copy_rows_per_s": round(a.copy_rows / (c1 - c0), 1),
                "worker_errors": self.worker_errors,
                "writer_rows_in_copy_snapshot": int(in_copy),
                "state_when_writer_finished": written_state}

    def run_copy_ref(self):
        """One local session loading large_rows rows into the subscriber, for scale."""
        n = self.a.large_rows
        self.sub.sql("DROP TABLE IF EXISTS bench_large")
        self.sub.sql(f"CREATE TABLE bench_large ({TABLES['bench_large'][1]})")
        with tempfile.NamedTemporaryFile("w", suffix=".csv", delete=False) as f:
            for i in range(1, n + 1):
                f.write(f"{i},0,{'x' * 100}\n")
        t0 = time.time()
        self.sub.sql(f"\\copy bench_large (id, v, pad) FROM '{f.name}' WITH (FORMAT csv)")
        copy_s = time.time() - t0
        os.unlink(f.name)
        t0 = time.time()
        self.sub.sql(f"INSERT INTO bench_large (id, v, pad) SELECT g, 0, {PAD} "
                     f"FROM generate_series({n + 1}, {2 * n}) g")
        insert_s = time.time() - t0
        self.sub.sql("DROP TABLE bench_large")
        return {"workload": "copy-ref", "label": self.a.label,
                "time": time.strftime("%Y-%m-%d %H:%M:%S"), "rows": n,
                "copy_rows_per_s": round(n / copy_s, 1),
                "insert_select_rows_per_s": round(n / insert_s, 1)}

    def run(self):
        w = self.a.workload
        if w == "copy-ref":
            return self.run_copy_ref()
        self.cleanup()
        if w == "empty":
            return self.run_empty()
        if w == "oltp":
            return self.run_oltp()
        if w == "indexed":
            return self.run_oltp(indexed=True)
        if w.startswith("large-"):
            return self.run_large(w.split("-")[1])
        if w == "copy-drain":
            return self.run_copy_drain()
        return self.run_copy_catchup()


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("workload", choices=["empty", "oltp", "indexed", "large-insert",
                                        "large-update", "large-delete", "copy-drain",
                                        "copy-catchup", "copy-ref"])
    p.add_argument("--publisher", choices=["pg", "yb"], default="yb")
    p.add_argument("--label", default="", help="free text stored with the result")
    p.add_argument("--out", help="append the result to this file as one JSON line")
    p.add_argument("--sub-src", default=os.environ.get("SUB_SRC", DEFAULT_SRC))
    p.add_argument("--pub-src", default=os.environ.get("PUB_SRC"))
    p.add_argument("--pg-bin", default=os.environ.get("PG_BIN", ""))
    p.add_argument("--pg-port", type=int, default=int(os.environ.get("PG_PORT", 5440)))
    p.add_argument("--sub-host", default="127.0.0.12")
    p.add_argument("--sub-tservers", default="127.0.0.12,127.0.0.13,127.0.0.14")
    p.add_argument("--ybpub-host", default="127.0.0.11")
    p.add_argument("--clients", type=int, default=8)
    p.add_argument("--txns", type=int, default=2500, help="transactions per client")
    p.add_argument("--hot", type=int, default=100000, help="rows the updates pick from")
    p.add_argument("--large-rows", type=int, default=50000)
    p.add_argument("--copy-rows", type=int, default=1000000)
    p.add_argument("--catchup-txns", type=int, default=4000)
    p.add_argument("--poll-interval", type=float, default=2.0)
    p.add_argument("--timeout", type=int, default=1800)
    args = p.parse_args()
    args.pub_src = args.pub_src or args.sub_src

    res = Bench(args).run()
    print(json.dumps(res, indent=2))
    if args.out:
        with open(args.out, "a") as f:
            f.write(json.dumps(res) + "\n")


if __name__ == "__main__":
    sys.exit(main())
