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

// Tests of the tserver simulator against real masters (ExternalMiniCluster with no tservers).
//
// TServerSimTest checks the basic control flows: create, alter and drop table, replica moves off a
// blacklisted tserver and leader moves off a leader-blacklisted tserver.
//
// TServerSimScaleTest and TServerSimFullReportTest are scenarios for master scaling bugs. They
// log a "TSERVER_SIM_RESULT" line with the measurements and are meant to be run against master
// builds with and without a fix.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "yb/client/client.h"
#include "yb/client/schema.h"
#include "yb/client/table_alterer.h"
#include "yb/client/table_creator.h"
#include "yb/client/table_info.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/common_types.pb.h"
#include "yb/common/wire_protocol.h"

#include "yb/gutil/casts.h"
#include "yb/gutil/strings/split.h"

#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/integration-tests/tserver_sim.h"

#include "yb/master/master_client.pb.h"
#include "yb/master/master_cluster.pb.h"
#include "yb/master/master_cluster.proxy.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/flags.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"

#include "yb/yql/pgwrapper/libpq_utils.h"

DEFINE_NON_RUNTIME_int32(tserver_sim_scale_num_tservers, 60,
    "Number of simulated tservers in the scale scenarios.");
DEFINE_NON_RUNTIME_int32(tserver_sim_scale_num_tables, 4,
    "Number of tables in the scale scenarios. Each has tablets on every tserver.");
DEFINE_NON_RUNTIME_int32(tserver_sim_scale_tablets_per_table, 200,
    "Number of tablets per table in the scale scenarios.");
DEFINE_NON_RUNTIME_int32(tserver_sim_scale_churn_secs, 60,
    "How long the scale scenarios move leaders and replicas around.");
DEFINE_NON_RUNTIME_int32(tserver_sim_scale_sys_catalog_latency_ms, 50,
    "Mean latency injected into the masters' WAL appends (log_inject_latency), to model the "
    "sys catalog persist latency of a multi-region master quorum. 0 disables the injection.");
DEFINE_NON_RUNTIME_int32(tserver_sim_scale_master_rpc_workers, 0,
    "rpc_workers_limit (normal-priority pool) of the masters. 0 keeps the default.");
DEFINE_NON_RUNTIME_int32(tserver_sim_burst_num_tservers, 150,
    "Number of simulated tservers in the leader burst scenario.");
DEFINE_NON_RUNTIME_int32(tserver_sim_burst_num_tablets, 3000,
    "Number of tablets of the table in the leader burst scenario.");
DEFINE_NON_RUNTIME_int32(tserver_sim_burst_replication_factor, 7,
    "Replication factor in the leader burst scenario. Every leader move is reported by every "
    "replica of the tablet.");
DEFINE_NON_RUNTIME_int32(tserver_sim_burst_max_concurrent_moves, 1280,
    "load_balancer_max_concurrent_moves of the masters in the leader burst scenario.");
DEFINE_NON_RUNTIME_int32(tserver_sim_burst_report_batch_size, 100,
    "catalog_manager_report_batch_size of the masters in the leader burst scenario.");
DEFINE_NON_RUNTIME_int32(tserver_sim_burst_data_blacklist_count, 0,
    "Number of tservers put on the server blacklist when the leader blacklist is cleared, so that "
    "re-replication (remote bootstraps, adds and removes) runs during the leader burst.");
DEFINE_NON_RUNTIME_int32(tserver_sim_burst_rbs_delay_ms, 500,
    "Simulated remote bootstrap duration in the leader burst scenario.");

DEFINE_NON_RUNTIME_int32(tserver_sim_ms_num_tservers, 200,
    "Number of simulated tservers in the master scale scenarios.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_peers_per_tserver, 50,
    "Tablet peers per tserver, replication included, created before the master scale scenarios.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_replication_factor, 3,
    "Replication factor in the master scale scenarios.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_wide_tables, 5,
    "Number of wide tables (tablets on every tserver) in the Mixed table shape.");
DEFINE_NON_RUNTIME_double(tserver_sim_ms_wide_peer_fraction, 0.1875,
    "Share of the peers that belong to the wide tables. The rest are in small tables.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_small_table_tablets, 4,
    "Tablets per small table in the Mixed table shape.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_create_threads, 16,
    "Threads that create the tables of the Mixed table shape.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_sys_catalog_latency_ms, 75,
    "Mean latency injected into the masters' WAL appends in the master scale scenarios.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_max_concurrent_moves, 1280,
    "load_balancer_max_concurrent_moves of the masters in the master scale scenarios.");
DEFINE_NON_RUNTIME_string(tserver_sim_ms_scenarios,
    "idle,leader_blacklist,data_blacklist,preferred_zones,create_table,alter_table,create_index",
    "Comma-separated master scale scenarios to run, in order, on one cluster.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_idle_secs, 300, "Duration of the idle scenario.");
DEFINE_NON_RUNTIME_double(tserver_sim_ms_leader_blacklist_fraction, 0.5,
    "Fraction of the tservers of each zone put on the leader blacklist.");
DEFINE_NON_RUNTIME_double(tserver_sim_ms_data_blacklist_fraction, 0.25,
    "Fraction of the tservers of each zone put on the server blacklist.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_preferred_zone_rounds, 6,
    "Number of preferred zone changes; each moves the preferred zone to the next zone.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_preferred_zone_interval_secs, 20,
    "Time between preferred zone changes.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_create_table_tablets, 1000,
    "Tablets of the table created (and then dropped) by the create_table scenario.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_alter_cycles, 10,
    "ADD COLUMN + DROP COLUMN cycles of the alter_table scenario.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_alter_interval_secs, 20,
    "Time between the ALTERs of the alter_table scenario.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_probe_rate, 20,
    "GetTableSchema and GetTableLocations calls per second issued by the probe during scenarios.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_quiet_secs, 30,
    "A scenario phase ends once no leader or replica changed for this long and the load balancer "
    "is idle.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_phase_timeout_secs, 1800,
    "Upper bound on the time a scenario phase waits to settle.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_slow_rwc_lock_log_ms, 5000,
    "slow_rwc_lock_log_ms of the masters. Each warning above it logs a stack trace, which costs "
    "master CPU when there are thousands of them.");
DEFINE_NON_RUNTIME_bool(tserver_sim_ms_ysql, true,
    "Add one real tserver with PG (zone 'real') so that scenarios can run YSQL DDL. The cluster "
    "placement stays on that zone, so system tables (transaction status, advisory locks, ...) "
    "live there. User tables go to the simulated tservers: YCQL tables through table placement, "
    "YSQL tables through a tablespace. Table placement overrides the cluster preferred zones, so "
    "the preferred_zones scenario is skipped.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_indexes_per_table, 1,
    "UNIQUE constraints per YSQL table, each an index created by the CREATE TABLE statement.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_index_tablets, 4,
    "Tablets of each UNIQUE-constraint index created by CREATE TABLE (ysql_num_tablets of the "
    "real tserver): a constraint index takes no SPLIT INTO clause.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_backfill_total_secs, 300,
    "Simulated backfill time per base tablet: the sim answers BackfillIndex chunks (10-20 s each) "
    "with a resume key until this much time has passed since the tablet's first chunk.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_create_index_tablets, -1,
    "SPLIT INTO of the index built by the create_index scenario. -1: as many as the base table.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_create_index_cycles, 2,
    "CREATE INDEX + DROP INDEX cycles of the create_index scenario, on the first wide table.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_tablespace_leader_interval_secs, 40,
    "Time between leader preference changes of the YSQL preferred_zones scenario. The master "
    "reads tablespace placement every ysql_tablespace_info_refresh_secs (30 s).");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_ysql_table_tablets, 1000,
    "Tablets of the YSQL tables created by the ysql_create_table and ysql_alter_table scenarios.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_ysql_ddl_cycles, 10,
    "CREATE + DROP (ysql_create_table) or ADD + DROP COLUMN (ysql_alter_table) cycles.");
DEFINE_NON_RUNTIME_int32(tserver_sim_ms_ysql_ddl_interval_secs, 20,
    "Time between the DDLs of the YSQL scenarios.");
DEFINE_NON_RUNTIME_string(tserver_sim_ms_run_dir, "",
    "If set, the master scale scenarios write masters.json (pid and addresses of each master) "
    "and the current phase there, for an external metrics collector.");

namespace yb::tserver_sim {

using namespace std::literals;

namespace {

constexpr auto kKeyspace = "sim_ks";
const auto kTimeout = MonoDelta::FromSeconds(120);

struct LatencySummary {
  size_t count = 0;
  size_t over_1s = 0;
  MonoDelta p50;
  MonoDelta p99;
  MonoDelta max;

  std::string ToString() const {
    return Format(
        "count: $0 over_1s: $1 p50_ms: $2 p99_ms: $3 max_ms: $4", count, over_1s,
        p50.ToMilliseconds(), p99.ToMilliseconds(), max.ToMilliseconds());
  }
};

LatencySummary Summarize(std::vector<MonoDelta> latencies) {
  LatencySummary result;
  result.count = latencies.size();
  if (latencies.empty()) {
    return result;
  }
  std::sort(latencies.begin(), latencies.end());
  auto at = [&latencies](double fraction) {
    return latencies[std::min<size_t>(
        latencies.size() - 1, static_cast<size_t>(fraction * latencies.size()))];
  };
  result.p50 = at(0.5);
  result.p99 = at(0.99);
  result.max = latencies.back();
  result.over_1s = latencies.end() - std::lower_bound(
      latencies.begin(), latencies.end(), MonoDelta::FromSeconds(1));
  return result;
}

}  // namespace

class TServerSimTest : public YBTest {
 protected:
  void SetUp() override {
    YBTest::SetUp();
    ExternalMiniClusterOptions opts;
    opts.num_masters = NumMasters();
    opts.num_tablet_servers = 0;
    opts.replication_factor = narrow_cast<int>(ReplicationFactor());
    opts.enable_ysql = false;
    opts.extra_master_flags = {
        "--enable_automatic_tablet_splitting=false",
    };
    AddMasterFlags(&opts.extra_master_flags);
    CustomizeClusterOptions(&opts);
    cluster_ = std::make_unique<ExternalMiniCluster>(opts);
    ASSERT_OK(cluster_->Start());
    ASSERT_NO_FATALS(AfterClusterStart());

    SimOptions sim_options;
    sim_options.num_tservers = NumTServers();
    for (size_t i = 0; i != cluster_->num_masters(); ++i) {
      sim_options.master_addresses.push_back(cluster_->master(i)->bound_rpc_hostport());
    }
    CustomizeSimOptions(&sim_options);
    sim_ = std::make_unique<SimCluster>(std::move(sim_options));
    ASSERT_OK(sim_->Start());
    ASSERT_OK(sim_->WaitForAllReported(kTimeout));

    client_ = ASSERT_RESULT(cluster_->CreateClient());
    ASSERT_OK(client_->CreateNamespaceIfNotExists(kKeyspace, YQLDatabase::YQL_DATABASE_CQL));
  }

