#pragma once
#include <rps/engine/ScanEngine.hpp>
#include <rps/server/GuiSessionManager.hpp>
#include <rps/coordinator/Coordinator.hpp>
#include <rps.grpc.pb.h>
#include <grpcpp/grpcpp.h>
#include <mutex>
#include <atomic>
#include <chrono>
#include <unordered_map>
#include <utility>

namespace rps::server {

class RpsServiceImpl final : public rps::v1::RpsService::Service {
public:
    RpsServiceImpl(const std::string& dbPath, const std::string& scannerBin);

    grpc::Status StartScan(grpc::ServerContext* context,
                           const rps::v1::StartScanRequest* request,
                           grpc::ServerWriter<rps::v1::ScanEvent>* writer) override;

    grpc::Status StopScan(grpc::ServerContext* context,
                          const rps::v1::StopScanRequest* request,
                          rps::v1::StopScanResponse* response) override;

    grpc::Status GetStatus(grpc::ServerContext* context,
                           const rps::v1::GetStatusRequest* request,
                           rps::v1::GetStatusResponse* response) override;

    grpc::Status Shutdown(grpc::ServerContext* context,
                           const rps::v1::ShutdownRequest* request,
                           rps::v1::ShutdownResponse* response) override;

    grpc::Status ListPlugins(grpc::ServerContext* context,
                             const rps::v1::ListPluginsRequest* request,
                             rps::v1::ListPluginsResponse* response) override;

    grpc::Status OpenPluginGui(grpc::ServerContext* context,
                               const rps::v1::OpenPluginGuiRequest* request,
                               grpc::ServerWriter<rps::v1::PluginEvent>* writer) override;

    grpc::Status ClosePluginGui(grpc::ServerContext* context,
                                const rps::v1::ClosePluginGuiRequest* request,
                                rps::v1::ClosePluginGuiResponse* response) override;

    grpc::Status ShowPluginGui(grpc::ServerContext* context,
                               const rps::v1::ShowPluginGuiRequest* request,
                               rps::v1::ShowPluginGuiResponse* response) override;

    grpc::Status SetPluginGuiAlwaysOnTop(grpc::ServerContext* context,
                                         const rps::v1::SetPluginGuiAlwaysOnTopRequest* request,
                                         rps::v1::SetPluginGuiAlwaysOnTopResponse* response) override;

    grpc::Status ClosePluginSession(grpc::ServerContext* context,
                                    const rps::v1::ClosePluginSessionRequest* request,
                                    rps::v1::ClosePluginSessionResponse* response) override;

    grpc::Status GetPluginState(grpc::ServerContext* context,
                                const rps::v1::GetPluginStateRequest* request,
                                rps::v1::GetPluginStateResponse* response) override;

    grpc::Status SetPluginState(grpc::ServerContext* context,
                                const rps::v1::SetPluginStateRequest* request,
                                rps::v1::SetPluginStateResponse* response) override;

    grpc::Status LoadPreset(grpc::ServerContext* context,
                            const rps::v1::LoadPresetRequest* request,
                            rps::v1::LoadPresetResponse* response) override;

    grpc::Status StreamAudio(grpc::ServerContext* context,
                             grpc::ServerReaderWriter<rps::v1::AudioOutputBlock,
                                                     rps::v1::AudioInputBlock>* stream) override;

    grpc::Status ListAudioDevices(grpc::ServerContext* context,
                                  const rps::v1::ListAudioDevicesRequest* request,
                                  rps::v1::ListAudioDevicesResponse* response) override;

    // -- Graph lifecycle (Phase 8) --

    grpc::Status CreateGraph(grpc::ServerContext* context,
                             const rps::v1::CreateGraphRequest* request,
                             rps::v1::CreateGraphResponse* response) override;

    grpc::Status DestroyGraph(grpc::ServerContext* context,
                              const rps::v1::DestroyGraphRequest* request,
                              rps::v1::DestroyGraphResponse* response) override;

    grpc::Status AddNode(grpc::ServerContext* context,
                         const rps::v1::AddNodeRequest* request,
                         rps::v1::AddNodeResponse* response) override;

    grpc::Status ConnectNodes(grpc::ServerContext* context,
                              const rps::v1::ConnectNodesRequest* request,
                              rps::v1::ConnectNodesResponse* response) override;

    grpc::Status ValidateGraph(grpc::ServerContext* context,
                               const rps::v1::ValidateGraphRequest* request,
                               rps::v1::ValidateGraphResponse* response) override;

    grpc::Status ActivateGraph(grpc::ServerContext* context,
                               const rps::v1::ActivateGraphRequest* request,
                               rps::v1::ActivateGraphResponse* response) override;

    grpc::Status DeactivateGraph(grpc::ServerContext* context,
                                 const rps::v1::DeactivateGraphRequest* request,
                                 rps::v1::DeactivateGraphResponse* response) override;

    grpc::Status GetGraphInfo(grpc::ServerContext* context,
                              const rps::v1::GetGraphInfoRequest* request,
                              rps::v1::GetGraphInfoResponse* response) override;

    grpc::Status ListGraphs(grpc::ServerContext* context,
                            const rps::v1::ListGraphsRequest* request,
                            rps::v1::ListGraphsResponse* response) override;

    // -- Chain convenience (Phase 8) --

    grpc::Status CreateChain(grpc::ServerContext* context,
                             const rps::v1::CreateChainRequest* request,
                             rps::v1::CreateChainResponse* response) override;

    grpc::Status DestroyChain(grpc::ServerContext* context,
                              const rps::v1::DestroyChainRequest* request,
                              rps::v1::DestroyChainResponse* response) override;

