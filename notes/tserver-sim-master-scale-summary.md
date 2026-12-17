# Master scale simulator: results by scenario

Date: 2026-12-16. Plan: [tserver-sim-master-scale-plan.md](tserver-sim-master-scale-plan.md). Details per run: [tserver-sim-master-scale-results.md](tserver-sim-master-scale-results.md).

## Summary

- **Scale reached:** 200 tservers, 200 peers per tserver with YSQL (all Phase 1 scenarios run so far). **400 peers per tserver: not reached.**
- **Failures observed:** only **long heartbeats**, during load balancer moves and CREATE INDEX backfill, growing with scale (leader preference rotation p99: 1.4 s at 50 peers, 2.0 s at 100, 3.0 s at 200). No lease loss, no high master CPU, no full RPC thread pools, no slow object locks, no memory growth.
- Earlier runs with YCQL tables (no Postgres) reached 200 peers per tserver and showed the same picture.

## Results by scenario

Highest scale: 200 tservers, 3 masters, RF3, 75 ms sys catalog write latency, default master thread pools.

| Scenario | Highest scale (peers per tserver) | Long heartbeats | Lease loss | Master CPU | RPC threads full | Object locks slow | Memory | Long DDL (P1) |
|---|---|---|---|---|---|---|---|---|
| 1.1 Idle | 200 | No | No | No | No | — | No | — |
| 1.2 Leader blacklist 50% and clear | 200 | **Yes**: p99 1.3 s on clear | No | No | No | — | No | — |
| 1.3 Data blacklist 25% and remove | 200 | **Yes**: master p99 4.0 s on remove; rebalance not done after 30 min | No | No | No | — | No | — |
| 1.4 Leader preference rotation (`ALTER TABLESPACE`) | 200 | **Yes**: p99 3.0 s, max 5.9 s | No | No | No | No | No | — |
| 1.5 CREATE / DROP TABLE, 1000 tablets | 200 | No (p99 0.3 s) | No | No | No | No | No | No: CREATE 1.4x (10 → 14 s), DROP 1.0x (6 s) |
| 1.6 ALTER TABLE add / drop column | 200 | No | No | No | No | No | No | No: 1.1x (1.6 → 1.7 s) |
| 1.10 CREATE INDEX, 496 base tablets | 200 | **Yes**: master p99 4.4 s during backfill | No | No | No | No | No | No: 1.1x (29 → 33 s, includes simulated backfill) |
| 1.10 CREATE INDEX, 5-min backfill per tablet (246 base + 246 index tablets, ~10,000 backfill RPCs) | 100 | No (p99 15 ms; 11 heartbeats > 1 s, max 1.8 s) | No | No | No | No | No | — (5.5 min, set by the simulated backfill) |

Cluster bring-up (not a planned scenario, same at every scale):
- 200 tservers registering at once: heartbeats up to 20 s, about 50 heartbeat timeouts (15 s).
- 16 sessions running CREATE TABLE at once: object-lock acquire up to 18 s. DDLs waiting for each other, not a master failure.

## Failure definitions used

| Failure | Threshold |
|---|---|
| Long heartbeats | p99 > 1 s, or any heartbeat timeout (15 s) |
| Lease loss | any tserver loses its YSQL lease |
| High master CPU | leader > 2x its idle CPU for 30 s, or ≥ 80% of its cores |
| RPC threads full | any RPC queue overflow at default thread pool sizes |
| Object locks slow | acquire or release p99 > 1 s for a single DDL |
| Memory | peak > 2x idle, or growth across repeated cycles |
| Long DDL (P1) | DDL time > 10x its time at the lowest scale |

## Not yet run

- 400 peers per tserver (setup alone about 2 hours; 49 min at 200 peers).
- Phase 1 scenarios 1.8, 1.9, 1.11–1.17; all of Phase 2 (failures) and Phase 3 (colocation).