  void TearDown() override {
    if (sim_) {
      LOG(INFO) << "Simulator stats: " << sim_->Stats().ToString();
    }
    client_.reset();
    if (sim_) {
      sim_->Shutdown();
    }
    if (cluster_) {
      cluster_->Shutdown();
    }
    YBTest::TearDown();
  }

  virtual size_t NumMasters() { return 1; }
  virtual size_t NumTServers() { return 6; }
  virtual size_t ReplicationFactor() { return 3; }
  virtual void AddMasterFlags(std::vector<std::string>* flags) {}
  virtual void CustomizeClusterOptions(ExternalMiniClusterOptions* opts) {}
  // Runs after the masters and any real tservers are up, before the simulated tservers start.
  virtual void AfterClusterStart() {}
  virtual void CustomizeSimOptions(SimOptions* options) {}

  Result<client::YBTableInfo> CreateTable(
      const std::string& name, int num_tablets,
      const ReplicationInfoPB* replication_info = nullptr) {
    client::YBSchemaBuilder builder;
    builder.AddColumn("k")->Type(DataType::INT32)->HashPrimaryKey()->NotNull();
    builder.AddColumn("v")->Type(DataType::INT32);
    client::YBSchema schema;
    RETURN_NOT_OK(builder.Build(&schema));
    client::YBTableName table_name(YQL_DATABASE_CQL, kKeyspace, name);
    auto creator = client_->NewTableCreator();
    creator->table_name(table_name)
        .schema(&schema)
        .num_tablets(num_tablets)
        .timeout(MonoDelta::FromSeconds(600));
    if (replication_info) {
      creator->replication_info(*replication_info);
    }
    RETURN_NOT_OK(creator->Create());
    return client_->GetYBTableInfo(table_name);
  }

  // Replaces the server blacklist (or the leader blacklist) with the given tservers.
  Status SetBlacklist(const std::vector<size_t>& tservers, bool leader_blacklist) {
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>();
    rpc::RpcController rpc;
    rpc.set_timeout(MonoDelta::FromSeconds(30));
    master::GetMasterClusterConfigRequestPB get_req;
    master::GetMasterClusterConfigResponsePB get_resp;
    RETURN_NOT_OK(proxy.GetMasterClusterConfig(get_req, &get_resp, &rpc));
    if (get_resp.has_error()) {
      return StatusFromPB(get_resp.error().status());
    }
    auto config = get_resp.cluster_config();
    auto* blacklist =
        leader_blacklist ? config.mutable_leader_blacklist() : config.mutable_server_blacklist();
    blacklist->clear_hosts();
    for (auto idx : tservers) {
      HostPortToPB(sim_->rpc_address(idx), blacklist->add_hosts());
    }
    master::ChangeMasterClusterConfigRequestPB change_req;
    *change_req.mutable_cluster_config() = config;
    master::ChangeMasterClusterConfigResponsePB change_resp;
    rpc.Reset();
    RETURN_NOT_OK(proxy.ChangeMasterClusterConfig(change_req, &change_resp, &rpc));
    if (change_resp.has_error()) {
      return StatusFromPB(change_resp.error().status());
    }
    return Status::OK();
  }

  // Sets the cluster placement: num_replicas replicas over the simulator's zones, at least
  // min_per_zone in each.
  Status SetPlacement(const std::vector<std::string>& zones, int num_replicas, int min_per_zone) {
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>();
    rpc::RpcController rpc;
    rpc.set_timeout(MonoDelta::FromSeconds(30));
    master::GetMasterClusterConfigRequestPB get_req;
    master::GetMasterClusterConfigResponsePB get_resp;
    RETURN_NOT_OK(proxy.GetMasterClusterConfig(get_req, &get_resp, &rpc));
    if (get_resp.has_error()) {
      return StatusFromPB(get_resp.error().status());
    }
    auto config = get_resp.cluster_config();
    auto* live_replicas = config.mutable_replication_info()->mutable_live_replicas();
    live_replicas->Clear();
    live_replicas->set_num_replicas(num_replicas);
    for (const auto& zone : zones) {
      auto* block = live_replicas->add_placement_blocks();
      block->mutable_cloud_info()->set_placement_cloud("cloud1");
      block->mutable_cloud_info()->set_placement_region("region1");
      block->mutable_cloud_info()->set_placement_zone(zone);
      block->set_min_num_replicas(min_per_zone);
    }
    master::ChangeMasterClusterConfigRequestPB change_req;
    *change_req.mutable_cluster_config() = config;
    master::ChangeMasterClusterConfigResponsePB change_resp;
    rpc.Reset();
    RETURN_NOT_OK(proxy.ChangeMasterClusterConfig(change_req, &change_resp, &rpc));
    if (change_resp.has_error()) {
      return StatusFromPB(change_resp.error().status());
    }
    return Status::OK();
  }

  size_t TotalReplicas() {
    size_t result = 0;
    for (size_t i = 0; i != sim_->num_tservers(); ++i) {
      result += sim_->NumReplicas(i);
    }
    return result;
  }

  // Waits until the master's tablet locations of the table show the replicas and leaders the
  // simulator holds.
  Status WaitForMasterToMatchSim(const client::YBTableInfo& table, MonoDelta timeout = kTimeout) {
    std::string last_mismatch;
    auto status = WaitFor([this, &table, &last_mismatch]() -> Result<bool> {
      google::protobuf::RepeatedPtrField<master::TabletLocationsPB> locations;
      RETURN_NOT_OK(client_->GetTabletsFromTableId(table.table_id, 0, &locations));
      std::map<std::string, const master::TabletLocationsPB*> by_id;
      for (const auto& location : locations) {
        by_id[location.tablet_id()] = &location;
      }
      const auto sim_tablets = sim_->TabletsOfTable(table.table_id);
      if (by_id.size() != sim_tablets.size()) {
        last_mismatch = Format("master: $0 tablets, sim: $1", by_id.size(), sim_tablets.size());
        return false;
      }
      for (const auto& tablet : sim_tablets) {
        auto it = by_id.find(tablet.tablet_id);
        if (it == by_id.end()) {
          last_mismatch = Format("tablet $0 missing on master", tablet.tablet_id);
          return false;
        }
        std::set<std::string> master_peers;
        std::string master_leader;
        for (const auto& replica : it->second->replicas()) {
          master_peers.insert(replica.ts_info().permanent_uuid());
          if (replica.role() == PeerRole::LEADER) {
            master_leader = replica.ts_info().permanent_uuid();
          }
        }
        const std::set<std::string> sim_peers(tablet.peers.begin(), tablet.peers.end());
        if (master_peers != sim_peers || master_leader != tablet.leader) {
          last_mismatch = Format(
              "tablet $0: master peers $1 leader $2, sim peers $3 leader $4", tablet.tablet_id,
              master_peers, master_leader, sim_peers, tablet.leader);
          return false;
        }
      }
      return true;
    }, timeout, "Master view matches the simulator");
    if (!status.ok()) {
      return status.CloneAndAppend(last_mismatch);
    }
    return status;
  }

  size_t TServerWithMost(const std::function<size_t(size_t)>& count) {
    size_t best = 0;
    for (size_t i = 1; i != sim_->num_tservers(); ++i) {
      if (count(i) > count(best)) {
        best = i;
      }
    }
    return best;
  }

