# Master scale scenarios: results

Plan: [tserver-sim-master-scale-plan.md](tserver-sim-master-scale-plan.md). Run dirs (`runs/...`) are kept outside this repo (author's notes).

Runs 1–4 predate YSQL mode: their tables were created through `YBClient` (YCQL), with no indexes and no Postgres. Their master-side results cover load balancer moves and tablet fan-out; they do not cover object locks, catalog writes or YSQL DDL.

### Run 1: Phase 1 (1.1–1.6), 50 peers per tserver

Run dir: `runs/ms_20261216_140620_p50/` (`summary.md`, `monitor.jsonl`, `test.log`). Date: 2026-12-16.
Build: worktree `~/code/tserver-sim-yugabyte-db` at `335b4297e79` (stock master code) + the `TServerSimMasterScaleTest` fixture (uncommitted).
Settings: §2 (200 tservers, RF3, 3 zones, 3 masters, 75 ms persist latency, report batch size 100, default thread pools, lease 30 s / 1 s). Host: 6 vCPU dev host, no core pinning.
Differences from §2 in this run: master memory limit 1 GB (max master RSS 481 MB, under the limit); `slow_rwc_lock_log_ms` 5 s.

**Setup time**

| Step | Time |
|---|---|
| 3 masters start; 200 sim tservers register and send full reports | 25.5 s |
| Create 682 tables (5 × 125 + 677 × 4 = 3,333 tablets, 9,999 peers), 16 threads | 132.8 s (5.1 tables/s) |
| Settle: every tablet has a leader and 3 voters, LB idle, master view matches sim (wide tables + 2% sample) | 36.5 s |
| Total | 194.8 s (3.2 min) |

**Per phase** (HB = sim heartbeat round trip; master = leader `TSHeartbeat` handler, max over 2 s windows of p99)

| Phase | Time | Leader moves | HB p99 / max | HB > 1 s | Master TSHeartbeat p99 | "TSHeartbeat took a long time" (max) | Probe GetTableSchema / GetTableLocations p99 |
|---|---|---|---|---|---|---|---|
| Registration (before table creation) | 25 s | — | — | 36 timeouts (15 s) | — | 190 (18.5 s); 147 > 5 s; 35 > 15 s | — |
| Table creation | 133 s | — | — | — | — | 41 (2.0 s) | — |
| 1.1 idle | 300 s | 0 | 8 / 20 ms | 0 | 4 ms | 0 | 4 / 4 ms |
| 1.2 leader blacklist 50% | 26 s | 1,558 | 322 / 1,555 ms | 13 | 1,139 ms | 13 (1.6 s) | 3 / 3 ms |
| 1.2 clear | 7 s | 1,649 | 523 / 1,521 ms | 21 | 1,352 ms | 21 (1.5 s) | 4 / 3 ms |
| 1.3 data blacklist 25% (51 tservers, 2,549 replicas) | 135 s | 1,606 | 689 / 2,206 ms | 118 | 1,860 ms | 117 (2.2 s) | 5 / 5 ms |
| 1.3 remove (2,537 replicas back) | 224 s | 3,335 | 950 / 2,968 ms | 428 | 2,671 ms | 423 (3.0 s) | 5 / 4 ms |
| 1.4 preferred zone, 6 changes × 20 s | 132 s | 21,953 | 1,806 / 3,255 ms | 1,103 | 2,753 ms | 1,102 (3.3 s) | 5 / 5 ms |
| 1.5 CREATE TABLE 1000 tablets | 4.4 s | 1,000 | 401 / 997 ms | 0 | 627 ms | 0 | 5 / 4 ms |
| 1.5 DROP TABLE | 0.5 s | 0 | 7 / 24 ms | 0 | 10 ms | 0 | 3 / 5 ms |
| 1.6 ALTER w0 (125 tablets), 20 alters | 406 s | 0 | 10 / 157 ms | 0 | 141 ms | 0 | 4 / 4 ms |

All phases:
- LEASE: 0 lease losses; max lease age ≤ 1.03 s. 3,124 lease refresh failures, all during setup.
- RPC: 0 queue overflows; max queue depth 4 (`MasterYsqlLease`); `threads_running_Master` max 183 (setup), 145 (1.4).
- CPU: leader 0.6–0.9 cores average, 1.56 max (1.4).
- MRPC: client GetTableSchema / GetTableLocations p99 ≤ 5 ms, max 31 ms. Probe errors 0.
- DDL: CREATE TABLE 1000 tablets 4.4 s; DROP 0.5 s; ALTER p50 295 ms, max 362 ms.
- Sim: 0 unsupported RPCs; 0 heartbeat timeouts after setup.

Signals tripped:
- **HB (P0):** registration (35 heartbeats > 15 s), 1.3 (master p99 2.7 s), 1.4 (sim p99 1.8 s, 1,103 heartbeats > 1 s).
- **LOT:** "RPC took a long time (master_heartbeat_service.cc:478)" 1,912: TSHeartbeat held the leader shared lock long. `rwc_lock` warnings 0 (threshold `slow_rwc_lock_log_ms` 5 s).
- **MEM (watch):** leader RSS 311 MB after setup, 457 MB after 1.4, 437 MB at the end. Not conclusive; tcmalloc and `mem_tracker_server` gauges were not collected in this run (fixed in `ms_monitor.py` for the next runs).

Other master warnings (symptoms of master view lag during moves):
- `async_rpc_tasks.cc:958` "ChangeConfig() failed on leader ... No further retry": 1,016 (1.3 add), 2,001 (1.3 remove).
- `async_rpc_tasks.cc:1073` "Incorrect state config leader ... for a leader step down op": 867 (1.4).
- `master_heartbeat_service.cc:1169` "Stale heartbeat for Tablet": 408 (1.3 add), 838 (1.3 remove).

Not verified: why heartbeats take 1–3 s in 1.3 and 1.4 with no `rwc_lock` warning. Next run: `--slow_rwc_lock_log_ms=500` on the masters to show tablet lock waits under 5 s.

### Run 2: Phase 1 (1.1–1.6), 100 peers per tserver

Run dir: `runs/ms_20261216_151159_p100/`. Settings: §2, master memory limit 4 GB, `slow_rwc_lock_log_ms=500`.
An earlier attempt (`runs/ms_20261216_143610_p100_killed_at_32min/`) was killed by `run-test.sh` at 32 minutes during 1.4; its 1.1–1.3 numbers match this run.

**Setup time**

| Step | 50 peers (Run 1) | 100 peers |
|---|---|---|
| Registration of 200 tservers | 25.5 s | 25.2 s |
| Table creation | 682 tables, 132.8 s (5.1 tables/s) | 1,359 tables (5 × 250 + 1,354 × 4 = 6,666 tablets), 266.7 s (5.1 tables/s) |
| Settle | 36.5 s | 42.5 s |
| Total | 194.8 s (3.2 min) | 334.5 s (5.6 min) |

Creation rate is flat at 5.1 tables/s (16 threads). Projection: 200 peers ≈ 10 min, 400 peers ≈ 19 min (5,405 tables).

**Per phase**

| Phase | Time | Leader moves | HB p99 / max | HB > 1 s | HB timeouts | Master TSHeartbeat p99 | Leader CPU avg / max | Probe GetTableSchema / GetTableLocations p99 |
|---|---|---|---|---|---|---|---|---|
| 1.1 idle | 300 s | 0 | 7 / 30 ms | 0 | 0 | 3 ms | 0.82 / 0.92 | 3 / 3 ms |
| 1.2 leader blacklist 50% | 57 s | 3,142 | 388 / 1,546 ms | 28 | 0 | 1.4 s | 0.99 / 1.84 | 6 / 5 ms |
| 1.2 clear | 16 s | 3,974 | 1,066 / 2,110 ms | 104 | 0 | 2.0 s | 1.10 / 3.75 | 16 / 12 ms |
| 1.3 data blacklist 25% (5,097 replicas) | 356 s | 2,826 | 531 / 2,559 ms | 148 | 0 | 2.1 s | 0.92 / 1.74 | 5 / 5 ms |
| 1.3 remove (5,096 replicas back) | 529 s | 7,661 | 1,200 / 6,114 ms | 1,372 | 0 | 5.0 s | 1.00 / 3.42 | 8 / 8 ms |
| 1.4 preferred zone, 6 changes × 20 s | 193 s | 24,358 | **11,202 / 14,948 ms** | 1,844 | **61** (931 failures) | **18.2 s** | **4.51 / 5.82** | 54 / 54 ms |
| 1.5 CREATE TABLE 1000 tablets | 4.3 s | 1,000 | 586 / 2,462 ms | 16 | 0 | 1.3 s | 0.92 / 1.85 | 8 / 8 ms |
| 1.5 DROP TABLE | 0.5 s | 0 | 6 / 18 ms | 0 | 0 | 3 ms | 0.87 / 1.16 | 3 / 2 ms |
| 1.6 ALTER w0 (250 tablets), 20 alters | 406 s | 0 | 11 / 165 ms | 0 | 0 | 98 ms | 0.82 / 1.01 | 5 / 5 ms |

All phases:
- LEASE: 0 lease losses; max lease age ≤ 1.43 s. `RefreshYsqlLease` p99 ≤ 5 ms, except 1.4: 88 ms (max 161 ms).
- RPC: 0 queue overflows; max queue depth 8 (`MasterYsqlLease`, 1.4); `threads_running_Master` max 189.
- MRPC: master GetTableSchema / GetTableLocations p99 ≤ 25 ms, except 1.4: 68 / 43 ms. Client p99 ≤ 16 ms, except 1.4: 54 ms.
- MEM: leader tcmalloc allocated 597–680 MB outside 1.4, 740 MB peak in 1.4; RSS rose from 510 MB (1.1) to 713 MB (end) while allocated bytes stayed flat. No leak evidence; RSS growth is consistent with allocator caching (not verified).
- DDL: CREATE TABLE 1000 tablets 4.3 s; DROP 0.46 s; ALTER p50 276 ms, max 426 ms.
- Lock warnings (threshold 0.5 s), 1.4: 30,849 "Long time holding write then commit lock", 8,278 "Long time holding write lock", 5,665 "Long time trying to take write lock".

Change from 50 to 100 peers per tserver:
- 1.4: HB p99 1.8 s → 11.2 s; 0 → 61 heartbeat timeouts; leader CPU 0.84 → 4.51 cores average.
- 1.3 remove: HB max 3.0 s → 6.1 s; heartbeats > 1 s 428 → 1,372.
- 1.2 clear: HB p99 0.52 s → 1.07 s.

Caveat on 1.4: each lock warning above `slow_rwc_lock_log_ms` captures a stack trace (`rwc_lock.cc`), and this run logged about 45k of them. That adds master CPU. Control run (1.4 at 100 peers, default 5 s threshold) below.

### Run 3: control for 1.4 at 100 peers per tserver

Run dir: `runs/ms_20261216_155359_p100/`. Scenarios: 1.1 idle (120 s), then 1.4. `slow_rwc_lock_log_ms` 5 s (default). Setup 323 s.

| 1.4 at 100 peers | Run 2 (0.5 s lock warnings, after 1.2–1.3) | Run 3 (5 s, after idle) |
|---|---|---|
| Leader moves | 24,358 | 43,464 |
| HB p99 / max | 11.2 s / 14.9 s | 874 ms / 1,643 ms |
| HB > 1 s / timeouts | 1,844 / 61 | 152 / 0 |
| Master TSHeartbeat p99 | 18.2 s | 1.44 s |
| Leader CPU avg / max | 4.51 / 5.82 cores | 0.99 / 1.24 cores |
| `rwc_lock` warnings | ~45k | 0 |
| Probe p99 | 54 ms | 6 ms |

- The Run 2 1.4 result is mostly the cost of the lock warnings: each one captures a stack trace. Not isolated: Run 3 also ran 1.4 right after idle instead of after 1.2–1.3.
- Hypothesis for production: in a lock convoy with thousands of `rwc_lock` warnings per minute (2026-10-08 incident: 2,800–7,500/min at the default 5 s), the stack-trace capture adds master CPU and lengthens the convoy. Not measured.
- Clean 100-peer numbers for 1.2–1.3 (5 s threshold) are in the killed attempt `runs/ms_20261216_143610_p100_killed_at_32min/`: 1.2 add HB p99 385 ms / max 1.9 s; 1.2 clear 658 ms / 1.3 s; 1.3 add 610 ms / 2.4 s; 1.3 remove 883 ms / 3.9 s, 1,050 heartbeats > 1 s.
- Order effect (not isolated): 1.4 at 50 peers after 1.3 had HB p99 1.8 s; 1.4 at 100 peers after idle had 0.87 s. Candidate: global leader balancing deferred during 1.3 (`load_balancer_num_idle_runs`, #36984) runs during 1.4.
- Rule for later runs: `slow_rwc_lock_log_ms` stays at 5 s; use 0.5 s only in a run dedicated to finding lock waits.

### Run 4: Phase 1 (1.1–1.6), 200 peers per tserver

Run dir: `runs/ms_20261216_160508_p200/`. Settings: §2, master memory limit 4 GB, `slow_rwc_lock_log_ms` 5 s. Test passed.

**Setup time**: registration 27.5 s; 2,713 tables (5 × 500 + 2,708 × 4 = 13,332 tablets) in 519.6 s (5.2 tables/s); settle 60.5 s; total 607.6 s (10.1 min).

| Phase | Settle | Leader moves | HB p99 / max | HB > 1 s | Master TSHeartbeat p99 | Leader CPU avg / max |
|---|---|---|---|---|---|---|
| 1.1 idle | — | 0 | 5 / 26 ms | 0 | 2 ms | 0.95 / 1.10 |
| 1.2 leader blacklist 50% | 129 s | 5,916 | 361 / 1,021 ms | 1 | 0.79 s | 1.04 / 1.23 |
| 1.2 clear | 37 s | 8,005 | 751 / 1,262 ms | 35 | 1.15 s | 1.01 / 1.24 |
| 1.3 data blacklist 25% (10,199 replicas) | 990 s | 5,530 | 410 / 1,547 ms | 142 | 1.47 s | 0.96 / 1.27 |
| 1.3 remove | **not settled after 1,770 s** (11,235 replicas moved back) | 17,169 | 578 / 2,635 ms | 1,436 | 2.41 s | 0.98 / 1.64 |
| 1.4 preferred zone, 6 × 20 s | 833 s | 43,387 | 1,326 / 3,529 ms | 2,638 | 3.39 s | 1.03 / 1.90 |
| 1.5 CREATE TABLE 1000 tablets (4.35 s) | 0.3 s | 1,000 | 493 / 2,021 ms | 17 | 1.17 s | 0.94 / 1.19 |
| 1.5 DROP TABLE (0.47 s) | 0.2 s | 0 | 5 / 25 ms | 0 | 2 ms | 1.00 / 1.24 |
| 1.6 ALTER w0 (500 tablets), p50 266 ms, max 372 ms | — | 0 | 10 / 118 ms | 0 | 111 ms | 0.96 / 1.17 |

- LEASE: 0 losses; max lease age 1.49 s. Heartbeat timeouts after setup: 0.
- 1.4 ran while 1.3 rebalancing may still have been running; not comparable with 1.4 at 50 / 100 peers.
- Replica move rate in 1.3 add: 18.5/s (50 peers), 14.3/s (100), 10.3/s (200).
- MEM: leader RSS 905 MB (1.1) → 1,165 MB (1.4) → 1,088 MB (end); tcmalloc allocated 732 MB (1.1) → 1,090 MB (1.4) → 952 MB (end). Allocated bytes stay ~220 MB above the 1.1 value after 1.4 with no net table change; not conclusive without repeat cycles. RSS above 1 GB: the `ExternalMiniCluster` default limit would have been hit.


### YSQL mixed mode: bring-up notes (2026-12-16)

- Pinning only `system.transactions` with table placement fails: the master then treats it as a placement-local transaction table (`GetPlacementLocalTransactionStatusTables`, comment "system.transaction is filtered out because it cannot have a placement set"), and DDL transactions fail with "Unknown transaction" / "expired or aborted".
- With the cluster placement on the simulated zones, the load balancer moves the system tables created at startup (`pg_advisory_locks`, `pg_auto_analyze_table`, `yb_system.pg_yb_notifications`) onto simulated tservers; their Raft groups then mix real and simulated peers.
- Working layout: cluster placement on the real zone; user tables placed explicitly on the simulated zones.
- Smoke run (`runs/smoke_20261216_174630_12ts_ysql/`, 12 simulated tservers, 30-tablet YSQL table, 75 ms): CREATE TABLE 5.2 s, DROP 4.6 s, ALTER ADD / DROP COLUMN 1.6–1.7 s; `AcquireObjectLocksGlobal` p99 150–195 ms; `ReleaseObjectLocksGlobal` p99 390–520 ms; `RefreshYsqlLease` p99 114–134 ms during DDL (< 1 ms idle); 0 unsupported RPCs.

## YSQL runs

### Run Y1: Phase 1 (1.1–1.6, 1.10), YSQL, 50 peers per tserver

Run dir: `runs/ms_20261216_182458_p50/`. Settings: plan §2; all tables YSQL in tablespace `sim_ts`, one inline UNIQUE index each; 1 real PG tserver; master memory limit 4 GB; `slow_rwc_lock_log_ms` 5 s. Test passed; 0 unsupported RPCs.

**Setup time**: registration 22.2 s; 344 tables (5 × (121 + 4) + 339 × (4 + 4) = 3,337 tablets, 10,011 peers) from 16 PG sessions in 434.6 s (0.79 tables/s, about 20 s per CREATE TABLE); settle 30.1 s; total 486.9 s (8.1 min). Projection at the same rate: 100 peers ≈ 15 min, 200 peers ≈ 29 min, 400 peers ≈ 57 min.

| Phase | Settle | Leader moves | HB p99 / max | HB > 1 s | Master TSHeartbeat p99 | `AcquireObjectLocksGlobal` p99 | `ReleaseObjectLocksGlobal` p99 | Leader CPU avg / max |
|---|---|---|---|---|---|---|---|---|
| Setup: 16 parallel CREATE TABLE | — | — | — | 54 timeouts (registration) | 16.9 s (registration) | **18.5 s** | 1.1 s | 0.93 / 1.39 |
| 1.1 idle | — | 0 | 10 / 43 ms | 0 | 3 ms | — | — | 0.73 / 0.92 |
| 1.2 leader blacklist 50% | 23 s | 1,621 | 305 / 1,113 ms | 2 | 0.82 s | — | — | 0.91 / 1.23 |
| 1.2 clear | 8 s | 1,699 | 366 / 1,097 ms | 3 | 0.87 s | — | — | 0.80 / 1.10 |
| 1.3 data blacklist 25% | 128 s | 1,423 | 622 / 2,162 ms | 76 | 1.50 s | — | — | 0.85 / 1.10 |
| 1.3 remove | 170 s | 2,899 | 1,173 / 4,422 ms | 492 | 3.31 s | — | — | 0.82 / 1.31 |
| 1.4 tablespace leader rotation, 6 × 40 s | 24 s | 21,916 | 1,438 / 3,276 ms | 978 | 2.98 s | 215 ms | 379 ms | 0.79 / 1.53 |
| 1.5 CREATE (1000 + 4 index tablets) / DROP, 10 cycles | — | 10,052 | 305 / 1,733 ms | 97 | 1.47 s | 232 ms | 447 ms | 0.76 / 1.33 |
| 1.6 ALTER w0 (125 tablets), 20 alters | — | 0 | 18 / 150 ms | 0 | 143 ms | 197 ms | 502 ms | 0.70 / 1.03 |
| 1.10 CREATE INDEX on w0 (121 base tablets), 5 cycles | — | 21 | 14 / 249 ms | 0 | 236 ms | 424 ms | 442 ms | 0.71 / 1.02 |

DDL latency (client): CREATE TABLE p50 10.2 s (max 10.7 s); DROP TABLE p50 6.2 s; ALTER ADD / DROP COLUMN p50 1.6 s (max 1.8 s); CREATE INDEX p50 28.9 s (max 29.7 s; includes the 10–20 s simulated backfill; 605 `BackfillIndex` RPCs = 5 × 121); DROP INDEX p50 2.7 s.

Other: 0 lease losses, max lease age 1.09 s; `RefreshYsqlLease` max 1.29 s (setup), 365 ms (1.10), 234 ms (idle); 0 queue overflows, max queue depth 4; `threads_running_Master` max 185; probe GetTableSchema / GetTableLocations p99 ≤ 8 ms; leader RSS 400 → 523 MB, tcmalloc allocated 554–585 MB (flat); `rwc_lock` warnings 0 (5 s threshold); 7 DDL retries during setup.

Problems found:
1. **Object-lock acquire under concurrent DDL (OL, P0):** `AcquireObjectLocksGlobal` p99 18.5 s while 16 sessions ran CREATE TABLE (each CREATE about 20 s; 10 s when run alone in 1.5). Not separated: waiting on locks held by the other sessions vs fan-out to 201 tservers. Next: same setup with 1, 4, 16 sessions.
2. **Long heartbeats in load balancer phases (HB, P0):** 1.3 remove sim p99 1.17 s, master p99 3.3 s, max 4.4 s; 1.4 sim p99 1.44 s, 978 heartbeats > 1 s. Same range as the YCQL runs at this scale.
3. **Registration storm (HB, P0):** 54 heartbeat timeouts (15 s), master `TSHeartbeat` up to 20 s while 200 tservers register (all runs).
4. **Release slower than acquire (OL, watch):** `ReleaseObjectLocksGlobal` p99 380–500 ms in every DDL phase vs acquire 200–420 ms; also nonzero in 1.1–1.2 with no DDL running (cause not checked).
5. **DDL latency (P1):** CREATE TABLE 10 s, CREATE INDEX 29 s, ALTER 1.6 s at 75 ms persist latency.

### Run Y2: Phase 1 (1.1–1.6, 1.10), YSQL, 100 peers per tserver

Run dir: `runs/ms_20261216_191843_p100/`. Settings as Y1. Test passed; 0 unsupported RPCs.

**Setup time**: registration 22.2 s; 682 tables (5 × (246 + 4) + 677 × (4 + 4) = 6,666 tablets, 19,998 peers) in 916.3 s (0.74 tables/s; 100 tables per 120–125 s at the start, per 150 s at the end); settle 69.8 s; total 1,008 s (16.8 min).

| Phase | Settle | Leader moves | HB p99 / max | HB > 1 s | Master TSHeartbeat p99 | `AcquireObjectLocksGlobal` p99 | `ReleaseObjectLocksGlobal` p99 | Leader CPU avg / max |
|---|---|---|---|---|---|---|---|---|
| Setup: 16 parallel CREATE TABLE | — | — | — | 53 timeouts (registration) | 17.0 s (registration) | **18.2 s** | **3.3 s** | 0.98 / 1.34 |
| 1.1 idle | — | 0 | 9 / 32 ms | 0 | 3 ms | — | 420 ms | 0.89 / 1.00 |
| 1.2 leader blacklist 50% | 24 s | 3,024 | 610 / 1,677 ms | 12 | 1.03 s | — | 326 ms | 1.02 / 1.21 |
| 1.2 clear | 12 s | 3,865 | 1,202 / 1,915 ms | 126 | 1.90 s | — | 299 ms | 0.95 / 1.39 |
| 1.3 data blacklist 25% | 284 s | 2,654 | 641 / 2,116 ms | 181 | 1.93 s | — | 360 ms | 0.91 / 1.35 |
| 1.3 remove | 680 s | 8,096 | 973 / 3,378 ms | 1,276 | 3.24 s | — | — | 0.94 / 1.46 |
| 1.4 tablespace leader rotation, 6 × 40 s | 43 s | 44,274 | **2,046** / 3,372 ms | **2,845** | 3.03 s | 222 ms | 401 ms | 1.04 / 1.79 |
| 1.5 CREATE (1000 + 4 index tablets) / DROP, 10 cycles | — | 10,040 | 308 / 1,651 ms | 73 | 1.26 s | 245 ms | 457 ms | 0.90 / 1.40 |
| 1.6 ALTER w0 (250 tablets), 20 alters | — | 0 | 27 / 166 ms | 0 | 155 ms | 184 ms | 545 ms | 0.83 / 1.09 |
| 1.10 CREATE INDEX on w0 (246 base tablets), 5 cycles | — | 20 | 67 / **3,318** ms | **184** | **3.05 s** | 406 ms | 420 ms | 0.85 / 1.16 |

DDL latency (client): CREATE TABLE p50 10.3 s (max 12.6 s); DROP p50 6.3 s; ALTER p50 1.6 s (max 2.3 s); CREATE INDEX p50 30.8 s (1,230 `BackfillIndex` RPCs = 5 × 246); DROP INDEX p50 2.7 s.

Other: 0 lease losses, max lease age 1.61 s; `RefreshYsqlLease` max 1.58 s (setup); 0 queue overflows, max queue depth 6; `threads_running_Master` max 185; probe p99 ≤ 9 ms; leader RSS 572 → 750 MB, tcmalloc allocated 673–732 MB.

Change from 50 to 100 peers (YSQL):
- 1.4: HB p99 1.44 s → 2.05 s; heartbeats > 1 s 978 → 2,845.
- 1.2 clear: HB p99 0.37 s → 1.20 s.
- 1.10 CREATE INDEX: heartbeats > 1 s 0 → 184, master TSHeartbeat p99 0.24 s → 3.05 s. Base tablets 121 → 246.
- Setup `ReleaseObjectLocksGlobal` p99 1.1 s → 3.3 s; acquire unchanged at about 18 s.

New problem found:
6. **Heartbeat stall during CREATE INDEX backfill (HB, P0):** at 246 base tablets, 184 heartbeats > 1 s (max 3.3 s) while backfill RPCs complete; in the same window the catalog manager background task ran 1.4 s per pass 165 times ("RPC took a long time (catalog_manager_bg_tasks.cc:348)") and the master logged "Could not launch backfill … Backfill already in progress" 97 times (`backfill_index.cc:640`). Runs Y1–Y2 used one `BackfillIndex` RPC per base tablet (10–20 s, then "done"), 5 cycles, 4 index tablets. Not verified: candidate is per-tablet backfill bookkeeping (`BackfillTablet::UpdateBackfilledUntil` writes the index table entry, 75 ms each) holding the table lock that heartbeats for the same table need. Next: a 1.10-only run with `--tserver_sim_ms_slow_rwc_lock_log_ms=500`.

### Run Y3: Phase 1 (1.1–1.6, 1.10), YSQL, 200 peers per tserver

Run dir: `runs/ms_20261216_202944_p200/`. Settings as Y1. Test passed; 0 unsupported RPCs.

**Setup time**: 1,359 tables (13,332 tablets, 39,996 peers) in 1,944 s (0.70 tables/s); settle 987 s (load balancer evening out replicas); total 2,955 s (49 min).

| Phase | HB p99 / max | HB > 1 s | Master TSHeartbeat p99 | Leader CPU avg / max |
|---|---|---|---|---|
| 1.1 idle | 6 / 46 ms | 0 | 4 ms | 0.99 / 1.12 |
| 1.2 leader blacklist 50% | 658 / 1,600 ms | 45 | 1.34 s | 1.09 / 1.25 |
| 1.2 clear | 1,264 / 2,168 ms | 231 | 1.89 s | 1.10 / 1.49 |
| 1.3 data blacklist 25% | 560 / 3,390 ms | 387 | 2.97 s | 0.97 / 1.51 |
| 1.3 remove (not settled after 1,770 s) | 833 / 5,125 ms | 2,346 | 3.98 s | 1.00 / 1.81 |
| 1.4 tablespace leader rotation | 2,984 / 5,891 ms | 6,470 | 5.01 s | 1.21 / 2.42 |
| 1.5 CREATE / DROP 1000 tablets | 298 / 1,701 ms | 64 | 1.18 s | 1.01 / 1.44 |
| 1.6 ALTER w0 (500 tablets) | 20 / 164 ms | 0 | 157 ms | 0.99 / 1.25 |
| 1.10 CREATE INDEX on w0 (496 base tablets) | 88 / 4,464 ms | 318 | 4.39 s | 1.00 / 1.85 |

DDL: CREATE TABLE p50 14.0 s, DROP 6.4 s, ALTER 1.7 s, CREATE INDEX 32.9 s. Object locks (single DDL): acquire p99 ≤ 445 ms, release ≤ 467 ms. 0 lease losses (max lease age 1.9 s); 0 queue overflows (max depth 16, `MasterYsqlLease`, 1.4); leader tcmalloc allocated 643 MB (idle) – 1,021 MB (peak, setup); RSS 850 – 1,146 MB.

### Run Y4: 1.10 CREATE INDEX with a 5-minute backfill per tablet, YSQL, 100 peers per tserver

Run dir: `runs/ms_20261216_224518_p100/`. Scenarios: 1.1 idle (120 s), 1.10 (2 cycles). Backfill: each `BackfillIndex` chunk 10–20 s, resume key until 300 s per tablet. Test passed.

- CREATE INDEX on w0: 246 base tablets, 246 index tablets (`SPLIT INTO`); 10,093 `BackfillIndex` RPCs for 492 tablet backfills; CREATE INDEX 332 s.
- Heartbeats: sim p99 15 ms, 11 heartbeats > 1 s, max 1.8 s; master `TSHeartbeat` p99 peak 1.4 s (one 2 s window). 0 lease losses; leader CPU 0.86 avg / 1.15 max; 0 queue overflows; object locks acquire / release p99 414 / 395 ms.
- Compared with Y2 (single 10–20 s chunk per tablet, 184 heartbeats > 1 s, max 3.3 s): spreading the backfill over 5 min removed most of the stall. Candidate: in Y2 all 246 tablets finished within the same 10 s window; here completions are spread out. Not verified.
