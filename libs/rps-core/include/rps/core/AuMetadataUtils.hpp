#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace rps::core::au {

/// Safety caps to guard against malformed AudioUnit plugins reporting absurd counts.
inline constexpr uint32_t kMaxAuBusesPerScope = 64;
inline constexpr size_t   kMaxAuParamsPerElement = 16384;

/// Common AudioUnit FourCC component type constants.
inline constexpr uint32_t kAuTypeEffect          = 0x61756678u; // 'aufx'
inline constexpr uint32_t kAuTypeMusicDevice     = 0x61756D75u; // 'aumu'
inline constexpr uint32_t kAuTypeMusicEffect     = 0x61756D66u; // 'aumf'
inline constexpr uint32_t kAuTypeGenerator       = 0x6175676Eu; // 'augn'
inline constexpr uint32_t kAuTypeMixer           = 0x61756D78u; // 'aumx'
inline constexpr uint32_t kAuTypePanner          = 0x6175706Eu; // 'aupn'
inline constexpr uint32_t kAuTypeOfflineEffect   = 0x61756F6Cu; // 'auol'
inline constexpr uint32_t kAuTypeOutput          = 0x61756F75u; // 'auou'
inline constexpr uint32_t kAuTypeFormatConverter   = 0x61756663u; // 'aufc'
inline constexpr uint32_t kAuTypeMidiProcessor     = 0x61756D69u; // 'aumi'
inline constexpr uint32_t kAuTypeRemoteEffect      = 0x61757278u; // 'aurx'
inline constexpr uint32_t kAuTypeRemoteGenerator   = 0x61757267u; // 'aurg'
inline constexpr uint32_t kAuTypeRemoteInstrument  = 0x61757269u; // 'auri'
inline constexpr uint32_t kAuTypeRemoteMusicEffect = 0x6175726Du; // 'aurm'
inline constexpr uint32_t kAuTypeCocoaView         = 0x61757677u; // 'auvw'

/// Parameter scope categories queried from an AudioUnit.
enum class AuParamScope : uint8_t {
    Global = 0,
    Input  = 1,
    Output = 2,
};

struct AuNameSplit {
    std::string vendor;
    std::string name;
};

namespace detail {

inline std::string_view trimAscii(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return sv;
}

inline std::optional<uint32_t> parseUnsignedOrSigned32(std::string_view sv) {
    sv = trimAscii(sv);
    if (sv.empty()) return std::nullopt;

    if (sv.size() > 2 && sv[0] == '0' && (sv[1] == 'x' || sv[1] == 'X')) {
        auto hex = sv.substr(2);
        if (hex.empty()) return std::nullopt;
        uint64_t val = 0;
        auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), val, 16);
        if (ec != std::errc{} || ptr != hex.data() + hex.size() || val > 0xFFFFFFFFULL) {
            return std::nullopt;
        }
        return static_cast<uint32_t>(val);
    }

    if (sv.front() == '-') {
        int64_t sval = 0;
        auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), sval, 10);
        if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
            return std::nullopt;
        }
        if (sval < static_cast<int64_t>(std::numeric_limits<int32_t>::min()) || sval > 0) {
            return std::nullopt;
        }
        return static_cast<uint32_t>(static_cast<int32_t>(sval));
    }

    uint64_t uval = 0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), uval, 10);
    if (ec != std::errc{} || ptr != sv.data() + sv.size() || uval > 0xFFFFFFFFULL) {
        return std::nullopt;
    }
    return static_cast<uint32_t>(uval);
}

} // namespace detail

