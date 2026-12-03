#pragma once

#include <rps/scanner/IPluginFormatScanner.hpp>
#include <string>

namespace rps::scanner {

class AuScanner : public IPluginFormatScanner {
public:
    std::string getFormatName() const override { return "au"; }
    bool canHandle(const boost::filesystem::path& pluginPath) const override;
    rps::ipc::ScanResult scan(const boost::filesystem::path& pluginPath, ProgressCallback progressCb) override;
    int32_t probeLatency(const boost::filesystem::path& pluginPath,
                         uint32_t sampleRate,
                         const ProgressCallback& progressCb,
                         const std::string& pluginUid = "",
                         std::string* outPluginName = nullptr) override;
};

} // namespace rps::scanner