  std::unique_ptr<ExternalMiniCluster> cluster_;
  std::unique_ptr<SimCluster> sim_;
  std::unique_ptr<client::YBClient> client_;
};

TEST_F(TServerSimTest, CreateTable) {
  const auto table = ASSERT_RESULT(CreateTable("t", 12));
  const auto tablets = sim_->TabletsOfTable(table.table_id);
  ASSERT_EQ(tablets.size(), 12);
  for (const auto& tablet : tablets) {
    ASSERT_EQ(tablet.voters.size(), 3) << tablet.tablet_id;
    ASSERT_FALSE(tablet.leader.empty()) << tablet.tablet_id;
  }
  ASSERT_EQ(TotalReplicas(), 36);
  ASSERT_OK(WaitForMasterToMatchSim(table));
  ASSERT_EQ(sim_->Stats().unsupported_rpcs, 0);
}

TEST_F(TServerSimTest, AlterTable) {
  const auto table = ASSERT_RESULT(CreateTable("t", 6));
  for (const auto* column : {"v2", "v3"}) {
    auto alterer = client_->NewTableAlterer(table.table_name);
    alterer->AddColumn(column)->Type(DataType::INT32);
    ASSERT_OK(alterer->wait(true)->Alter());
    const auto info = ASSERT_RESULT(client_->GetYBTableInfo(table.table_name));
    const auto version = info.schema.version();
    for (const auto& tablet : sim_->TabletsOfTable(table.table_id)) {
      ASSERT_EQ(tablet.schema_version, version) << tablet.tablet_id;
    }
  }
  ASSERT_EQ(ASSERT_RESULT(client_->GetYBTableInfo(table.table_name)).schema.version(), 2);
  ASSERT_EQ(sim_->Stats().unsupported_rpcs, 0);
}

TEST_F(TServerSimTest, DropTable) {
  const auto table = ASSERT_RESULT(CreateTable("t", 6));
  ASSERT_EQ(TotalReplicas(), 18);
  ASSERT_OK(client_->DeleteTable(table.table_name, /* wait= */ true));
  ASSERT_FALSE(ASSERT_RESULT(client_->TableExists(table.table_name)));
  ASSERT_OK(WaitFor(
      [this] { return TotalReplicas() == 0 && sim_->Tablets().empty(); }, kTimeout,
      "Simulated tservers drop all replicas"));
  ASSERT_EQ(sim_->Stats().unsupported_rpcs, 0);
}

TEST_F(TServerSimTest, BlacklistMovesReplicas) {
  const auto table = ASSERT_RESULT(CreateTable("t", 12));
  ASSERT_OK(WaitForMasterToMatchSim(table));
  const auto victim = TServerWithMost([this](size_t i) { return sim_->NumReplicas(i); });
  ASSERT_GT(sim_->NumReplicas(victim), 0);
  const auto& victim_uuid = sim_->permanent_uuid(victim);

  ASSERT_OK(SetBlacklist({victim}, /* leader_blacklist= */ false));
  ASSERT_OK(WaitFor(
      [this, victim] { return sim_->NumReplicas(victim) == 0; }, kTimeout,
      "Replicas move off the blacklisted tserver"));
  ASSERT_OK(WaitFor([this, &table, &victim_uuid] {
    for (const auto& tablet : sim_->TabletsOfTable(table.table_id)) {
      if (tablet.voters.size() != 3 || tablet.peers.size() != 3 || tablet.leader.empty() ||
          std::count(tablet.peers.begin(), tablet.peers.end(), victim_uuid)) {
        return false;
      }
    }
    return true;
  }, kTimeout, "Every tablet has 3 voters off the blacklisted tserver"));
  ASSERT_EQ(TotalReplicas(), 36);
  ASSERT_OK(WaitForMasterToMatchSim(table));
  ASSERT_EQ(sim_->Stats().unsupported_rpcs, 0);
}

TEST_F(TServerSimTest, LeaderBlacklistMovesLeaders) {
  const auto table = ASSERT_RESULT(CreateTable("t", 12));
  ASSERT_OK(WaitForMasterToMatchSim(table));
  const auto victim = TServerWithMost([this](size_t i) { return sim_->NumLeaders(i); });
  ASSERT_GT(sim_->NumLeaders(victim), 0);
  const auto replicas_before = sim_->NumReplicas(victim);

  ASSERT_OK(SetBlacklist({victim}, /* leader_blacklist= */ true));
  ASSERT_OK(WaitFor(
      [this, victim] { return sim_->NumLeaders(victim) == 0; }, kTimeout,
      "Leaders move off the leader-blacklisted tserver"));
  ASSERT_EQ(sim_->NumReplicas(victim), replicas_before);
  ASSERT_OK(WaitForMasterToMatchSim(table));
  ASSERT_EQ(sim_->Stats().unsupported_rpcs, 0);
}

TEST_F(TServerSimTest, RestartSendsFullReport) {
  const auto table = ASSERT_RESULT(CreateTable("t", 6));
  const auto completed_before = sim_->Stats().full_reports_completed;
  sim_->Restart(0);
  ASSERT_OK(WaitFor([this, completed_before] {
    return sim_->HasCompletedFullReport(0) &&
           sim_->Stats().full_reports_completed > completed_before;
  }, kTimeout, "Restarted tserver completes a full report"));
  ASSERT_OK(WaitForMasterToMatchSim(table));
}

// Reproduces #35002 (fixed by a903782cb5b): the first chunk of a full report times out on the
// tserver but the master processes it. The tserver restarts the full report, and a master without
// the fix rejects the continuation chunks of the new report forever.
class TServerSimFullReportTest : public TServerSimTest {
 protected:
  size_t NumTServers() override { return 3; }

  void AddMasterFlags(std::vector<std::string>* flags) override {
    // Each chunk carries 2 tablets, processed in 2 batches with the injected sleep between them.
    flags->push_back("--tablet_report_limit=2");
    flags->push_back("--enable_load_balancing=false");
  }

  void CustomizeSimOptions(SimOptions* options) override {
    options->heartbeat_rpc_timeout = MonoDelta::FromSeconds(2);
  }
};

TEST_F(TServerSimFullReportTest, FullReportCompletesAfterHeartbeatTimeout) {
  ASSERT_OK(ResultToStatus(CreateTable("t", 6)));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_inject_latency_during_tablet_report_ms", "3000"));
  const auto started_before = sim_->Stats().full_reports_started;
  sim_->Restart(0);
  // The first chunk times out on the tserver, which then starts a new full report.
  ASSERT_OK(WaitFor([this, started_before] {
    return sim_->Stats().full_reports_started >= started_before + 2;
  }, kTimeout, "TServer restarts its full report after a timeout"));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_inject_latency_during_tablet_report_ms", "0"));

  const auto status = WaitFor(
      [this] { return sim_->HasCompletedFullReport(0); }, MonoDelta::FromSeconds(60),
      "Master accepts the restarted full report");
  const auto stats = sim_->Stats();
  LOG(INFO) << "TSERVER_SIM_RESULT FullReportCompletesAfterHeartbeatTimeout completed: "
            << status.ok()
            << " full_reports_started: " << stats.full_reports_started - started_before << " "
            << stats.ToString();
  ASSERT_OK(status);
}

// Scale scenarios: a few tables with tablets on every tserver, while the load balancer moves
// leaders (rotating leader blacklist) and replicas (one blacklisted tserver).
class TServerSimScaleTest : public TServerSimTest {
 protected:
  size_t NumMasters() override { return 3; }
  size_t NumTServers() override { return FLAGS_tserver_sim_scale_num_tservers; }

  void AddMasterFlags(std::vector<std::string>* flags) override {
    if (FLAGS_tserver_sim_scale_sys_catalog_latency_ms > 0) {
      flags->push_back("--log_inject_latency=true");
      flags->push_back(Format(
          "--log_inject_latency_ms_mean=$0", FLAGS_tserver_sim_scale_sys_catalog_latency_ms));
      flags->push_back(Format(
          "--log_inject_latency_ms_stddev=$0",
          FLAGS_tserver_sim_scale_sys_catalog_latency_ms / 4));
    }
    if (FLAGS_tserver_sim_scale_master_rpc_workers > 0) {
      flags->push_back(
          Format("--rpc_workers_limit=$0", FLAGS_tserver_sim_scale_master_rpc_workers));
      // 0 would make the high-priority pool, which serves consensus, use the same limit.
      flags->push_back("--rpc_high_priority_workers_limit=1024");
    }
    // Short lease so that a stalled lease refresh shows up within the scenario.
    flags->push_back("--master_ysql_operation_lease_ttl_ms=6000");
    flags->push_back("--ysql_operation_lease_ttl_client_buffer_ms=1000");
  }

  void CustomizeSimOptions(SimOptions* options) override {
    options->zones = {"zone1", "zone2", "zone3"};
    options->lease_rpc_timeout = MonoDelta::FromSeconds(5);
  }

  void CreateTables() {
    const auto start = MonoTime::Now();
    for (int i = 0; i != FLAGS_tserver_sim_scale_num_tables; ++i) {
      tables_.push_back(ASSERT_RESULT(
          CreateTable(Format("t$0", i), FLAGS_tserver_sim_scale_tablets_per_table)));
    }
    LOG(INFO) << "Created " << tables_.size() << " tables in " << MonoTime::Now() - start;
    for (const auto& table : tables_) {
      ASSERT_OK(WaitForMasterToMatchSim(table, MonoDelta::FromSeconds(300)));
    }
  }

  // Moves leaders around for the configured time: every 10 s the leader blacklist switches to the
  // next third of the tservers. One tserver is on the server blacklist throughout.
  void Churn() {
    const auto n = sim_->num_tservers();
    ASSERT_OK(SetBlacklist({n - 1}, /* leader_blacklist= */ false));
    const auto deadline = MonoTime::Now() + FLAGS_tserver_sim_scale_churn_secs * 1s;
    for (size_t round = 0; MonoTime::Now() < deadline; ++round) {
      std::vector<size_t> group;
      for (size_t i = round % 3; i < n - 1; i += 3) {
        group.push_back(i);
      }
      ASSERT_OK(SetBlacklist(group, /* leader_blacklist= */ true));
      SleepFor(10s);
    }
    ASSERT_OK(SetBlacklist({}, /* leader_blacklist= */ true));
    ASSERT_OK(SetBlacklist({}, /* leader_blacklist= */ false));
  }

  std::vector<client::YBTableInfo> tables_;
};

// #32090 (7d22074bf58): heartbeats that report tablets of the same table serialized on the table
// write lock, held across the sys catalog write. Measures heartbeat latency during leader and
// replica churn on tables with tablets on every tserver.
TEST_F(TServerSimScaleTest, HeartbeatLatencyUnderChurn) {
  ASSERT_NO_FATALS(CreateTables());
  sim_->TakeHeartbeatLatencies();
  const auto before = sim_->Stats();
  ASSERT_NO_FATALS(Churn());
  const auto latencies = Summarize(sim_->TakeHeartbeatLatencies());
  const auto after = sim_->Stats();
  LOG(INFO) << "TSERVER_SIM_RESULT HeartbeatLatencyUnderChurn tservers: " << sim_->num_tservers()
            << " tablets: " << sim_->Tablets().size() << " heartbeats: { " << latencies.ToString()
            << " } heartbeat_timeouts: " << after.heartbeat_timeouts - before.heartbeat_timeouts
            << " heartbeat_failures: " << after.heartbeat_failures - before.heartbeat_failures
            << " lease_losses: " << after.lease_losses - before.lease_losses
            << " max_lease_age_ms: " << sim_->MaxLeaseAge().ToMilliseconds();
  for (const auto& table : tables_) {
    ASSERT_OK(WaitForMasterToMatchSim(table, MonoDelta::FromSeconds(300)));
  }
}

// #31589 (d212939a4ee): lease refreshes shared the regular-priority RPC pool with heartbeats. When
// heartbeats block in the master (as in #32090), lease refreshes queue behind them and leases
// expire. Run with --tserver_sim_scale_master_rpc_workers set low so the pool fills.
TEST_F(TServerSimScaleTest, LeaseRefreshUnderChurn) {
  ASSERT_NO_FATALS(CreateTables());
  const auto before = sim_->Stats();
  std::atomic<int64_t> max_lease_age_ms{0};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor(
      [this, &stop = thread_holder.stop_flag(), &max_lease_age_ms] {
    while (!stop) {
      max_lease_age_ms = std::max(max_lease_age_ms.load(), sim_->MaxLeaseAge().ToMilliseconds());
      SleepFor(200ms);
    }
  });
  ASSERT_NO_FATALS(Churn());
  thread_holder.Stop();
  const auto after = sim_->Stats();
  const auto lease_losses = after.lease_losses - before.lease_losses;
  LOG(INFO) << "TSERVER_SIM_RESULT LeaseRefreshUnderChurn tservers: " << sim_->num_tservers()
            << " lease_losses: " << lease_losses
            << " lease_refresh_failures: "
            << after.lease_refresh_failures - before.lease_refresh_failures
            << " max_lease_age_ms: " << max_lease_age_ms
            << " heartbeat_timeouts: " << after.heartbeat_timeouts - before.heartbeat_timeouts;
  ASSERT_EQ(lease_losses, 0);
}

}  // namespace yb::tserver_sim

