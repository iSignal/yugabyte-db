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

#include "yb/integration-tests/tserver_sim.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>

#include "yb/common/hybrid_time.h"
#include "yb/common/pgsql_protocol.messages.h"
#include "yb/common/read_hybrid_time.h"
#include "yb/common/version_info.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/consensus.service.h"
#include "yb/consensus/metadata.pb.h"
#include "yb/consensus/opid_util.h"

#include "yb/gutil/casts.h"
#include "yb/gutil/walltime.h"

#include "yb/master/master_heartbeat.pb.h"
#include "yb/master/master_heartbeat.proxy.h"
#include "yb/master/master_ysql_lease.pb.h"
#include "yb/master/master_ysql_lease.proxy.h"

#include "yb/rpc/connection_context.h"
#include "yb/rpc/messenger.h"
#include "yb/rpc/proxy.h"
#include "yb/rpc/rpc_context.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/service_pool.h"
#include "yb/rpc/thread_pool.h"
#include "yb/rpc/yb_rpc.h"

#include "yb/tablet/operations.pb.h"
#include "yb/tablet/tablet_types.pb.h"

#include "yb/tserver/backup.service.h"
#include "yb/tserver/tserver_admin.pb.h"
#include "yb/tserver/tserver_admin.service.h"
#include "yb/tserver/tserver_service.pb.h"
#include "yb/tserver/tserver_service.service.h"
#include "yb/tserver/tserver_types.pb.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/random_util.h"
#include "yb/util/status_format.h"
#include "yb/util/thread.h"
#include "yb/util/tostring.h"
#include "yb/util/uuid.h"

namespace yb::tserver_sim {

using consensus::ConsensusStatePB;
using consensus::PeerMemberType;
using tserver::TabletServerErrorPB;

namespace {

constexpr size_t kServiceQueueLength = 1000;
constexpr int kMaxFailuresBeforeBackoff = 3;

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      CoarseMonoClock::now().time_since_epoch()).count();
}

struct SimPeer {
  std::string uuid;
  PeerMemberType member_type;
  HostPort address;
};

struct SimTablet {
  std::string tablet_id;
  std::string table_id;
  int64_t term = 0;
  int64_t opid_index = consensus::kInvalidOpIdIndex;
  std::string leader;
  std::vector<SimPeer> peers;
  std::map<std::string, uint32_t> table_versions;
  size_t num_replicas = 0;

  SimPeer* FindPeer(const std::string& uuid) {
    auto it = std::find_if(
        peers.begin(), peers.end(), [&uuid](const SimPeer& peer) { return peer.uuid == uuid; });
    return it == peers.end() ? nullptr : &*it;
  }

  uint32_t primary_schema_version() const {
    auto it = table_versions.find(table_id);
    return it == table_versions.end() ? 0 : it->second;
  }

  ConsensusStatePB ToConsensusState() const {
    ConsensusStatePB cstate;
    cstate.set_current_term(term);
    if (!leader.empty()) {
      cstate.set_leader_uuid(leader);
    }
    auto* config = cstate.mutable_config();
    config->set_committed_op_index(opid_index);
    for (const auto& peer : peers) {
      auto* peer_pb = config->add_peers();
      peer_pb->set_permanent_uuid(peer.uuid);
      peer_pb->set_member_type(peer.member_type);
      HostPortToPB(peer.address, peer_pb->add_last_known_private_addr());
    }
    return cstate;
  }

  SimTabletView ToView() const {
    SimTabletView view;
    view.tablet_id = tablet_id;
    view.table_id = table_id;
    view.term = term;
    view.opid_index = opid_index;
    view.leader = leader;
    for (const auto& peer : peers) {
      view.peers.push_back(peer.uuid);
      if (peer.member_type == PeerMemberType::VOTER) {
        view.voters.push_back(peer.uuid);
      }
    }
    view.schema_version = primary_schema_version();
    return view;
  }
};

struct SimReplica {
  tablet::RaftGroupStatePB state = tablet::RaftGroupStatePB::RUNNING;
  // A replica removed from the config does not learn about its removal. It keeps reporting the
  // last config it was a member of until the master deletes it.
  std::optional<ConsensusStatePB> removed_cstate;
};

template <class Resp>
void SetError(Resp* resp, TabletServerErrorPB::Code code, const Status& status) {
  auto* error = resp->mutable_error();
  error->set_code(code);
  StatusToPB(status, error->mutable_status());
}

}  // namespace

struct SimTServer {
  size_t idx = 0;
  std::string uuid;
  HostPort address;
  std::string zone;
  std::atomic<bool> paused{false};

  // Fields below are guarded by SimCluster::Impl::mutex_.
  int64_t instance_seqno = 0;
  std::map<std::string, SimReplica> replicas;
  // Tablet id -> sequence number of the first report that has to carry the tablet's latest change.
  std::map<std::string, uint32_t> dirty;
  uint32_t next_report_seq = 0;
  std::optional<uint32_t> full_report_seq_no;
  bool needs_reregister = true;
  bool needs_full_tablet_report = false;
  size_t report_limit = std::numeric_limits<size_t>::max();
  std::string universe_uuid;
  int64_t config_index = -1;
  int32_t cluster_config_version = 0;
  uint32_t auto_flags_config_version = 0;
  bool completed_full_report = false;
  bool lease_live = false;
  uint64_t lease_epoch = 0;
  int64_t lease_expiry_ms = 0;
  int64_t last_lease_refresh_ms = 0;

  // Used only by the tserver's own threads.
  size_t heartbeat_master_idx = 0;
  size_t lease_master_idx = 0;
  scoped_refptr<Thread> heartbeat_thread;
  scoped_refptr<Thread> lease_thread;
};

class SimCluster::Impl {
 public:
  explicit Impl(SimOptions options)
      : options_(std::move(options)),
        heartbeat_rpc_timeout_ms_(options_.heartbeat_rpc_timeout.ToMilliseconds()) {}

  ~Impl() { Shutdown(); }

  Status Start();
  void Shutdown();

  size_t num_tservers() const { return tservers_.size(); }
  const SimTServer& tserver(size_t idx) const { return *tservers_.at(idx); }
  SimTServer& tserver(size_t idx) { return *tservers_.at(idx); }

  Result<size_t> IndexOf(const std::string& uuid) const {
    auto it = by_uuid_.find(uuid);
    if (it == by_uuid_.end()) {
      return STATUS_FORMAT(NotFound, "No simulated tserver $0", uuid);
    }
    return it->second->idx;
  }

  bool HasCompletedFullReport(size_t idx) const {
    std::lock_guard lock(mutex_);
    const auto& ts = tserver(idx);
    return ts.completed_full_report && !ts.needs_reregister;
  }

  void Restart(size_t idx);
  void SetHeartbeatRpcTimeout(MonoDelta timeout) {
    heartbeat_rpc_timeout_ms_ = timeout.ToMilliseconds();
  }

  std::vector<SimTabletView> Tablets(const std::string* table_id) const;
  size_t NumReplicas(size_t idx) const;
  size_t NumLeaders(size_t idx) const;
  SimStats Stats() const;
  std::vector<MonoDelta> TakeHeartbeatLatencies();
  MonoDelta MaxLeaseAge() const;

  // Returns the tserver the RPC was sent to, or nullptr after responding with an error.
  SimTServer* Lookup(rpc::RpcContext* context);
  void CountUnsupported(const char* method);
  // Answers a BackfillIndex RPC as done after SimOptions::backfill_delay_{min,max}, from the timer
  // thread, so that a long backfill does not hold a service thread.
  void RespondToBackfillLater(
      const tserver::BackfillIndexRequestPB& req, rpc::RpcContext context,
      tserver::BackfillIndexResponsePB* resp);
  void CountRead() { ++read_rpcs_; }

  void CreateTablet(
      SimTServer* ts, const tserver::CreateTabletRequestPB& req,
      tserver::CreateTabletResponsePB* resp);
  void DeleteTablet(
      SimTServer* ts, const tserver::DeleteTabletRequestPB& req,
      tserver::DeleteTabletResponsePB* resp);
  void AlterSchema(
      SimTServer* ts, const tablet::ChangeMetadataRequestPB& req,
      tserver::ChangeMetadataResponsePB* resp);
  void ChangeConfig(
      SimTServer* ts, const consensus::ChangeConfigRequestPB& req,
      consensus::ChangeConfigResponsePB* resp);
  void RunLeaderElection(
      SimTServer* ts, const consensus::RunLeaderElectionRequestPB& req,
      consensus::RunLeaderElectionResponsePB* resp);
  void LeaderStepDown(
      SimTServer* ts, const consensus::LeaderStepDownRequestPB& req,
      consensus::LeaderStepDownResponsePB* resp);

 private:
  template <class Service>
  Status RegisterService(std::unique_ptr<Service> service);

