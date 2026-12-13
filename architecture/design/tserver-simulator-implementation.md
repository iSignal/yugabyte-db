# Tserver simulator: implementation

The simulator impersonates hundreds of yb-tservers inside one test process, so that real yb-masters can be driven at a
scale of 100s of tservers and 1000s of tablets on one host. It hosts no data and runs no Raft: each tablet is an entry
in an in-memory map. It is for finding and reproducing master scaling problems (heartbeat processing, load balancer,
sys catalog writes, YSQL lease), not for testing tserver behavior.

Code:

| File | Content |
|---|---|
| `src/yb/integration-tests/tserver_sim.h`, `.cc` | `SimCluster`: listeners, heartbeat and lease loops, tablet map, tserver RPC services |
| `src/yb/integration-tests/tserver_sim-itest.cc` | Basic tests and scale scenarios against an `ExternalMiniCluster` with no real tservers |

## Architecture

```
 test process (tserver_sim-itest)                     ExternalMiniCluster
 +------------------------------------------+         +------------------+
 | scenario: YBClient DDL, blacklists       | ------> | yb-master x1..3  |
 | SimCluster                               |         |                  |
 |   N x {heartbeat thread, lease thread}   | ------> |  TSHeartbeat     |
 |   one server Messenger, N listen ports   | <------ |  CreateTablet,   |
 |   tablet map: term, opid, config, leader |         |  ChangeConfig .. |
 +------------------------------------------+         +------------------+
```

### Endpoints

- One server `rpc::Messenger` calls `ListenAddress(127.0.0.1:0)` once per simulated tserver; one acceptor thread serves
  all ports.
- Four services are registered once: `TabletServerAdminService`, `ConsensusService`, `TabletServerService`,
  `TabletServerBackupService`. A handler finds the target tserver from `RpcContext::local_address()`, the address the
  master dialed. `dest_uuid` cannot be used: several admin RPCs do not carry it.
- Each tserver registers its own address, a random permanent uuid and a zone (`zones[i % zones.size()]`).

### Heartbeat loop (one thread per tserver)

Mirrors the real tserver so that the master sees the same request sequence:

| Real code | Simulator |
|---|---|
| `HeartbeatPoller::TryHeartbeat` | `Impl::TryHeartbeat`: registration on `needs_reregister`, `universe_uuid` handshake, echo of `config_index` / `cluster_config_version` / `auto_flags_config_version` |
| `TSTabletManager::StartFullTabletReport` | `StartFullReportUnlocked`: marks every replica dirty, pages by `tablet_report_limit` |
| `TSTabletManager::GenerateTabletReport` | `GenerateIncrementalReportUnlocked`: reports dirty tablets, removed tablets go to `removed_tablet_ids` |
| `TSTabletManager::MarkTabletReportAcknowledged` | Acks clear a dirty entry only if its sequence number is not newer than the report |
| `HeartbeatPoller::IntervalToNextPoll` | No wait while a full report or re-registration is in progress |

One synchronous `TSHeartbeat` is in flight per tserver, with the real timeout (15 s, `SetHeartbeatRpcTimeout`). On a
not-the-leader response the tserver moves to the next master (round robin).

### Lease loop (one thread per tserver)

`RefreshYsqlLease` every second. The lease is counted as lost when the local expiry
(`local_request_send_time_ms + ttl - buffer`, computed by the master) passes before a refresh succeeds, including a
refresh that succeeds only after the expiry. Lease refreshes run on their own thread so that a slow heartbeat does not
delay them, as on a real tserver.

### Tablet map

```
tablet_id -> { term, opid_index, leader, peers[{uuid, member_type}], table_versions, num_replicas }
tserver   -> replicas{ tablet_id -> { state, removed_cstate } }, dirty{ tablet_id -> report seq }
```

The map follows the rules the master checks on reports:

| Event | Check | Change |
|---|---|---|
| `CreateTablet` | - | Replica RUNNING; tablet starts at `opid_index = -1`, `term = 0`, no leader |
| `RunLeaderElection` | receiver is a voter | `term += 1`, leader = receiver |
| `LeaderStepDown(new_leader)` | receiver is leader; target is a RUNNING voter | `term += 1`, leader = target |
| `ChangeConfig` ADD / REMOVE / CHANGE_ROLE | receiver is leader; `cas_config_opid_index` matches | Config edit, `opid_index += 1`; ADD starts a remote bootstrap timer |
| Remote bootstrap timer (`rbs_delay`) | peer still in config | Peer RUNNING and VOTER, `opid_index += 1` |
| `DeleteTablet` | TOMBSTONED: replica's `opid_index <= cas` | Replica removed; reported in `removed_tablet_ids` |
| `AlterSchema` | receiver is leader; tablet version not newer | Version set |