namespace yb::tserver_sim {

// GH #36984: a burst of thousands of leader moves stalls master heartbeats for seconds, on a
// master that has the #32090 fix. Each leader move is reported by every replica of the tablet;
// the master write-locks the tablets of a report batch until the batch's sys catalog write
// commits, so heartbeats that report the same tablets queue behind each other.
//
// The burst comes from a leader blacklist on 2/3 of the tservers and then from clearing it.
class TServerSimLeaderBurstTest : public TServerSimTest {
 protected:
  size_t NumMasters() override { return 3; }
  size_t NumTServers() override { return FLAGS_tserver_sim_burst_num_tservers; }
  size_t ReplicationFactor() override { return FLAGS_tserver_sim_burst_replication_factor; }

  void AddMasterFlags(std::vector<std::string>* flags) override {
    if (FLAGS_tserver_sim_scale_sys_catalog_latency_ms > 0) {
      flags->push_back("--log_inject_latency=true");
      flags->push_back(Format(
          "--log_inject_latency_ms_mean=$0", FLAGS_tserver_sim_scale_sys_catalog_latency_ms));
      flags->push_back(Format(
          "--log_inject_latency_ms_stddev=$0",
          FLAGS_tserver_sim_scale_sys_catalog_latency_ms / 4));
    }
    flags->push_back(Format(
        "--load_balancer_max_concurrent_moves=$0", FLAGS_tserver_sim_burst_max_concurrent_moves));
    flags->push_back(Format(
        "--catalog_manager_report_batch_size=$0", FLAGS_tserver_sim_burst_report_batch_size));
    flags->push_back("--load_balancer_max_concurrent_tablet_remote_bootstraps=240");
  }

  void CustomizeSimOptions(SimOptions* options) override {
    options->zones = {"zone1", "zone2", "zone3"};
    options->rbs_delay = MonoDelta::FromMilliseconds(FLAGS_tserver_sim_burst_rbs_delay_ms);
  }

  // Logs tablets whose leader in the simulator is on a blacklisted tserver, with the master's view.
  void LogStuckLeaders(const client::YBTableInfo& table, const std::vector<size_t>& blacklisted) {
    std::set<std::string> blacklisted_uuids;
    for (auto idx : blacklisted) {
      blacklisted_uuids.insert(sim_->permanent_uuid(idx));
    }
    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> locations;
    ASSERT_OK(client_->GetTabletsFromTableId(table.table_id, 0, &locations));
    std::map<std::string, std::string> master_leaders;
    for (const auto& location : locations) {
      for (const auto& replica : location.replicas()) {
        if (replica.role() == PeerRole::LEADER) {
          master_leaders[location.tablet_id()] = replica.ts_info().permanent_uuid();
        }
      }
    }
    size_t logged = 0;
    size_t stuck = 0;
    for (const auto& tablet : sim_->TabletsOfTable(table.table_id)) {
      if (!blacklisted_uuids.contains(tablet.leader)) {
        continue;
      }
      ++stuck;
      if (logged++ < 10) {
        LOG(INFO) << "Stuck leader: tablet " << tablet.tablet_id << " term " << tablet.term
                  << " sim leader " << tablet.leader << " (tserver "
                  << ASSERT_RESULT(sim_->IndexOf(tablet.leader)) << ") master leader "
                  << master_leaders[tablet.tablet_id] << " voters " << AsString(tablet.voters);
      }
    }
    LOG(INFO) << "Stuck leaders: " << stuck;
  }

  std::pair<size_t, size_t> MinMaxLeaders() {
    size_t min_leaders = std::numeric_limits<size_t>::max();
    size_t max_leaders = 0;
    for (size_t i = 0; i != sim_->num_tservers(); ++i) {
      const auto leaders = sim_->NumLeaders(i);
      min_leaders = std::min(min_leaders, leaders);
      max_leaders = std::max(max_leaders, leaders);
    }
    return {min_leaders, max_leaders};
  }

  // Applies the action, then waits until `done` holds and no leader changed for `quiet`. A load
  // balancer run can take over 10 s under the burst, so `quiet` must be longer than that. Logs the
  // leader moves, the burst duration and the heartbeat latencies seen meanwhile.
  void RunLeaderMovePhase(
      const std::string& phase, const std::function<Status()>& action,
      const std::function<bool()>& done = [] { return true; },
      const std::function<std::string()>& progress = [] { return std::string(); }) {
    const auto quiet = 45s;
    const auto phase_timeout = MonoDelta::FromSeconds(420);
    sim_->TakeHeartbeatLatencies();
    const auto before = sim_->Stats();
    const auto start = MonoTime::Now();
    ASSERT_OK(action());
    auto last_changes = before.leader_changes;
    auto last_change_time = start;
    int64_t peak_moves_per_sec = 0;
    bool settled = true;
    for (int iteration = 1;; ++iteration) {
      SleepFor(1s);
      const auto changes = sim_->Stats().leader_changes;
      peak_moves_per_sec = std::max(peak_moves_per_sec, changes - last_changes);
      const auto now = MonoTime::Now();
      if (changes != last_changes) {
        last_changes = changes;
        last_change_time = now;
      } else if (now - last_change_time > quiet && done()) {
        break;
      }
      if (iteration % 10 == 0) {
        LOG(INFO) << "Phase " << phase << " at " << (now - start).ToSeconds()
                  << " s: leader changes " << changes - before.leader_changes << " " << progress();
      }
      if (now - start > phase_timeout) {
        settled = false;
        break;
      }
    }
    const auto latencies = Summarize(sim_->TakeHeartbeatLatencies());
    const auto after = sim_->Stats();
    const auto [min_leaders, max_leaders] = MinMaxLeaders();
    LOG(INFO) << "TSERVER_SIM_RESULT LeaderBalanceBurst phase: " << phase
              << " settled: " << settled
              << " tservers: " << sim_->num_tservers()
              << " tablets: " << FLAGS_tserver_sim_burst_num_tablets
              << " rf: " << FLAGS_tserver_sim_burst_replication_factor
              << " max_concurrent_moves: " << FLAGS_tserver_sim_burst_max_concurrent_moves
              << " report_batch_size: " << FLAGS_tserver_sim_burst_report_batch_size
              << " data_blacklisted: " << FLAGS_tserver_sim_burst_data_blacklist_count
              << " persist_latency_ms: " << FLAGS_tserver_sim_scale_sys_catalog_latency_ms
              << " leader_moves: " << after.leader_stepdowns - before.leader_stepdowns
              << " burst_secs: " << (last_change_time - start).ToSeconds()
              << " peak_moves_per_sec: " << peak_moves_per_sec
              << " leaders_per_tserver: [" << min_leaders << ", " << max_leaders << "]"
              << " heartbeats: { " << latencies.ToString() << " }"
              << " heartbeat_timeouts: " << after.heartbeat_timeouts - before.heartbeat_timeouts
              << " heartbeat_failures: " << after.heartbeat_failures - before.heartbeat_failures
              << " lease_losses: " << after.lease_losses - before.lease_losses;
  }
};

TEST_F(TServerSimLeaderBurstTest, LeaderBalanceBurst) {
  // Every tablet gets at least RF / 3 replicas in each zone, so its leader can move to the zone
  // that is not leader-blacklisted below.
  const auto rf = FLAGS_tserver_sim_burst_replication_factor;
  ASSERT_OK(SetPlacement({"zone1", "zone2", "zone3"}, rf, rf / 3));
  const auto start = MonoTime::Now();
  const auto table = ASSERT_RESULT(CreateTable("burst", FLAGS_tserver_sim_burst_num_tablets));
  ASSERT_OK(WaitForMasterToMatchSim(table, MonoDelta::FromSeconds(600)));
  LOG(INFO) << "Created table with " << FLAGS_tserver_sim_burst_num_tablets << " tablets in "
            << MonoTime::Now() - start;
  ASSERT_NO_FATALS(RunLeaderMovePhase("settle_after_create", [] { return Status::OK(); }));

  std::vector<size_t> blacklisted;
  for (size_t i = 0; i != sim_->num_tservers(); ++i) {
    if (i % 3 != 0) {
      blacklisted.push_back(i);
    }
  }
  // TServer i is in zone i % 3, so the tservers left without the leader blacklist are all in
  // zone1, which holds replicas of every tablet.
  auto no_blacklisted_leaders = [this, &blacklisted] {
    return std::all_of(blacklisted.begin(), blacklisted.end(), [this](size_t idx) {
      return sim_->NumLeaders(idx) == 0;
    });
  };
  auto blacklisted_leaders = [this, &blacklisted] {
    size_t leaders = 0;
    size_t tservers = 0;
    for (auto idx : blacklisted) {
      const auto n = sim_->NumLeaders(idx);
      leaders += n;
      tservers += n != 0;
    }
    return Format("leaders on blacklisted tservers: $0 on $1 tservers", leaders, tservers);
  };
  ASSERT_NO_FATALS(RunLeaderMovePhase("leader_blacklist", [this, &blacklisted] {
    return SetBlacklist(blacklisted, /* leader_blacklist= */ true);
  }, no_blacklisted_leaders, blacklisted_leaders));
  if (!no_blacklisted_leaders()) {
    ASSERT_NO_FATALS(LogStuckLeaders(table, blacklisted));
  }
  // Optionally start re-replication at the same time: data-blacklist tservers of zone2 and zone3,
  // whose replicas then move to the other tservers of the same zone.
  std::vector<size_t> data_blacklisted;
  const auto data_blacklist_count =
      static_cast<size_t>(std::max(FLAGS_tserver_sim_burst_data_blacklist_count, 0));
  for (size_t i = 0; i != sim_->num_tservers() && data_blacklisted.size() < data_blacklist_count;
       ++i) {
    if (i % 3 != 0) {
      data_blacklisted.push_back(i);
    }
  }
  auto data_moved = [this, &data_blacklisted] {
    return std::all_of(data_blacklisted.begin(), data_blacklisted.end(), [this](size_t idx) {
      return sim_->NumReplicas(idx) == 0;
    });
  };
  auto replicas_on_data_blacklisted = [this, &data_blacklisted] {
    size_t replicas = 0;
    for (auto idx : data_blacklisted) {
      replicas += sim_->NumReplicas(idx);
    }
    return Format("replicas on data-blacklisted tservers: $0", replicas);
  };
  ASSERT_NO_FATALS(RunLeaderMovePhase("clear_leader_blacklist", [this, &data_blacklisted] {
    RETURN_NOT_OK(SetBlacklist({}, /* leader_blacklist= */ true));
    return data_blacklisted.empty()
        ? Status::OK() : SetBlacklist(data_blacklisted, /* leader_blacklist= */ false);
  }, data_moved, replicas_on_data_blacklisted));
  ASSERT_OK(WaitForMasterToMatchSim(table, MonoDelta::FromSeconds(300)));
  ASSERT_EQ(sim_->Stats().unsupported_rpcs, 0);
}

}  // namespace yb::tserver_sim

