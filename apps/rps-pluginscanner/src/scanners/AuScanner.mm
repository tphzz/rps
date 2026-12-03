#include <rps/scanner/AuScanner.hpp>
#include <rps/core/AuMetadataUtils.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include <boost/filesystem.hpp>

#ifdef __APPLE__
#include <dlfcn.h>
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <AudioToolbox/AudioToolbox.h>
#endif

extern bool g_verbose;

namespace rps::scanner {

#ifdef __APPLE__
namespace {

namespace au_util = rps::core::au;

struct ParsedAuComponent {
    uint32_t type = 0;
    uint32_t subtype = 0;
    uint32_t manufacturer = 0;
    uint32_t version = 0;
    bool     hasPlistVersion = false;
    uint32_t flags = 0;
    std::string typeStr;
    std::string subtypeStr;
    std::string manufacturerStr;
    std::string uid;
    std::string fullName;
    std::string vendor;
    std::string name;
    std::string versionStr;
    std::string category;
    std::string description;
    std::string factoryFunction;
    bool isAuv3Extension = false;
};

struct ScannedAuComponent {
    ParsedAuComponent meta;
    uint32_t numInputs = 0;
    uint32_t numOutputs = 0;
    int32_t  latencySamples = -1;
    uint32_t latencySampleRate = 0;
    std::string scanMethod = "plist";
    std::string registrationMode = "unregistered";
    std::vector<rps::ipc::ParameterInfo> parameters;
};

NSString* safeGetNSString(id obj) {
    if (!obj || obj == [NSNull null]) return nil;
    if ([obj isKindOfClass:[NSString class]]) return static_cast<NSString*>(obj);
    if ([obj respondsToSelector:@selector(stringValue)]) return [obj stringValue];
    return [obj description];
}

std::string nsStringToUtf8(NSString* str) {
    if (!str) return {};
    const char* utf8 = [str UTF8String];
    return utf8 ? std::string(utf8) : std::string{};
}

/// Extract a FourCC uint32_t from an Info.plist value (NSNumber or NSString).
/// Preserves MacRoman single-byte encodings (e.g. `©` = 0xA9) and falls back to
/// base-10 / 0x-hex integer parsing via rps::core::au::parseAuFourCC().
std::optional<uint32_t> extractFourCCFromPlistValue(id val) {
    if (!val || val == [NSNull null]) return std::nullopt;

    if ([val isKindOfClass:[NSNumber class]]) {
        NSNumber* num = static_cast<NSNumber*>(val);
        // Handle negative signed 32-bit integers stored in plists without UB
        long long raw = [num longLongValue];
        if (raw >= 0 && raw <= 0xFFFFFFFFLL) {
            return static_cast<uint32_t>(raw);
        }
        if (raw < 0 && raw >= -2147483648LL) {
            return static_cast<uint32_t>(static_cast<int32_t>(raw));
        }
        std::string s = nsStringToUtf8([num stringValue]);
        return au_util::parseAuFourCC(s, /*preferNumeric=*/true);
    }

    if ([val isKindOfClass:[NSString class]]) {
        NSString* str = static_cast<NSString*>(val);
        // Prefer MacRoman byte encoding for 4-character OSTypes (e.g. '©123')
        NSData* macRoman = [str dataUsingEncoding:NSMacOSRomanStringEncoding];
        if (macRoman && [macRoman length] == 4) {
            std::string_view rawBytes(
                static_cast<const char*>([macRoman bytes]),
                static_cast<size_t>([macRoman length]));
            if (auto parsed = au_util::parseAuFourCC(rawBytes, /*preferNumeric=*/false)) {
                return parsed;
            }
        }
        // Fallback: UTF-8 string (handles 4-char ASCII, decimal strings, and 0x-hex strings)
        std::string utf8 = nsStringToUtf8(str);
        return au_util::parseAuFourCC(utf8, /*preferNumeric=*/false);
    }

    std::string desc = nsStringToUtf8(safeGetNSString(val));
    return au_util::parseAuFourCC(desc, /*preferNumeric=*/false);
}

bool iequalsAscii(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

/// Extract all valid audio component descriptors from an AUv2 .component or AUv3 .appex bundle.
std::vector<ParsedAuComponent> extractBundleComponents(
    NSBundle* bundle,
    const boost::filesystem::path& pluginPath,
    const std::function<void(const std::string&)>& logStage) {

    std::vector<ParsedAuComponent> components;
    NSDictionary* infoDict = [bundle infoDictionary];
    if (!infoDict || ![infoDict isKindOfClass:[NSDictionary class]]) {
        throw std::runtime_error("No valid Info.plist found in bundle.");
    }

    bool isAuv3 = false;
    id rawArray = infoDict[@"AudioComponents"];
    if (!rawArray || ![rawArray isKindOfClass:[NSArray class]] ||
        [static_cast<NSArray*>(rawArray) count] == 0) {
        // Check AUv3 App Extension (.appex) layout: NSExtension -> NSExtensionAttributes -> AudioComponents
        id nsExt = infoDict[@"NSExtension"];
        if (nsExt && [nsExt isKindOfClass:[NSDictionary class]]) {
            id extAttrs = static_cast<NSDictionary*>(nsExt)[@"NSExtensionAttributes"];
            if (extAttrs && [extAttrs isKindOfClass:[NSDictionary class]]) {
                id extComps = static_cast<NSDictionary*>(extAttrs)[@"AudioComponents"];
                if (extComps && [extComps isKindOfClass:[NSArray class]] &&
                    [static_cast<NSArray*>(extComps) count] > 0) {
                    rawArray = extComps;
                    isAuv3 = true;
                }
            }
        }
    }

    if (!rawArray || ![rawArray isKindOfClass:[NSArray class]] ||
        [static_cast<NSArray*>(rawArray) count] == 0) {
        logStage("No AudioComponents array found in Info.plist - skipping.");
        throw std::runtime_error("SKIP: No AudioComponents array found in Info.plist.");
    }

    const std::string fallbackStem = pluginPath.stem().string();
    NSString* bundleVersionNs = safeGetNSString(infoDict[@"CFBundleShortVersionString"]);
    if (!bundleVersionNs || [bundleVersionNs length] == 0) {
        bundleVersionNs = safeGetNSString(infoDict[@"CFBundleVersion"]);
    }
    const std::string bundleVersionFallback = nsStringToUtf8(bundleVersionNs);

    NSArray* audioComponents = static_cast<NSArray*>(rawArray);
    for (id item in audioComponents) {
        if (![item isKindOfClass:[NSDictionary class]]) {
            continue;
        }
        NSDictionary* compDict = static_cast<NSDictionary*>(item);

        auto typeOpt = extractFourCCFromPlistValue(compDict[@"type"]);
        auto subtypeOpt = extractFourCCFromPlistValue(compDict[@"subtype"]);
        auto manufOpt = extractFourCCFromPlistValue(compDict[@"manufacturer"]);

        if (!typeOpt || !subtypeOpt || !manufOpt) {
            logStage("Skipping AudioComponents entry with invalid/missing FourCC.");
            continue;
        }

        if (!au_util::isAuScanRelevantType(*typeOpt)) {
            logStage("Skipping non-audio component type '" + au_util::formatAuFourCC(*typeOpt) + "'.");
            continue;
        }

        ParsedAuComponent pc;
        pc.type = *typeOpt;
        pc.subtype = *subtypeOpt;
        pc.manufacturer = *manufOpt;
        pc.typeStr = au_util::formatAuFourCC(pc.type);
        pc.subtypeStr = au_util::formatAuFourCC(pc.subtype);
        pc.manufacturerStr = au_util::formatAuFourCC(pc.manufacturer);
        pc.uid = au_util::makeAuComponentUid(pc.type, pc.subtype, pc.manufacturer);
        pc.category = au_util::auCategoryFromType(pc.type);
        pc.isAuv3Extension = isAuv3;

        pc.fullName = nsStringToUtf8(safeGetNSString(compDict[@"name"]));
        auto split = au_util::splitAuComponentName(pc.fullName, fallbackStem);
        pc.vendor = std::move(split.vendor);
        pc.name = std::move(split.name);

        pc.description = nsStringToUtf8(safeGetNSString(compDict[@"description"]));
        pc.factoryFunction = nsStringToUtf8(safeGetNSString(compDict[@"factoryFunction"]));

        if (id verVal = compDict[@"version"]) {
            if ([verVal isKindOfClass:[NSNumber class]]) {
                pc.version = [static_cast<NSNumber*>(verVal) unsignedIntValue];
                pc.hasPlistVersion = true;
                pc.versionStr = au_util::formatAuVersion(pc.version);
            } else {
                std::string rawVer = nsStringToUtf8(safeGetNSString(verVal));
                if (auto parsedVer = au_util::parseAuVersion(rawVer)) {
                    pc.version = *parsedVer;
                    pc.hasPlistVersion = true;
                    pc.versionStr = au_util::formatAuVersion(pc.version);
                } else if (!rawVer.empty()) {
                    pc.versionStr = rawVer;
                }
            }
        }
        if (pc.versionStr.empty()) {
            pc.versionStr = !bundleVersionFallback.empty() ? bundleVersionFallback : "1.0.0";
        }

        if (id sandboxSafe = compDict[@"sandboxSafe"];
            sandboxSafe && [sandboxSafe respondsToSelector:@selector(boolValue)] &&
            [sandboxSafe boolValue]) {
            pc.flags |= kAudioComponentFlag_SandboxSafe;
        }

        components.push_back(std::move(pc));
    }

    if (components.empty()) {
        logStage("AudioComponents array contained no valid audio components - skipping.");
        throw std::runtime_error("SKIP: No valid audio components in AudioComponents array.");
    }

    return components;
}

/// Resolve a factory symbol from the bundle's Mach-O executable and register the component
/// in-process inside this short-lived worker using AudioComponentRegister().
AudioComponent tryDynamicRegisterComponent(
    NSBundle* bundle,
    const boost::filesystem::path& pluginPath,
    const ParsedAuComponent& pc,
    const AudioComponentDescription& desc,
    const std::function<void(const std::string&)>& logStage) {

    if (pc.isAuv3Extension) {
        logStage("AUv3 app extension '" + pc.uid + "' is not registered with PlugInKit; skipping dynamic AudioComponentRegister.");
        return nullptr;
    }

    if (pc.factoryFunction.empty()) {
        logStage("No factoryFunction specified in Info.plist for '" + pc.uid + "' — cannot dynamically register.");
        return nullptr;
    }

    void* symPtr = nullptr;

    // 1. Try CFBundleGetFunctionPointerForName (handles bundled executables and frameworks cleanly)
    NSString* bundlePathNs = [NSString stringWithUTF8String:pluginPath.string().c_str()];
    NSString* fnNameNs = [NSString stringWithUTF8String:pc.factoryFunction.c_str()];
    if (bundlePathNs && fnNameNs) {
        CFURLRef bundleUrl = CFURLCreateWithFileSystemPath(
            kCFAllocatorDefault,
            (CFStringRef)bundlePathNs,
            kCFURLPOSIXPathStyle,
            true);
        if (bundleUrl) {
            // Note: intentionally keep cfBundle loaded for the lifetime of this short-lived worker
            // process (mirrors Vst3Scanner/ClapScanner — avoids crash-on-unload in third-party plugins).
            CFBundleRef cfBundle = CFBundleCreate(kCFAllocatorDefault, bundleUrl);
            CFRelease(bundleUrl);
            if (cfBundle) {
                symPtr = CFBundleGetFunctionPointerForName(cfBundle, (CFStringRef)fnNameNs);
            }
        }
    }

    // 2. Fallback: dlopen(executablePath) + dlsym
    if (!symPtr) {
        NSString* execPathNs = [bundle executablePath];
        if (execPathNs && [execPathNs length] > 0) {
            const char* execPath = [execPathNs UTF8String];
            if (execPath) {
                void* handle = dlopen(execPath, RTLD_LAZY | RTLD_LOCAL);
                if (handle) {
                    symPtr = dlsym(handle, pc.factoryFunction.c_str());
                } else {
                    const char* dlErr = dlerror();
                    logStage("dlopen failed for '" + std::string(execPath) + "': " +
                             std::string(dlErr ? dlErr : "unknown error"));
                }
            }
        }
    }

    if (!symPtr) {
        logStage("Could not resolve factoryFunction symbol '" + pc.factoryFunction +
                 "' for component '" + pc.uid + "'.");
        return nullptr;
    }

    AudioComponentFactoryFunction factoryFn = nullptr;
    static_assert(sizeof(factoryFn) == sizeof(symPtr));
    std::memcpy(&factoryFn, &symPtr, sizeof(factoryFn));

    std::string regName = !pc.fullName.empty() ? pc.fullName : (pc.vendor + ": " + pc.name);
    NSString* regNameNs = [NSString stringWithUTF8String:regName.c_str()];
    CFStringRef cfRegName = regNameNs ? (CFStringRef)regNameNs : CFSTR("AudioUnit");

    AudioComponentDescription regDesc = desc;
    regDesc.componentFlags = 0;
    regDesc.componentFlagsMask = 0;

    AudioComponent registered = AudioComponentRegister(
        &regDesc,
        cfRegName,
        pc.hasPlistVersion ? pc.version : 0x00010000u,
        factoryFn);

    if (registered) {
        logStage("Dynamically registered unregistered AU component '" + pc.uid +
                 "' via factoryFunction '" + pc.factoryFunction + "'.");
    } else {
        logStage("AudioComponentRegister returned null for '" + pc.uid + "'.");
    }
    return registered;
}

/// Resolve an AudioComponent via system registry first, then dynamic in-process registration.
AudioComponent resolveAudioComponent(
    NSBundle* bundle,
    const boost::filesystem::path& pluginPath,
    const ParsedAuComponent& pc,
    std::string& outRegMode,
    const std::function<void(const std::string&)>& logStage) {

    AudioComponentDescription desc = {};
    desc.componentType = pc.type;
    desc.componentSubType = pc.subtype;
    desc.componentManufacturer = pc.manufacturer;
    desc.componentFlags = 0;
    desc.componentFlagsMask = 0;

    AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
    if (comp) {
        outRegMode = "system";
        return comp;
    }

    comp = tryDynamicRegisterComponent(bundle, pluginPath, pc, desc, logStage);
    if (comp) {
        outRegMode = "dynamic";
        return comp;
    }

    outRegMode = "unregistered";
    return nullptr;
}

/// Query total channel counts for Input and Output scopes, using StreamFormat first
/// and falling back cleanly to kAudioUnitProperty_SupportedNumChannels when needed.
void queryAudioUnitChannelCounts(AudioUnit au,
                                 uint32_t componentType,
                                 uint32_t& outInputs,
                                 uint32_t& outOutputs,
                                 uint32_t& outInBuses,
                                 uint32_t& outOutBuses,
                                 double& outSampleRate) {
    outInputs = 0;
    outOutputs = 0;
    outInBuses = 0;
    outOutBuses = 0;
    outSampleRate = 48000.0;

    UInt32 rawInBuses = 0;
    UInt32 size = sizeof(rawInBuses);
    bool haveInBusCount =
        (AudioUnitGetProperty(au, kAudioUnitProperty_ElementCount, kAudioUnitScope_Input, 0, &rawInBuses, &size) == noErr);
    if (haveInBusCount) {
        outInBuses = std::min<uint32_t>(rawInBuses, au_util::kMaxAuBusesPerScope);
    }

    UInt32 rawOutBuses = 0;
    size = sizeof(rawOutBuses);
    bool haveOutBusCount =
        (AudioUnitGetProperty(au, kAudioUnitProperty_ElementCount, kAudioUnitScope_Output, 0, &rawOutBuses, &size) == noErr);
    if (haveOutBusCount) {
        outOutBuses = std::min<uint32_t>(rawOutBuses, au_util::kMaxAuBusesPerScope);
    }

    bool anyInFormatOk = false;
    for (uint32_t b = 0; b < outInBuses; ++b) {
        AudioStreamBasicDescription fmt = {};
        UInt32 fmtSize = sizeof(fmt);
        if (AudioUnitGetProperty(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, b, &fmt, &fmtSize) == noErr &&
            fmt.mChannelsPerFrame > 0) {
            outInputs += fmt.mChannelsPerFrame;
            anyInFormatOk = true;
            if (fmt.mSampleRate > 0.0) {
                outSampleRate = fmt.mSampleRate;
            }
        }
    }

    bool anyOutFormatOk = false;
    for (uint32_t b = 0; b < outOutBuses; ++b) {
        AudioStreamBasicDescription fmt = {};
        UInt32 fmtSize = sizeof(fmt);
        if (AudioUnitGetProperty(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, b, &fmt, &fmtSize) == noErr &&
            fmt.mChannelsPerFrame > 0) {
            outOutputs += fmt.mChannelsPerFrame;
            anyOutFormatOk = true;
            if (fmt.mSampleRate > 0.0) {
                outSampleRate = fmt.mSampleRate;
            }
        }
    }

    // Fallback to kAudioUnitProperty_SupportedNumChannels if StreamFormat failed or reported 0
    const bool needInFallback = (outInBuses > 0 && !anyInFormatOk && componentType != au_util::kAuTypeMusicDevice &&
                                 componentType != au_util::kAuTypeGenerator);
    const bool needOutFallback = (outOutBuses > 0 && !anyOutFormatOk);
    if (needInFallback || needOutFallback) {
        UInt32 infoSize = 0;
        if (AudioUnitGetPropertyInfo(au, kAudioUnitProperty_SupportedNumChannels, kAudioUnitScope_Global, 0,
                                     &infoSize, nullptr) == noErr &&
            infoSize >= sizeof(AUChannelInfo)) {
            const size_t count = std::min<size_t>(infoSize / sizeof(AUChannelInfo), 64);
            std::vector<AUChannelInfo> infos(count);
            UInt32 readSize = static_cast<UInt32>(count * sizeof(AUChannelInfo));
            if (AudioUnitGetProperty(au, kAudioUnitProperty_SupportedNumChannels, kAudioUnitScope_Global, 0,
                                     infos.data(), &readSize) == noErr) {
                const size_t actual = readSize / sizeof(AUChannelInfo);
                uint32_t bestIn = 0;
                uint32_t bestOut = 0;
                for (size_t i = 0; i < actual; ++i) {
                    const SInt16 ci = infos[i].inChannels;
                    const SInt16 co = infos[i].outChannels;
                    // Negative values are wildcards (-1 = any matching count, -2 = any independent count)
                    const uint32_t effIn = (ci > 0) ? static_cast<uint32_t>(ci)
                                                    : (ci < 0 ? 2u : 0u);
                    const uint32_t effOut = (co > 0) ? static_cast<uint32_t>(co)
                                                     : (co < 0 ? 2u : 0u);
                    if (effIn == 2 && effOut == 2) {
                        bestIn = 2;
                        bestOut = 2;
                        break;
                    }
                    bestIn = std::max(bestIn, effIn);
                    bestOut = std::max(bestOut, effOut);
                }
                if (needInFallback && bestIn > 0) outInputs = bestIn;
                if (needOutFallback && bestOut > 0) outOutputs = bestOut;
            }
        }
    }

    // Final conservative fallback if buses exist but neither StreamFormat nor SupportedNumChannels succeeded
    if (needInFallback && outInputs == 0) {
        outInputs = outInBuses * 2;
    }
    if (needOutFallback && outOutputs == 0) {
        outOutputs = outOutBuses * 2;
    }
}

/// Extract parameters across Global, Input, and Output scopes with deduplication,
/// safety bounds, @try/@catch isolation, and proper CFNameRelease memory semantics.
void extractScopedParameters(AudioUnit au,
                             uint32_t inBusCount,
                             uint32_t outBusCount,
                             const std::string& componentPrefix,
                             std::vector<rps::ipc::ParameterInfo>& outParams,
                             const std::function<void(const std::string&)>& logStage) {
    // Deduplication key: (scopeCode << 48) | (busIndex << 32) | paramID
    std::unordered_set<uint64_t> seenKeys;

    auto extractScope = [&](AudioUnitScope caScope,
                            au_util::AuParamScope scopeEnum,
                            uint32_t busCount) {
        const uint32_t clampedBuses = (scopeEnum == au_util::AuParamScope::Global)
            ? 1u
            : std::min<uint32_t>(busCount, au_util::kMaxAuBusesPerScope);

        for (uint32_t busIdx = 0; busIdx < clampedBuses; ++busIdx) {
            UInt32 paramListSize = 0;
            if (AudioUnitGetPropertyInfo(au, kAudioUnitProperty_ParameterList,
                                         caScope, busIdx, &paramListSize, nullptr) != noErr ||
                paramListSize < sizeof(AudioUnitParameterID)) {
                continue;
            }

            size_t numParams = paramListSize / sizeof(AudioUnitParameterID);
            if (numParams > au_util::kMaxAuParamsPerElement) {
                logStage("Clamping parameter count from " + std::to_string(numParams) +
                         " to " + std::to_string(au_util::kMaxAuParamsPerElement));
                numParams = au_util::kMaxAuParamsPerElement;
            }

            std::vector<AudioUnitParameterID> paramIDs(numParams);
            UInt32 readSize = static_cast<UInt32>(numParams * sizeof(AudioUnitParameterID));
            if (AudioUnitGetProperty(au, kAudioUnitProperty_ParameterList,
                                     caScope, busIdx, paramIDs.data(), &readSize) != noErr) {
                continue;
            }

            const size_t actualCount = std::min<size_t>(readSize / sizeof(AudioUnitParameterID), numParams);
            for (size_t i = 0; i < actualCount; ++i) {
                const AudioUnitParameterID pid = paramIDs[i];
                const uint64_t dedupKey =
                    (static_cast<uint64_t>(static_cast<uint8_t>(scopeEnum)) << 48) |
                    (static_cast<uint64_t>(busIdx) << 32) |
                    static_cast<uint64_t>(pid);
                if (!seenKeys.insert(dedupKey).second) {
                    continue;
                }

                // Per CoreAudio docs, kAudioUnitProperty_ParameterInfo takes (scope, paramID)
                AudioUnitParameterInfo paramInfo = {};
                UInt32 infoSize = sizeof(paramInfo);
                if (AudioUnitGetProperty(au, kAudioUnitProperty_ParameterInfo,
                                         caScope, pid, &paramInfo, &infoSize) != noErr) {
                    continue;
                }

                std::string rawName;
                if ((paramInfo.flags & kAudioUnitParameterFlag_HasCFNameString) && paramInfo.cfNameString) {
                    @try {
                        const char* utf8 = [(NSString*)paramInfo.cfNameString UTF8String];
                        rawName = (utf8 && utf8[0] != '\0') ? std::string(utf8) : ("Param " + std::to_string(pid));
                    } @catch (...) {
                        rawName = "Param " + std::to_string(pid);
                    }
                    // Release cfNameString strictly if and only if CFNameRelease flag is set
                    if (paramInfo.flags & kAudioUnitParameterFlag_CFNameRelease) {
                        CFRelease(paramInfo.cfNameString);
                    }
                } else if (paramInfo.name[0] != '\0') {
                    // Guard against non-null-terminated fixed 52-byte char array
                    size_t len = 0;
                    while (len < sizeof(paramInfo.name) && paramInfo.name[len] != '\0') {
                        ++len;
                    }
                    rawName.assign(paramInfo.name, len);
                } else {
                    rawName = "Param " + std::to_string(pid);
                }

                std::string formattedName = au_util::formatScopedAuParamName(
                    scopeEnum, busIdx, clampedBuses, rawName);
                if (!componentPrefix.empty()) {
                    formattedName = "[" + componentPrefix + "] " + formattedName;
                }

                outParams.push_back({
                    static_cast<uint32_t>(pid),
                    std::move(formattedName),
                    static_cast<double>(paramInfo.defaultValue),
                });
            }
        }
    };

    extractScope(kAudioUnitScope_Global, au_util::AuParamScope::Global, 1);
    extractScope(kAudioUnitScope_Input, au_util::AuParamScope::Input, inBusCount);
    extractScope(kAudioUnitScope_Output, au_util::AuParamScope::Output, outBusCount);
}

/// Best-effort read of kAudioUnitProperty_Latency (in seconds) converted to integer samples.
int32_t readAudioUnitLatencySamples(AudioUnit au, double sampleRate) {
    Float64 latencySeconds = 0.0;
    UInt32 latSize = sizeof(latencySeconds);
    if (AudioUnitGetProperty(au, kAudioUnitProperty_Latency,
                             kAudioUnitScope_Global, 0,
                             &latencySeconds, &latSize) != noErr) {
        return -1;
    }
    if (!std::isfinite(latencySeconds) || latencySeconds < 0.0) {
        return -1;
    }
    const double sr = (std::isfinite(sampleRate) && sampleRate > 0.0) ? sampleRate : 48000.0;
    const double samples = latencySeconds * sr;
    if (!std::isfinite(samples) || samples < 0.0 || samples > 10000000.0) {
        return -1;
    }
    return static_cast<int32_t>(std::llround(samples));
}

} // namespace
#endif // __APPLE__

bool AuScanner::canHandle(const boost::filesystem::path& pluginPath) const {
#ifdef __APPLE__
    std::string ext = pluginPath.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return (ext == ".component" || ext == ".app" || ext == ".appex") &&
           boost::filesystem::is_directory(pluginPath);
#else
    (void)pluginPath;
    return false;
#endif
}

rps::ipc::ScanResult AuScanner::scan(const boost::filesystem::path& pluginPath,
                                     ProgressCallback progressCb) {
    rps::ipc::ScanResult result;
    result.format = "au";

#ifdef __APPLE__
    auto logStage = [&](const std::string& stage) {
        if (g_verbose) {
            std::cerr << "[au] " << pluginPath.filename().string() << ": " << stage << std::endl;
        }
    };

    progressCb(10, "Loading bundle...");

    @autoreleasepool {
        @try {
            NSString* bundlePath = [NSString stringWithUTF8String:pluginPath.string().c_str()];
            NSBundle* bundle = bundlePath ? [NSBundle bundleWithPath:bundlePath] : nil;
            if (!bundle) {
                throw std::runtime_error("Failed to load NSBundle from path: " + pluginPath.string());
            }

            progressCb(20, "Reading Info.plist...");
            auto parsedComponents = extractBundleComponents(bundle, pluginPath, logStage);
            const bool multiComponent = parsedComponents.size() > 1;
            logStage("Found " + std::to_string(parsedComponents.size()) + " audio component(s) in bundle.");

            std::vector<ScannedAuComponent> scanned;
            scanned.reserve(parsedComponents.size());

            for (size_t idx = 0; idx < parsedComponents.size(); ++idx) {
                ScannedAuComponent item;
                item.meta = parsedComponents[idx];

                const int pctBase = 25 + static_cast<int>((idx * 65) / parsedComponents.size());
                progressCb(pctBase, "Resolving component " + std::to_string(idx + 1) + "/" +
                                    std::to_string(parsedComponents.size()) + "...");

                logStage("Component [" + std::to_string(idx) + "]: uid=" + item.meta.uid +
                         " name='" + item.meta.name + "' vendor='" + item.meta.vendor + "'");

                AudioComponent comp = resolveAudioComponent(
                    bundle, pluginPath, item.meta, item.registrationMode, logStage);

                if (comp) {
                    // Enrich version & display name from AudioComponent registry when available
                    UInt32 compVersion = 0;
                    if (AudioComponentGetVersion(comp, &compVersion) == noErr && compVersion != 0) {
                        item.meta.version = compVersion;
                        item.meta.versionStr = au_util::formatAuVersion(compVersion);
                    }
                    CFStringRef cfCompName = nullptr;
                    if (AudioComponentCopyName(comp, &cfCompName) == noErr && cfCompName) {
                        std::string regFullName = nsStringToUtf8((NSString*)cfCompName);
                        CFRelease(cfCompName);
                        if (!regFullName.empty()) {
                            auto split = au_util::splitAuComponentName(regFullName, item.meta.name);
                            if (item.meta.vendor == "Unknown Vendor" && !split.vendor.empty()) {
                                item.meta.vendor = split.vendor;
                            }
                            if (!split.name.empty()) {
                                item.meta.name = split.name;
                            }
                        }
                    }

                    AudioUnit au = nullptr;
                    OSStatus err = AudioComponentInstanceNew(comp, &au);
                    if (err == noErr && au) {
                        item.scanMethod = "audiounit";
                        uint32_t inBuses = 0;
                        uint32_t outBuses = 0;
                        double sampleRate = 48000.0;

                        @try {
                            queryAudioUnitChannelCounts(
                                au, item.meta.type,
                                item.numInputs, item.numOutputs,
                                inBuses, outBuses, sampleRate);

                            const int32_t lat = readAudioUnitLatencySamples(au, sampleRate);
                            if (lat >= 0) {
                                item.latencySamples = lat;
                                item.latencySampleRate = static_cast<uint32_t>(std::llround(sampleRate));
                            }

                            const std::string paramPrefix = multiComponent ? item.meta.name : "";
                            extractScopedParameters(au, inBuses, outBuses, paramPrefix, item.parameters, logStage);
                            logStage("Component [" + std::to_string(idx) + "]: " +
                                     std::to_string(item.numInputs) + " in / " +
                                     std::to_string(item.numOutputs) + " out, " +
                                     std::to_string(item.parameters.size()) + " params, latency=" +
                                     std::to_string(item.latencySamples) + " smp (" + item.registrationMode + ")");
                        } @catch (NSException* innerEx) {
                            logStage("Non-fatal Cocoa exception inspecting AudioUnit '" + item.meta.uid +
                                     "': " + nsStringToUtf8(innerEx.reason));
                        }

                        // Intentionally skip AudioComponentInstanceDispose(au) on short-lived worker exit
                        // to prevent teardown crashes in buggy third-party AU plugins.
                    } else {
                        logStage("AudioComponentInstanceNew failed for '" + item.meta.uid +
                                 "' (err=" + std::to_string(err) + ") -> fallback to plist metadata.");
                        item.scanMethod = "plist";
                    }
                } else {
                    logStage("AudioComponent unresolved for '" + item.meta.uid + "' -> fallback to plist metadata.");
                    item.scanMethod = "plist";
                }

                scanned.push_back(std::move(item));
            }

            // Populate primary ScanResult fields from the first valid audio component
            const auto& primary = scanned.front();
            result.name = primary.meta.name;
            result.vendor = primary.meta.vendor;
            result.version = primary.meta.versionStr;
            result.uid = primary.meta.uid;
            result.category = primary.meta.category;
            result.description = primary.meta.description;
            result.numInputs = primary.numInputs;
            result.numOutputs = primary.numOutputs;
            result.latencySamples = primary.latencySamples;
            result.latencySampleRate = primary.latencySampleRate;
            result.scanMethod = primary.scanMethod;

            // Backward-compatible top-level extraData keys
            result.extraData["au_type"] = primary.meta.typeStr;
            result.extraData["au_subtype"] = primary.meta.subtypeStr;
            result.extraData["au_manufacturer"] = primary.meta.manufacturerStr;
            result.extraData["au_type_num"] = std::to_string(primary.meta.type);
            result.extraData["au_subtype_num"] = std::to_string(primary.meta.subtype);
            result.extraData["au_manufacturer_num"] = std::to_string(primary.meta.manufacturer);
            result.extraData["au_flags"] = std::to_string(primary.meta.flags);
            result.extraData["au_registration_mode"] = primary.registrationMode;

            // Multi-component expansion payload consumed by DatabaseManager::upsertAuPlugins()
            result.extraData["au_component_count"] = std::to_string(scanned.size());
            for (size_t i = 0; i < scanned.size(); ++i) {
                const auto& sc = scanned[i];
                const std::string pfx = "au_c" + std::to_string(i) + "_";
                result.extraData[pfx + "name"] = sc.meta.name;
                result.extraData[pfx + "uid"] = sc.meta.uid;
                result.extraData[pfx + "vendor"] = sc.meta.vendor;
                result.extraData[pfx + "version"] = sc.meta.versionStr;
                result.extraData[pfx + "category"] = sc.meta.category;
                result.extraData[pfx + "description"] = sc.meta.description;
                result.extraData[pfx + "au_type"] = sc.meta.typeStr;
                result.extraData[pfx + "au_subtype"] = sc.meta.subtypeStr;
                result.extraData[pfx + "au_manufacturer"] = sc.meta.manufacturerStr;
                result.extraData[pfx + "au_type_num"] = std::to_string(sc.meta.type);
                result.extraData[pfx + "au_subtype_num"] = std::to_string(sc.meta.subtype);
                result.extraData[pfx + "au_manufacturer_num"] = std::to_string(sc.meta.manufacturer);
                result.extraData[pfx + "au_flags"] = std::to_string(sc.meta.flags);
                result.extraData[pfx + "num_inputs"] = std::to_string(sc.numInputs);
                result.extraData[pfx + "num_outputs"] = std::to_string(sc.numOutputs);
                result.extraData[pfx + "latency_samples"] = std::to_string(sc.latencySamples);
                result.extraData[pfx + "latency_sample_rate"] = std::to_string(sc.latencySampleRate);
                result.extraData[pfx + "scan_method"] = sc.scanMethod;
                result.extraData[pfx + "registration_mode"] = sc.registrationMode;

                for (const auto& p : sc.parameters) {
                    result.parameters.push_back(p);
                }
            }

            progressCb(95, "Metadata extraction complete.");
        } @catch (NSException* e) {
            std::string reason = nsStringToUtf8(e.reason);
            std::string name = nsStringToUtf8(e.name);
            if (reason.empty()) reason = "Unknown Objective-C exception";
            if (name.empty()) name = "NSException";
            throw std::runtime_error("Cocoa Exception (" + name + "): " + reason);
        }
    }
#else
    (void)pluginPath;
    (void)progressCb;
    throw std::runtime_error("AU scanner only supported on Apple platforms");
#endif

    progressCb(100, "Done.");
    return result;
}

int32_t AuScanner::probeLatency(const boost::filesystem::path& pluginPath,
                                uint32_t sampleRate,
                                const ProgressCallback& progressCb,
                                const std::string& pluginUid,
                                std::string* outPluginName) {
#ifdef __APPLE__
    auto logStage = [&](const std::string& stage) {
        if (g_verbose) {
            std::cerr << "[au-latency] " << pluginPath.filename().string() << ": " << stage << std::endl;
        }
    };

    const uint32_t targetSr = (sampleRate > 0) ? sampleRate : 48000u;
    progressCb(10, "Loading AU bundle for latency probe...");

    @autoreleasepool {
        try {
            @try {
                NSString* bundlePath = [NSString stringWithUTF8String:pluginPath.string().c_str()];
                NSBundle* bundle = bundlePath ? [NSBundle bundleWithPath:bundlePath] : nil;
                if (!bundle) {
                    return -1;
                }

                auto components = extractBundleComponents(bundle, pluginPath, logStage);
                const ParsedAuComponent* target = &components.front();
                if (!pluginUid.empty()) {
                    for (const auto& c : components) {
                        if (iequalsAscii(c.uid, pluginUid)) {
                            target = &c;
                            break;
                        }
                    }
                }

                if (outPluginName) {
                    *outPluginName = target->name;
                }

                progressCb(30, "Resolving AudioComponent...");
                std::string regMode;
                AudioComponent comp = resolveAudioComponent(bundle, pluginPath, *target, regMode, logStage);
                if (!comp) {
                    return -1;
                }

                progressCb(50, "Instantiating AudioUnit...");
                AudioUnit au = nullptr;
                if (AudioComponentInstanceNew(comp, &au) != noErr || !au) {
                    return -1;
                }

                // Configure canonical non-interleaved float32 stereo stream format at targetSr
                AudioStreamBasicDescription asbd = {};
                asbd.mSampleRate = static_cast<Float64>(targetSr);
                asbd.mFormatID = kAudioFormatLinearPCM;
                asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
                asbd.mBytesPerPacket = sizeof(Float32);
                asbd.mFramesPerPacket = 1;
                asbd.mBytesPerFrame = sizeof(Float32);
                asbd.mChannelsPerFrame = 2;
                asbd.mBitsPerChannel = 32;

                UInt32 inBuses = 0;
                UInt32 outBuses = 0;
                UInt32 sz = sizeof(UInt32);
                if (AudioUnitGetProperty(au, kAudioUnitProperty_ElementCount, kAudioUnitScope_Input, 0, &inBuses, &sz) == noErr &&
                    inBuses > 0) {
                    AudioUnitSetProperty(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &asbd, sizeof(asbd));
                }
                sz = sizeof(UInt32);
                if (AudioUnitGetProperty(au, kAudioUnitProperty_ElementCount, kAudioUnitScope_Output, 0, &outBuses, &sz) == noErr &&
                    outBuses > 0) {
                    AudioUnitSetProperty(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &asbd, sizeof(asbd));
                }

                UInt32 maxFrames = 512;
                AudioUnitSetProperty(au, kAudioUnitProperty_MaximumFramesPerSlice,
                                     kAudioUnitScope_Global, 0, &maxFrames, sizeof(maxFrames));

                progressCb(70, "Initializing AudioUnit...");
                bool initialized = (AudioUnitInitialize(au) == noErr);
                int32_t latSamples = readAudioUnitLatencySamples(au, static_cast<double>(targetSr));
                if (initialized) {
                    AudioUnitUninitialize(au);
                }

                progressCb(100, "Latency probe complete.");
                return latSamples;
            } @catch (NSException* e) {
                logStage("Cocoa exception during latency probe: " + nsStringToUtf8(e.reason));
                return -1;
            }
        } catch (const std::exception& e) {
            logStage(std::string("Exception during latency probe: ") + e.what());
            return -1;
        }
    }
#else
    (void)pluginPath;
    (void)sampleRate;
    (void)progressCb;
    (void)pluginUid;
    (void)outPluginName;
    return -1;
#endif
}

} // namespace rps::scanner
