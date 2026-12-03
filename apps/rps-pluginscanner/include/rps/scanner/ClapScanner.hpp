#pragma once

#include <rps/scanner/IPluginFormatScanner.hpp>
#include <string>

namespace rps::scanner {

class ClapScanner : public IPluginFormatScanner {
public:
    std::string getFormatName() const override { return "clap"; }
    bool canHandle(const boost::filesystem::path& pluginPath) const override;
    rps::ipc::ScanResult scan(const boost::filesystem::path& pluginPath, ProgressCallback progressCb) override;
    int32_t probeLatency(const boost::filesystem::path& pluginPath,
                         uint32_t sampleRate,
                         const ProgressCallback& progressCb,
                         const std::string& pluginUid = "",
                         std::string* outPluginName = nullptr) override;

private:
    rps::ipc::ScanResult scanInternal(const boost::filesystem::path& pluginPath,
                                      const ProgressCallback& progressCb,
                                      bool probeLatencyOnly,
                                      uint32_t sampleRate,
                                      const std::string& targetUid = "");
};

} // namespace rps::scanner