/// Parse an AudioUnit FourCC from either:
///  - a 4-byte raw/MacRoman character code (when !preferNumeric and raw.size() == 4),
///    using unsigned uint8_t packing (avoiding signed-char sign extension), OR
///  - a base-10 integer string (unsigned or signed 32-bit), OR
///  - a 0x-prefixed hexadecimal string.
///
/// Set @p preferNumeric = true when the source Info.plist value was an NSNumber so
/// numeric values like `1234` parse numerically rather than as ASCII `'1','2','3','4'`.
inline std::optional<uint32_t> parseAuFourCC(std::string_view raw, bool preferNumeric = false) {
    if (raw.empty()) return std::nullopt;

    if (!preferNumeric && raw.size() == 4) {
        return (static_cast<uint32_t>(static_cast<uint8_t>(raw[0])) << 24)
             | (static_cast<uint32_t>(static_cast<uint8_t>(raw[1])) << 16)
             | (static_cast<uint32_t>(static_cast<uint8_t>(raw[2])) << 8)
             |  static_cast<uint32_t>(static_cast<uint8_t>(raw[3]));
    }

    return detail::parseUnsignedOrSigned32(raw);
}

/// Format a 32-bit FourCC into a clean, valid UTF-8 display string:
///  - 4-char ASCII string when all 4 bytes are printable ASCII (0x20..0x7E),
///  - otherwise uppercase hex `0xXXXXXXXX`.
inline std::string formatAuFourCC(uint32_t code) {
    const std::array<uint8_t, 4> bytes = {
        static_cast<uint8_t>((code >> 24) & 0xFFu),
        static_cast<uint8_t>((code >> 16) & 0xFFu),
        static_cast<uint8_t>((code >> 8) & 0xFFu),
        static_cast<uint8_t>(code & 0xFFu),
    };
    const bool allPrintable = std::all_of(bytes.begin(), bytes.end(), [](uint8_t b) {
        return b >= 0x20u && b <= 0x7Eu;
    });
    if (allPrintable) {
        return std::string{
            static_cast<char>(bytes[0]),
            static_cast<char>(bytes[1]),
            static_cast<char>(bytes[2]),
            static_cast<char>(bytes[3]),
        };
    }
    return std::format("0x{:08X}", code);
}

/// Build the canonical RPS UID string for an AudioUnit component:
/// `<type>-<subtype>-<manufacturer>` using normalized printable or hex FourCC strings.
inline std::string makeAuComponentUid(uint32_t type, uint32_t subtype, uint32_t manufacturer) {
    return std::format("{}-{}-{}",
                       formatAuFourCC(type),
                       formatAuFourCC(subtype),
                       formatAuFourCC(manufacturer));
}

/// Format a packed AudioUnit component version (16.8.8 bit layout) as `major.minor.patch`.
inline std::string formatAuVersion(uint32_t packed) {
    const uint32_t major = (packed >> 16) & 0xFFFFu;
    const uint32_t minor = (packed >> 8) & 0xFFu;
    const uint32_t patch = packed & 0xFFu;
    return std::format("{}.{}.{}", major, minor, patch);
}

/// Parse an AU version string from Info.plist into a packed 16.8.8 uint32_t.
/// Accepts either numeric values (`65536`, `0x00010203`) or dotted strings (`1.2.3`, `2.4`).
inline std::optional<uint32_t> parseAuVersion(std::string_view raw) {
    raw = detail::trimAscii(raw);
    if (raw.empty()) return std::nullopt;

    if (auto num = detail::parseUnsignedOrSigned32(raw); num.has_value()) {
        return num;
    }

    // Strip leading 'v' or 'V' if present
    if ((raw.front() == 'v' || raw.front() == 'V') && raw.size() > 1) {
        raw.remove_prefix(1);
    }

    std::array<uint32_t, 3> parts{0, 0, 0};
    size_t partIdx = 0;
    size_t pos = 0;
    while (pos <= raw.size() && partIdx < 3) {
        const size_t dot = raw.find('.', pos);
        const std::string_view token = (dot == std::string_view::npos)
            ? raw.substr(pos)
            : raw.substr(pos, dot - pos);
        if (token.empty()) return std::nullopt;

        uint32_t v = 0;
        auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), v, 10);
        if (ec != std::errc{} || ptr != token.data() + token.size()) {
            return std::nullopt;
        }
        parts[partIdx++] = v;

        if (dot == std::string_view::npos) break;
        pos = dot + 1;
    }

    if (partIdx == 0) return std::nullopt;
    const uint32_t major = std::min<uint32_t>(parts[0], 0xFFFFu);
    const uint32_t minor = std::min<uint32_t>(parts[1], 0xFFu);
    const uint32_t patch = std::min<uint32_t>(parts[2], 0xFFu);
    return (major << 16) | (minor << 8) | patch;
}