  SimTablet* FindTabletUnlocked(const std::string& tablet_id);
  // Finds the tablet and the receiving tserver's replica of it, or fills resp with an error.
  template <class Resp>
  SimTablet* FindHostedTabletUnlocked(SimTServer* ts, const std::string& tablet_id, Resp* resp);
  void MarkDirtyUnlocked(SimTServer* ts, const std::string& tablet_id);
  void MarkPeersDirtyUnlocked(const SimTablet& tablet);
  void FillReportedTabletUnlocked(
      const std::string& tablet_id, const SimReplica& replica, master::ReportedTabletPB* out);
  void StartFullReportUnlocked(SimTServer* ts, master::TabletReportPB* report);
  void GenerateIncrementalReportUnlocked(SimTServer* ts, master::TabletReportPB* report);
  void FillRegistrationUnlocked(const SimTServer& ts, master::TSRegistrationPB* reg);
  void CompleteRemoteBootstrap(const std::string& tablet_id, const std::string& peer_uuid);

  void HeartbeatLoop(SimTServer* ts);
  Status TryHeartbeat(SimTServer* ts);
  void LeaseLoop(SimTServer* ts);
  Status RefreshLease(SimTServer* ts);
  void TimerLoop();
  void RunAfter(MonoDelta delay, std::function<void()> f);
  // Returns true once the cluster is shutting down.
  bool WaitForStop(MonoDelta delay);
  const HostPort& MasterAddress(size_t* idx);
  void OnNotLeader(size_t* idx);

  SimOptions options_;
  MetricRegistry metric_registry_;
  scoped_refptr<MetricEntity> metric_entity_;
  std::unique_ptr<rpc::Messenger> server_messenger_;
  std::unique_ptr<rpc::Messenger> client_messenger_;
  std::unique_ptr<rpc::ProxyCache> proxy_cache_;
  rpc::ThreadPoolPtr service_thread_pool_;
  std::vector<scoped_refptr<rpc::ServicePool>> service_pools_;
  std::vector<std::unique_ptr<SimTServer>> tservers_;
  std::unordered_map<std::string, SimTServer*> by_address_;
  std::unordered_map<std::string, SimTServer*> by_uuid_;

  // Guards tablets_, heartbeat_latencies_ and the guarded fields of every SimTServer.
  mutable std::mutex mutex_;
  std::map<std::string, SimTablet> tablets_;
  std::vector<MonoDelta> heartbeat_latencies_;

  std::atomic<bool> started_{false};
  std::atomic<bool> stop_{false};
  std::mutex stop_mutex_;
  std::condition_variable stop_cond_;

  std::mutex timer_mutex_;
  std::condition_variable timer_cond_;
  std::multimap<CoarseTimePoint, std::function<void()>> timers_;
  scoped_refptr<Thread> timer_thread_;

  std::atomic<int64_t> heartbeat_rpc_timeout_ms_;

  std::atomic<int64_t> heartbeats_{0};
  std::atomic<int64_t> heartbeat_failures_{0};
  std::atomic<int64_t> heartbeat_timeouts_{0};
  std::atomic<int64_t> full_reports_started_{0};
  std::atomic<int64_t> full_reports_completed_{0};
  std::atomic<int64_t> lease_refreshes_{0};
  std::atomic<int64_t> lease_refresh_failures_{0};
  std::atomic<int64_t> lease_losses_{0};
  std::atomic<int64_t> leader_changes_{0};
  std::atomic<int64_t> leader_stepdowns_{0};
  std::atomic<int64_t> unsupported_rpcs_{0};
  std::atomic<int64_t> backfill_rpcs_{0};
  std::atomic<int64_t> backfill_tablets_done_{0};
  std::mutex backfill_mutex_;
  // Key: tablet id / read_at_hybrid_time of a backfill in progress.
  std::unordered_map<std::string, CoarseTimePoint> backfill_start_;
  std::unordered_map<std::string, int64_t> backfill_chunks_;
  std::atomic<int64_t> read_rpcs_{0};
};