namespace yb::tserver_sim {

// Master scale scenarios (~/ysql/notes/tserver-simulator/11-master-scale-scenarios.md, 1.1-1.6).
//
// Setup builds the Mixed table shape: a few wide tables with tablets on every tserver hold
// --tserver_sim_ms_wide_peer_fraction of the peers, and small 4-tablet tables hold the rest. Then
// the scenarios in --tserver_sim_ms_scenarios run one after another on the same cluster. Each
// phase logs a TSERVER_SIM_RESULT line with heartbeat, lease and probe (GetTableSchema,
// GetTableLocations) latencies. Master-side metrics (CPU, memory, RPC queues, handler latencies)
// are collected outside the test from the masters listed in --tserver_sim_ms_run_dir.
class TServerSimMasterScaleTest : public TServerSimTest {
 protected:
  void SetUp() override {
    const auto start = MonoTime::Now();
    TServerSimTest::SetUp();
    registration_time_ = MonoTime::Now() - start;
  }

  void TearDown() override {
    lease_sampler_.Stop();
    StopProbe();
    MarkPhase("done");
    TServerSimTest::TearDown();
  }

  size_t NumMasters() override { return 3; }
  size_t NumTServers() override { return FLAGS_tserver_sim_ms_num_tservers; }
  size_t ReplicationFactor() override { return FLAGS_tserver_sim_ms_replication_factor; }

  void AddMasterFlags(std::vector<std::string>* flags) override {
    // With YSQL, initdb runs first and the persist latency is turned on afterwards: initdb writes
    // the whole PG catalog through the sys catalog.
    if (FLAGS_tserver_sim_ms_sys_catalog_latency_ms > 0 && !FLAGS_tserver_sim_ms_ysql) {
      flags->push_back("--log_inject_latency=true");
      flags->push_back(Format(
          "--log_inject_latency_ms_mean=$0", FLAGS_tserver_sim_ms_sys_catalog_latency_ms));
      flags->push_back(Format(
          "--log_inject_latency_ms_stddev=$0", FLAGS_tserver_sim_ms_sys_catalog_latency_ms / 4));
    }
    if (FLAGS_tserver_sim_ms_ysql) {
      // Tablespace-local transaction tables would be placed on simulated tservers.
      flags->push_back("--auto_create_local_transaction_tables=false");
    }
    flags->push_back("--catalog_manager_report_batch_size=100");
    flags->push_back("--load_balancer_max_concurrent_tablet_remote_bootstraps=240");
    flags->push_back("--load_balancer_max_concurrent_adds=480");
    flags->push_back(
        Format("--slow_rwc_lock_log_ms=$0", FLAGS_tserver_sim_ms_slow_rwc_lock_log_ms));
    // ExternalMiniCluster caps daemons at 1 GB, below a master's footprint at these scales.
    flags->push_back("--memory_limit_hard_bytes=4294967296");
    flags->push_back(Format(
        "--load_balancer_max_concurrent_moves=$0", FLAGS_tserver_sim_ms_max_concurrent_moves));
  }

  void CustomizeSimOptions(SimOptions* options) override {
    options->zones = kZones;
    options->backfill_total = MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_backfill_total_secs);
  }

  void CustomizeClusterOptions(ExternalMiniClusterOptions* opts) override {
    if (!FLAGS_tserver_sim_ms_ysql) {
      return;
    }
    opts->num_tablet_servers = 1;
    opts->enable_ysql = true;
    // initdb and the transaction status table run on the one real tserver.
    opts->replication_factor = 1;
    opts->extra_tserver_flags.push_back("--placement_cloud=cloud1");
    opts->extra_tserver_flags.push_back("--placement_region=region1");
    opts->extra_tserver_flags.push_back(Format("--placement_zone=$0", kRealZone));
    opts->extra_tserver_flags.push_back("--ysql_enable_auto_analyze=false");
    // Index tablets otherwise default to a multiple of the live tserver count (201).
    opts->extra_tserver_flags.push_back(
        Format("--ysql_num_tablets=$0", FLAGS_tserver_sim_ms_index_tablets));
  }

  void AfterClusterStart() override {
    if (!FLAGS_tserver_sim_ms_ysql) {
      return;
    }
    // System tables (transaction status, advisory locks, auto analyze, notifications) follow the
    // cluster placement. Keep it on the real tserver: a Raft group with simulated peers cannot
    // replicate, and system.transactions cannot have a table placement of its own.
    ASSERT_OK(SetPlacement({kRealZone}, 1, 1));
    if (FLAGS_tserver_sim_ms_sys_catalog_latency_ms > 0) {
      const auto latency = FLAGS_tserver_sim_ms_sys_catalog_latency_ms;
      ASSERT_OK(cluster_->SetFlagOnMasters("log_inject_latency_ms_mean", AsString(latency)));
      ASSERT_OK(cluster_->SetFlagOnMasters("log_inject_latency_ms_stddev", AsString(latency / 4)));
      ASSERT_OK(cluster_->SetFlagOnMasters("log_inject_latency", "true"));
    }
  }

  // Placement of user tables on the simulated zones.
  ReplicationInfoPB SimPlacement() const {
    ReplicationInfoPB result;
    auto* live_replicas = result.mutable_live_replicas();
    live_replicas->set_num_replicas(FLAGS_tserver_sim_ms_replication_factor);
    for (const auto& zone : kZones) {
      auto* block = live_replicas->add_placement_blocks();
      block->mutable_cloud_info()->set_placement_cloud("cloud1");
      block->mutable_cloud_info()->set_placement_region("region1");
      block->mutable_cloud_info()->set_placement_zone(zone);
      block->set_min_num_replicas(1);
    }
    return result;
  }

  // YCQL tables of the scenarios: cluster placement without YSQL, table placement with YSQL.
  Result<client::YBTableInfo> CreateSimTable(const std::string& name, int num_tablets) {
    if (!FLAGS_tserver_sim_ms_ysql) {
      return CreateTable(name, num_tablets);
    }
    const auto placement = SimPlacement();
    return CreateTable(name, num_tablets, &placement);
  }

  // replica_placement of tablespace sim_ts: the simulated zones, optionally with a preferred zone
  // for leaders.
  std::string SimTablespacePlacement(std::optional<size_t> leader_zone = std::nullopt) const {
    std::string blocks;
    for (size_t i = 0; i != kZones.size(); ++i) {
      blocks += Format(
          "$0{\"cloud\":\"cloud1\",\"region\":\"region1\",\"zone\":\"$1\","
          "\"min_num_replicas\":1$2}", blocks.empty() ? "" : ",", kZones[i],
          leader_zone == i ? ",\"leader_preference\":1" : "");
    }
    return Format(
        "'{\"num_replicas\":$0,\"placement_blocks\":[$1]}'",
        FLAGS_tserver_sim_ms_replication_factor, blocks);
  }

  // A YSQL connection whose new tables go to the simulated tservers.
  Result<pgwrapper::PGConn> ConnectYsql() {
    auto conn = VERIFY_RESULT(cluster_->ConnectToDB("yugabyte"));
    if (!sim_tablespace_created_) {
      RETURN_NOT_OK(conn.ExecuteFormat(
          "CREATE TABLESPACE sim_ts WITH (replica_placement=$0)", SimTablespacePlacement()));
      sim_tablespace_created_ = true;
    }
    RETURN_NOT_OK(conn.Execute("SET default_tablespace = sim_ts"));
    return conn;
  }

  // Each v<i> column has a UNIQUE constraint: an index created by the CREATE TABLE statement.
  static std::string YsqlCreateTableStatement(const std::string& name, int tablets) {
    std::string columns = "k INT";
    for (int i = 0; i < std::max(FLAGS_tserver_sim_ms_indexes_per_table, 1); ++i) {
      columns += Format(
          ", v$0 INT$1", i, i < FLAGS_tserver_sim_ms_indexes_per_table ? " UNIQUE" : "");
    }
    return Format(
        "CREATE TABLE IF NOT EXISTS $0 ($1, PRIMARY KEY (k HASH)) SPLIT INTO $2 TABLETS",
        name, columns, tablets);
  }

  static int IndexTabletsPerTable() {
    return FLAGS_tserver_sim_ms_indexes_per_table * FLAGS_tserver_sim_ms_index_tablets;
  }

  // Runs the statement, retrying errors from concurrent DDL. The statement must be idempotent.
  static Status ExecuteWithRetries(pgwrapper::PGConn* conn, const std::string& statement) {
    Status status;
    for (int attempt = 0; attempt != 20; ++attempt) {
      status = conn->Execute(statement);
      if (status.ok()) {
        return status;
      }
      if (attempt < 3) {
        LOG(INFO) << "Retrying '" << statement << "': " << status;
      }
      SleepFor(MonoDelta::FromMilliseconds(100 * (1 << std::min(attempt, 4))));
    }
    return status;
  }

  void WriteRunInfo() {
    if (FLAGS_tserver_sim_ms_run_dir.empty()) {
      return;
    }
    std::ofstream out(FLAGS_tserver_sim_ms_run_dir + "/masters.json");
    out << "{\"test_pid\": " << getpid() << ", \"masters\": [";
    for (size_t i = 0; i != cluster_->num_masters(); ++i) {
      auto* master = cluster_->master(i);
      out << (i ? ", " : "") << "{\"idx\": " << i << ", \"pid\": " << master->pid()
          << ", \"uuid\": \"" << master->uuid() << "\""
          << ", \"http\": \"" << master->bound_http_hostport().ToString() << "\""
          << ", \"rpc\": \"" << master->bound_rpc_hostport().ToString() << "\""
          << ", \"root_dir\": \"" << master->GetRootDir() << "\"}";
    }
    out << "]}\n";
  }

