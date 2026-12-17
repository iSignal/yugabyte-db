// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.
//

// Simulated tablet servers for master scale testing.
//
// One process impersonates N yb-tservers. Each simulated tserver has its own RPC address,
// registers with the real masters, sends heartbeats with tablet reports and refreshes its YSQL
// lease. It hosts no data: a tablet is an entry in a shared map holding the term, the config
// opid index, the config and the leader. Master->tserver RPCs (CreateTablet, ChangeConfig,
// LeaderStepDown, DeleteTablet, AlterSchema, ...) change that map. Every change marks the tablet
// dirty on all its peers, which then report it on their next heartbeat.
//
// The rules the map follows are the ones the master checks on reports: the term and the config
// opid index only increase, there is one leader per term, ChangeConfig and DeleteTablet honour
// their CAS opid index, and a replica removed from the config keeps reporting the last config it
// was a member of.

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"
#include "yb/util/result.h"
#include "yb/util/status.h"

namespace yb::tserver_sim {

struct SimOptions {
  size_t num_tservers = 3;
  std::vector<HostPort> master_addresses;
  std::string bind_host = "127.0.0.1";
  std::string cloud = "cloud1";
  std::string region = "region1";
  // TServer i is placed in zones[i % zones.size()].
  std::vector<std::string> zones = {"zone1"};
  MonoDelta heartbeat_interval = MonoDelta::FromSeconds(1);
  MonoDelta heartbeat_rpc_timeout = MonoDelta::FromSeconds(15);
  bool enable_ysql_lease = true;
  MonoDelta lease_refresh_interval = MonoDelta::FromSeconds(1);
  MonoDelta lease_rpc_timeout = MonoDelta::FromSeconds(15);
  // Time a new replica spends in remote bootstrap before it becomes a RUNNING voter.
  MonoDelta rbs_delay = MonoDelta::FromMilliseconds(500);
  // Index backfill holds no rows. Each BackfillIndex RPC (one chunk) answers after a random delay
  // in [backfill_delay_min, backfill_delay_max]. It returns a resume key, so that the master sends
  // the next chunk, until backfill_total has passed since the tablet's first chunk; then "done".
  MonoDelta backfill_delay_min = MonoDelta::FromSeconds(10);
  MonoDelta backfill_delay_max = MonoDelta::FromSeconds(20);
  MonoDelta backfill_total = MonoDelta::FromSeconds(0);
  size_t num_service_threads = 16;
};

// Ground truth for one tablet, as held by the simulator.
struct SimTabletView {
  std::string tablet_id;
  std::string table_id;
  int64_t term = 0;
  int64_t opid_index = 0;
  std::string leader;
  std::vector<std::string> voters;
  std::vector<std::string> peers;
  uint32_t schema_version = 0;
};

struct SimStats {
  int64_t heartbeats = 0;
  int64_t heartbeat_failures = 0;
  int64_t heartbeat_timeouts = 0;
  int64_t full_reports_started = 0;
  int64_t full_reports_completed = 0;
  int64_t lease_refreshes = 0;
  int64_t lease_refresh_failures = 0;
  int64_t lease_losses = 0;
  int64_t leader_changes = 0;
  int64_t leader_stepdowns = 0;
  int64_t unsupported_rpcs = 0;
  int64_t backfill_rpcs = 0;
  int64_t backfill_tablets_done = 0;
  int64_t read_rpcs = 0;

  std::string ToString() const;
};

class SimCluster {
 public:
  explicit SimCluster(SimOptions options);
  ~SimCluster();

  Status Start();
  void Shutdown();

  size_t num_tservers() const;
  const std::string& permanent_uuid(size_t idx) const;
  HostPort rpc_address(size_t idx) const;
  Result<size_t> IndexOf(const std::string& permanent_uuid) const;

  // Waits until every tserver is registered and has completed a full tablet report.
  Status WaitForAllReported(MonoDelta timeout);
  // Whether the tserver has completed a full report since its last (re)start.
  bool HasCompletedFullReport(size_t idx) const;

  // A paused tserver sends no heartbeats or lease refreshes and fails every RPC it receives.
  void SetPaused(size_t idx, bool paused);
  // Simulates a process restart: a new instance seqno, so the tserver re-registers and sends a
  // full tablet report. Tablets and their Raft state survive.
  // TODO: give up leadership on restart and report BOOTSTRAPPING replicas until they are up.
  void Restart(size_t idx);
  void SetHeartbeatRpcTimeout(MonoDelta timeout);

  std::vector<SimTabletView> Tablets() const;
  std::vector<SimTabletView> TabletsOfTable(const std::string& table_id) const;
  size_t NumReplicas(size_t idx) const;
  size_t NumLeaders(size_t idx) const;

  SimStats Stats() const;
  // Round trip times of successful heartbeats since the last call.
  std::vector<MonoDelta> TakeHeartbeatLatencies();
  // Worst time since the last lease refresh, over all tservers that hold a lease.
  MonoDelta MaxLeaseAge() const;

  class Impl;

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace yb::tserver_sim