namespace {

// Methods the simulator does not implement fail with NotSupported and bump a counter. A nonzero
// counter after a run means the master used a code path the simulator does not cover.
#define SIM_UNSUPPORTED(Method, Req, Resp) \
  void Method(const Req* req, Resp* resp, rpc::RpcContext context) override { \
    impl_->CountUnsupported(#Method); \
    context.RespondFailure(STATUS(NotSupported, "Not supported by tserver_sim: " #Method)); \
  }

#define SIM_UNSUPPORTED_SYNC(Method, Req, Resp) \
  Result<Resp> Method(const Req& req, CoarseTimePoint deadline) override { \
    impl_->CountUnsupported(#Method); \
    return STATUS(NotSupported, "Not supported by tserver_sim: " #Method); \
  }

#define SIM_HANDLE(Method, Req, Resp) \
  void Method(const Req* req, Resp* resp, rpc::RpcContext context) override { \
    auto* ts = impl_->Lookup(&context); \
    if (ts) { \
      impl_->Method(ts, *req, resp); \
      context.RespondSuccess(); \
    } \
  }

#define SIM_RESPOND_OK(Method, Req, Resp) \
  void Method(const Req* req, Resp* resp, rpc::RpcContext context) override { \
    if (impl_->Lookup(&context)) { \
      context.RespondSuccess(); \
    } \
  }

class SimAdminService : public tserver::TabletServerAdminServiceIf {
 public:
  SimAdminService(const scoped_refptr<MetricEntity>& entity, SimCluster::Impl* impl)
      : TabletServerAdminServiceIf(entity), impl_(impl) {}

  SIM_HANDLE(CreateTablet, tserver::CreateTabletRequestPB, tserver::CreateTabletResponsePB)
  SIM_HANDLE(DeleteTablet, tserver::DeleteTabletRequestPB, tserver::DeleteTabletResponsePB)
  SIM_HANDLE(AlterSchema, tablet::ChangeMetadataRequestPB, tserver::ChangeMetadataResponsePB)
  SIM_RESPOND_OK(
      UpdateTransactionTablesVersion,
      tserver::UpdateTransactionTablesVersionRequestPB,
      tserver::UpdateTransactionTablesVersionResponsePB)

  void WaitForYsqlBackendsCatalogVersion(
      const tserver::WaitForYsqlBackendsCatalogVersionRequestPB* req,
      tserver::WaitForYsqlBackendsCatalogVersionResponsePB* resp,
      rpc::RpcContext context) override {
    if (impl_->Lookup(&context)) {
      resp->set_num_lagging_backends(0);
      context.RespondSuccess();
    }
  }

  SIM_UNSUPPORTED(
      PrepareDeleteTransactionTablet,
      tserver::PrepareDeleteTransactionTabletRequestPB,
      tserver::PrepareDeleteTransactionTabletResponsePB)
  // Index backfill on a tablet that holds no rows: the safe time is the current time, and the
  // backfill finishes after a delay, so the master runs its backfill stages and RPC fan-out.
  void GetSafeTime(
      const tserver::GetSafeTimeRequestPB* req, tserver::GetSafeTimeResponsePB* resp,
      rpc::RpcContext context) override {
    if (impl_->Lookup(&context)) {
      resp->set_safe_time(HybridTime::FromMicros(GetCurrentTimeMicros()).ToUint64());
      context.RespondSuccess();
    }
  }

  void BackfillIndex(
      const tserver::BackfillIndexRequestPB* req, tserver::BackfillIndexResponsePB* resp,
      rpc::RpcContext context) override {
    if (impl_->Lookup(&context)) {
      impl_->RespondToBackfillLater(*req, std::move(context), resp);
    }
  }

  // Index metadata changes after a backfill; the simulated tablets keep no per-index state.
  SIM_RESPOND_OK(BackfillDone, tablet::ChangeMetadataRequestPB, tserver::ChangeMetadataResponsePB)
  SIM_UNSUPPORTED(
      TableBackfillChunk,
      tserver::TableBackfillChunkRequestPB,
      tserver::TableBackfillChunkResponsePB)
  SIM_RESPOND_OK(
      MarkNonConcurrentIndexDone,
      tablet::ChangeMetadataRequestPB,
      tserver::ChangeMetadataResponsePB)
  SIM_UNSUPPORTED(FlushTablets, tserver::FlushTabletsRequestPB, tserver::FlushTabletsResponsePB)
  SIM_UNSUPPORTED(
      AlterTabletTier, tserver::AlterTabletTierRequestPB, tserver::AlterTabletTierResponsePB)
  SIM_UNSUPPORTED(
      GetTabletTierInfo, tserver::GetTabletTierInfoRequestPB, tserver::GetTabletTierInfoResponsePB)
  SIM_UNSUPPORTED(CountIntents, tserver::CountIntentsRequestPB, tserver::CountIntentsResponsePB)
  SIM_UNSUPPORTED(
      ClearRocksDBCache, tserver::ClearRocksDBCacheRequestPB, tserver::ClearRocksDBCacheResponsePB)
  SIM_UNSUPPORTED(
      AddTableToTablet, tserver::AddTableToTabletRequestPB, tserver::AddTableToTabletResponsePB)
  SIM_UNSUPPORTED(
      RemoveTableFromTablet,
      tserver::RemoveTableFromTabletRequestPB,
      tserver::RemoveTableFromTabletResponsePB)
  SIM_UNSUPPORTED(SplitTablet, tablet::SplitTabletRequestPB, tserver::SplitTabletResponsePB)
  SIM_UNSUPPORTED(UpgradeYsql, tserver::UpgradeYsqlRequestPB, tserver::UpgradeYsqlResponsePB)
  SIM_UNSUPPORTED(
      ApplyXClusterGuardedInfoIfNewer,
      tserver::ApplyXClusterGuardedInfoIfNewerRequestPB,
      tserver::ApplyXClusterGuardedInfoIfNewerResponsePB)
  SIM_UNSUPPORTED(CloneTablet, tablet::CloneTabletRequestPB, tserver::CloneTabletResponsePB)
  SIM_UNSUPPORTED(ClonePgSchema, tserver::ClonePgSchemaRequestPB, tserver::ClonePgSchemaResponsePB)
  SIM_UNSUPPORTED(EnableDbConns, tserver::EnableDbConnsRequestPB, tserver::EnableDbConnsResponsePB)
  SIM_UNSUPPORTED(TestRetry, tserver::TestRetryRequestPB, tserver::TestRetryResponsePB)
  SIM_UNSUPPORTED(
      GetPgSocketDir, tserver::GetPgSocketDirRequestPB, tserver::GetPgSocketDirResponsePB)
  SIM_UNSUPPORTED(
      GetActiveRbsInfo, tserver::GetActiveRbsInfoRequestPB, tserver::GetActiveRbsInfoResponsePB)

 private:
  SimCluster::Impl* impl_;
};

class SimConsensusService : public consensus::ConsensusServiceIf {
 public:
  SimConsensusService(const scoped_refptr<MetricEntity>& entity, SimCluster::Impl* impl)
      : ConsensusServiceIf(entity), impl_(impl) {}

  SIM_HANDLE(ChangeConfig, consensus::ChangeConfigRequestPB, consensus::ChangeConfigResponsePB)
  SIM_HANDLE(
      RunLeaderElection,
      consensus::RunLeaderElectionRequestPB,
      consensus::RunLeaderElectionResponsePB)
  SIM_HANDLE(
      LeaderStepDown, consensus::LeaderStepDownRequestPB, consensus::LeaderStepDownResponsePB)

  SIM_UNSUPPORTED(
      UpdateConsensus, consensus::LWConsensusRequestPB, consensus::LWConsensusResponsePB)
  SIM_UNSUPPORTED(
      MultiRaftUpdateConsensus,
      consensus::MultiRaftConsensusRequestPB,
      consensus::MultiRaftConsensusResponsePB)
  SIM_UNSUPPORTED(RequestConsensusVote, consensus::VoteRequestPB, consensus::VoteResponsePB)
  SIM_UNSUPPORTED(
      UnsafeChangeConfig,
      consensus::UnsafeChangeConfigRequestPB,
      consensus::UnsafeChangeConfigResponsePB)
  SIM_UNSUPPORTED(
      GetNodeInstance, consensus::GetNodeInstanceRequestPB, consensus::GetNodeInstanceResponsePB)
  SIM_UNSUPPORTED(
      LeaderElectionLost,
      consensus::LeaderElectionLostRequestPB,
      consensus::LeaderElectionLostResponsePB)
  SIM_UNSUPPORTED(GetLastOpId, consensus::GetLastOpIdRequestPB, consensus::GetLastOpIdResponsePB)
  SIM_UNSUPPORTED(
      GetConsensusState,
      consensus::GetConsensusStateRequestPB,
      consensus::GetConsensusStateResponsePB)
  SIM_UNSUPPORTED(
      StartRemoteBootstrap,
      consensus::StartRemoteBootstrapRequestPB,
      consensus::StartRemoteBootstrapResponsePB)

 private:
  SimCluster::Impl* impl_;
};

class SimTabletServerService : public tserver::TabletServerServiceIf {
 public:
  SimTabletServerService(const scoped_refptr<MetricEntity>& entity, SimCluster::Impl* impl)
      : TabletServerServiceIf(entity), impl_(impl) {}

  // Global object locks fan out to every tserver that holds a YSQL lease. The simulator hosts no
  // PG backends, so it grants them at once.
  SIM_RESPOND_OK(
      AcquireObjectLocks, tserver::AcquireObjectLockRequestPB, tserver::AcquireObjectLockResponsePB)
  SIM_RESPOND_OK(
      ReleaseObjectLocks, tserver::ReleaseObjectLockRequestPB, tserver::ReleaseObjectLockResponsePB)

  SIM_UNSUPPORTED(Write, tserver::LWWriteRequestPB, tserver::LWWriteResponsePB)
  SIM_UNSUPPORTED(
      WaitForAsyncWrite, tserver::WaitForAsyncWriteRequestPB, tserver::WaitForAsyncWriteResponsePB)
  // The simulated tablets hold no rows. PG reads them when it builds an index inside CREATE TABLE
  // (UNIQUE constraint); a response without a rows sidecar is an empty result.
  void Read(
      const tserver::LWReadRequestPB* req, tserver::LWReadResponsePB* resp,
      rpc::RpcContext context) override {
    if (!impl_->Lookup(&context)) {
      return;
    }
    impl_->CountRead();
    for (size_t i = 0; i != req->pgsql_batch().size(); ++i) {
      resp->add_pgsql_batch()->set_status(PgsqlResponsePB::PGSQL_STATUS_OK);
    }
    const auto now = HybridTime::FromMicros(GetCurrentTimeMicros());
    if (!req->has_read_time()) {
      ReadHybridTime::SingleTime(now).ToPB(resp->mutable_used_read_time());
    }
    resp->set_propagated_hybrid_time(now.ToUint64());
    context.RespondSuccess();
  }
  SIM_UNSUPPORTED(
      VerifyTableRowRange,
      tserver::VerifyTableRowRangeRequestPB,
      tserver::VerifyTableRowRangeResponsePB)
  SIM_UNSUPPORTED(NoOp, tserver::NoOpRequestPB, tserver::NoOpResponsePB)
  SIM_UNSUPPORTED(ListTablets, tserver::ListTabletsRequestPB, tserver::ListTabletsResponsePB)
  SIM_UNSUPPORTED(
      GetLogLocation, tserver::GetLogLocationRequestPB, tserver::GetLogLocationResponsePB)
  SIM_UNSUPPORTED(Checksum, tserver::ChecksumRequestPB, tserver::ChecksumResponsePB)
  SIM_UNSUPPORTED(
      ListTabletsForTabletServer,
      tserver::ListTabletsForTabletServerRequestPB,
      tserver::ListTabletsForTabletServerResponsePB)
  SIM_UNSUPPORTED(ImportData, tserver::ImportDataRequestPB, tserver::ImportDataResponsePB)
  SIM_UNSUPPORTED(
      UpdateTransaction, tserver::UpdateTransactionRequestPB, tserver::UpdateTransactionResponsePB)
  SIM_UNSUPPORTED(
      GetTransactionStatus,
      tserver::GetTransactionStatusRequestPB,
      tserver::GetTransactionStatusResponsePB)
  SIM_UNSUPPORTED(
      GetOldTransactions,
      tserver::GetOldTransactionsRequestPB,
      tserver::GetOldTransactionsResponsePB)
  SIM_UNSUPPORTED(
      GetOldSingleShardWaiters,
      tserver::GetOldSingleShardWaitersRequestPB,
      tserver::GetOldSingleShardWaitersResponsePB)
  SIM_UNSUPPORTED(
      GetTransactionStatusAtParticipant,
      tserver::GetTransactionStatusAtParticipantRequestPB,
      tserver::GetTransactionStatusAtParticipantResponsePB)
  SIM_UNSUPPORTED(
      AbortTransaction, tserver::AbortTransactionRequestPB, tserver::AbortTransactionResponsePB)
  SIM_UNSUPPORTED(
      UpdateTransactionWaitingForStatus,
      tserver::UpdateTransactionWaitingForStatusRequestPB,
      tserver::UpdateTransactionWaitingForStatusResponsePB)
  SIM_UNSUPPORTED(
      ProbeTransactionDeadlock,
      tserver::ProbeTransactionDeadlockRequestPB,
      tserver::ProbeTransactionDeadlockResponsePB)
  SIM_UNSUPPORTED(Truncate, tserver::TruncateRequestPB, tserver::TruncateResponsePB)
  SIM_UNSUPPORTED(
      GetTabletStatus, tserver::GetTabletStatusRequestPB, tserver::GetTabletStatusResponsePB)
  SIM_UNSUPPORTED(
      GetMasterAddresses,
      tserver::GetMasterAddressesRequestPB,
      tserver::GetMasterAddressesResponsePB)
  SIM_UNSUPPORTED(Publish, tserver::PublishRequestPB, tserver::PublishResponsePB)
  SIM_UNSUPPORTED(
      IsTabletServerReady,
      tserver::IsTabletServerReadyRequestPB,
      tserver::IsTabletServerReadyResponsePB)
  SIM_UNSUPPORTED(GetSplitKey, tserver::GetSplitKeyRequestPB, tserver::GetSplitKeyResponsePB)
  SIM_UNSUPPORTED(
      GetTserverCatalogVersionInfo,
      tserver::GetTserverCatalogVersionInfoRequestPB,
      tserver::GetTserverCatalogVersionInfoResponsePB)
  SIM_UNSUPPORTED(
      ListMasterServers, tserver::ListMasterServersRequestPB, tserver::ListMasterServersResponsePB)
  SIM_UNSUPPORTED(GetLockStatus, tserver::GetLockStatusRequestPB, tserver::GetLockStatusResponsePB)
  SIM_UNSUPPORTED(
      GetObjectLockStatus,
      tserver::GetObjectLockStatusRequestPB,
      tserver::GetObjectLockStatusResponsePB)
  SIM_UNSUPPORTED(
      CancelTransaction, tserver::CancelTransactionRequestPB, tserver::CancelTransactionResponsePB)
  SIM_UNSUPPORTED(
      GetCompatibleSchemaVersion,
      tserver::GetCompatibleSchemaVersionRequestPB,
      tserver::GetCompatibleSchemaVersionResponsePB)
  SIM_UNSUPPORTED(
      StartRemoteSnapshotTransfer,
      tserver::StartRemoteSnapshotTransferRequestPB,
      tserver::StartRemoteSnapshotTransferResponsePB)
  SIM_UNSUPPORTED(
      GetTabletKeyRanges,
      tserver::GetTabletKeyRangesRequestPB,
      tserver::GetTabletKeyRangesResponsePB)
  SIM_UNSUPPORTED(
      CheckTserverTabletHealth,
      tserver::CheckTserverTabletHealthRequestPB,
      tserver::CheckTserverTabletHealthResponsePB)
  SIM_UNSUPPORTED(
      ClearAllMetaCachesOnServer,
      tserver::ClearAllMetaCachesOnServerRequestPB,
      tserver::ClearAllMetaCachesOnServerResponsePB)
  SIM_UNSUPPORTED(
      ClearMetacache, tserver::ClearMetacacheRequestPB, tserver::ClearMetacacheResponsePB)
  SIM_UNSUPPORTED(
      ClearYCQLMetaDataCacheOnServer,
      tserver::ClearYCQLMetaDataCacheOnServerRequestPB,
      tserver::ClearYCQLMetaDataCacheOnServerResponsePB)
  SIM_UNSUPPORTED(
      ClearUniverseUuid, tserver::ClearUniverseUuidRequestPB, tserver::ClearUniverseUuidResponsePB)
  // Online CREATE INDEX waits for sessions holding conflicting locks on every tserver. The
  // simulated tservers host no sessions, so there is nothing to wait for.
  SIM_RESPOND_OK(
      WaitForLockersMultiple,
      tserver::WaitForLockersMultipleRequestPB,
      tserver::WaitForLockersMultipleResponsePB)
  SIM_UNSUPPORTED(GetMetrics, tserver::GetMetricsRequestPB, tserver::GetMetricsResponsePB)
  SIM_UNSUPPORTED(
      SetActiveTableIdsForMetrics,
      tserver::SetActiveTableIdsForMetricsRequestPB,
      tserver::SetActiveTableIdsForMetricsResponsePB)
  SIM_UNSUPPORTED(
      AdminExecutePgsql, tserver::AdminExecutePgsqlRequestPB, tserver::AdminExecutePgsqlResponsePB)
  SIM_UNSUPPORTED(
      GetLocalPgTxnSnapshot,
      tserver::GetLocalPgTxnSnapshotRequestPB,
      tserver::GetLocalPgTxnSnapshotResponsePB)
  SIM_UNSUPPORTED(
      GetTserverCatalogMessageLists,
      tserver::GetTserverCatalogMessageListsRequestPB,
      tserver::GetTserverCatalogMessageListsResponsePB)
  SIM_UNSUPPORTED(
      TriggerRelcacheInitConnection,
      tserver::TriggerRelcacheInitConnectionRequestPB,
      tserver::TriggerRelcacheInitConnectionResponsePB)
  SIM_UNSUPPORTED(PgRemoteExec, tserver::PgRemoteExecRequestPB, tserver::PgRemoteExecResponsePB)
  SIM_UNSUPPORTED(
      CollectYsqlCallHomeStats,
      tserver::CollectYsqlCallHomeStatsRequestPB,
      tserver::CollectYsqlCallHomeStatsResponsePB)
  SIM_UNSUPPORTED_SYNC(
      GetYSQLLeaseInfo, tserver::GetYSQLLeaseInfoRequestPB, tserver::GetYSQLLeaseInfoResponsePB)
  SIM_UNSUPPORTED_SYNC(
      VerifyVectorIndexes,
      tserver::VerifyVectorIndexesRequestPB,
      tserver::VerifyVectorIndexesResponsePB)
  SIM_UNSUPPORTED_SYNC(
      DumpTabletData, tserver::DumpTabletDataRequestPB, tserver::DumpTabletDataResponsePB)
  SIM_UNSUPPORTED_SYNC(
      ConnectivityState, tserver::ConnectivityStateRequestPB, tserver::ConnectivityStateResponsePB)

 private:
  SimCluster::Impl* impl_;
};

class SimBackupService : public tserver::TabletServerBackupServiceIf {
 public:
  SimBackupService(const scoped_refptr<MetricEntity>& entity, SimCluster::Impl* impl)
      : TabletServerBackupServiceIf(entity), impl_(impl) {}

  SIM_UNSUPPORTED(
      TabletSnapshotOp, tserver::TabletSnapshotOpRequestPB, tserver::TabletSnapshotOpResponsePB)

 private:
  SimCluster::Impl* impl_;
};

#undef SIM_UNSUPPORTED
#undef SIM_UNSUPPORTED_SYNC
#undef SIM_HANDLE
#undef SIM_RESPOND_OK

}  // namespace

template <class Service>
Status SimCluster::Impl::RegisterService(std::unique_ptr<Service> service) {
  const auto service_name = service->service_name();
  auto pool = make_scoped_refptr<rpc::ServicePool>(
      kServiceQueueLength, [thread_pool = service_thread_pool_](auto) { return thread_pool; },
      &server_messenger_->scheduler(), std::move(service), server_messenger_->metric_entity());
  RETURN_NOT_OK(server_messenger_->RegisterService(service_name, pool));
  service_pools_.push_back(std::move(pool));
  return Status::OK();
}

Status SimCluster::Impl::Start() {
  SCHECK(!options_.master_addresses.empty(), InvalidArgument, "No master addresses");
  SCHECK(!options_.zones.empty(), InvalidArgument, "No zones");
  metric_entity_ = METRIC_ENTITY_server.Instantiate(&metric_registry_, "tserver_sim");

  rpc::MessengerBuilder server_builder("tserver_sim_server");
  server_builder.set_metric_entity(metric_entity_);
  server_messenger_ = VERIFY_RESULT(server_builder.Build());
  rpc::MessengerBuilder client_builder("tserver_sim_client");
  client_builder.set_metric_entity(metric_entity_);
  client_messenger_ = VERIFY_RESULT(client_builder.Build());
  proxy_cache_ = std::make_unique<rpc::ProxyCache>(client_messenger_.get());

  const auto bind_ip = VERIFY_RESULT(ParseIpAddress(options_.bind_host));
  for (size_t i = 0; i != options_.num_tservers; ++i) {
    auto ts = std::make_unique<SimTServer>();
    ts->idx = i;
    ts->uuid = Uuid::Generate().ToHexString();
    ts->zone = options_.zones[i % options_.zones.size()];
    ts->instance_seqno = GetCurrentTimeMicros();
    Endpoint bound_endpoint;
    RETURN_NOT_OK(server_messenger_->ListenAddress(
        rpc::CreateConnectionContextFactory<rpc::YBInboundConnectionContext>(),
        Endpoint(bind_ip, 0), &bound_endpoint));
    ts->address = HostPort::FromBoundEndpoint(bound_endpoint);
    by_address_[AsString(bound_endpoint)] = ts.get();
    by_uuid_[ts->uuid] = ts.get();
    LOG(INFO) << "Simulated tserver " << i << ": " << ts->uuid << " at " << ts->address
              << " in zone " << ts->zone;
    tservers_.push_back(std::move(ts));
  }

  service_thread_pool_ = std::make_shared<rpc::ThreadPool>(rpc::ThreadPoolOptions{
      .name = "tserver_sim",
      .max_workers = options_.num_service_threads,
  });
  RETURN_NOT_OK(RegisterService(std::make_unique<SimAdminService>(metric_entity_, this)));
  RETURN_NOT_OK(RegisterService(std::make_unique<SimConsensusService>(metric_entity_, this)));
  RETURN_NOT_OK(RegisterService(std::make_unique<SimTabletServerService>(metric_entity_, this)));
  RETURN_NOT_OK(RegisterService(std::make_unique<SimBackupService>(metric_entity_, this)));
  RETURN_NOT_OK(server_messenger_->StartAcceptor());
  started_ = true;

  RETURN_NOT_OK(Thread::Create("tserver_sim", "timer", [this] { TimerLoop(); }, &timer_thread_));
  for (auto& ts_ptr : tservers_) {
    auto* ts = ts_ptr.get();
    RETURN_NOT_OK(Thread::Create(
        "tserver_sim", Format("hb_$0", ts->idx), [this, ts] { HeartbeatLoop(ts); },
        &ts->heartbeat_thread));
    if (options_.enable_ysql_lease) {
      RETURN_NOT_OK(Thread::Create(
          "tserver_sim", Format("lease_$0", ts->idx), [this, ts] { LeaseLoop(ts); },
          &ts->lease_thread));
    }
  }
  return Status::OK();
}

void SimCluster::Impl::Shutdown() {
  if (!started_.exchange(false)) {
    return;
  }
  {
    std::lock_guard lock(stop_mutex_);
    stop_ = true;
  }
  stop_cond_.notify_all();
  {
    std::lock_guard lock(timer_mutex_);
  }
  timer_cond_.notify_all();
  // Aborts RPCs the tserver threads are blocked on.
  client_messenger_->Shutdown();
  for (auto& ts : tservers_) {
    if (ts->heartbeat_thread) {
      ts->heartbeat_thread->Join();
    }
    if (ts->lease_thread) {
      ts->lease_thread->Join();
    }
  }
  if (timer_thread_) {
    timer_thread_->Join();
  }
  server_messenger_->UnregisterAllServices();
  for (auto& pool : service_pools_) {
    pool->Shutdown();
  }
  server_messenger_->Shutdown();
  if (service_thread_pool_) {
    service_thread_pool_->Shutdown();
  }
}

bool SimCluster::Impl::WaitForStop(MonoDelta delay) {
  std::unique_lock lock(stop_mutex_);
  return stop_cond_.wait_for(
      lock, delay.ToSteadyDuration(), [this] { return stop_.load(); });
}

void SimCluster::Impl::RespondToBackfillLater(
    const tserver::BackfillIndexRequestPB& req, rpc::RpcContext context,
    tserver::BackfillIndexResponsePB* resp) {
  ++backfill_rpcs_;
  // read_at_hybrid_time is fixed for one backfill of a tablet, across its chunks.
  auto key = Format("$0/$1", req.tablet_id(), req.read_at_hybrid_time());
  {
    std::lock_guard lock(backfill_mutex_);
    backfill_start_.try_emplace(key, CoarseMonoClock::now());
  }
  const auto min_ms = options_.backfill_delay_min.ToMilliseconds();
  const auto max_ms = std::max(options_.backfill_delay_max.ToMilliseconds(), min_ms);
  auto shared_context = std::make_shared<rpc::RpcContext>(std::move(context));
  RunAfter(MonoDelta::FromMilliseconds(RandomUniformInt(min_ms, max_ms)),
           [this, shared_context, resp, key = std::move(key)] {
    std::string backfilled_until;
    {
      std::lock_guard lock(backfill_mutex_);
      auto it = backfill_start_.find(key);
      if (it != backfill_start_.end() &&
          CoarseMonoClock::now() - it->second < options_.backfill_total.ToSteadyDuration()) {
        // Any non-empty key makes the master send the next chunk from it.
        backfilled_until = Format("sim-chunk-$0", ++backfill_chunks_[key]);
      } else {
        backfill_start_.erase(key);
        backfill_chunks_.erase(key);
        ++backfill_tablets_done_;
      }
    }
    // An empty backfilled_until marks the tablet as done (BackfillTablet::UpdateBackfilledUntil).
    resp->set_backfilled_until(backfilled_until);
    shared_context->RespondSuccess();
  });
}

void SimCluster::Impl::RunAfter(MonoDelta delay, std::function<void()> f) {
  {
    std::lock_guard lock(timer_mutex_);
    timers_.emplace(CoarseMonoClock::now() + delay, std::move(f));
  }
  timer_cond_.notify_one();
}

void SimCluster::Impl::TimerLoop() {
  std::unique_lock lock(timer_mutex_);
  while (!stop_) {
    if (timers_.empty()) {
      timer_cond_.wait_for(lock, std::chrono::milliseconds(100));
      continue;
    }
    auto it = timers_.begin();
    const auto now = CoarseMonoClock::now();
    if (it->first > now) {
      const auto wait = std::min<CoarseMonoClock::duration>(
          it->first - now, std::chrono::milliseconds(100));
      timer_cond_.wait_for(lock, wait);
      continue;
    }
    auto f = std::move(it->second);
    timers_.erase(it);
    lock.unlock();
    f();
    lock.lock();
  }
}

const HostPort& SimCluster::Impl::MasterAddress(size_t* idx) {
  return options_.master_addresses[*idx % options_.master_addresses.size()];
}

void SimCluster::Impl::OnNotLeader(size_t* idx) {
  ++*idx;
}

SimTServer* SimCluster::Impl::Lookup(rpc::RpcContext* context) {
  auto it = by_address_.find(AsString(context->local_address()));
  if (it == by_address_.end()) {
    context->RespondFailure(STATUS_FORMAT(
        NotFound, "No simulated tserver at $0", context->local_address()));
    return nullptr;
  }
  if (it->second->paused) {
    context->RespondFailure(STATUS(ServiceUnavailable, "Simulated tserver is paused"));
    return nullptr;
  }
  return it->second;
}

void SimCluster::Impl::CountUnsupported(const char* method) {
  ++unsupported_rpcs_;
  YB_LOG_EVERY_N_SECS(WARNING, 10) << "tserver_sim: unsupported RPC " << method;
}

SimTablet* SimCluster::Impl::FindTabletUnlocked(const std::string& tablet_id) {
  auto it = tablets_.find(tablet_id);
  return it == tablets_.end() ? nullptr : &it->second;
}

template <class Resp>
SimTablet* SimCluster::Impl::FindHostedTabletUnlocked(
    SimTServer* ts, const std::string& tablet_id, Resp* resp) {
  auto* tablet = FindTabletUnlocked(tablet_id);
  if (!tablet || !ts->replicas.contains(tablet_id)) {
    SetError(resp, TabletServerErrorPB::TABLET_NOT_FOUND,
             STATUS_FORMAT(NotFound, "Tablet $0 not found on $1", tablet_id, ts->uuid));
    return nullptr;
  }
  return tablet;
}

void SimCluster::Impl::MarkDirtyUnlocked(SimTServer* ts, const std::string& tablet_id) {
  ts->dirty[tablet_id] = ts->next_report_seq;
}

void SimCluster::Impl::MarkPeersDirtyUnlocked(const SimTablet& tablet) {
  for (const auto& peer : tablet.peers) {
    auto it = by_uuid_.find(peer.uuid);
    if (it != by_uuid_.end() && it->second->replicas.contains(tablet.tablet_id)) {
      MarkDirtyUnlocked(it->second, tablet.tablet_id);
    }
  }
}

void SimCluster::Impl::CreateTablet(
    SimTServer* ts, const tserver::CreateTabletRequestPB& req,
    tserver::CreateTabletResponsePB* resp) {
  std::lock_guard lock(mutex_);
  auto& tablet = tablets_[req.tablet_id()];
  if (tablet.tablet_id.empty()) {
    tablet.tablet_id = req.tablet_id();
    tablet.table_id = req.table_id();
    if (req.config().has_committed_op_index()) {
      tablet.opid_index = req.config().committed_op_index();
    }
    for (const auto& peer : req.config().peers()) {
      tablet.peers.push_back(SimPeer {
        .uuid = peer.permanent_uuid(),
        .member_type = peer.member_type(),
        .address = peer.last_known_private_addr().empty()
            ? HostPort() : HostPortFromPB(peer.last_known_private_addr(0)),
      });
    }
    tablet.table_versions[req.table_id()] = 0;
  }
  if (ts->replicas.contains(req.tablet_id())) {
    return;
  }
  ts->replicas[req.tablet_id()] = SimReplica();
  ++tablet.num_replicas;
  MarkDirtyUnlocked(ts, req.tablet_id());
}

void SimCluster::Impl::DeleteTablet(
    SimTServer* ts, const tserver::DeleteTabletRequestPB& req,
    tserver::DeleteTabletResponsePB* resp) {
  std::lock_guard lock(mutex_);
  auto it = ts->replicas.find(req.tablet_id());
  if (it == ts->replicas.end()) {
    SetError(resp, TabletServerErrorPB::TABLET_NOT_FOUND,
             STATUS_FORMAT(NotFound, "Tablet $0 not found", req.tablet_id()));
    return;
  }
  if (req.hide_only()) {
    return;
  }
  auto* tablet = FindTabletUnlocked(req.tablet_id());
  if (req.delete_type() == tablet::TABLET_DATA_TOMBSTONED &&
      req.has_cas_config_opid_index_less_or_equal()) {
    const auto replica_opid_index = it->second.removed_cstate
        ? it->second.removed_cstate->config().committed_op_index()
        : (tablet ? tablet->opid_index : consensus::kInvalidOpIdIndex);
    if (replica_opid_index > req.cas_config_opid_index_less_or_equal()) {
      SetError(resp, TabletServerErrorPB::CAS_FAILED, STATUS_FORMAT(
          IllegalState, "Replica config opid index $0 is above $1", replica_opid_index,
          req.cas_config_opid_index_less_or_equal()));
      return;
    }
  }
  ts->replicas.erase(it);
  // Reports the tablet in removed_tablet_ids on the next heartbeat.
  MarkDirtyUnlocked(ts, req.tablet_id());
  if (tablet && --tablet->num_replicas == 0) {
    tablets_.erase(req.tablet_id());
  }
}

void SimCluster::Impl::AlterSchema(
    SimTServer* ts, const tablet::ChangeMetadataRequestPB& req,
    tserver::ChangeMetadataResponsePB* resp) {
  std::lock_guard lock(mutex_);
  auto* tablet = FindHostedTabletUnlocked(ts, req.tablet_id(), resp);
  if (!tablet) {
    return;
  }
  // Mirrors the checks of TabletServiceAdminImpl::AlterSchema.
  if (tablet->leader != ts->uuid) {
    SetError(resp, TabletServerErrorPB::NOT_THE_LEADER,
             STATUS_FORMAT(IllegalState, "$0 is not the leader of $1", ts->uuid, req.tablet_id()));
    return;
  }
  const auto& table_id = req.alter_table_id().empty() ? tablet->table_id : req.alter_table_id();
  auto version_it = tablet->table_versions.find(table_id);
  if (version_it == tablet->table_versions.end()) {
    SetError(resp, TabletServerErrorPB::TABLET_NOT_FOUND,
             STATUS_FORMAT(NotFound, "Table $0 not on tablet $1", table_id, req.tablet_id()));
    return;
  }
  if (!req.has_wal_retention_secs() && version_it->second == req.schema_version()) {
    return;
  }
  if (version_it->second > req.schema_version()) {
    SetError(resp, TabletServerErrorPB::TABLET_HAS_A_NEWER_SCHEMA, STATUS_FORMAT(
        InvalidArgument, "Tablet $0 has schema version $1, request has $2", req.tablet_id(),
        version_it->second, req.schema_version()));
    return;
  }
  version_it->second = req.schema_version();
  MarkPeersDirtyUnlocked(*tablet);
}

void SimCluster::Impl::ChangeConfig(
    SimTServer* ts, const consensus::ChangeConfigRequestPB& req,
    consensus::ChangeConfigResponsePB* resp) {
  std::lock_guard lock(mutex_);
  auto* tablet = FindHostedTabletUnlocked(ts, req.tablet_id(), resp);
  if (!tablet) {
    return;
  }
  if (tablet->leader != ts->uuid) {
    SetError(resp, TabletServerErrorPB::NOT_THE_LEADER,
             STATUS_FORMAT(IllegalState, "$0 is not the leader of $1", ts->uuid, req.tablet_id()));
    return;
  }
  if (req.has_cas_config_opid_index() && req.cas_config_opid_index() != tablet->opid_index) {
    SetError(resp, TabletServerErrorPB::CAS_FAILED, STATUS_FORMAT(
        IllegalState, "Request has cas_config_opid_index $0, config has $1",
        req.cas_config_opid_index(), tablet->opid_index));
    return;
  }
  const auto& server = req.server();
  const auto& uuid = server.permanent_uuid();
  auto peer_ts_it = by_uuid_.find(uuid);
  auto* peer_ts = peer_ts_it == by_uuid_.end() ? nullptr : peer_ts_it->second;
  switch (req.type()) {
    case consensus::ADD_SERVER: {
      if (tablet->FindPeer(uuid)) {
        SetError(resp, TabletServerErrorPB::ADD_CHANGE_CONFIG_ALREADY_PRESENT,
                 STATUS_FORMAT(IllegalState, "$0 already in config", uuid));
        return;
      }
      tablet->peers.push_back(SimPeer {
        .uuid = uuid,
        .member_type = server.member_type(),
        .address = server.last_known_private_addr().empty()
            ? HostPort() : HostPortFromPB(server.last_known_private_addr(0)),
      });
      ++tablet->opid_index;
      if (peer_ts) {
        auto [replica_it, inserted] = peer_ts->replicas.try_emplace(req.tablet_id());
        if (inserted) {
          ++tablet->num_replicas;
        }
        replica_it->second = SimReplica();
        replica_it->second.state = tablet::RaftGroupStatePB::BOOTSTRAPPING;
      }
      MarkPeersDirtyUnlocked(*tablet);
      RunAfter(options_.rbs_delay, [this, tablet_id = req.tablet_id(), uuid] {
        CompleteRemoteBootstrap(tablet_id, uuid);
      });
      return;
    }
    case consensus::REMOVE_SERVER: {
      if (!tablet->FindPeer(uuid)) {
        SetError(resp, TabletServerErrorPB::REMOVE_CHANGE_CONFIG_NOT_PRESENT,
                 STATUS_FORMAT(NotFound, "$0 not in config", uuid));
        return;
      }
      if (uuid == tablet->leader) {
        SetError(resp, TabletServerErrorPB::LEADER_NEEDS_STEP_DOWN,
                 STATUS_FORMAT(InvalidArgument, "Cannot remove the leader $0", uuid));
        return;
      }
      auto cstate_before_removal = tablet->ToConsensusState();
      std::erase_if(tablet->peers, [&uuid](const SimPeer& peer) { return peer.uuid == uuid; });
      ++tablet->opid_index;
      if (peer_ts) {
        auto replica_it = peer_ts->replicas.find(req.tablet_id());
        if (replica_it != peer_ts->replicas.end()) {
          replica_it->second.removed_cstate = std::move(cstate_before_removal);
        }
      }
      MarkPeersDirtyUnlocked(*tablet);
      return;
    }
    case consensus::CHANGE_ROLE: {
      auto* peer = tablet->FindPeer(uuid);
      if (!peer) {
        SetError(resp, TabletServerErrorPB::REMOVE_CHANGE_CONFIG_NOT_PRESENT,
                 STATUS_FORMAT(NotFound, "$0 not in config", uuid));
        return;
      }
      peer->member_type = server.member_type();
      ++tablet->opid_index;
      MarkPeersDirtyUnlocked(*tablet);
      return;
    }
    default:
      SetError(resp, TabletServerErrorPB::UNKNOWN_ERROR,
               STATUS_FORMAT(NotSupported, "Change config type $0", req.type()));
      return;
  }
}

void SimCluster::Impl::CompleteRemoteBootstrap(
    const std::string& tablet_id, const std::string& peer_uuid) {
  std::lock_guard lock(mutex_);
  auto* tablet = FindTabletUnlocked(tablet_id);
  auto* peer = tablet ? tablet->FindPeer(peer_uuid) : nullptr;
  if (!peer) {
    return;
  }
  auto ts_it = by_uuid_.find(peer_uuid);
  if (ts_it != by_uuid_.end()) {
    auto replica_it = ts_it->second->replicas.find(tablet_id);
    if (replica_it != ts_it->second->replicas.end()) {
      replica_it->second.state = tablet::RaftGroupStatePB::RUNNING;
    }
  }
  // The leader promotes the bootstrapped peer with a CHANGE_ROLE config change.
  if (peer->member_type == PeerMemberType::PRE_VOTER) {
    peer->member_type = PeerMemberType::VOTER;
  } else if (peer->member_type == PeerMemberType::PRE_OBSERVER) {
    peer->member_type = PeerMemberType::OBSERVER;
  } else {
    return;
  }
  ++tablet->opid_index;
  MarkPeersDirtyUnlocked(*tablet);
}

void SimCluster::Impl::RunLeaderElection(
    SimTServer* ts, const consensus::RunLeaderElectionRequestPB& req,
    consensus::RunLeaderElectionResponsePB* resp) {
  std::lock_guard lock(mutex_);
  auto* tablet = FindHostedTabletUnlocked(ts, req.tablet_id(), resp);
  if (!tablet) {
    return;
  }
  auto* peer = tablet->FindPeer(ts->uuid);
  if (!peer || peer->member_type != PeerMemberType::VOTER) {
    SetError(resp, TabletServerErrorPB::UNKNOWN_ERROR,
             STATUS_FORMAT(IllegalState, "$0 is not a voter of $1", ts->uuid, req.tablet_id()));
    return;
  }
  if (tablet->leader != ts->uuid) {
    ++tablet->term;
    tablet->leader = ts->uuid;
    ++leader_changes_;
    MarkPeersDirtyUnlocked(*tablet);
  }
}

void SimCluster::Impl::LeaderStepDown(
    SimTServer* ts, const consensus::LeaderStepDownRequestPB& req,
    consensus::LeaderStepDownResponsePB* resp) {
  std::lock_guard lock(mutex_);
  auto* tablet = FindHostedTabletUnlocked(ts, req.tablet_id(), resp);
  if (!tablet) {
    return;
  }
  if (tablet->leader != ts->uuid) {
    SetError(resp, TabletServerErrorPB::NOT_THE_LEADER,
             STATUS_FORMAT(IllegalState, "$0 is not the leader of $1", ts->uuid, req.tablet_id()));
    return;
  }
  auto can_lead = [this, ts, &req](const SimPeer& peer) {
    if (peer.uuid == ts->uuid || peer.member_type != PeerMemberType::VOTER) {
      return false;
    }
    auto it = by_uuid_.find(peer.uuid);
    if (it == by_uuid_.end() || it->second->paused) {
      return false;
    }
    auto replica_it = it->second->replicas.find(req.tablet_id());
    return replica_it != it->second->replicas.end() &&
           replica_it->second.state == tablet::RaftGroupStatePB::RUNNING &&
           !replica_it->second.removed_cstate;
  };
  std::string new_leader;
  if (!req.new_leader_uuid().empty()) {
    auto* peer = tablet->FindPeer(req.new_leader_uuid());
    if (peer && can_lead(*peer)) {
      new_leader = peer->uuid;
    }
  } else {
    for (const auto& peer : tablet->peers) {
      if (can_lead(peer)) {
        new_leader = peer.uuid;
        break;
      }
    }
  }
  if (new_leader.empty()) {
    SetError(resp, TabletServerErrorPB::LEADER_NOT_READY_TO_STEP_DOWN, STATUS_FORMAT(
        IllegalState, "No peer of $0 can take over leadership (requested: $1)", req.tablet_id(),
        req.new_leader_uuid()));
    return;
  }
  ++tablet->term;
  tablet->leader = new_leader;
  ++leader_changes_;
  ++leader_stepdowns_;
  MarkPeersDirtyUnlocked(*tablet);
}

void SimCluster::Impl::FillReportedTabletUnlocked(
    const std::string& tablet_id, const SimReplica& replica, master::ReportedTabletPB* out) {
  const auto& tablet = tablets_.at(tablet_id);
  out->set_tablet_id(tablet_id);
  out->set_state(replica.state);
  out->set_tablet_data_state(tablet::TABLET_DATA_READY);
  out->set_schema_version(tablet.primary_schema_version());
  for (const auto& [table_id, version] : tablet.table_versions) {
    (*out->mutable_table_to_version())[table_id] = version;
  }
  out->set_fs_data_dir("/tserver_sim");
  out->set_is_hidden(false);
  *out->mutable_committed_consensus_state() =
      replica.removed_cstate ? *replica.removed_cstate : tablet.ToConsensusState();
}

// Mirrors TSTabletManager::StartFullTabletReport.
void SimCluster::Impl::StartFullReportUnlocked(SimTServer* ts, master::TabletReportPB* report) {
  const auto seq = ts->next_report_seq++;
  report->set_sequence_number(seq);
  for (const auto& [tablet_id, _] : ts->replicas) {
    ts->dirty[tablet_id] = seq;
  }
  size_t reported = 0;
  for (const auto& [tablet_id, replica] : ts->replicas) {
    if (reported >= ts->report_limit) {
      break;
    }
    FillReportedTabletUnlocked(tablet_id, replica, report->add_updated_tablets());
    ++reported;
  }
  report->set_remaining_tablet_count(narrow_cast<int32_t>(ts->dirty.size() - reported));
}

// Mirrors TSTabletManager::GenerateTabletReport.
void SimCluster::Impl::GenerateIncrementalReportUnlocked(
    SimTServer* ts, master::TabletReportPB* report) {
  report->set_sequence_number(ts->next_report_seq++);
  size_t reported = 0;
  for (auto it = ts->dirty.begin(); it != ts->dirty.end();) {
    auto replica_it = ts->replicas.find(it->first);
    if (replica_it == ts->replicas.end()) {
      report->add_removed_tablet_ids(it->first);
      it = ts->dirty.erase(it);
      continue;
    }
    if (reported < ts->report_limit) {
      FillReportedTabletUnlocked(it->first, replica_it->second, report->add_updated_tablets());
      ++reported;
    }
    ++it;
  }
  report->set_remaining_tablet_count(narrow_cast<int32_t>(ts->dirty.size() - reported));
}

void SimCluster::Impl::FillRegistrationUnlocked(
    const SimTServer& ts, master::TSRegistrationPB* reg) {
  auto* common = reg->mutable_common();
  HostPortToPB(ts.address, common->add_private_rpc_addresses());
  HostPortToPB(ts.address, common->add_http_addresses());
  auto* cloud_info = common->mutable_cloud_info();
  cloud_info->set_placement_cloud(options_.cloud);
  cloud_info->set_placement_region(options_.region);
  cloud_info->set_placement_zone(ts.zone);
  reg->mutable_resources()->set_core_count(4);
  VersionInfo::GetVersionInfoPB(reg->mutable_version_info());
}

// Mirrors HeartbeatPoller::TryHeartbeat.
Status SimCluster::Impl::TryHeartbeat(SimTServer* ts) {
  master::TSHeartbeatRequestPB req;
  {
    std::lock_guard lock(mutex_);
    auto* instance = req.mutable_common()->mutable_ts_instance();
    instance->set_permanent_uuid(ts->uuid);
    instance->set_instance_seqno(ts->instance_seqno);
    instance->set_start_time_us(ts->instance_seqno);
    if (ts->needs_reregister) {
      FillRegistrationUnlocked(*ts, req.mutable_registration());
    }
    auto* report = req.mutable_tablet_report();
    if (ts->needs_full_tablet_report) {
      StartFullReportUnlocked(ts, report);
      ts->full_report_seq_no = report->sequence_number();
      report->set_full_report_seq_no(*ts->full_report_seq_no);
      ++full_reports_started_;
    } else {
      GenerateIncrementalReportUnlocked(ts, report);
      if (ts->full_report_seq_no) {
        report->set_full_report_seq_no(*ts->full_report_seq_no);
      }
    }
    report->set_is_incremental(!ts->full_report_seq_no);
    if (!ts->universe_uuid.empty()) {
      req.set_universe_uuid(ts->universe_uuid);
    }
    int32_t num_live_tablets = 0;
    int32_t leader_count = 0;
    for (const auto& [tablet_id, replica] : ts->replicas) {
      if (replica.removed_cstate) {
        continue;
      }
      ++num_live_tablets;
      if (tablets_.at(tablet_id).leader == ts->uuid) {
        ++leader_count;
      }
    }
    req.set_num_live_tablets(num_live_tablets);
    req.set_leader_count(leader_count);
    req.set_config_index(ts->config_index);
    req.set_cluster_config_version(ts->cluster_config_version);
    req.set_auto_flags_config_version(ts->auto_flags_config_version);
  }

  auto master_idx = ts->heartbeat_master_idx;
  master::MasterHeartbeatProxy proxy(proxy_cache_.get(), MasterAddress(&master_idx));
  rpc::RpcController controller;
  controller.set_timeout(MonoDelta::FromMilliseconds(heartbeat_rpc_timeout_ms_));
  master::TSHeartbeatResponsePB resp;
  const auto start = MonoTime::Now();
  ++heartbeats_;
  auto status = proxy.TSHeartbeat(req, &resp, &controller);
  if (!status.ok()) {
    ++heartbeat_failures_;
    if (status.IsTimedOut()) {
      ++heartbeat_timeouts_;
    }
    return status;
  }
  const auto latency = MonoTime::Now() - start;
  if (!resp.universe_uuid().empty()) {
    std::lock_guard lock(mutex_);
    ts->universe_uuid = resp.universe_uuid();
  }
  bool leader_master = resp.leader_master();
  if (resp.has_error()) {
    if (resp.error().code() != master::MasterErrorPB::NOT_THE_LEADER) {
      ++heartbeat_failures_;
      return StatusFromPB(resp.error().status());
    }
    leader_master = false;
  }
  if (!leader_master) {
    OnNotLeader(&ts->heartbeat_master_idx);
    return STATUS(ServiceUnavailable, "Master is not the leader");
  }

  std::lock_guard lock(mutex_);
  heartbeat_latencies_.push_back(latency);
  if (resp.has_master_config()) {
    ts->config_index = resp.master_config().committed_op_index();
  }
  ts->needs_reregister = resp.needs_reregister();
  ts->needs_full_tablet_report = resp.needs_full_tablet_report();
  if (resp.has_cluster_config_version()) {
    ts->cluster_config_version = resp.cluster_config_version();
  }
  if (resp.has_auto_flags_config()) {
    ts->auto_flags_config_version = resp.auto_flags_config().config_version();
  }
  if (resp.has_tablet_report_limit()) {
    ts->report_limit = resp.tablet_report_limit();
  }
  if (ts->needs_full_tablet_report) {
    return STATUS(TryAgain, "Master asked for a full tablet report");
  }
  const auto& report = req.tablet_report();
  const bool all_processed = report.remaining_tablet_count() == 0 &&
                             !resp.tablet_report().processing_truncated();
  for (const auto& tablet : resp.tablet_report().tablets()) {
    auto it = ts->dirty.find(tablet.tablet_id());
    if (it != ts->dirty.end() && it->second <= static_cast<uint32_t>(report.sequence_number())) {
      ts->dirty.erase(it);
    }
  }
  if (all_processed && ts->full_report_seq_no) {
    ts->full_report_seq_no.reset();
    ts->completed_full_report = true;
    ++full_reports_completed_;
  }
  return Status::OK();
}

// Mirrors MasterLeaderPollScheduler + HeartbeatPoller::Poll / IntervalToNextPoll.
void SimCluster::Impl::HeartbeatLoop(SimTServer* ts) {
  int consecutive_failures = 0;
  while (!stop_) {
    if (ts->paused) {
      if (WaitForStop(MonoDelta::FromMilliseconds(50))) {
        break;
      }
      continue;
    }
    Status status;
    do {
      status = TryHeartbeat(ts);
    } while (status.IsTryAgain() && !stop_);
    if (status.ok()) {
      consecutive_failures = 0;
    } else {
      ++consecutive_failures;
      // TryHeartbeat already moved on from a master that is not the leader.
      if (!status.IsServiceUnavailable() &&
          (status.IsNetworkError() || consecutive_failures >= kMaxFailuresBeforeBackoff)) {
        OnNotLeader(&ts->heartbeat_master_idx);
      }
    }
    auto wait = options_.heartbeat_interval;
    {
      std::lock_guard lock(mutex_);
      if ((ts->full_report_seq_no || ts->needs_reregister || ts->needs_full_tablet_report) &&
          consecutive_failures <= kMaxFailuresBeforeBackoff) {
        wait = MonoDelta::kZero;
      }
    }
    if (WaitForStop(wait)) {
      break;
    }
  }
}

Status SimCluster::Impl::RefreshLease(SimTServer* ts) {
  master::RefreshYsqlLeaseRequestPB req;
  {
    std::lock_guard lock(mutex_);
    auto* instance = req.mutable_instance();
    instance->set_permanent_uuid(ts->uuid);
    instance->set_instance_seqno(ts->instance_seqno);
    instance->set_start_time_us(ts->instance_seqno);
    if (ts->lease_live) {
      req.set_current_lease_epoch(ts->lease_epoch);
    }
  }
  req.set_local_request_send_time_ms(NowMs());
  master::MasterYsqlLeaseProxy proxy(proxy_cache_.get(), MasterAddress(&ts->lease_master_idx));
  rpc::RpcController controller;
  controller.set_timeout(options_.lease_rpc_timeout);
  master::RefreshYsqlLeaseResponsePB resp;
  RETURN_NOT_OK(proxy.RefreshYsqlLease(req, &resp, &controller));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  const auto& info = resp.info();
  std::lock_guard lock(mutex_);
  if (ts->lease_live && NowMs() > ts->lease_expiry_ms) {
    // The lease expired while this refresh was in flight. A real tserver kills its PG backends
    // at that point, whatever the outcome of the refresh.
    ++lease_losses_;
    LOG(WARNING) << "Simulated tserver " << ts->idx << " lost its YSQL lease: refresh took "
                 << NowMs() - req.local_request_send_time_ms() << " ms";
  } else if (info.new_lease() && ts->lease_live && info.lease_epoch() != ts->lease_epoch) {
    // The master expired our lease before we noticed.
    ++lease_losses_;
  }
  ts->lease_live = true;
  ts->lease_epoch = info.lease_epoch();
  ts->lease_expiry_ms = info.lease_expiry_time_ms();
  ts->last_lease_refresh_ms = NowMs();
  ++lease_refreshes_;
  return Status::OK();
}

void SimCluster::Impl::LeaseLoop(SimTServer* ts) {
  while (!stop_) {
    if (!ts->paused) {
      auto status = RefreshLease(ts);
      if (!status.ok()) {
        ++lease_refresh_failures_;
        OnNotLeader(&ts->lease_master_idx);
      }
    }
    {
      std::lock_guard lock(mutex_);
      if (ts->lease_live && NowMs() > ts->lease_expiry_ms) {
        ts->lease_live = false;
        ++lease_losses_;
        LOG(WARNING) << "Simulated tserver " << ts->idx << " lost its YSQL lease";
      }
    }
    if (WaitForStop(options_.lease_refresh_interval)) {
      break;
    }
  }
}

void SimCluster::Impl::Restart(size_t idx) {
  std::lock_guard lock(mutex_);
  auto& ts = tserver(idx);
  ts.instance_seqno = std::max<int64_t>(GetCurrentTimeMicros(), ts.instance_seqno + 1);
  ts.dirty.clear();
  ts.full_report_seq_no.reset();
  ts.needs_reregister = true;
  ts.needs_full_tablet_report = false;
  ts.completed_full_report = false;
  ts.lease_live = false;
}

std::vector<SimTabletView> SimCluster::Impl::Tablets(const std::string* table_id) const {
  std::lock_guard lock(mutex_);
  std::vector<SimTabletView> result;
  for (const auto& [_, tablet] : tablets_) {
    if (!table_id || tablet.table_id == *table_id) {
      result.push_back(tablet.ToView());
    }
  }
  return result;
}

size_t SimCluster::Impl::NumReplicas(size_t idx) const {
  std::lock_guard lock(mutex_);
  const auto& replicas = tserver(idx).replicas;
  return std::count_if(replicas.begin(), replicas.end(), [](const auto& entry) {
    return !entry.second.removed_cstate;
  });
}

size_t SimCluster::Impl::NumLeaders(size_t idx) const {
  std::lock_guard lock(mutex_);
  const auto& ts = tserver(idx);
  size_t result = 0;
  for (const auto& [tablet_id, replica] : ts.replicas) {
    if (!replica.removed_cstate && tablets_.at(tablet_id).leader == ts.uuid) {
      ++result;
    }
  }
  return result;
}

SimStats SimCluster::Impl::Stats() const {
  return SimStats {
    .heartbeats = heartbeats_,
    .heartbeat_failures = heartbeat_failures_,
    .heartbeat_timeouts = heartbeat_timeouts_,
    .full_reports_started = full_reports_started_,
    .full_reports_completed = full_reports_completed_,
    .lease_refreshes = lease_refreshes_,
    .lease_refresh_failures = lease_refresh_failures_,
    .lease_losses = lease_losses_,
    .leader_changes = leader_changes_,
    .leader_stepdowns = leader_stepdowns_,
    .unsupported_rpcs = unsupported_rpcs_,
    .backfill_rpcs = backfill_rpcs_,
    .backfill_tablets_done = backfill_tablets_done_,
    .read_rpcs = read_rpcs_,
  };
}

std::vector<MonoDelta> SimCluster::Impl::TakeHeartbeatLatencies() {
  std::lock_guard lock(mutex_);
  return std::exchange(heartbeat_latencies_, {});
}

MonoDelta SimCluster::Impl::MaxLeaseAge() const {
  std::lock_guard lock(mutex_);
  const auto now = NowMs();
  int64_t result = 0;
  for (const auto& ts : tservers_) {
    if (ts->last_lease_refresh_ms) {
      result = std::max(result, now - ts->last_lease_refresh_ms);
    }
  }
  return MonoDelta::FromMilliseconds(result);
}

std::string SimStats::ToString() const {
  return YB_STRUCT_TO_STRING(
      heartbeats, heartbeat_failures, heartbeat_timeouts, full_reports_started,
      full_reports_completed, lease_refreshes, lease_refresh_failures, lease_losses,
      leader_changes, leader_stepdowns, unsupported_rpcs, backfill_rpcs, backfill_tablets_done,
      read_rpcs);
}

SimCluster::SimCluster(SimOptions options) : impl_(std::make_unique<Impl>(std::move(options))) {}

SimCluster::~SimCluster() = default;

Status SimCluster::Start() { return impl_->Start(); }

void SimCluster::Shutdown() { impl_->Shutdown(); }

size_t SimCluster::num_tservers() const { return impl_->num_tservers(); }

const std::string& SimCluster::permanent_uuid(size_t idx) const {
  return impl_->tserver(idx).uuid;
}

HostPort SimCluster::rpc_address(size_t idx) const { return impl_->tserver(idx).address; }

Result<size_t> SimCluster::IndexOf(const std::string& permanent_uuid) const {
  return impl_->IndexOf(permanent_uuid);
}

Status SimCluster::WaitForAllReported(MonoDelta timeout) {
  return WaitFor([this] {
    for (size_t i = 0; i != num_tservers(); ++i) {
      if (!HasCompletedFullReport(i)) {
        return false;
      }
    }
    return true;
  }, timeout, "All simulated tservers registered and sent a full report");
}

bool SimCluster::HasCompletedFullReport(size_t idx) const {
  return impl_->HasCompletedFullReport(idx);
}

void SimCluster::SetPaused(size_t idx, bool paused) { impl_->tserver(idx).paused = paused; }

void SimCluster::Restart(size_t idx) { impl_->Restart(idx); }

void SimCluster::SetHeartbeatRpcTimeout(MonoDelta timeout) {
  impl_->SetHeartbeatRpcTimeout(timeout);
}

std::vector<SimTabletView> SimCluster::Tablets() const { return impl_->Tablets(nullptr); }

std::vector<SimTabletView> SimCluster::TabletsOfTable(const std::string& table_id) const {
  return impl_->Tablets(&table_id);
}

size_t SimCluster::NumReplicas(size_t idx) const { return impl_->NumReplicas(idx); }

size_t SimCluster::NumLeaders(size_t idx) const { return impl_->NumLeaders(idx); }

SimStats SimCluster::Stats() const { return impl_->Stats(); }

std::vector<MonoDelta> SimCluster::TakeHeartbeatLatencies() {
  return impl_->TakeHeartbeatLatencies();
}

MonoDelta SimCluster::MaxLeaseAge() const { return impl_->MaxLeaseAge(); }

}  // namespace yb::tserver_sim