  // Tells the external collector which phase is running.
  void MarkPhase(const std::string& phase) {
    LOG(INFO) << "TSERVER_SIM_PHASE " << phase;
    if (FLAGS_tserver_sim_ms_run_dir.empty()) {
      return;
    }
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    {
      std::ofstream out(FLAGS_tserver_sim_ms_run_dir + "/phase.tmp");
      out << phase << "\n";
    }
    std::rename((FLAGS_tserver_sim_ms_run_dir + "/phase.tmp").c_str(),
                (FLAGS_tserver_sim_ms_run_dir + "/phase").c_str());
    std::ofstream log(FLAGS_tserver_sim_ms_run_dir + "/phases.log", std::ios::app);
    log << now_ms << " " << phase << "\n";
  }

  Status CreateMixedTables() {
    const auto n = sim_->num_tservers();
    const auto rf = FLAGS_tserver_sim_ms_replication_factor;
    const double total_peers = 1.0 * FLAGS_tserver_sim_ms_peers_per_tserver * n;
    const auto wide_tables = FLAGS_tserver_sim_ms_wide_tables;
    // With YSQL, every table also has IndexTabletsPerTable() index tablets.
    const int index_tablets = FLAGS_tserver_sim_ms_ysql ? IndexTabletsPerTable() : 0;
    const int wide_tablets = std::max<int>(1, static_cast<int>(std::lround(
        total_peers * FLAGS_tserver_sim_ms_wide_peer_fraction / (wide_tables * rf))) -
        index_tablets);
    const int small_tablets = FLAGS_tserver_sim_ms_small_table_tablets;
    const int small_tables = std::max<int>(0, static_cast<int>(std::lround(
        (total_peers - 1.0 * wide_tables * (wide_tablets + index_tablets) * rf) /
        ((small_tablets + index_tablets) * rf))));
    std::vector<std::pair<std::string, int>> specs;
    for (int i = 0; i != wide_tables; ++i) {
      specs.emplace_back(Format("w$0", i), wide_tablets);
    }
    for (int i = 0; i != small_tables; ++i) {
      specs.emplace_back(Format("s$0", i), small_tablets);
    }
    expected_tablets_ = wide_tables * (wide_tablets + index_tablets) +
                        small_tables * (small_tablets + index_tablets);
    LOG(INFO) << "TSERVER_SIM_SETUP shape: wide " << wide_tables << " x " << wide_tablets
              << " small " << small_tables << " x " << small_tablets
              << " index tablets per table: " << index_tablets
              << " tablets: " << expected_tablets_ << " peers: " << expected_tablets_ * rf;
    if (FLAGS_tserver_sim_ms_ysql) {
      return CreateMixedTablesYsql(specs);
    }

    std::atomic<size_t> next{0};
    std::mutex mutex;
    Status first_error;
    std::vector<std::optional<client::YBTableInfo>> created(specs.size());
    const auto start = MonoTime::Now();
    TestThreadHolder threads;
    for (int t = 0; t != FLAGS_tserver_sim_ms_create_threads; ++t) {
      threads.AddThreadFunctor([&] {
        for (;;) {
          const auto idx = next.fetch_add(1);
          if (idx >= specs.size()) {
            return;
          }
          {
            std::lock_guard lock(mutex);
            if (!first_error.ok()) {
              return;
            }
          }
          auto result = CreateSimTable(specs[idx].first, specs[idx].second);
          std::lock_guard lock(mutex);
          if (!result.ok()) {
            if (first_error.ok()) {
              first_error = result.status().CloneAndPrepend(specs[idx].first);
            }
            return;
          }
          created[idx].emplace(std::move(*result));
          if ((idx + 1) % 100 == 0) {
            LOG(INFO) << "TSERVER_SIM_SETUP created " << idx + 1 << " of " << specs.size()
                      << " tables in " << (MonoTime::Now() - start).ToSeconds() << " s";
          }
        }
      });
    }
    threads.JoinAll();
    RETURN_NOT_OK(first_error);
    tables_.reserve(created.size());
    for (auto& table : created) {
      tables_.push_back(std::move(*table));
    }
    create_time_ = MonoTime::Now() - start;
    return Status::OK();
  }

  // Creates the tables (with their UNIQUE indexes) from --tserver_sim_ms_create_threads YSQL
  // sessions, then looks up their table ids for the scenarios and the probe.
  Status CreateMixedTablesYsql(const std::vector<std::pair<std::string, int>>& specs) {
    RETURN_NOT_OK(ResultToStatus(ConnectYsql()));
    std::atomic<size_t> next{0};
    std::mutex mutex;
    Status first_error;
    const auto start = MonoTime::Now();
    TestThreadHolder threads;
    for (int t = 0; t != FLAGS_tserver_sim_ms_create_threads; ++t) {
      threads.AddThreadFunctor([&] {
        auto conn = ConnectYsql();
        for (;;) {
          const auto idx = next.fetch_add(1);
          if (idx >= specs.size()) {
            return;
          }
          auto status = conn.ok() ? ExecuteWithRetries(
              &*conn, YsqlCreateTableStatement(specs[idx].first, specs[idx].second))
              : conn.status();
          std::lock_guard lock(mutex);
          if (!status.ok()) {
            if (first_error.ok()) {
              first_error = status.CloneAndPrepend(specs[idx].first);
            }
            return;
          }
          if ((idx + 1) % 100 == 0) {
            LOG(INFO) << "TSERVER_SIM_SETUP created " << idx + 1 << " of " << specs.size()
                      << " tables in " << (MonoTime::Now() - start).ToSeconds() << " s";
          }
        }
      });
    }
    threads.JoinAll();
    RETURN_NOT_OK(first_error);
    create_time_ = MonoTime::Now() - start;

    std::map<std::string, client::YBTableName> by_name;
    for (auto& name : VERIFY_RESULT(client_->ListTables("", false, "yugabyte"))) {
      by_name.emplace(name.table_name(), std::move(name));
    }
    for (const auto& [name, tablets] : specs) {
      auto it = by_name.find(name);
      SCHECK(it != by_name.end(), NotFound, Format("Table $0 not listed", name));
      tables_.push_back(VERIFY_RESULT(client_->GetYBTableInfo(it->second)));
    }
    return Status::OK();
  }

  size_t TabletsWithLeaderAndFullConfig() {
    const auto rf = static_cast<size_t>(FLAGS_tserver_sim_ms_replication_factor);
    size_t result = 0;
    for (const auto& tablet : sim_->Tablets()) {
      result += !tablet.leader.empty() && tablet.voters.size() == rf && tablet.peers.size() == rf;
    }
    return result;
  }