- Every change marks the tablet dirty on all its peers; each peer reports it on its own next heartbeat.
- A replica removed from the config keeps reporting the last consensus state that contains it (`removed_cstate`), as a
  real replica does until it is tombstoned. The master's `DeleteTablet` CAS relies on that.
- Term and opid index only increase, and each leader change increments the term, so the master never sees two leaders
  in one term.
- The other 82 methods of the four services return `NotSupported` and increment `SimStats::unsupported_rpcs`. A nonzero
  count means the master used a path the simulator does not cover; the basic tests assert it is 0. The stubs were
  generated from the build's `*.service.h`.

### Knobs

| API | Effect |
|---|---|
| `SetPaused(i, bool)` | No heartbeats or lease refreshes; every RPC to the tserver fails with ServiceUnavailable |
| `Restart(i)` | New instance seqno: re-registration and a full tablet report; tablets survive |
| `SetHeartbeatRpcTimeout` | Client-side heartbeat timeout |
| `SimOptions::rbs_delay` | Remote bootstrap duration |
| `Stats()`, `TakeHeartbeatLatencies()`, `MaxLeaseAge()` | Heartbeat counts, timeouts, full reports, lease losses, leader changes, RTT samples |

### Not simulated

- Raft elections on failure: a paused tserver keeps its leaderships.
- `leader_info`, `storage_metadata` and metrics in heartbeats.
- Colocated tables (`AddTableToTablet` / `RemoveTableFromTablet`), splits, snapshots, backfill.
- Reads and writes, PG, YSQL DDL. Tables are created with `YBClient` (YCQL).
- Restart does not drop leaderships or report bootstrapping replicas.

## Tests and scenarios

| Test | What it checks |
|---|---|
| `TServerSimTest.CreateTable` | 12 tablets with 3 voters and a leader each; master locations match the simulator |
| `TServerSimTest.AlterTable` | Two column adds reach every tablet at the master's schema version |
| `TServerSimTest.DropTable` | Every replica is deleted |
| `TServerSimTest.BlacklistMovesReplicas` | Server blacklist: replicas leave the tserver; each tablet keeps 3 voters |
| `TServerSimTest.LeaderBlacklistMovesLeaders` | Leader blacklist: leaders leave the tserver; replicas stay |
| `TServerSimTest.RestartSendsFullReport` | Restart leads to re-registration and a completed full report |
| `TServerSimFullReportTest.FullReportCompletesAfterHeartbeatTimeout` | #35002 scenario |
| `TServerSimScaleTest.HeartbeatLatencyUnderChurn` | #32090 scenario |
| `TServerSimScaleTest.LeaseRefreshUnderChurn` | #31589 scenario |
| `TServerSimLeaderBurstTest.LeaderBalanceBurst` | #36984 scenario |

The scale scenarios log one `TSERVER_SIM_RESULT` line per measurement.

Master sys catalog persist latency is modeled with `--log_inject_latency`, applied to every WAL append on every
master (`tserver_sim_scale_sys_catalog_latency_ms`, default 50 ms). Masters run on one host, so without it a sys
catalog write takes about a millisecond and no lock is held long enough to matter.

### Running

```
cd <worktree>
# Basic tests, about 30 s.
./yb_build.sh release --cxx-test tserver_sim-itest --gtest_filter 'TServerSimTest.*' \
    --sj --skip-pg-parquet --no-odyssey --no-ybc
# Scenario flags go through YB_EXTRA_GTEST_FLAGS; scale runs need a longer test timeout.
YB_TEST_TIMEOUT=1800 \
YB_EXTRA_GTEST_FLAGS="--tserver_sim_burst_num_tablets=6000 --tserver_sim_scale_sys_catalog_latency_ms=200" \
./yb_build.sh release --cxx-test tserver_sim-itest --gtest_filter 'TServerSimLeaderBurstTest.*' \
    --sj --skip-pg-parquet --no-odyssey --no-ybc
```

Release builds only. On a 6 vCPU / 15 GB host, 150 tservers used about 1.3 GB in the test process and did not swap.
Raise the tserver count in steps.

