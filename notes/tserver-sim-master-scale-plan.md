# Master scale scenarios for the tserver simulator

Date: 2026-12-16.

Sources:
- Internal master scaling test plan ("test plan §3.x" below refers to its sections).
- Dmitry's framework: `~/code/gcloud-test-framework` at `fbbbbd7`. File refs below are relative to that repo; `D:n` = `config/default.yaml` line n.
- Simulator notes: `00-final-plan.md` (simulator design notes, not in this repo), `09-scenarios.md` (simulator design notes, not in this repo), [tserver-simulator-implementation.md](../architecture/design/tserver-simulator-implementation.md).

Per-scenario operation knobs start at Dmitry's values. Cluster scale and persist latency are fixed in §2.

## 1. Method

Per scenario:
1. Run 1.1 (idle fleet) at the same peer step. It is the baseline for CPU, memory and warning counts.
2. Scale sweep: peers per tserver 50 → 100 → 200 → 400 (Mixed shape, §2), operation knobs at start values.
3. Intensity sweep at 400 peers per tserver: raise one operation knob per step (about 2x).
4. At the first step with a P0 signal (§3): repeat that step and the step below it twice. Run-to-run variance is not measured yet.
5. Record the bottleneck (§4). Then go on to the next knob.

Discard a run if sim timer lag > 100 ms or `SimStats::unsupported_rpcs` > 0. A sim limit is not a master limit.

How to run (1.1–1.6, 1.10; test `TServerSimMasterScaleTest.Phase1` in `src/yb/integration-tests/tserver_sim-itest.cc`, worktree `~/code/tserver-sim-yugabyte-db`):

```
tools/ms_run.sh <peers_per_tserver> [--tserver_sim_ms_<knob>=<value> ...]
```