  // Waits until no leader moved and no replica count changed for --tserver_sim_ms_quiet_secs and
  // the load balancer is idle.
  Status WaitForQuiet(MonoDelta timeout, const std::function<bool()>& done = [] { return true; }) {
    const auto quiet = MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_quiet_secs);
    const auto deadline = MonoTime::Now() + timeout;
    auto last_changes = sim_->Stats().leader_changes;
    auto last_replicas = TotalReplicas();
    auto last_change_time = MonoTime::Now();
    for (;;) {
      SleepFor(1s);
      const auto changes = sim_->Stats().leader_changes;
      const auto replicas = TotalReplicas();
      const auto now = MonoTime::Now();
      if (changes != last_changes || replicas != last_replicas) {
        last_changes = changes;
        last_replicas = replicas;
        last_change_time = now;
      } else if (now - last_change_time > quiet && done()) {
        auto idle = client_->IsLoadBalancerIdle();
        if (idle.ok() && *idle) {
          return Status::OK();
        }
        // The load balancer reports recent activity also for runs that change nothing, e.g. when
        // it cannot move leaders whose replicas are all on blacklisted tservers.
        if (now - last_change_time > quiet * 4) {
          LOG(INFO) << "Quiet for " << now - last_change_time << " but load balancer not idle: "
                    << (idle.ok() ? "busy" : idle.status().ToString());
          return Status::OK();
        }
      }
      if (now > deadline) {
        return STATUS_FORMAT(TimedOut, "Not quiet after $0", timeout);
      }
    }
  }

  void SetUpMixedShape() {
    MarkPhase("setup_tables");
    if (!FLAGS_tserver_sim_ms_ysql) {
      ASSERT_OK(SetPlacement(kZones, FLAGS_tserver_sim_ms_replication_factor, 1));
    }
    ASSERT_OK(CreateMixedTables());
    const auto settle_start = MonoTime::Now();
    MarkPhase("setup_settle");
    ASSERT_OK(WaitFor([this] {
      return sim_->Tablets().size() == expected_tablets_ &&
             TabletsWithLeaderAndFullConfig() == expected_tablets_;
    }, MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_phase_timeout_secs),
    "Every tablet has a leader and a full config"));
    ASSERT_OK(WaitForQuiet(MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_phase_timeout_secs)));
    // Master view: every wide table and a sample of small tables.
    std::mt19937 rng(42);
    for (size_t i = 0; i != tables_.size(); ++i) {
      if (i < static_cast<size_t>(FLAGS_tserver_sim_ms_wide_tables) || rng() % 50 == 0) {
        ASSERT_OK(WaitForMasterToMatchSim(tables_[i], MonoDelta::FromSeconds(300)));
      }
    }
    settle_time_ = MonoTime::Now() - settle_start;
    LOG(INFO) << "TSERVER_SIM_SETUP tservers: " << sim_->num_tservers()
              << " peers_per_tserver: " << TotalReplicas() / sim_->num_tservers()
              << " rf: " << FLAGS_tserver_sim_ms_replication_factor
              << " tables: " << tables_.size() << " tablets: " << expected_tablets_
              << " peers: " << TotalReplicas()
              << " persist_latency_ms: " << FLAGS_tserver_sim_ms_sys_catalog_latency_ms
              << " registration_secs: " << registration_time_.ToSeconds()
              << " create_secs: " << create_time_.ToSeconds()
              << " tables_per_sec: " << tables_.size() / std::max(create_time_.ToSeconds(), 1e-3)
              << " settle_secs: " << settle_time_.ToSeconds()
              << " total_secs: "
              << (registration_time_ + create_time_ + settle_time_).ToSeconds();
  }

  // Calls GetTableSchema and GetTableLocations on random tables at --tserver_sim_ms_probe_rate.
  void StartProbe() {
    probe_threads_.AddThreadFunctor([this, &stop = probe_threads_.stop_flag()] {
      std::mt19937 rng(7);
      const auto period = MonoDelta::FromMicroseconds(
          1000000 / std::max(FLAGS_tserver_sim_ms_probe_rate, 1));
      while (!stop) {
        const auto next = MonoTime::Now() + period;
        const auto& table = tables_[rng() % tables_.size()];
        auto start = MonoTime::Now();
        auto schema = client_->GetYBTableInfo(table.table_name);
        const auto schema_latency = MonoTime::Now() - start;
        google::protobuf::RepeatedPtrField<master::TabletLocationsPB> locations;
        start = MonoTime::Now();
        auto status = client_->GetTabletsFromTableId(table.table_id, 0, &locations);
        const auto locations_latency = MonoTime::Now() - start;
        {
          std::lock_guard lock(probe_mutex_);
          if (schema.ok()) {
            schema_latencies_.push_back(schema_latency);
          } else {
            ++probe_errors_;
          }
          if (status.ok()) {
            locations_latencies_.push_back(locations_latency);
          } else {
            ++probe_errors_;
          }
        }
        SleepUntil(next);
      }
    });
  }

  void StopProbe() { probe_threads_.Stop(); }

  struct ProbeResult {
    std::vector<MonoDelta> schema;
    std::vector<MonoDelta> locations;
    int64_t errors = 0;
  };

  ProbeResult TakeProbe() {
    std::lock_guard lock(probe_mutex_);
    ProbeResult result;
    result.schema.swap(schema_latencies_);
    result.locations.swap(locations_latencies_);
    result.errors = std::exchange(probe_errors_, 0);
    return result;
  }

  void StartLeaseSampler() {
    lease_sampler_.AddThreadFunctor([this, &stop = lease_sampler_.stop_flag()] {
      while (!stop) {
        const auto age = sim_->MaxLeaseAge().ToMilliseconds();
        auto current = phase_max_lease_age_ms_.load();
        while (age > current && !phase_max_lease_age_ms_.compare_exchange_weak(current, age)) {
        }
        SleepFor(200ms);
      }
    });
  }

  // Runs the action, then waits until `done` holds and the cluster is quiet. Logs one
  // TSERVER_SIM_RESULT line for the phase.
  void RunPhase(
      const std::string& phase, const std::function<Status()>& action,
      const std::function<bool()>& done = [] { return true; },
      const std::function<std::string()>& extra = [] { return std::string(); }) {
    MarkPhase(phase);
    sim_->TakeHeartbeatLatencies();
    TakeProbe();
    phase_max_lease_age_ms_ = 0;
    const auto before = sim_->Stats();
    const auto start = MonoTime::Now();
    ASSERT_OK(action());
    const auto action_time = MonoTime::Now() - start;
    const auto settle_status =
        WaitForQuiet(MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_phase_timeout_secs), done);
    const auto quiet = MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_quiet_secs);
    const auto total_time = MonoTime::Now() - start;
    const auto heartbeats = Summarize(sim_->TakeHeartbeatLatencies());
    auto probe = TakeProbe();
    const auto after = sim_->Stats();
    LOG(INFO) << "TSERVER_SIM_RESULT MasterScale phase: " << phase
              << " settled: " << settle_status.ok()
              << " peers_per_tserver: " << FLAGS_tserver_sim_ms_peers_per_tserver
              << " action_secs: " << action_time.ToSeconds()
              << " settle_secs: " << (total_time - action_time - quiet).ToSeconds()
              << " leader_changes: " << after.leader_changes - before.leader_changes
              << " heartbeats: { " << heartbeats.ToString() << " }"
              << " heartbeat_timeouts: " << after.heartbeat_timeouts - before.heartbeat_timeouts
              << " heartbeat_failures: " << after.heartbeat_failures - before.heartbeat_failures
              << " full_reports_started: "
              << after.full_reports_started - before.full_reports_started
              << " lease_losses: " << after.lease_losses - before.lease_losses
              << " lease_refresh_failures: "
              << after.lease_refresh_failures - before.lease_refresh_failures
              << " max_lease_age_ms: " << phase_max_lease_age_ms_.load()
              << " get_table_schema: { " << Summarize(std::move(probe.schema)).ToString() << " }"
              << " get_table_locations: { " << Summarize(std::move(probe.locations)).ToString()
              << " } probe_errors: " << probe.errors
              << " unsupported_rpcs: " << after.unsupported_rpcs << " " << extra();
    MarkPhase("between");
  }

  // The first `fraction` of the tservers of each zone. TServer i is in zone i % 3.
  std::vector<size_t> PickPerZone(double fraction) {
    std::vector<size_t> result;
    const auto n = sim_->num_tservers();
    const auto zones = kZones.size();
    for (size_t zone = 0; zone != zones; ++zone) {
      const auto in_zone = (n - zone + zones - 1) / zones;
      const auto take = std::max<size_t>(1, static_cast<size_t>(std::ceil(fraction * in_zone)));
      for (size_t k = 0; k != take; ++k) {
        result.push_back(zone + k * zones);
      }
    }
    return result;
  }

  std::string LeadersOn(const std::vector<size_t>& tservers) {
    size_t leaders = 0;
    for (auto idx : tservers) {
      leaders += sim_->NumLeaders(idx);
    }
    return Format("leaders_on_blacklisted: $0", leaders);
  }

  Status SetPreferredZone(const std::string& zone) {
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>();
    rpc::RpcController rpc;
    rpc.set_timeout(MonoDelta::FromSeconds(30));
    master::SetPreferredZonesRequestPB req;
    master::SetPreferredZonesResponsePB resp;
    auto* cloud_info = req.add_multi_preferred_zones()->add_zones();
    cloud_info->set_placement_cloud("cloud1");
    cloud_info->set_placement_region("region1");
    cloud_info->set_placement_zone(zone);
    RETURN_NOT_OK(proxy.SetPreferredZones(req, &resp, &rpc));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    return Status::OK();
  }

  Status ClearPreferredZones() {
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>();
    rpc::RpcController rpc;
    rpc.set_timeout(MonoDelta::FromSeconds(30));
    master::GetMasterClusterConfigRequestPB get_req;
    master::GetMasterClusterConfigResponsePB get_resp;
    RETURN_NOT_OK(proxy.GetMasterClusterConfig(get_req, &get_resp, &rpc));
    if (get_resp.has_error()) {
      return StatusFromPB(get_resp.error().status());
    }
    auto config = get_resp.cluster_config();
    config.mutable_replication_info()->clear_affinitized_leaders();
    config.mutable_replication_info()->clear_multi_affinitized_leaders();
    master::ChangeMasterClusterConfigRequestPB change_req;
    *change_req.mutable_cluster_config() = config;
    master::ChangeMasterClusterConfigResponsePB change_resp;
    rpc.Reset();
    RETURN_NOT_OK(proxy.ChangeMasterClusterConfig(change_req, &change_resp, &rpc));
    if (change_resp.has_error()) {
      return StatusFromPB(change_resp.error().status());
    }
    return Status::OK();
  }

  void RunIdle() {
    ASSERT_NO_FATALS(RunPhase("1.1_idle", []() -> Status {
      SleepFor(MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_idle_secs));
      return Status::OK();
    }));
  }

  void RunLeaderBlacklist() {
    const auto group = PickPerZone(FLAGS_tserver_sim_ms_leader_blacklist_fraction);
    // With one replica per zone, a tablet whose replicas are all blacklisted keeps its leader, so
    // the phase ends when leaders stop moving rather than at zero leaders on the group.
    ASSERT_NO_FATALS(RunPhase("1.2_leader_blacklist_add", [this, &group]() -> Status {
      return SetBlacklist(group, /* leader_blacklist= */ true);
    }, [] { return true; }, [this, &group] { return LeadersOn(group); }));
    ASSERT_NO_FATALS(RunPhase("1.2_leader_blacklist_clear", [this]() -> Status {
      return SetBlacklist({}, /* leader_blacklist= */ true);
    }));
  }

  void RunDataBlacklist() {
    const auto group = PickPerZone(FLAGS_tserver_sim_ms_data_blacklist_fraction);
    auto replicas_on_group = [this, &group] {
      size_t replicas = 0;
      for (auto idx : group) {
        replicas += sim_->NumReplicas(idx);
      }
      return replicas;
    };
    const auto replicas_before = replicas_on_group();
    ASSERT_NO_FATALS(RunPhase("1.3_data_blacklist_add", [this, &group]() -> Status {
      return SetBlacklist(group, /* leader_blacklist= */ false);
    }, [&replicas_on_group] { return replicas_on_group() == 0; },
    [&replicas_on_group, replicas_before, &group] {
      return Format("blacklisted_tservers: $0 replicas_moved_off: $1 replicas_left: $2",
                    group.size(), replicas_before, replicas_on_group());
    }));
    ASSERT_NO_FATALS(RunPhase("1.3_data_blacklist_remove", [this]() -> Status {
      return SetBlacklist({}, /* leader_blacklist= */ false);
    }, [] { return true; }, [&replicas_on_group] {
      return Format("replicas_moved_back: $0", replicas_on_group());
    }));
  }

  void RunPreferredZones() {
    ASSERT_NO_FATALS(RunPhase("1.4_preferred_zones", [this]() -> Status {
      for (int round = 0; round != FLAGS_tserver_sim_ms_preferred_zone_rounds; ++round) {
        RETURN_NOT_OK(SetPreferredZone(kZones[round % kZones.size()]));
        SleepFor(MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_preferred_zone_interval_secs));
      }
      return ClearPreferredZones();
    }));
  }

  void RunCreateTable() {
    std::optional<client::YBTableInfo> table;
    MonoDelta create_time;
    ASSERT_NO_FATALS(RunPhase("1.5_create_table", [this, &table, &create_time]() -> Status {
      const auto start = MonoTime::Now();
      table.emplace(
          VERIFY_RESULT(CreateSimTable("big", FLAGS_tserver_sim_ms_create_table_tablets)));
      create_time = MonoTime::Now() - start;
      return Status::OK();
    }, [this, &table] {
      const auto tablets = sim_->TabletsOfTable(table->table_id);
      return tablets.size() == static_cast<size_t>(FLAGS_tserver_sim_ms_create_table_tablets) &&
             std::all_of(tablets.begin(), tablets.end(), [](const auto& t) {
               return !t.leader.empty();
             });
    }, [&create_time] {
      return Format("tablets: $0 create_secs: $1", FLAGS_tserver_sim_ms_create_table_tablets,
                    create_time.ToSeconds());
    }));
    MonoDelta drop_time;
    ASSERT_NO_FATALS(RunPhase("1.5_drop_table", [this, &table, &drop_time]() -> Status {
      const auto start = MonoTime::Now();
      RETURN_NOT_OK(client_->DeleteTable(table->table_name, /* wait= */ true));
      drop_time = MonoTime::Now() - start;
      return Status::OK();
    }, [this, &table] { return sim_->TabletsOfTable(table->table_id).empty(); },
    [&drop_time] { return Format("drop_secs: $0", drop_time.ToSeconds()); }));
  }

  void RunAlterTable() {
    const auto& table = tables_[0];
    std::vector<MonoDelta> alter_latencies;
    ASSERT_NO_FATALS(RunPhase("1.6_alter_table", [this, &table, &alter_latencies]() -> Status {
      const auto interval = MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_alter_interval_secs);
      for (int cycle = 0; cycle != FLAGS_tserver_sim_ms_alter_cycles; ++cycle) {
        const auto column = Format("a$0", cycle);
        auto start = MonoTime::Now();
        auto alterer = client_->NewTableAlterer(table.table_name);
        alterer->AddColumn(column)->Type(DataType::INT32);
        RETURN_NOT_OK(alterer->wait(true)->Alter());
        alter_latencies.push_back(MonoTime::Now() - start);
        SleepFor(interval);
        start = MonoTime::Now();
        alterer = client_->NewTableAlterer(table.table_name);
        alterer->DropColumn(column);
        RETURN_NOT_OK(alterer->wait(true)->Alter());
        alter_latencies.push_back(MonoTime::Now() - start);
        SleepFor(interval);
      }
      return Status::OK();
    }, [] { return true; }, [&table, &alter_latencies] {
      return Format("table: $0 alters: { $1 }", table.table_name.table_name(),
                    Summarize(alter_latencies).ToString());
    }));
  }

  // 1.5 with YSQL: CREATE TABLE ... SPLIT INTO (with its UNIQUE indexes), then DROP TABLE.
  void RunYsqlCreateTable() {
    auto conn = ASSERT_RESULT(ConnectYsql());
    const auto tablets = FLAGS_tserver_sim_ms_ysql_table_tablets;
    const size_t new_tablets = tablets + IndexTabletsPerTable();
    const auto interval = MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_ysql_ddl_interval_secs);
    std::vector<MonoDelta> creates;
    std::vector<MonoDelta> drops;
    const auto tablets_before = sim_->Tablets().size();
    ASSERT_NO_FATALS(RunPhase("1.5_create_drop_table", [&]() -> Status {
      for (int cycle = 0; cycle != FLAGS_tserver_sim_ms_ysql_ddl_cycles; ++cycle) {
        auto start = MonoTime::Now();
        RETURN_NOT_OK(conn.Execute(YsqlCreateTableStatement("ysql_ct", tablets)));
        creates.push_back(MonoTime::Now() - start);
        RETURN_NOT_OK(WaitFor([this, tablets_before, new_tablets] {
          return sim_->Tablets().size() == tablets_before + new_tablets;
        }, MonoDelta::FromSeconds(300), "Table and index tablets on simulated tservers"));
        SleepFor(interval);
        start = MonoTime::Now();
        RETURN_NOT_OK(conn.Execute("DROP TABLE ysql_ct"));
        drops.push_back(MonoTime::Now() - start);
        RETURN_NOT_OK(WaitFor([this, tablets_before] {
          return sim_->Tablets().size() == tablets_before;
        }, MonoDelta::FromSeconds(300), "Table and index tablets deleted"));
        SleepFor(interval);
      }
      return Status::OK();
    }, [] { return true; }, [&creates, &drops, tablets] {
      return Format("tablets: $0 creates: { $1 } drops: { $2 }", tablets,
                    Summarize(creates).ToString(), Summarize(drops).ToString());
    }));
  }

  // 1.6 with YSQL: ALTER TABLE ADD / DROP COLUMN on the first wide table.
  void RunYsqlAlterTable() {
    auto conn = ASSERT_RESULT(ConnectYsql());
    const auto table = tables_[0].table_name.table_name();
    const auto interval = MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_ysql_ddl_interval_secs);
    std::vector<MonoDelta> alters;
    ASSERT_NO_FATALS(RunPhase("1.6_alter_table", [&]() -> Status {
      for (int cycle = 0; cycle != FLAGS_tserver_sim_ms_ysql_ddl_cycles; ++cycle) {
        auto start = MonoTime::Now();
        RETURN_NOT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN a$1 INT", table, cycle));
        alters.push_back(MonoTime::Now() - start);
        SleepFor(interval);
        start = MonoTime::Now();
        RETURN_NOT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN a$1", table, cycle));
        alters.push_back(MonoTime::Now() - start);
        SleepFor(interval);
      }
      return Status::OK();
    }, [] { return true; }, [&alters, &table] {
      return Format("table: $0 alters: { $1 }", table, Summarize(alters).ToString());
    }));
  }

  // 1.10: CREATE INDEX (online, with backfill) on the first wide table, then DROP INDEX. The
  // simulated tservers answer each base tablet's BackfillIndex after SimOptions::backfill_delay.
  void RunYsqlCreateIndex() {
    auto conn = ASSERT_RESULT(ConnectYsql());
    const auto table = tables_[0].table_name.table_name();
    const size_t base_tablets = sim_->TabletsOfTable(tables_[0].table_id).size();
    const auto index_tablets = FLAGS_tserver_sim_ms_create_index_tablets > 0
        ? static_cast<size_t>(FLAGS_tserver_sim_ms_create_index_tablets) : base_tablets;
    const auto interval = MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_ysql_ddl_interval_secs);
    std::vector<MonoDelta> creates;
    std::vector<MonoDelta> drops;
    const auto backfills_before = sim_->Stats().backfill_rpcs;
    const auto tablets_done_before = sim_->Stats().backfill_tablets_done;
    ASSERT_NO_FATALS(RunPhase("1.10_create_index", [&]() -> Status {
      for (int cycle = 0; cycle != FLAGS_tserver_sim_ms_create_index_cycles; ++cycle) {
        auto start = MonoTime::Now();
        RETURN_NOT_OK(conn.ExecuteFormat(
            "CREATE INDEX ci ON $0 (v0) SPLIT INTO $1 TABLETS", table, index_tablets));
        creates.push_back(MonoTime::Now() - start);
        SleepFor(interval);
        start = MonoTime::Now();
        RETURN_NOT_OK(conn.Execute("DROP INDEX ci"));
        drops.push_back(MonoTime::Now() - start);
        SleepFor(interval);
      }
      return Status::OK();
    }, [] { return true; }, [&] {
      return Format(
          "table: $0 base_tablets: $1 index_tablets: $2 backfill_rpcs: $3 "
          "backfill_tablets_done: $4 creates: { $5 } drops: { $6 }", table, base_tablets,
          index_tablets,
          sim_->Stats().backfill_rpcs - backfills_before,
          sim_->Stats().backfill_tablets_done - tablets_done_before,
          Summarize(creates).ToString(), Summarize(drops).ToString());
    }));
  }

  // 1.4 with YSQL: rotate the leader preference of tablespace sim_ts over the simulated zones.
  void RunPreferredZonesTablespace() {
    auto conn = ASSERT_RESULT(ConnectYsql());
    ASSERT_NO_FATALS(RunPhase("1.4_preferred_zones_tablespace", [&]() -> Status {
      for (int round = 0; round != FLAGS_tserver_sim_ms_preferred_zone_rounds; ++round) {
        RETURN_NOT_OK(conn.ExecuteFormat(
            "ALTER TABLESPACE sim_ts SET (replica_placement=$0)",
            SimTablespacePlacement(round % kZones.size())));
        SleepFor(MonoDelta::FromSeconds(FLAGS_tserver_sim_ms_tablespace_leader_interval_secs));
      }
      return conn.ExecuteFormat(
          "ALTER TABLESPACE sim_ts SET (replica_placement=$0)", SimTablespacePlacement());
    }));
  }

  static constexpr auto kRealZone = "real";
  bool sim_tablespace_created_ = false;
  const std::vector<std::string> kZones = {"zone1", "zone2", "zone3"};
  std::vector<client::YBTableInfo> tables_;
  size_t expected_tablets_ = 0;
  MonoDelta registration_time_;
  MonoDelta create_time_;
  MonoDelta settle_time_;
  TestThreadHolder probe_threads_;
  TestThreadHolder lease_sampler_;
  std::mutex probe_mutex_;
  std::vector<MonoDelta> schema_latencies_;
  std::vector<MonoDelta> locations_latencies_;
  int64_t probe_errors_ = 0;
  std::atomic<int64_t> phase_max_lease_age_ms_{0};
};