| Flag | Default | Used by |
|---|---|---|
| `tserver_sim_scale_num_tservers` | 60 | Scale scenarios |
| `tserver_sim_scale_num_tables`, `tserver_sim_scale_tablets_per_table` | 4, 200 | Scale scenarios |
| `tserver_sim_scale_churn_secs` | 60 | Scale scenarios |
| `tserver_sim_scale_sys_catalog_latency_ms` | 50 | Scale and burst scenarios |
| `tserver_sim_scale_master_rpc_workers` | 0 (default pool) | Lease scenario: caps the master's normal-priority RPC pool only |
| `tserver_sim_burst_num_tservers`, `tserver_sim_burst_num_tablets` | 150, 3000 | Burst scenario |
| `tserver_sim_burst_replication_factor` | 7 | Burst scenario |
| `tserver_sim_burst_max_concurrent_moves`, `tserver_sim_burst_report_batch_size` | 1280, 100 | Burst scenario: master `load_balancer_max_concurrent_moves`, `catalog_manager_report_batch_size` |
| `tserver_sim_burst_data_blacklist_count`, `tserver_sim_burst_rbs_delay_ms` | 0, 500 | Burst scenario: re-replication during the burst |

## Reproducing fixed bugs

Each fix was reverted in the worktree, the master rebuilt, the scenario run, and the fix restored. The reverts:

| Fix | Revert |
|---|---|
| #32090 (7d22074bf58) | `git show 7d22074bf58 -- src/yb/master/master_heartbeat_service.cc \| git apply -R` (heartbeats take blocking table write locks again) |
| #35002 (a903782cb5b) | `git show a903782cb5b -- src/yb/master/master_heartbeat_service.cc src/yb/master/ts_descriptor.cc src/yb/master/ts_descriptor.h \| git apply -R` |
| #31589 (d212939a4ee) | In `Master::RegisterServices`, register `MakeMasterYsqlLeaseService` with `rpc::ServicePriority::kNormal` instead of `kHigh` (the pre-fix pool) |

### #32090: heartbeats serialized on the table write lock

`TServerSimScaleTest.HeartbeatLatencyUnderChurn`: 4 tables with tablets on every tserver; for 60-90 s the leader
blacklist moves to the next third of the tservers every 10 s, and one tserver is on the server blacklist.

| Master | Tservers / tablets | Persist latency | Heartbeats done | p50 | p99 | max | "Long time trying to take write lock" |
|---|---|---|---|---|---|---|---|
| Fixed | 60 / 800 | 10 ms | 3475 | 2 ms | 216 ms | 348 ms | - |
| Reverted | 60 / 800 | 10 ms | 2996 | 6 ms | 1245 ms | 1616 ms | - |
| Fixed | 150 / 2000 | 20 ms | 12741 | 45 ms | 234 ms | 470 ms | 0 |
| Reverted | 150 / 2000 | 20 ms | 6939 | 4 ms | 6893 ms | 13539 ms | 413 |

With the fix reverted, p99 is 29x higher at 150 tservers, the max approaches the 15 s heartbeat timeout, and the master
completes about half as many heartbeats.

### #31589: lease refresh behind blocked heartbeats

`TServerSimScaleTest.LeaseRefreshUnderChurn` with `--tserver_sim_scale_master_rpc_workers=16` and a 6 s lease
(5 s on the tserver), 150 tservers, 2000 tablets, 20 ms persist latency:

| #32090 fix | #31589 fix | Lease losses | Max lease age |
|---|---|---|---|
| present | present | 0 | 0.97 s |
| present | reverted | 0 | 1.08 s |
| reverted | present | 0 | 1.00 s |
| reverted | reverted | **8** | **10.9 s** |

Leases are lost only when heartbeats block in the master and lease refreshes share their pool; either fix alone
prevents it.

### #35002: restarted full report rejected forever

`TServerSimFullReportTest.FullReportCompletesAfterHeartbeatTimeout`: 1 master, 3 tservers, `tablet_report_limit=2`,
simulator heartbeat timeout 2 s. While one tserver restarts, the master sleeps 3 s between report batches
(`TEST_inject_latency_during_tablet_report_ms`), so the first chunk of the full report times out on the tserver; then
the sleep is removed.

| Master | Full report completes | Full reports started | Master rejections ("expected a tablet report continuing the full report") |
|---|---|---|---|
| Fixed | yes | 3 | - |
| Reverted | no (60 s) | 158,736 | 158,747 |