/// Map an AU component type FourCC to a standardized RPS category string.
inline std::string auCategoryFromType(uint32_t type) {
    switch (type) {
        case kAuTypeMusicDevice:       return "Instrument";
        case kAuTypeRemoteInstrument:  return "Instrument";
        case kAuTypeEffect:            return "Effect";
        case kAuTypeRemoteEffect:      return "Effect";
        case kAuTypeMusicEffect:       return "Effect|Instrument";
        case kAuTypeRemoteMusicEffect: return "Effect|Instrument";
        case kAuTypeGenerator:         return "Generator";
        case kAuTypeRemoteGenerator:   return "Generator";
        case kAuTypeMixer:             return "Mixer";
        case kAuTypePanner:            return "Panner";
        case kAuTypeOfflineEffect:     return "Offline Effect";
        case kAuTypeOutput:            return "Output";
        case kAuTypeFormatConverter:   return "Format Converter";
        case kAuTypeMidiProcessor:     return "MIDI Processor";
        default:                       return "Effect";
    }
}

/// Return true if an AudioComponent `type` is an actual AudioUnit plugin type
/// (excluding UI-only views like `auvw` and non-AudioUnit CoreAudio components
/// such as AudioFile `afil` or AudioCodec `aenc`/`adec`).
inline bool isAuScanRelevantType(uint32_t type) {
    switch (type) {
        case kAuTypeOutput:
        case kAuTypeMusicDevice:
        case kAuTypeMusicEffect:
        case kAuTypeFormatConverter:
        case kAuTypeEffect:
        case kAuTypeMixer:
        case kAuTypePanner:
        case kAuTypeGenerator:
        case kAuTypeOfflineEffect:
        case kAuTypeMidiProcessor:
        case kAuTypeRemoteEffect:
        case kAuTypeRemoteGenerator:
        case kAuTypeRemoteInstrument:
        case kAuTypeRemoteMusicEffect:
            return true;
        default:
            return false;
    }
}

/// Split an Apple AudioComponent display name (`"Manufacturer: PluginName"`) cleanly.
inline AuNameSplit splitAuComponentName(std::string_view fullName, std::string_view fallbackName) {
    fullName = detail::trimAscii(fullName);
    if (fullName.empty()) {
        return {"Unknown Vendor", std::string(fallbackName)};
    }
    if (const size_t sep = fullName.find(':'); sep != std::string_view::npos) {
        const auto vendor = detail::trimAscii(fullName.substr(0, sep));
        const auto name = detail::trimAscii(fullName.substr(sep + 1));
        if (!vendor.empty() && !name.empty()) {
            return {std::string(vendor), std::string(name)};
        }
    }
    return {"Unknown Vendor", std::string(fullName)};
}

/// Format an AudioUnit parameter name with its scope & bus prefix so Global parameters
/// remain unchanged while Input/Output bus parameters are disambiguated clearly.
inline std::string formatScopedAuParamName(AuParamScope scope,
                                           uint32_t busIndex,
                                           uint32_t busCount,
                                           std::string_view rawName) {
    switch (scope) {
        case AuParamScope::Global:
            return std::string(rawName);
        case AuParamScope::Input:
            if (busCount <= 1) {
                return std::format("[Input] {}", rawName);
            }
            return std::format("[Input {}] {}", busIndex, rawName);
        case AuParamScope::Output:
            if (busCount <= 1) {
                return std::format("[Output] {}", rawName);
            }
            return std::format("[Output {}] {}", busIndex, rawName);
    }
    return std::string(rawName);
}

} // namespace rps::core::au