TEST_F(TServerSimMasterScaleTest, Phase1) {
  WriteRunInfo();
  ASSERT_NO_FATALS(SetUpMixedShape());
  StartLeaseSampler();
  StartProbe();
  for (const auto& scenario : SplitStringUsing(FLAGS_tserver_sim_ms_scenarios, ",")) {
    if (scenario == "idle") {
      ASSERT_NO_FATALS(RunIdle());
    } else if (scenario == "leader_blacklist") {
      ASSERT_NO_FATALS(RunLeaderBlacklist());
    } else if (scenario == "data_blacklist") {
      ASSERT_NO_FATALS(RunDataBlacklist());
    } else if (scenario == "preferred_zones") {
      if (FLAGS_tserver_sim_ms_ysql) {
        ASSERT_NO_FATALS(RunPreferredZonesTablespace());
      } else {
        ASSERT_NO_FATALS(RunPreferredZones());
      }
    } else if (scenario == "create_table") {
      if (FLAGS_tserver_sim_ms_ysql) {
        ASSERT_NO_FATALS(RunYsqlCreateTable());
      } else {
        ASSERT_NO_FATALS(RunCreateTable());
      }
    } else if (scenario == "alter_table") {
      if (FLAGS_tserver_sim_ms_ysql) {
        ASSERT_NO_FATALS(RunYsqlAlterTable());
      } else {
        ASSERT_NO_FATALS(RunAlterTable());
      }
    } else if (scenario == "create_index") {
      ASSERT_TRUE(FLAGS_tserver_sim_ms_ysql) << scenario << " needs --tserver_sim_ms_ysql";
      ASSERT_NO_FATALS(RunYsqlCreateIndex());
    } else {
      FAIL() << "Unknown scenario " << scenario;
    }
  }
  StopProbe();
  LOG(INFO) << "TSERVER_SIM_RESULT MasterScale final: " << sim_->Stats().ToString();
}

}  // namespace yb::tserver_sim