    // -- Graph detail & mutation (Phase 11) --

    grpc::Status GetGraphDetail(grpc::ServerContext* context,
                                const rps::v1::GetGraphDetailRequest* request,
                                rps::v1::GetGraphDetailResponse* response) override;

    grpc::Status RemoveNode(grpc::ServerContext* context,
                            const rps::v1::RemoveNodeRequest* request,
                            rps::v1::RemoveNodeResponse* response) override;

    grpc::Status DisconnectNodes(grpc::ServerContext* context,
                                 const rps::v1::DisconnectNodesRequest* request,
                                 rps::v1::DisconnectNodesResponse* response) override;

    grpc::Status OpenGraphNodeGui(grpc::ServerContext* context,
                                  const rps::v1::OpenGraphNodeGuiRequest* request,
                                  grpc::ServerWriter<rps::v1::PluginEvent>* writer) override;

    grpc::Status CloseGraphNodeGui(grpc::ServerContext* context,
                                   const rps::v1::CloseGraphNodeGuiRequest* request,
                                   rps::v1::CloseGraphNodeGuiResponse* response) override;

    grpc::Status SetGraphNodeGuiAlwaysOnTop(grpc::ServerContext* context,
                                            const rps::v1::SetGraphNodeGuiAlwaysOnTopRequest* request,
                                            rps::v1::SetGraphNodeGuiAlwaysOnTopResponse* response) override;

    grpc::Status GetGraphNodeState(grpc::ServerContext* context,
                                   const rps::v1::GetGraphNodeStateRequest* request,
                                   rps::v1::GetPluginStateResponse* response) override;

    grpc::Status SetGraphNodeState(grpc::ServerContext* context,
                                   const rps::v1::SetGraphNodeStateRequest* request,
                                   rps::v1::SetPluginStateResponse* response) override;

    grpc::Status LoadGraphNodePreset(grpc::ServerContext* context,
                                     const rps::v1::LoadGraphNodePresetRequest* request,
                                     rps::v1::LoadPresetResponse* response) override;

    grpc::Status GetGraphNodeParameters(grpc::ServerContext* context,
                                        const rps::v1::GetGraphNodeParametersRequest* request,
                                        rps::v1::ParameterList* response) override;

    grpc::Status GetGraphNodePresets(grpc::ServerContext* context,
                                     const rps::v1::GetGraphNodePresetsRequest* request,
                                     rps::v1::PresetList* response) override;

    grpc::Status SaveGraph(grpc::ServerContext* context,
                           const rps::v1::SaveGraphRequest* request,
                           rps::v1::SaveGraphResponse* response) override;

    grpc::Status LoadGraph(grpc::ServerContext* context,
                           const rps::v1::LoadGraphRequest* request,
                           rps::v1::LoadGraphResponse* response) override;

    grpc::Status SwapGraphLive(grpc::ServerContext* context,
                               const rps::v1::SwapGraphLiveRequest* request,
                               rps::v1::SwapGraphLiveResponse* response) override;

    grpc::Status SetNodeGain(grpc::ServerContext* context,
                             const rps::v1::SetNodeGainRequest* request,
                             rps::v1::SetNodeGainResponse* response) override;

    grpc::Status SetNodeBypass(grpc::ServerContext* context,
                               const rps::v1::SetNodeBypassRequest* request,
                               rps::v1::SetNodeBypassResponse* response) override;

    grpc::Status SetNodeDelta(grpc::ServerContext* context,
                              const rps::v1::SetNodeDeltaRequest* request,
                              rps::v1::SetNodeDeltaResponse* response) override;

    grpc::Status SetNodeDelay(grpc::ServerContext* context,
                              const rps::v1::SetNodeDelayRequest* request,
                              rps::v1::SetNodeDelayResponse* response) override;

    grpc::Status SetNodeMixerGains(grpc::ServerContext* context,
                                   const rps::v1::SetNodeMixerGainsRequest* request,
                                   rps::v1::SetNodeMixerGainsResponse* response) override;

    grpc::Status InsertNodeOnEdge(grpc::ServerContext* context,
                                  const rps::v1::InsertNodeOnEdgeRequest* request,
                                  rps::v1::InsertNodeOnEdgeResponse* response) override;

    grpc::Status WatchGraphEvents(grpc::ServerContext* context,
                                  const rps::v1::WatchGraphEventsRequest* request,
                                  grpc::ServerWriter<rps::v1::GraphEvent>* writer) override;

    grpc::Status RestartGraphSlice(grpc::ServerContext* context,
                                   const rps::v1::RestartGraphSliceRequest* request,
                                   rps::v1::RestartGraphSliceResponse* response) override;

    // Called by main to set the server pointer for shutdown
    void setServer(grpc::Server* server);

    // Stop the current scan immediately (kills scanner children).
    // Safe to call from a signal handler context.
    void stopScan();

private:
    void recordLearnedLatency(const std::string& pluginPath,
                              const std::string& pluginUid,
                              uint32_t latencySamples,
                              uint32_t sampleRate);

    rps::engine::ScanEngine m_engine;
    GuiSessionManager m_guiManager;
    rps::coordinator::Coordinator m_coordinator;
    std::string m_dbPath;
    std::string m_scannerBin;
    std::chrono::steady_clock::time_point m_startTime;
    std::mutex m_latencyCacheMutex;
    std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> m_persistedLatency;
    grpc::Server* m_server = nullptr;
    std::mutex m_serverMutex;
};

} // namespace rps::server