## GH #36984: leader balancing burst stalls heartbeats

The issue reports thousands of leader moves in a few minutes, with `load_balancer_max_concurrent_moves=1280`,
`catalog_manager_report_batch_size=100`, RF7 and cross-region masters. TSHeartbeat took 1-13 s, on a master that has
the #32090 fix.

`TServerSimLeaderBurstTest.LeaderBalanceBurst`: 3 masters, 150 tservers in 3 zones, placement of RF7 with at least 2
replicas per zone, one table. Phases:
1. Leader-blacklist the 100 tservers of zones 2 and 3; leaders move to zone 1.
2. Clear the leader blacklist; the balancer moves leaders back.

Each phase ends when no leader changed for 45 s (a single balancer run can take over 10 s here).

### Results

All runs: 150 tservers, RF7. Heartbeat (HB) columns are measured by the simulator over both phases.

| Run | Tablets | Persist latency | Max concurrent moves | Report batch size | Leader moves | Peak moves/s | HB > 1 s | HB p99 | HB max |
|---|---|---|---|---|---|---|---|---|---|
| V1 | 3000 | 50 ms | 1280 | 100 | 4287 | 1280 | 0 | 161 ms | 836 ms |
| V1 | 6000 | 50 ms | 1280 | 100 | 8972 | 1280 | 0 | 316 ms | 710 ms |
| V5: V1 + re-replication off 10 tservers, 240 concurrent bootstraps | 6000 | 50 ms | 1280 | 100 | 8338 | 1280 | 3 | 272 ms | 1047 ms |
| **V1** | 6000 | **200 ms** | 1280 | 100 | 8659 | 1119 | **682** | 2.3 s | 6.3 s |
| V2 | 6000 | 200 ms | **100** | 100 | 8960 | 100 | 1552 | 2.1 s | 7.0 s |
| V3 | 6000 | 200 ms | 1280 | **1** | 10797 | 1280 | 1701 | 10.9 s | 12.3 s |

- The stall reproduces at 200 ms persist latency and not at 50 ms, even at 1280 moves per second.
- Lowering `load_balancer_max_concurrent_moves` to 100 (V2) spreads the stall over 3x longer and produces more slow
  heartbeats in total.
- `catalog_manager_report_batch_size=1` (V3) is worse than 100: master heartbeat processing runs into its safe
  deadline (about 10 s).
- The master logged about 1,120 "TSHeartbeat took a long time" during the V1 bursts at 200 ms and none during the bursts
  at 50 ms.

### Mechanism

A leader move changes the tablet's term. The master persists the new consensus state from the heartbeat that reports
it: `ProcessTabletReportBatch` write-locks each reported tablet of a batch, writes the mutated tablets of the batch in
one sys catalog `Upsert`, and releases the locks of all tablets in the batch only after that write commits
(`master_heartbeat_service.cc`, the `Upsert` and the `tablet_write_locks` commit loop). Every heartbeat therefore waits
for sys catalog writes on its critical path:

- **Batch size 100.** Locks on up to 100 tablets, mutated or not, are held for at least one persist latency. At RF7
  each move is reported by 7 tservers; the other reporters wait for the lock and then hold their own batch's locks
  during their own write, so waits chain.
- **Batch size 1.** Each lock covers one tablet, but the batches of one heartbeat run one after another and each waits
  for its own write: a heartbeat with k changed tablets takes about k persist latencies.
- **Raft group commit** combines concurrent writes from different heartbeat threads into shared appends and
  replication rounds. That raises throughput, but every `Upsert` still waits at least one persist latency, and it
  cannot merge the writes one heartbeat issues in sequence or shorten lock waits that are chained across heartbeats.

Not yet verified: how much of the wait comes from the reports that change nothing (same term and opid as the committed
state) yet still take the write lock. Next step: master-side counters of lock wait time split by mutating and
non-mutating reports.

### Other master stalls seen in these runs

- Registration of 150 tservers at 50 ms persist latency: master heartbeat processing up to 9-10 s while the tservers
  register and send their first full reports.
- A single catalog manager background run (load balancer) took up to 14 s during a burst.
- Creating a 6000-tablet RF7 table with `catalog_manager_report_batch_size=1` at 200 ms: `ProcessPendingAssignmentsPerTable`
  held tablet write-then-commit locks for 39-66 s while heartbeats reported the new tablets.
