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
#include <functional>
#include <limits>
#include <map>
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
    cluster_ = std::make_unique<ExternalMiniCluster>(opts);
    ASSERT_OK(cluster_->Start());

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
  virtual void CustomizeSimOptions(SimOptions* options) {}

  Result<client::YBTableInfo> CreateTable(const std::string& name, int num_tablets) {
    client::YBSchemaBuilder builder;
    builder.AddColumn("k")->Type(DataType::INT32)->HashPrimaryKey()->NotNull();
    builder.AddColumn("v")->Type(DataType::INT32);
    client::YBSchema schema;
    RETURN_NOT_OK(builder.Build(&schema));
    client::YBTableName table_name(YQL_DATABASE_CQL, kKeyspace, name);
    RETURN_NOT_OK(client_->NewTableCreator()
        ->table_name(table_name)
        .schema(&schema)
        .num_tablets(num_tablets)
        .timeout(MonoDelta::FromSeconds(600))
        .Create());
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