The run tools and run directories are kept outside this repo (author's notes).

| File | Role |
|---|---|
| `tools/ms_run.sh` | Starts the collector and the test; writes `runs/ms_<time>_p<peers>/` |
| `tools/ms_monitor.py` | Every 2 s, per master: CPU cores, RSS, leader flag, handler latency histograms (reset per read), `rpcs_in_queue_*`, `threads_running_Master*`, `rpcs_queue_overflow` → `monitor.jsonl` |
| `tools/ms_summarize.py` | Per phase: leader metrics, master WARNING counts by type (LOT, lock warnings, queue full, full-report rejects), top call sites → `summary.md` |

Test output: one `TSERVER_SIM_SETUP` line (setup timing) and one `TSERVER_SIM_RESULT` line per phase (sim heartbeat RTT, lease, probe GetTableSchema / GetTableLocations latency).
Scenario knobs: `--tserver_sim_ms_*` flags in the test file.
`ms_run.sh` runs the test binary directly: `yb_build.sh` / `run-test.sh` kill any test after 32 minutes (`PROCESS_TREE_SUPERVISOR_TEST_TIMEOUT_SEC` in `build-support/common-test-env.sh`; `YB_TEST_TIMEOUT` does not change it).

## 2. Cluster scale and fixed settings

| Setting | Value | Set by |
|---|---|---|
| Tservers | 200 | `tserver_sim_*_num_tservers` |
| Peers per tserver (tablet replicas; replication included) | start 50; steps 50, 100, 200, 400 (target); 800 optional for headroom | tables × tablets per table × RF / 200 |
| Total peers | 10k, 20k, 40k, 80k | — |
| Tablets at RF3 / RF7 | 3,333 / 1,429 at 50 peers per tserver; 26,667 / 11,429 at 400 | — |
| Table shape | Mixed (below) | sim setup (MIXED, §5) |
| Sys catalog persist latency | 75 ms | `tserver_sim_scale_sys_catalog_latency_ms=75` (`--log_inject_latency`) |
| Master thread pools and queues | defaults: `rpc_workers_limit` 1024, `master_svc_queue_length` 1000, `master_ysql_lease_svc_queue_length` 1000 | do not set `tserver_sim_scale_master_rpc_workers` |
| Masters | 3 | `ExternalMiniCluster` |
| Master memory limit | 4 GB (`--memory_limit_hard_bytes`); `ExternalMiniCluster` default is 1 GB | master flag |
| Lock wait logging | `--slow_rwc_lock_log_ms` 5 s (default). 0.5 s only in dedicated diagnosis runs: each warning captures a stack trace and adds master CPU (Run 3) | `--tserver_sim_ms_slow_rwc_lock_log_ms` |
| Zones | 3, placement min 2 replicas per zone | sim `zones`; `modify_placement_info` |
| `catalog_manager_report_batch_size` | 100 (Dmitry main; default 1) | master flag |
| `tablet_report_limit` | 1000 (default) | master flag |
| Lease TTL / refresh | 30 s / 1 s (defaults); 180 s / 30 s (Dmitry main) as a variant | `master_ysql_operation_lease_ttl_ms`, `ysql_lease_refresher_interval_ms` |
| LB limits | Dmitry main: `load_balancer_max_concurrent_tablet_remote_bootstraps` 240, `load_balancer_max_concurrent_adds` 480 | master flags |
| Host | 200 tservers is at the limit of a 6 vCPU, 15 GB dev host (N ≤ 150–200). Pin masters and sim to separate cores, or use the 16 vCPU dev-clone host | `taskset` |

### Table shape: Mixed

All tables are YSQL tables in tablespace `sim_ts`. Each has one inline `UNIQUE` constraint: an index created by the CREATE TABLE statement, 4 tablets (`--tserver_sim_ms_indexes_per_table`, `--tserver_sim_ms_index_tablets`). A constraint index takes no SPLIT INTO clause (`gram.y`), so its tablet count comes from `ysql_num_tablets` on the real tserver, which the harness sets from `--tserver_sim_ms_index_tablets`.

- 5 wide tables: tablets on every tserver (≥ 200 peers each). About 19% of peers, index included.
- Small tables: 4 tablets each (`ysql_num_tablets=4` on Dmitry's main cluster) + 4 index tablets. About 81% of peers.
- Both groups double at each step. Bulk-DROP incident shape: LB wakes on the wide tables during small-table DDL.

| Peers per tserver | RF | Wide tables (base + index tablets) | Small tables (base + index tablets) | Tablets | Total peers |
|---|---|---|---|---|---|
| 50 | 3 | 5 × (121 + 4) | 339 × (4 + 4) | 3,337 | 10,011 |
| 100 | 3 | 5 × (246 + 4) | 677 × (4 + 4) | 6,666 | 19,998 |
| 200 | 3 | 5 × (496 + 4) | 1,354 × (4 + 4) | 13,332 | 39,996 |
| 400 | 3 | 5 × (996 + 4) | 2,708 × (4 + 4) | 26,664 | 79,992 |
| 400 | 7 | 5 × (425 + 4) | 1,160 × (4 + 4) | 11,425 | 79,975 |

Later variants: Wide (~27 tables × 1000 tablets at RF3); Many small (~4,900 relations × ~5 tablets, like the anonymized test schema); 2 indexes per table (anonymized test schema: ~1,915 tables, ~3,000 indexes).

Setup: `CREATE TABLE IF NOT EXISTS ... SPLIT INTO n TABLETS` from 16 parallel PG sessions, retried on errors from concurrent DDL.

Open:
- **RF.** Dmitry runs RF7; at a fixed peer count the RF changes the tablet count and the reports per tablet change. Proposal: RF3 for the sweeps, RF7 at 400 peers per tserver.

## 3. Failure signals

| ID | Signal | Pri | Threshold (proposal) | Source |
|---|---|---|---|---|
| LEASE | Failure to retain YSQL lease | P0 | any lease loss; warning at max lease age > TTL / 2 | sim lease-loss counter, `MaxLeaseAge()`; `handler_latency_yb_master_MasterYsqlLease_RefreshYsqlLease` |
| HB | Long heartbeats | P0 | p99 > 1 s; any heartbeat timeout (15 s, `heartbeat_rpc_timeout_ms`) | sim RTT samples; `handler_latency_yb_master_MasterHeartbeat_TSHeartbeat`; log "TSHeartbeat took a long time" (`master_ts_heartbeat_long_operation_warning_ms` 1 s) |
| MRPC | Long master client RPCs | P0 | p99 > 100 ms; any > 1 s | `handler_latency_yb_master_MasterDdl_GetTableSchema`, `handler_latency_yb_master_MasterClient_GetTableLocations`, `..._GetTabletLocations`; client-side latency from the harness probe (no PG backends issue these RPCs in the sim; the probe calls them at a fixed rate) |
| CPU | High master CPU | P0 | leader > 2x idle baseline (1.1) at the same peer step for ≥ 30 s, or ≥ 80% of its pinned cores | `cpu_utime` + `cpu_stime` per master (Δ / Δwall = cores) |
| RPC | Master RPC threads full (default pool sizes) | P0 | any `rpcs_queue_overflow`; `rpcs_in_queue_<service>` > 0 for ≥ 10 s; `threads_running_Master` near `rpc_workers_limit` | master metrics; log "dropped due to backpressure. The ... queue is full" |
| OL | Long object lock acquire / release | P0 | p99 > 1 s; any > 10 s | `handler_latency_yb_master_MasterDdl_AcquireObjectLocksGlobal`, `..._ReleaseObjectLocksGlobal`; Dmitry's `collectors/table_lock_metrics.py` |
| MEM | High master memory or leak | P0 | peak > 2x idle baseline; leak: after 10 identical cycles and settle, RSS or root `mem_tracker` > 10% over the pre-cycle value, or rising per cycle | `/proc/<pid>/status` VmRSS per master; `/mem-trackers` |
| LOT | Long operation trackers and lock warnings (catch-all) | P0 | any new call site vs 1.1 baseline; count per minute | master WARNING lines: `LongOperationTracker` "running for" / "took a long time" (TSHeartbeat, `CatalogManagerBgTasks::RunOnceAsLeader`, snapshot `Poll`, "Waiting for task ... to finish in progress step"); `rwc_lock` "Long time trying to take write lock", "Long time holding write lock", "Long time holding write then commit lock" |
| DDL | Long DDL execution time | P1 | > 10x its time at 50 peers per tserver | scenario log |
| CONV | Master view diverges | P1 | master tablet locations do not match sim 2 min after the operation ends | sim vs `GetTableLocations` |

YSQL-only signals: OL needs YSQL mode (§5). LEASE is measured in every run: the sim lease loop runs with or without PG.

## 4. Bottleneck record (per failing step)

| Field | Content |
|---|---|
| Knobs | peer step, table shape, RF, operation knobs; same for the step below |
| Signals | every §3 signal with its value, not only the one that tripped |
| Master metrics | TSHeartbeat p50/p99/max, queue time vs handler time; sys catalog write latency; `rpcs_in_queue_*`; `threads_running_Master*`; CPU cores per master; RSS and `mem_tracker`; `catalog_load_ms` |
| LOT counts | per message / call site per minute, all masters |
| Stacks | `/threadz` at 1 s during the burst; `perf record` on the leader; `/mem-trackers` at peak |
| Path | function and lock that blocks (e.g. `ProcessTabletReportBatch` tablet write locks across `SysCatalogTable::Upsert`) |
| Issue | existing GH issue, or new |

## 5. Simulator features

| ID | Feature | Status | LOC (00-final-plan §9) |
|---|---|---|---|
| Base | CreateTablet, RunLeaderElection, LeaderStepDown, ChangeConfig, RBS timer, DeleteTablet, AlterSchema; `SetPaused`, `Restart`, `SetHeartbeatRpcTimeout`, `rbs_delay`; lease loop | Built | — |
| YSQL | 1 real tserver with PG in zone `real` (default, `--tserver_sim_ms_ysql`). Cluster placement on that zone (RF1): system tables (transaction status, advisory locks, auto analyze, notifications) stay there. Scenario tables are YSQL tables in tablespace `sim_ts` over the simulated zones (`default_tablespace`), so their tablets go to the simulated tservers. Sim replies OK to `AcquireObjectLocks`, `ReleaseObjectLocks`, `WaitForYsqlBackendsCatalogVersion`, `WaitForLockersMultiple` | Built 2026-12-16 (uncommitted) | — |
| EMPTY | Sim answers `Read` with no rows (PG reads the base table when CREATE TABLE builds a UNIQUE index) and `MarkNonConcurrentIndexDone` with OK | Built 2026-12-16 (uncommitted) | — |
| BF | Dummy backfill: `GetSafeTime` returns the current time; `BackfillIndex` answers "done" after a random 10–20 s (`SimOptions::backfill_delay_{min,max}`) from the timer thread; `BackfillDone` OK | Built 2026-12-16 (uncommitted) | — |
| SNAP | `TabletSnapshotOp` | Not built | (above) |
| SPLIT | `SplitTablet`; `storage_metadata` in reports | Not built | (above) + 100 |
| CHAOS | Scenario driver: random sequence of operations and faults from a seed; logs each event with time for signal attribution | Not built | — |
| MIXED | Mixed table-shape setup (§2): YSQL tables with a UNIQUE index each, created from 16 parallel PG sessions | Built 2026-12-16 (uncommitted) | — |
| CDC | `cdc_state` placement, tserver CDC RPCs | Not analyzed | — |
| ELECT | Leader failover when a tserver is paused | Not built | 25 |
| LEASE-ONLY | Lease refresh stops, heartbeats continue | Not built | — |
| PART | Network partition of the master leader from tservers | Not built | — |
| RPCLAT | Per-tserver, per-method RPC latency or failure (`rpc_latency{ts, method}`, 03-plan §4) | Not built | — |
| COLO | `AddTableToTablet`, `RemoveTableFromTablet` | Not built | 40 |
| LAG | Per-peer report lag (followers report old schema / config) | Not built | 150–600 |
| DLAG | `delete_report_lag`: deleted replica keeps reporting | Not built | — |

## 6. Scenario index

| # | Scenario | Dmitry tests | Sim | Likely signals |
|---|---|---|---|---|
| **Phase 1** | **No colocation, no failures (except 1.17)** | | | |
| 1.1 | Idle fleet | — | Base | CPU, MEM, HB |
| 1.2 | Leader blacklist and clear | `regional_ddl_impact` `leader_blacklist`, `blacklist_recovery`, nemesis `tserver_leader_blacklist` | Base | HB, LEASE, LOT |
| 1.3 | Data blacklist (re-replication) | `blacklist_quarter`, `node_recovery`, `blacklist_recovery` | Base | HB, CPU, LOT |
| 1.4 | Leader preference change (`ALTER TABLESPACE` leader_preference) | `leader_pref_tablespace`, `leader_pref_cycle` | YSQL | HB |
| 1.5 | CREATE TABLE, many tablets | `tablet_limits`, `namespace_ddl`, `heartbeat_lease` | YSQL | HB, OL, LOT, MEM |
| 1.6 | ALTER TABLE (add / drop column) | `docdb_ddl`, `alter_table_under_load`, `ddl_scaling`, `varchar_widen_scaling`, `partitioned_ddl_chain` | YSQL; LAG | HB, MRPC, OL, RPC, DDL |
| 1.7 | Removed: table rewrite | — | — | — |
| 1.8 | DROP TABLE, many tables | `drop_table_heartbeat`, `drop_with_pgbench`, `docdb_ddl` dropper | YSQL; DLAG | HB, OL, LOT, MEM |
| 1.9 | DROP SCHEMA / DROP DATABASE | `drop_database`, `namespace_ddl` | YSQL | OL, HB, DDL |
| 1.10 | CREATE INDEX with backfill | `create_index_scaling`, `create_index_partition_scaling`, `tablespace_index_*` | YSQL, BF | CPU, RPC, OL |
| 1.11 | Catalog version bumps (GRANT / REVOKE / ANALYZE) | `pg_catalog`, `grant_revoke_loop`, `scale200` | YSQL (partial) | OL, RPC |
| 1.12 | Object-lock fan-out | `table_lock_simple_scaling`, `table_lock_partition_scaling`, `lease_bookkeeping_horde_scaled`, `globaldb_concurrent_ddl` | YSQL | OL, LEASE, RPC |
| 1.13 | Snapshots and schedules | `snapshot_ops`, `backup_snapshot`, `snapshot_lifecycle` | SNAP | RPC, LOT, MEM |
| 1.14 | CDC streams | `cdc_loop` | CDC, YSQL | HB, LOT |
| 1.15 | Tablet splits | `metacache_storm` | SPLIT | HB, LOT |
| 1.16 | Sys catalog flush / compaction | — | Base | HB, LEASE, LOT |
| 1.17 | Master leader failover: full-report convergence (#35002) | `master_leader_stepdown`, `master_stepdown_isolation` | Base | HB, LEASE, LOT, CPU, MEM |
| **Phase 2** | **Failures and combined sequences, no colocation** | | | |
| 2.1 | Master leader kill / partition during operations | `gcd_kill_lane` (stepdown + tserver kill) | Base; PART | HB, LEASE, CPU, MEM |
| 2.2 | Tserver restart / registration storm | 2026-10-08 incident | Base | HB, LOT, RPC |
| 2.3 | YSQL lease loss and regain | `tserver_freeze`, `tserver_master_cut`, `lease_*` | Base; LEASE-ONLY | LEASE, RPC, OL |
| 2.4 | Ungraceful tserver / zone loss | nemesis `tserver_kill` | ELECT | HB, LOT, OL |
| 2.5 | Slow or paused tserver during object-lock fan-out | `tserver_kill_locks_horde_scaled`, `lease_dead_tserver_horde_scaled` | YSQL, RPCLAT | OL, LEASE |
| 2.6 | Fixed combinations | test plan §3.9 | per part | all |
| 2.7 | Random sequences: DDL + LB moves + random failures | `globaldb_concurrent_ddl` with nemeses | CHAOS + parts | all |
| **Phase 3** | **Colocation** | | | |
| 3.1 | Colocated database DDL | — | COLO, YSQL | HB, OL |
| 3.2 | DROP DATABASE of a colocated database | `drop_database` | COLO, YSQL | OL, DDL |
| 3.3 | Phase 1 LB scenarios with a large colocated database present | — | COLO, YSQL | HB, LOT |
| 3.4 | 2.7 with a colocated database | — | COLO, YSQL, CHAOS | all |
| **Out of scope** | New-connection storm; advisory locks | `connection_stress`, `advisory_locks` | — | — |

Phase 1 order by sim readiness:
1. Implemented in `TServerSimMasterScaleTest.Phase1`: 1.1, 1.2, 1.3, 1.4, 1.5, 1.6, 1.10.
2. Scenario code only: 1.6 (partitions), 1.8, 1.9, 1.11, 1.12, 1.16, 1.17.
3. Sim handlers needed: 1.13 (SNAP), 1.15 (SPLIT), 1.14 (CDC).

Dmitry results below are from his main cluster (277 tservers, 7 masters, RF7, 2026-08-03 run, plus `docs/errors/`) unless stated.
Sim results: [tserver-sim-master-scale-results.md](tserver-sim-master-scale-results.md).

---

## 7. Phase 1: no colocation, no failures

Exception: 1.17 is a master failover test, run alone with no other fault.

Per-scenario tables list operation knobs only. Scale knobs are in §2.

### 1.1 Idle fleet

Baseline for every peer step. Master cost with no operation: tserver list in each heartbeat response (O(N²) per heartbeat interval), report processing, LB scans.

| Knob | Values |
|---|---|
| Peers per tserver | 0, 50, 100, 200, 400 |
| Table shape | Mixed (§2) |
| Duration | 10 min after registration and table creation settle |

Record: CPU cores per master, RSS, `mem_tracker`, TSHeartbeat p50/p99, LOT counts. These are the baselines for CPU, MEM, LOT.
Sim: registration of 150 tservers at 50 ms logged 147 "TSHeartbeat took a long time", max 9.0 s (`persist_tserver_registry` writes).

### 1.2 Leader blacklist and clear

`change_leader_blacklist ADD` on a fraction of tservers, wait, `REMOVE`. Each leader move changes the term; every replica reports it.
Path: `ProcessTabletReportBatch` write-locks reported tablets until the batch `Upsert` commits (#36984).

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Fraction blacklisted | 0.5 of each zone (`infra/disruptors.py:507`); tservers//3 (`blacklist_recovery`) | 1 tserver, 0.33, 0.5, 0.67 |
| `load_balancer_max_concurrent_moves` | 1280 (#36984 cluster) | 100 (default), 1280 |
| Hold | ADD, REMOVE 20 s later (`ddl_interval_sec`) | REMOVE after LB idle; REMOVE at once |
| `catalog_manager_report_batch_size` | 100 | 1, 100 |
| Concurrent re-replication | none | data blacklist of 10 tservers at REMOVE (sim V5) |

Dmitry: leader blacklist 50% → HB p99 10–13 s. Deferred global leader balancing burst (7,330 moves in 16 min, 285 tservers) → HB max 12.96 s (`docs/errors/2026-10-27_tablespace_index_250_rounds_product_findings.md`).
Sim (`TServerSimLeaderBurstTest.LeaderBalanceBurst`, 150 TS, 6000 tablets, RF7): no stall at 50 ms; stall at 200 ms (HB p99 2.3 s, max 6.3 s).
`max_concurrent_moves=100` spreads the stall; `report_batch_size=1` is worse (p99 10.9 s). Early lock release cut p99 by about 40%. Details: `09-scenarios.md` (simulator design notes, not in this repo).

### 1.3 Data blacklist (re-replication)

`change_blacklist ADD`: LB adds replicas elsewhere (ChangeConfig + RBS), then removes them from the blacklisted tservers.

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Tservers blacklisted | 0.25 of each zone (`disruptors.py:521`); tservers//3 (`node_recovery`); 1 (blacklist incident) | 1, 0.1, 0.25, 0.33 |
| `load_balancer_max_concurrent_tablet_remote_bootstraps` | 240 | 240, -1 (default) |
| `load_balancer_max_concurrent_adds` / `_removals` | 480 / 50 (default) | 25 / 50 (defaults), 480 / 480 |
| RBS duration | — | 0.5, 5, 30 s (`rbs_delay`) |
| REMOVE from blacklist | after LB idle (`node_recovery`) | after LB idle; at once |

Watch: LB completion time, `CatalogManagerBgTasks::RunOnceAsLeader` LOT lines, the global leader-balancing burst after re-replication ends (`load_balancer_num_idle_runs`).
Dmitry: data blacklist 25% → HB peak 29.4 s; blacklist of 1 tserver (406 tables) → API timeouts.
Sim: V5 (2801 replicas, RBS cap 240, 50 ms) → HB max 1047 ms, 3 heartbeats > 1 s.

### 1.4 Leader preference change

`ALTER TABLESPACE sim_ts SET (replica_placement=...)` with `"leader_preference":1` on one zone, rotated across the 3 simulated zones; at the end the leader preference is removed. With one replica per zone (RF3), each change moves about 2/3 of the leaders.
The master reads tablespace placement every `ysql_tablespace_info_refresh_secs` (30 s, non-runtime), so the rotation interval must exceed it.

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Zones in the rotation | 3 EU zones (D:193-196) | 3 |
| Tables affected | one partition per op (`leader_pref_tablespace`) | all tables in `sim_ts` |
| Rotation interval | 20 s (`ddl_interval_sec`) | 40 s (`--tserver_sim_ms_tablespace_leader_interval_secs`); 120 s |
| Rotations | — | 6 (`--tserver_sim_ms_preferred_zone_rounds`) |

Dmitry: preference cycle → new-conn p99 about 4 s, master HB not collected; `SET TABLESPACE` → HB about 2.5 s.

### 1.5 CREATE TABLE, many tablets

`CREATE TABLE ... (k INT, v0 INT UNIQUE, PRIMARY KEY (k HASH)) SPLIT INTO n TABLETS` in `sim_ts`, then `DROP TABLE`, in cycles. Master work: catalog writes, object locks on every tserver with a lease, CreateTablet fan-out for the table and its index, `ProcessPendingAssignmentsPerTable`, DDL verification.

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Tablets per CREATE | 3 (`tablet_limits`), 4 × N (`namespace_ddl`), 1000 (`rddl_big`) | 100, 1k (`--tserver_sim_ms_ysql_table_tablets`), 5k, 15k (test plan §3.4) |
| Cycles / interval | — | 10 / 20 s (`--tserver_sim_ms_ysql_ddl_cycles`, `--tserver_sim_ms_ysql_ddl_interval_secs`) |
| Concurrent creates | 1 | 1, 8, 32 |

Watch: create latency, object-lock acquire / release, "Long time holding write then commit lock", bg task run time (each new tablet waited about 16 s for the master background pass on main, `docs/runs/RUNS.md`).

### 1.6 ALTER TABLE (add / drop column)

`ALTER TABLE w0 ADD COLUMN` / `DROP COLUMN` on the first wide table. Master work: object locks, catalog version bump, `AsyncAlterTable` to every tablet leader; reports with an old schema version re-send AlterTable.

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Tablets of the altered table | 1000 (`rddl_big`); 64 (`varchar_widen_scaling`) | wide table of the peer step (121–996 tablets) |
| Partitions (cascade) | 7 × 12 tablets (`bench_regional`); 10, 100, 500 (`partitioned_ddl_chain`) | 10, 100, 500 |
| ALTER interval | 20 s (`regional_ddl_impact`); 3 s (`alter_table_under_load`) | 20, 3, 0.5 s |
| Concurrent ALTER sessions | 1 | 1, 8, 32 |
| Follower report lag | — | 0, 1, 5 s (LAG) |
| Background leader churn | none | 1.2 running |

Dmitry: DocDB DDL (ALTER / DROP TABLE) → HB p99 peak 28 s, sys catalog read mean 60.9 ms.

### 1.7 Removed: table rewrite

A rewrite causes master problems only when it runs long, and its length comes from the data copy. The sim has no data, so a rewrite is a CreateTable (1.5) plus a DropTable (1.8).

### 1.8 DROP TABLE, many tables

DeleteTablet to every replica; `CheckTableDeleted`; LB wakes on tables that lose load (bulk DROP incident).

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Tables dropped | batches 50, 100, 200, 500, 1000 (`drop_table_heartbeat.py:39`) | same |
| Tablets per dropped table | 3 (`rddl_dropper`); 15000 (test plan §3.4, ~105k replica deletes at RF7) | 3, 100, 5k |
| Drop concurrency | serial, 60 s settle per batch | 1, 8, 32 |
| Drop target | small tables | small tables of the Mixed shape; one wide table |
| Deleted replica keeps reporting | no | 0, 10 s (DLAG) |

Dmitry: DocDB DDL → HB peak 28 s (shared with 1.6). Bulk DROP incident → LB churn on large tables → heartbeat lock convoy → YSQL lease loss.

### 1.9 DROP SCHEMA / DROP DATABASE

One DDL drops many tables (`DeleteYsqlDBTables` for DROP DATABASE); DDL verification per table.

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Tables in the schema / database | 1 (`drop_database` scratch DB); 10 DBs (`namespace_ddl`) | 100, 1k, 5k |
| Tablets per table | 1–3 | 1, 4, 16 |
| Indexes per table | 0 | 0, 2 |
| Statement | DROP DATABASE | DROP SCHEMA CASCADE; DROP DATABASE |

### 1.10 CREATE INDEX with backfill

`CREATE INDEX ci ON w0 (v0) SPLIT INTO n TABLETS` (online), then `DROP INDEX ci`, in cycles. Master work: index CreateTablet fan-out; `WaitForLockersMultiple` and `WaitForYsqlBackendsCatalogVersion` to every tserver; 3 permission stages on the base table; `GetSafeTime` per base tablet; `BackfillIndex` chunks per base tablet leader, each followed by the master's per-tablet backfill bookkeeping; `BackfillDone`.
The sim holds no rows but runs the chunk protocol: each `BackfillIndex` answers after 10–20 s with a resume key until the tablet's backfill budget (default 5 min) has passed, then "done". At 246 base tablets that is about 20 chunks per tablet, about 5,000 `BackfillIndex` RPCs per CREATE INDEX. Main questions: master CPU, heartbeat stalls during backfill (results Y2, problem 6).

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Base tablets | 3 (`create_index_scaling`); 64 (`varchar_widen_scaling`) | wide table of the peer step (121–996 tablets) |
| Base partitions | 1, 10, 100 (`create_index_partition_scaling`) | 1, 100, 1000 |
| Backfill time per tablet | rows 0 … 1M | 5 min in 10–20 s chunks (`--tserver_sim_ms_backfill_total_secs`); 0 = one chunk |
| Index tablets | — | as many as the base table (`--tserver_sim_ms_create_index_tablets`, SPLIT INTO) |
| Index tablespace | same as base | different tablespace (test plan §3.6) |
| Cycles | — | 2 (`--tserver_sim_ms_create_index_cycles`) |
| Concurrent CREATE INDEX | 1; 64 sessions (`globaldb_concurrent_ddl`) | 1, 8, 64 |

Dmitry: 64 sessions of online CREATE INDEX → up to 1,720 `WaitForYsqlBackendsCatalogVersion`/min for 22 versions (#39093).

### 1.11 Catalog version bumps (GRANT / REVOKE / ANALYZE)

Master: catalog version write; per-database version map in each heartbeat response.
Sim measures master-side cost only. PG catalog refresh load needs real backends (out of scope).

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Bump rate | 1 per 20 s (`pg_catalog`); 1 per 3 s (`grant_revoke_loop`) | 1, 10/s |
| Databases | 1–10 | 1, 100, 1000 |
| Objects per GRANT | 100 tables (`ON ALL TABLES IN SCHEMA`) | 100, 1k |

Dmitry: PG-only DDL → existing-conn p99 about 410 ms, new-conn about 7 s; master HB flat (about 20 ms).

### 1.12 Object-lock fan-out

DDL and `LOCK TABLE` take global object locks: the master persists the lock and fans it out to every tserver with a live lease (200 here).

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Lock rate | 13 lock txn/s (`lease_bookkeeping_horde_scaled`, D:1372) | 13, 50, 200/s |
| Relations locked per statement | 1, 10, 100 partitions (`table_lock_simple_scaling`, D:368) | 1, 100, 1000 |
| Concurrent DDL sessions | 8 → 64 (`globaldb_concurrent_ddl`, D:1628) | 8, 64, 128 |
| Lock mode | ACCESS EXCLUSIVE + 7 others (`table_lock_partition_scaling`) | ACCESS EXCLUSIVE, SHARE |

Dmitry: `AcquireObjectLocksGlobal` 30.2 s per try with 285 tservers, fails on first refusal (`docs/errors/2026-10-20_catalog_read_holds_table_locks_stalls_ddl.md`); DDL commit stalls of ~14 min from a lost wakeup in the master lock manager (#34126).

### 1.13 Snapshots and schedules

One RPC per tablet for create and for delete, throttled by `max_concurrent_snapshot_rpcs_per_tserver` (default 1) × 200.

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Tablets in the database | 10 → 200 tables × 3 tablets (`snapshot_ops`) | all tablets of the peer step |
| `max_concurrent_snapshot_rpcs_per_tserver` | 1 | 1, 4 |
| Snapshot schedules | 0 | 1, 10; interval 1 min |
| Create / delete cycles | 1 | 10 (MEM leak check) |

Dmitry: snapshot create/delete → flat (small tablet counts).

### 1.14 CDC streams

Namespace stream create writes one `cdc_state` row per tablet and alters every tablet; master background pass scans `cdc_state` while any stream is DELETING.

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Streams | create/delete loop, 310 streams; `cdc_burst_streams` 0 | 10, 100, 1000 |
| Tablets in the namespace | `rddl_big` (1000 tablets) | all tablets of the peer step |
| Streams DELETING at once | 1 | 1, 100 |

Dmitry: 310 streams, no consumer → one HB spike about 11 s, then flat.

### 1.15 Tablet splits

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Manual splits in flight | 1 per 20 s (`metacache_storm`) | 10, 100, 1000 |
| `outstanding_tablet_split_limit` / `_per_tserver` | 0 / -1 (defaults) | 100 / 10, 1000 / 100 |

### 1.16 Sys catalog flush / compaction

`yb-admin flush_sys_catalog`, `compact_sys_catalog` repeated during another Phase 1 operation (test plan §3.10).

| Knob | Start | Sweep |
|---|---|---|
| Flush / compact interval | — | 60, 10 s |
| Concurrent operation | — | 1.2, 1.6 |
| PG catalog churn (#36099) | — | YSQL DDL loop |

### 1.17 Master leader failover: full-report convergence

New leader loads the catalog; every tserver re-registers and sends a full report, paged by `tablet_report_limit`.
Target: #35002 (fix `a903782cb5b`). Before the fix, a tserver could stay in a full-report loop forever.

Mechanism (commit message of `a903782cb5b`):
1. Master processes page 1 of a full report and records its seq no (`receiving_full_report_seq_no`).
2. Tserver gets no OK reply: RPC timeout, or the final leader check fails (`NOT_THE_LEADER` / `LEADER_HAS_NO_LEASE`).
3. Tserver starts a new full report. Master rejects its page 2: "... However we expected a tablet report continuing the full report ..." (ts_descriptor.cc:323).
4. Step 3 repeats until a master leader change or a tserver restart.

Observed trigger:
- New leader ran `ChangeConfig REMOVE_SERVER` of the old leader 1.5 s after catalog load.
- The pending config reset follower lease confirmations: about 80 ms without a leader lease.
- 5 tservers sent page 1 in that window. They looped for 23 min: 37,308 rejections, about 170 ms per cycle per tserver.

Precondition: a full report needs ≥ 2 pages, so peers per tserver must exceed `tablet_report_limit`.
At the default (1000) the Mixed steps (50–400 peers per tserver) send 1 page. Lower `tablet_report_limit`.

| Knob | Start | Sweep |
|---|---|---|
| Failover trigger | stepdown (`StepDownMasterLeader`); Dmitry: `master_leader_stepdown` | T1 stepdown; T2 kill -9 leader; T3 failover, then `ChangeConfig` REMOVE_SERVER of the old leader, then ADD_SERVER of a shell master (`StartShellMaster`): the observed incident sequence; T4 second stepdown while full reports are in progress |
| `tablet_report_limit` | 1000 (default) | 1000, 100, 25 (1, 4, 16 pages at 400 peers per tserver) |
| Heartbeat client timeout | 15 s | 15, 5, 2 s (`SetHeartbeatRpcTimeout`) |
| Failovers per run | 1 | 10; next one after all full reports complete + 60 s |
| Masters | 3 | 3; 5 for T3 (the observed cluster had 7) |
| Master build | current master | current; `a903782cb5b` reverted (expected: loop) |

Pass (proposal):
- Every tserver completes a full report within 60 s after "Completed load of sys catalog" on the new leader.
- 0 "expected a tablet report continuing the full report" lines after that point.
- Sim: full reports started = completed (per tserver).

Watch: `catalog_load_ms`, full-report duration per tserver, HB, LEASE during the full-report storm, new-leader CPU and RSS.
Sim so far: #35002 reproduced only with `TEST_inject_latency_during_tablet_report_ms` (1 master, 3 tservers, `tablet_report_limit=2`, client timeout 2 s). Reverted master: 158,736 full reports started, none completed. Natural trigger (T1–T4) not reproduced yet.
Check before T3: the sim restarts its full report after a `NOT_THE_LEADER` reply mid full report, as the real tserver did in the observed incident. The timeout path is verified by the #35002 sim repro.

## 8. Phase 2: failures and combined sequences, no colocation

Order:
1. Failure elements 2.1–2.5: each alone, with one Phase 1 operation running. Records the signature of each fault.
2. 2.6: fixed combinations.
3. 2.7: random sequences of Phase 1 operations and 2.1–2.5 faults.

### 2.1 Master leader kill / partition during operations

Same master path as 1.17, with Phase 1 operations in flight.

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Fault | `master_leader_stepdown`, min gap 900 s (`nemesis/nemeses.py:2573`) | kill -9 leader; kill -9 follower; partition of the leader (PART) |
| Interval | 900 s | 300 s (test plan §3.5) |
| Leaderless gap | 4.5 s | > lease TTL (kill, election delayed) |
| Concurrent operation | 64 DDL sessions | none; 1.2; 1.12 |

Watch: `catalog_load_ms`, full-report duration, HB timeouts, LEASE, new-leader RSS.
Dmitry: stepdown under 64 DDL sessions → 4.5 s leaderless, load at 0 rows/s for 4 s, 2,079 "Leader Master has changed" retries from 272 tservers in 5 s (#38085).

### 2.2 Tserver restart / registration storm

Many tservers re-register at once and send full reports (paged by `tablet_report_limit`).

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Tservers restarting together | 220–249 of 249 (2026-10-08 incident) | 1, 10%, 33%, 100% (`Restart(i)`) |
| Heartbeat client timeout | 15 s | 15, 5, 2 s (`SetHeartbeatRpcTimeout`) |
| `catalog_manager_report_batch_size` | 100 | 1, 100 |

Dmitry incident (2025.2.5.2): 2,800–7,500 `rwc_lock` warnings/min, 4,101 TSHeartbeat in flight (oldest 2,321 s), 191/249 tservers falsely DEAD, full-report restart loop (#32090, #32299, #35002).
Sim: #35002 reproduced with a TEST latency flag (`TServerSimFullReportTest`); natural trigger: 1.17.

### 2.3 YSQL lease loss and regain

Tservers stop refreshing past the TTL, then resume. Re-grant writes a new lease epoch per tserver (synchronous `Upsert` in `RefreshYsqlLease`, object_lock_info_manager.cc).

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Tservers affected | 1 (`tserver_freeze`, `tserver_master_cut`) | 1, 10%, 33%, 100% (test plan §3.2) |
| Pause length | past TTL; `max_down_s` 420 | TTL + 10 s |
| Heartbeats during pause | stopped (`tserver_master_cut`) | stopped (`SetPaused`); running (LEASE-ONLY) |
| Object locks held per tserver | 50 (`lease_dead_tserver_horde_scaled`) | 0, 50, 500 (YSQL) |
| Resume | together | together; staggered |

Dmitry: re-grant 38.5–38.9 ms vs 8.5 µs normal; poller has no backoff or jitter (`docs/errors/2026-11-11_lease_regrant_cost_github_issue.md`).
Sim: #31589 reproduced (8 lease losses, max lease age 10.9 s, both fixes reverted, 16 master RPC workers).

### 2.4 Ungraceful tserver / zone loss

Tservers stop without a blacklist: UNRESPONSIVE marking, leader elections, re-replication after `follower_unavailable_considered_failed_sec` (900 s).

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Tservers lost | 1 (`tserver_kill`, `max_down_s` 600) | 1; 1 zone (1/3) |
| Peers on a lost tserver | ~1,060; one tserver held ~26.7k (2026-11-16 OOM) | peer step; 10x skew on one tserver |
| Return | after `max_down_s` | never; after 900 s |

Dmitry: tserver with ~26.7k tablets OOM-restarts → 3 DDL stalls of 900–1,031 s; DeleteTablet TABLET_NOT_RUNNING retried every ~60 s until `unresponsive_ts_rpc_timeout_ms` (#37693).

### 2.5 Slow or paused tserver during object-lock fan-out

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| Fault on 1 tserver | SIGKILL every 10 min while holding a DDL / LOCK (`tserver_kill_locks_horde_scaled`) | RPC latency 1 s, 30 s (RPCLAT); `SetPaused` mid-fan-out |
| Lock traffic | 1.12 start values | 1.12 sweep |

Dmitry: fan-out releases 186–188 s after start, 11.5–59.6 s after lease loss; lease checked only after an RPC fails (`docs/errors/2026-11-02_table_locks_tablespaces_gp_4h_kill_product_findings.md`); session locks stuck 58 min after a tserver kill (#33051).

### 2.6 Fixed combinations

| Combination | Source |
|---|---|
| 2.3 lease loss (33%) + 1.6 DDL + 1.2 leader blacklist 50% | test plan §3.9 |
| 2.1 master kill + 1.14 namespace CDC create + 1.5 `SPLIT INTO 15000` | test plan §3.9 |
| 1.10 backfill + 1.13 snapshot create, same database | test plan §3.9 |
| 1.2 leader burst + 1.6 ALTER on a fleet-wide table | 03-plan S12 |
| 1.3 re-replication + 1.2 deferred leader burst | 09 S1 V5 |

### 2.7 Random sequences: DDL + LB moves + random failures

A seeded driver (CHAOS, §5) runs three streams at once:
- **DDL stream:** sessions issue a weighted mix of 1.5, 1.6 and 1.8–1.12 operations on the Mixed tables.
- **LB stream:** every interval, one of 1.2 (leader blacklist / clear), 1.3 (data blacklist / remove), 1.4 (preferred zones).
- **Fault stream:** random arrivals from 2.1–2.5; each fault is held, then reverted.

Every event is logged with its start and end time. Signals are attributed to the events in the window before them.
A failing run is replayed from its seed and event log, then reduced by removing events.

| Knob | Start (Dmitry) | Sweep |
|---|---|---|
| DDL mix | `scale200` P2 weights: ADD COLUMN .25, GRANT .25, REVOKE .20, DROP COLUMN .10, SET / DROP DEFAULT .10 each (`scale200_model.py:1114-1119`); YSQL | CREATE / ALTER / DROP TABLE, CREATE INDEX, DROP SCHEMA, LOCK TABLE |
| DDL sessions | 8, 16, 32, 64 (`globaldb_concurrent_ddl`, D:1628) | 1, 8, 32, 64 |
| DDL transaction blocks | 20% in blocks of 2–5 DDLs, 20% rolled back (D:1636-1639) | YSQL only |
| LB operation interval | 20 s (`regional_ddl_impact`) | 120, 20 s |
| LB operation size | leader blacklist 0.5 per zone; data blacklist 0.25 per zone (`disruptors.py:507`, `:521`) | 1.2 / 1.3 sweeps |
| Fault types | tserver kill + master stepdown (`gcd_kill_lane`, D:1665-1681) | one type per run, then all of 2.1–2.5 |
| Fault mean interval | 20 min ± 50% (kill lane, D:1593-1600) | 20 min, 5 min, 1 min |
| Fault hold | 240 s (D:1593-1600) | 30 s; lease TTL + 10 s; 240 s |
| Concurrent faults | 1 (framework: one nemesis per process) | 1, 2, 3 |
| Run length | 4 h (`table_locks_tablespaces_gp`) | 1 h, 4 h |
| Seed | logged per run | replay |

Pass (proposal), in addition to §3:
- CONV within 2 min after each fault is reverted.
- No lease loss on a tserver that is not under a fault.
- Master RSS and `mem_tracker` at the end within 10% of the 1.1 baseline (MEM leak check).

## 9. Phase 3: colocation

Each report of a colocated parent tablet read-locks every table in `table_to_version` (#33096 lock set).

| # | Operation | Knob | Sweep |
|---|---|---|---|
| 3.1 | CREATE / ALTER / DROP TABLE in a colocated database | tables per colocated tablet | 100, 1k, 5k |
| | | DDL rate | 1, 10/s |
| 3.2 | DROP DATABASE of a colocated database | tables | 100, 1k, 5k |
| 3.3 | 1.2 and 1.3 with a large colocated database present | tables per colocated tablet | 1k, 5k |
| 3.4 | 2.7 random sequences with a colocated database in the DDL stream | as 2.7 | as 2.7 |

## 10. Out of scope

- **New-connection storm** (observed incident: master read RPCs 10K/s → 16K/s, read latency 150 µs → 10 ms, RPC queue > 1K). Needs real PG backends doing catalog preload. Run on a real cluster, or build a catalog-read RPC load generator. Dmitry knobs: `connection_stress` bursts 10–500, rate 5–200/s; `new_conn_frac` 0.01.
- **Advisory locks** (test plan §3.8): DML only, no master load.

## 11. Results

[tserver-sim-master-scale-results.md](tserver-sim-master-scale-results.md).
