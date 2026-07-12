#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#include "sky_extractor/core.hpp"
#include "miniz.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_set>

namespace sky {
namespace {

constexpr std::size_t kMaxPropertiesBytes = 16 * 1024 * 1024;

class Cancelled final : public std::exception {
public:
    const char* what() const noexcept override { return "Scan cancelled"; }
};

void ThrowIfCancelled(const CancelToken& token) {
    if (token.IsCancelled()) {
        throw Cancelled();
    }
}

std::string LowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

bool EqualsIgnoreCase(const std::wstring& left, const std::wstring& right) {
    return _wcsicmp(left.c_str(), right.c_str()) == 0;
}

std::string TrimStart(std::string value) {
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), [](unsigned char ch) {
        return !std::isspace(ch);
    }));
    return value;
}

std::string TrimEnd(std::string value) {
    value.erase(std::find_if(value.rbegin(), value.rend(), [](unsigned char ch) {
        return !std::isspace(ch);
    }).base(), value.end());
    return value;
}

std::string Trim(std::string value) {
    return TrimEnd(TrimStart(std::move(value)));
}

std::vector<std::string> Split(const std::string& value, char separator) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= value.size()) {
        const auto end = value.find(separator, start);
        parts.push_back(value.substr(start, end == std::string::npos ? end : end - start));
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return parts;
}

std::string JoinInternal(std::initializer_list<std::string> parts) {
    std::string joined;
    for (const auto& part : parts) {
        if (part.empty()) {
            continue;
        }
        if (!joined.empty() && joined.back() != '/') {
            joined.push_back('/');
        }
        joined += part;
    }
    return NormalizeInternalPath(std::move(joined));
}

std::string InternalDirname(const std::string& path) {
    const auto slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string{} : path.substr(0, slash);
}

std::string InternalBasename(const std::string& path) {
    const auto slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool EndsWithIgnoreCase(const std::string& value, const std::string& suffix) {
    if (value.size() < suffix.size()) {
        return false;
    }
    return LowerAscii(value.substr(value.size() - suffix.size())) == LowerAscii(suffix);
}

std::string ReplacePropertiesExtension(const std::string& value) {
    if (EndsWithIgnoreCase(value, ".properties")) {
        return value.substr(0, value.size() - 11) + ".png";
    }
    return value + ".png";
}

std::string SafeFileName(std::string value, const std::string& fallback) {
    value = Trim(std::move(value));
    for (char& ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 32 || ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '/' ||
            ch == '\\' || ch == '|' || ch == '?' || ch == '*') {
            ch = '-';
        }
    }
    if (value.empty() || value == "." || value == "..") {
        return fallback;
    }
    if (value.size() > 120) {
        value.resize(120);
    }
    return value;
}

std::string Slugify(const std::string& value) {
    std::string slug;
    bool previousDash = false;
    for (unsigned char ch : LowerAscii(value)) {
        if (std::isalnum(ch)) {
            slug.push_back(static_cast<char>(ch));
            previousDash = false;
        } else if (!slug.empty() && !previousDash) {
            slug.push_back('-');
            previousDash = true;
        }
        if (slug.size() >= 64) {
            break;
        }
    }
    while (!slug.empty() && slug.back() == '-') {
        slug.pop_back();
    }
    return slug.empty() ? "pack" : slug;
}

std::string IsoTimestamp() {
    const auto now = std::chrono::system_clock::now();
    const auto raw = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
    gmtime_s(&utc, &raw);
    std::ostringstream stream;
    stream << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return stream.str();
}

void Emit(const ProgressCallback& callback, ProgressEvent event) {
    if (callback) {
        callback(event);
    }
}

void EnsureDirectory(const fs::path& path) {
    std::error_code error;
    fs::create_directories(path, error);
    if (error) {
        throw std::runtime_error("Could not create directory: " + PathToUtf8(path) + " (" +
                                 error.message() + ")");
    }
}

void WriteTextFile(const fs::path& path, const std::string& value) {
    EnsureDirectory(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        throw std::runtime_error("Could not write file: " + PathToUtf8(path));
    }
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
    if (!output) {
        throw std::runtime_error("Write failed: " + PathToUtf8(path));
    }
}

class Sha256 {
public:
    Sha256() {
        Check(BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM, nullptr, 0),
              "BCryptOpenAlgorithmProvider");

        DWORD objectSize = 0;
        DWORD bytesRead = 0;
        Check(BCryptGetProperty(algorithm_, BCRYPT_OBJECT_LENGTH,
                                reinterpret_cast<PUCHAR>(&objectSize), sizeof(objectSize),
                                &bytesRead, 0),
              "BCryptGetProperty(BCRYPT_OBJECT_LENGTH)");
        object_.resize(objectSize);

        DWORD hashSize = 0;
        Check(BCryptGetProperty(algorithm_, BCRYPT_HASH_LENGTH,
                                reinterpret_cast<PUCHAR>(&hashSize), sizeof(hashSize),
                                &bytesRead, 0),
              "BCryptGetProperty(BCRYPT_HASH_LENGTH)");
        digest_.resize(hashSize);

        Check(BCryptCreateHash(algorithm_, &hash_, object_.data(),
                               static_cast<ULONG>(object_.size()), nullptr, 0, 0),
              "BCryptCreateHash");
    }

    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    ~Sha256() {
        if (hash_) {
            BCryptDestroyHash(hash_);
        }
        if (algorithm_) {
            BCryptCloseAlgorithmProvider(algorithm_, 0);
        }
    }

    void Update(const void* data, std::size_t size) {
        if (finished_) {
            throw std::logic_error("Cannot update a finished SHA-256 hash.");
        }
        const auto* bytes = static_cast<const unsigned char*>(data);
        while (size > 0) {
            const auto chunk = static_cast<ULONG>(
                std::min<std::size_t>(size, static_cast<std::size_t>(ULONG_MAX)));
            Check(BCryptHashData(hash_, const_cast<PUCHAR>(bytes), chunk, 0), "BCryptHashData");
            bytes += chunk;
            size -= chunk;
        }
    }

    void Update(const std::string& value) { Update(value.data(), value.size()); }

    std::string Finish() {
        if (!finished_) {
            Check(BCryptFinishHash(hash_, digest_.data(), static_cast<ULONG>(digest_.size()), 0),
                  "BCryptFinishHash");
            finished_ = true;
        }
        static constexpr char digits[] = "0123456789abcdef";
        std::string hex;
        hex.reserve(digest_.size() * 2);
        for (const auto byte : digest_) {
            hex.push_back(digits[byte >> 4]);
            hex.push_back(digits[byte & 0x0f]);
        }
        return hex;
    }

private:
    static void Check(NTSTATUS status, const char* operation) {
        if (status < 0) {
            std::ostringstream message;
            message << operation << " failed with status 0x" << std::hex
                    << static_cast<unsigned long>(status);
            throw std::runtime_error(message.str());
        }
    }

    BCRYPT_ALG_HANDLE algorithm_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
    std::vector<unsigned char> object_;
    std::vector<unsigned char> digest_;
    bool finished_ = false;
};

void HashFileInto(const fs::path& path, Sha256& hash, const CancelToken& cancelToken) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("Could not open file for hashing: " + PathToUtf8(path));
    }
    std::vector<char> buffer(kIoChunkSize);
    while (input) {
        ThrowIfCancelled(cancelToken);
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0) {
            hash.Update(buffer.data(), static_cast<std::size_t>(count));
        }
    }
    if (!input.eof()) {
        throw std::runtime_error("Could not read file while hashing: " + PathToUtf8(path));
    }
}

std::string HashFile(const fs::path& path, const CancelToken& cancelToken) {
    Sha256 hash;
    HashFileInto(path, hash, cancelToken);
    return hash.Finish();
}

std::string HashString(const std::string& value) {
    Sha256 hash;
    hash.Update(value);
    return hash.Finish();
}

struct SplitProperty {
    std::string key;
    std::string value;
    std::string separator;
};

SplitProperty SplitPropertyLine(const std::string& line) {
    std::size_t separatorIndex = std::string::npos;
    char separator = '\0';
    bool escaped = false;
    for (std::size_t index = 0; index < line.size(); ++index) {
        const char ch = line[index];
        if (escaped) {
            escaped = false;
            continue;
        }
        if (ch == '\\') {
            escaped = true;
            continue;
        }
        if (ch == '=' || ch == ':') {
            separatorIndex = index;
            separator = ch;
            break;
        }
    }

    if (separatorIndex == std::string::npos) {
        escaped = false;
        for (std::size_t index = 0; index < line.size(); ++index) {
            const char ch = line[index];
            if (escaped) {
                escaped = false;
                continue;
            }
            if (ch == '\\') {
                escaped = true;
                continue;
            }
            if (std::isspace(static_cast<unsigned char>(ch))) {
                separatorIndex = index;
                separator = ' ';
                break;
            }
        }
    }

    if (separatorIndex == std::string::npos) {
        return {line, "", ""};
    }

    std::size_t valueStart = separatorIndex + 1;
    if (separator == ' ') {
        while (valueStart < line.size() &&
               std::isspace(static_cast<unsigned char>(line[valueStart]))) {
            ++valueStart;
        }
        if (valueStart < line.size() &&
            (line[valueStart] == '=' || line[valueStart] == ':')) {
            ++valueStart;
        }
    }
    while (valueStart < line.size() &&
           std::isspace(static_cast<unsigned char>(line[valueStart]))) {
        ++valueStart;
    }
    return {line.substr(0, separatorIndex), line.substr(valueStart),
            separator == ' ' ? " " : std::string(1, separator)};
}

std::string UnescapeProperty(const std::string& value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] == '\\' && index + 1 < value.size()) {
            const char next = value[index + 1];
            if (next == ':' || next == '=' || next == ' ' || next == '\\') {
                result.push_back(next);
                ++index;
                continue;
            }
        }
        result.push_back(value[index]);
    }
    return result;
}

bool IsNamespaceSource(const std::string& source) {
    const auto colon = source.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= source.size() ||
        source[colon + 1] == '/') {
        return false;
    }
    return std::all_of(source.begin(), source.begin() + static_cast<std::ptrdiff_t>(colon),
                       [](unsigned char ch) {
                           return std::isalnum(ch) || ch == '_' || ch == '.' || ch == '-';
                       });
}

std::size_t FirstNumber(const std::string& value) {
    const auto first = std::find_if(value.begin(), value.end(), [](unsigned char ch) {
        return std::isdigit(ch);
    });
    if (first == value.end()) {
        return std::numeric_limits<std::size_t>::max();
    }
    const auto end = std::find_if(first, value.end(), [](unsigned char ch) {
        return !std::isdigit(ch);
    });
    try {
        return static_cast<std::size_t>(std::stoull(std::string(first, end)));
    } catch (...) {
        return std::numeric_limits<std::size_t>::max();
    }
}

struct LayerIdentity {
    std::string layout;
    std::string worldId;
    std::string layerId;
    std::size_t worldNumber = 0;
    std::size_t layerNumber = 0;
};

LayerIdentity ParseLayerIdentity(const std::string& propertyPath) {
    const auto normalized = NormalizeInternalPath(propertyPath);
    const auto parts = Split(normalized, '/');
    LayerIdentity identity{"unknown", "world0", ReplacePropertiesExtension(InternalBasename(normalized))};
    identity.layerId = InternalBasename(normalized);
    if (EndsWithIgnoreCase(identity.layerId, ".properties")) {
        identity.layerId.resize(identity.layerId.size() - 11);
    }

    if (parts.size() >= 6 && LowerAscii(parts[0]) == "assets" &&
        LowerAscii(parts[1]) == "minecraft") {
        identity.layout = LowerAscii(parts[2]);
        identity.worldId = parts[4];
    } else if (parts.size() >= 3 && LowerAscii(parts[0]) == "terrain") {
        identity.layout = "legacy-terrain";
        identity.worldId = parts[1];
    }
    identity.worldNumber = FirstNumber(identity.worldId);
    identity.layerNumber = FirstNumber(identity.layerId);
    return identity;
}

bool IsSkyPropertyPath(const std::string& input) {
    const auto path = LowerAscii(NormalizeInternalPath(input));
    if (!EndsWithIgnoreCase(path, ".properties") ||
        !LowerAscii(InternalBasename(path)).starts_with("sky")) {
        return false;
    }

    const std::array<std::string, 2> roots = {
        "assets/minecraft/mcpatcher/sky/",
        "assets/minecraft/optifine/sky/",
    };
    for (const auto& root : roots) {
        if (path.starts_with(root)) {
            const auto rest = path.substr(root.size());
            const auto parts = Split(rest, '/');
            return parts.size() == 2 && parts[0].starts_with("world") &&
                   parts[0].size() > 5;
        }
    }

    if (path.starts_with("terrain/")) {
        const auto parts = Split(path.substr(8), '/');
        return parts.size() == 2 && parts[0].starts_with("sky") && parts[0].size() > 3;
    }
    return false;
}

std::string JsonEscape(const std::string& value) {
    std::ostringstream stream;
    stream << '"';
    for (std::size_t index = 0; index < value.size(); ++index) {
        const auto ch = static_cast<unsigned char>(value[index]);
        switch (ch) {
            case '"': stream << "\\\""; break;
            case '\\': stream << "\\\\"; break;
            case '\b': stream << "\\b"; break;
            case '\f': stream << "\\f"; break;
            case '\n': stream << "\\n"; break;
            case '\r': stream << "\\r"; break;
            case '\t': stream << "\\t"; break;
            default:
                if (ch < 0x20) {
                    stream << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                           << static_cast<unsigned>(ch) << std::dec << std::setfill(' ');
                } else if (ch < 0x80) {
                    stream << static_cast<char>(ch);
                } else {
                    std::size_t sequenceLength = 0;
                    if (ch >= 0xc2 && ch <= 0xdf) sequenceLength = 2;
                    else if (ch >= 0xe0 && ch <= 0xef) sequenceLength = 3;
                    else if (ch >= 0xf0 && ch <= 0xf4) sequenceLength = 4;

                    bool valid = sequenceLength > 0 && index + sequenceLength <= value.size();
                    for (std::size_t offset = 1; valid && offset < sequenceLength; ++offset) {
                        const auto continuation =
                            static_cast<unsigned char>(value[index + offset]);
                        valid = continuation >= 0x80 && continuation <= 0xbf;
                    }
                    if (valid && sequenceLength == 3) {
                        const auto second = static_cast<unsigned char>(value[index + 1]);
                        valid = !((ch == 0xe0 && second < 0xa0) ||
                                  (ch == 0xed && second >= 0xa0));
                    } else if (valid && sequenceLength == 4) {
                        const auto second = static_cast<unsigned char>(value[index + 1]);
                        valid = !((ch == 0xf0 && second < 0x90) ||
                                  (ch == 0xf4 && second >= 0x90));
                    }

                    if (valid) {
                        stream.write(value.data() + static_cast<std::ptrdiff_t>(index),
                                     static_cast<std::streamsize>(sequenceLength));
                        index += sequenceLength - 1;
                    } else {
                        stream << "\\u00" << std::hex << std::setw(2) << std::setfill('0')
                               << static_cast<unsigned>(ch) << std::dec << std::setfill(' ');
                    }
                }
        }
    }
    stream << '"';
    return stream.str();
}

std::string CsvCell(const std::string& value) {
    if (value.find_first_of("\",\n\r") == std::string::npos) {
        return value;
    }
    std::string escaped = "\"";
    for (char ch : value) {
        if (ch == '"') {
            escaped += "\"\"";
        } else {
            escaped.push_back(ch);
        }
    }
    escaped.push_back('"');
    return escaped;
}

std::string NormalizedValue(const SkyLayer& layer, const std::string& key) {
    const auto found = layer.settings.normalized.find(key);
    return found == layer.settings.normalized.end() ? "" : found->second;
}

std::string SeverityName(Severity severity) {
    switch (severity) {
        case Severity::Info: return "info";
        case Severity::Warning: return "warning";
        case Severity::Error: return "error";
    }
    return "warning";
}

std::string PackKindName(PackKind kind) {
    return kind == PackKind::Zip ? "zip" : "folder";
}

void WriteStringMap(std::ostream& output, const std::map<std::string, std::string>& values) {
    output << "{";
    bool first = true;
    for (const auto& [key, value] : values) {
        output << (first ? "" : ", ") << JsonEscape(key) << ": " << JsonEscape(value);
        first = false;
    }
    output << "}";
}

void WriteStringArray(std::ostream& output, const std::vector<std::string>& values) {
    output << "[";
    for (std::size_t index = 0; index < values.size(); ++index) {
        output << (index == 0 ? "" : ", ") << JsonEscape(values[index]);
    }
    output << "]";
}

void WriteStringArrayMap(
    std::ostream& output,
    const std::map<std::string, std::vector<std::string>>& values) {
    output << "{";
    bool first = true;
    for (const auto& [key, entries] : values) {
        output << (first ? "" : ", ") << JsonEscape(key) << ": ";
        WriteStringArray(output, entries);
        first = false;
    }
    output << "}";
}

void WriteSettings(std::ostream& output, const ParsedSkySettings& settings, int indent) {
    const std::string pad(static_cast<std::size_t>(indent), ' ');
    const std::string inner(static_cast<std::size_t>(indent + 2), ' ');
    output << "{\n";
    output << inner << "\"normalized\": "; WriteStringMap(output, settings.normalized); output << ",\n";
    output << inner << "\"values\": "; WriteStringMap(output, settings.values); output << ",\n";
    output << inner << "\"allValues\": "; WriteStringArrayMap(output, settings.allValues); output << ",\n";
    output << inner << "\"unknown\": "; WriteStringArrayMap(output, settings.unknown); output << ",\n";
    output << inner << "\"entries\": [";
    for (std::size_t index = 0; index < settings.entries.size(); ++index) {
        const auto& entry = settings.entries[index];
        output << (index == 0 ? "" : ",") << "\n" << inner << "  {"
               << "\"line\": " << entry.line
               << ", \"key\": " << JsonEscape(entry.key)
               << ", \"value\": " << JsonEscape(entry.value)
               << ", \"separator\": " << JsonEscape(entry.separator)
               << ", \"raw\": " << JsonEscape(entry.raw) << "}";
    }
    if (!settings.entries.empty()) {
        output << "\n" << inner;
    }
    output << "],\n";
    output << inner << "\"duplicateKeys\": "; WriteStringArray(output, settings.duplicateKeys); output << ",\n";
    output << inner << "\"rawText\": " << JsonEscape(settings.rawText) << "\n";
    output << pad << "}";
}

void WriteTextureResolution(
    std::ostream& output,
    const TextureResolution& resolution,
    int indent) {
    const std::string pad(static_cast<std::size_t>(indent), ' ');
    const std::string inner(static_cast<std::size_t>(indent + 2), ' ');
    output << "{\n";
    output << inner << "\"exists\": " << (resolution.exists ? "true" : "false") << ",\n";
    output << inner << "\"path\": " << JsonEscape(resolution.path) << ",\n";
    output << inner << "\"strategy\": " << JsonEscape(resolution.strategy) << ",\n";
    output << inner << "\"candidates\": [";
    for (std::size_t index = 0; index < resolution.candidates.size(); ++index) {
        const auto& candidate = resolution.candidates[index];
        output << (index == 0 ? "" : ",") << "\n" << inner << "  {\"path\": "
               << JsonEscape(candidate.path) << ", \"reason\": "
               << JsonEscape(candidate.reason) << "}";
    }
    if (!resolution.candidates.empty()) {
        output << "\n" << inner;
    }
    output << "]\n" << pad << "}";
}

void WriteLayer(std::ostream& output, const SkyLayer& layer, int indent) {
    const std::string pad(static_cast<std::size_t>(indent), ' ');
    const std::string inner(static_cast<std::size_t>(indent + 2), ' ');
    output << "{\n";
    output << inner << "\"id\": " << JsonEscape(layer.id) << ",\n";
    output << inner << "\"worldId\": " << JsonEscape(layer.worldId) << ",\n";
    output << inner << "\"layerId\": " << JsonEscape(layer.layerId) << ",\n";
    output << inner << "\"layout\": " << JsonEscape(layer.layout) << ",\n";
    output << inner << "\"propertiesPath\": " << JsonEscape(layer.propertiesPath) << ",\n";
    output << inner << "\"resolvedImagePath\": " << JsonEscape(layer.resolvedImagePath) << ",\n";
    output << inner << "\"imageMissing\": " << (layer.imageMissing ? "true" : "false") << ",\n";
    output << inner << "\"imageHash\": " << JsonEscape(layer.imageHash) << ",\n";
    output << inner << "\"imageSizeBytes\": " << layer.imageSizeBytes << ",\n";
    output << inner << "\"duplicateImageOf\": ";
    if (layer.duplicateImageOf) {
        output << "{\"packId\": " << JsonEscape(layer.duplicateImageOf->packId)
               << ", \"packName\": " << JsonEscape(layer.duplicateImageOf->packName)
               << ", \"layerId\": " << JsonEscape(layer.duplicateImageOf->layerId) << "}";
    } else {
        output << "null";
    }
    output << ",\n";
    output << inner << "\"textureResolution\": ";
    WriteTextureResolution(output, layer.textureResolution, indent + 2);
    output << ",\n";
    output << inner << "\"settings\": ";
    WriteSettings(output, layer.settings, indent + 2);
    output << ",\n";
    output << inner << "\"outputPaths\": {"
           << "\"layerDir\": " << JsonEscape(PathToUtf8(layer.outputPaths.layerDir))
           << ", \"settingsProperties\": " << JsonEscape(PathToUtf8(layer.outputPaths.settingsProperties))
           << ", \"settingsJson\": " << JsonEscape(PathToUtf8(layer.outputPaths.settingsJson))
           << ", \"image\": " << JsonEscape(PathToUtf8(layer.outputPaths.image)) << "}\n";
    output << pad << "}";
}

void WriteIssue(std::ostream& output, const ScanIssue& issue) {
    output << "{\"code\": " << JsonEscape(issue.code)
           << ", \"severity\": " << JsonEscape(SeverityName(issue.severity))
           << ", \"message\": " << JsonEscape(issue.message)
           << ", \"packPath\": " << JsonEscape(PathToUtf8(issue.packPath))
           << ", \"layerPath\": " << JsonEscape(issue.layerPath) << "}";
}

void WritePack(std::ostream& output, const PackResult& pack, int indent) {
    const std::string pad(static_cast<std::size_t>(indent), ' ');
    const std::string inner(static_cast<std::size_t>(indent + 2), ' ');
    output << "{\n";
    output << inner << "\"id\": " << JsonEscape(pack.id) << ",\n";
    output << inner << "\"name\": " << JsonEscape(pack.name) << ",\n";
    output << inner << "\"kind\": " << JsonEscape(PackKindName(pack.kind)) << ",\n";
    output << inner << "\"sourcePath\": " << JsonEscape(PathToUtf8(pack.sourcePath)) << ",\n";
    output << inner << "\"hash\": " << JsonEscape(pack.hash) << ",\n";
    output << inner << "\"outputDir\": " << JsonEscape(PathToUtf8(pack.outputDir)) << ",\n";
    output << inner << "\"layers\": [";
    for (std::size_t index = 0; index < pack.layers.size(); ++index) {
        output << (index == 0 ? "" : ",") << "\n" << inner << "  ";
        WriteLayer(output, pack.layers[index], indent + 4);
    }
    if (!pack.layers.empty()) {
        output << "\n" << inner;
    }
    output << "],\n";
    output << inner << "\"issues\": [";
    for (std::size_t index = 0; index < pack.issues.size(); ++index) {
        output << (index == 0 ? "" : ",") << "\n" << inner << "  ";
        WriteIssue(output, pack.issues[index]);
    }
    if (!pack.issues.empty()) {
        output << "\n" << inner;
    }
    output << "]\n";
    output << pad << "}";
}

void WritePackJson(const PackResult& pack) {
    if (pack.outputDir.empty()) {
        return;
    }
    std::ostringstream output;
    WritePack(output, pack, 0);
    output << "\n";
    WriteTextFile(pack.outputDir / L"pack.json", output.str());
}

void WriteLayerJson(const PackResult& pack, const SkyLayer& layer) {
    std::ostringstream output;
    output << "{\n  \"packId\": " << JsonEscape(pack.id)
           << ",\n  \"packName\": " << JsonEscape(pack.name)
           << ",\n  \"layer\": ";
    WriteLayer(output, layer, 2);
    output << "\n}\n";
    WriteTextFile(layer.outputPaths.settingsJson, output.str());
}

void WriteCatalogJson(const ScanResult& result) {
    std::ostringstream output;
    output << "{\n";
    output << "  \"schema\": \"minecraft-sky-extractor/catalog/v1\",\n";
    output << "  \"scannedAt\": " << JsonEscape(result.scannedAt) << ",\n";
    output << "  \"inputPath\": " << JsonEscape(PathToUtf8(result.inputPath)) << ",\n";
    output << "  \"outputPath\": " << JsonEscape(PathToUtf8(result.outputPath)) << ",\n";
    output << "  \"request\": {\"includeZips\": "
           << (result.request.includeZips ? "true" : "false")
           << ", \"includeFolders\": " << (result.request.includeFolders ? "true" : "false")
           << "},\n";
    const auto& summary = result.summary;
    output << "  \"summary\": {"
           << "\"cancelled\": " << (summary.cancelled ? "true" : "false")
           << ", \"packsScanned\": " << summary.packsScanned
           << ", \"packsWithSky\": " << summary.packsWithSky
           << ", \"layers\": " << summary.layers
           << ", \"missingImages\": " << summary.missingImages
           << ", \"duplicateImages\": " << summary.duplicateImages
           << ", \"warnings\": " << summary.warnings
           << ", \"errors\": " << summary.errors << "},\n";
    output << "  \"packs\": [";
    for (std::size_t index = 0; index < result.packs.size(); ++index) {
        output << (index == 0 ? "" : ",") << "\n    ";
        WritePack(output, result.packs[index], 4);
    }
    if (!result.packs.empty()) {
        output << "\n  ";
    }
    output << "]\n}\n";
    WriteTextFile(result.catalogPath, output.str());
}

}  // namespace

std::wstring Utf8ToWide(const std::string& value) {
    if (value.empty()) {
        return {};
    }
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                          static_cast<int>(value.size()), nullptr, 0);
    if (count <= 0) {
        return std::wstring(value.begin(), value.end());
    }
    std::wstring result(static_cast<std::size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                        static_cast<int>(value.size()), result.data(), count);
    return result;
}

std::string WideToUtf8(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }
    const int count = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                          static_cast<int>(value.size()), nullptr, 0,
                                          nullptr, nullptr);
    if (count <= 0) {
        return std::string(value.begin(), value.end());
    }
    std::string result(static_cast<std::size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                        result.data(), count, nullptr, nullptr);
    return result;
}

std::string PathToUtf8(const fs::path& value) {
    return WideToUtf8(value.wstring());
}

std::string NormalizeInternalPath(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    while (!value.empty() && value.front() == '/') {
        value.erase(value.begin());
    }
    std::vector<std::string> normalized;
    for (const auto& part : Split(value, '/')) {
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            if (!normalized.empty() && normalized.back() != "..") {
                normalized.pop_back();
            } else {
                normalized.push_back(part);
            }
        } else {
            normalized.push_back(part);
        }
    }
    std::ostringstream output;
    for (std::size_t index = 0; index < normalized.size(); ++index) {
        output << (index == 0 ? "" : "/") << normalized[index];
    }
    return output.str();
}

ParsedSkySettings ParseProperties(std::string rawText) {
    static const std::unordered_set<std::string> knownKeys = {
        "source", "startFadeIn", "endFadeIn", "endFadeOut", "blend", "rotate",
        "speed", "axis", "weather", "days", "daysLoop", "biomes", "heights",
        "transition",
    };

    ParsedSkySettings parsed;
    parsed.rawText = rawText;
    std::istringstream lines(rawText);
    std::string line;
    std::size_t lineNumber = 0;
    while (std::getline(lines, line)) {
        ++lineNumber;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto trimmedStart = TrimStart(line);
        if (trimmedStart.empty() || trimmedStart.front() == '#' ||
            trimmedStart.front() == '!') {
            continue;
        }

        auto split = SplitPropertyLine(line);
        const auto key = UnescapeProperty(Trim(split.key));
        const auto value = UnescapeProperty(Trim(split.value));
        if (key.empty()) {
            continue;
        }

        parsed.entries.push_back({lineNumber, key, value, split.separator, line});
        auto& all = parsed.allValues[key];
        if (!all.empty()) {
            parsed.duplicateKeys.push_back(key);
        }
        all.push_back(value);
        parsed.values[key] = value;
        if (!knownKeys.contains(key)) {
            parsed.unknown[key].push_back(value);
        }
    }

    for (const auto& key : knownKeys) {
        const auto found = parsed.values.find(key);
        if (found != parsed.values.end()) {
            parsed.normalized[key] = found->second;
        }
    }
    return parsed;
}

TextureResolution ResolveTexturePath(
    const std::string& propertyPath,
    const std::string& sourceValue,
    const PathIndex& pathIndex) {
    const auto normalizedProperty = NormalizeInternalPath(propertyPath);
    const auto propertyDir = InternalDirname(normalizedProperty);
    auto source = Trim(sourceValue);
    std::replace(source.begin(), source.end(), '\\', '/');

    TextureResolution resolution;
    auto add = [&resolution](const std::string& candidate, const std::string& reason) {
        const auto normalized = NormalizeInternalPath(candidate);
        if (normalized.empty() || normalized == ".." || normalized.starts_with("../")) {
            return;
        }
        const auto lower = LowerAscii(normalized);
        const auto duplicate = std::find_if(
            resolution.candidates.begin(), resolution.candidates.end(),
            [&lower](const TextureCandidate& existing) {
                return LowerAscii(existing.path) == lower;
            });
        if (duplicate == resolution.candidates.end()) {
            resolution.candidates.push_back({normalized, reason});
        }
    };

    if (source.empty()) {
        add(JoinInternal({propertyDir, ReplacePropertiesExtension(InternalBasename(normalizedProperty))}),
            "default-neighbor");
    } else if (source.starts_with("./")) {
        add(JoinInternal({propertyDir, source.substr(2)}), "property-relative");
    } else if (source.starts_with("~/")) {
        const auto lowerProperty = LowerAscii(normalizedProperty);
        std::string base;
        if (lowerProperty.find("/mcpatcher/") != std::string::npos) {
            base = "assets/minecraft/mcpatcher";
        } else if (lowerProperty.find("/optifine/") != std::string::npos) {
            base = "assets/minecraft/optifine";
        }
        add(JoinInternal({base, source.substr(2)}), "feature-root");
    } else if (IsNamespaceSource(source)) {
        const auto colon = source.find(':');
        add(JoinInternal({"assets", source.substr(0, colon), source.substr(colon + 1)}),
            "namespace");
    } else if (source.starts_with('/')) {
        add(source.substr(1), "pack-root");
    } else {
        add(JoinInternal({"assets/minecraft", source}), "assets-minecraft");
        add(JoinInternal({propertyDir, source}), "property-relative-fallback");
        add(source, "pack-root-fallback");
    }

    for (const auto& candidate : resolution.candidates) {
        const auto found = pathIndex.find(LowerAscii(candidate.path));
        if (found != pathIndex.end()) {
            resolution.exists = true;
            resolution.path = found->second;
            resolution.strategy = candidate.reason;
            return resolution;
        }
    }
    if (!resolution.candidates.empty()) {
        resolution.path = resolution.candidates.front().path;
        resolution.strategy = resolution.candidates.front().reason;
    }
    return resolution;
}

std::vector<std::string> DiscoverSkyProperties(
    const std::vector<std::string>& internalPaths) {
    std::vector<std::string> properties;
    for (const auto& path : internalPaths) {
        const auto normalized = NormalizeInternalPath(path);
        if (IsSkyPropertyPath(normalized)) {
            properties.push_back(normalized);
        }
    }
    std::sort(properties.begin(), properties.end(), [](const auto& left, const auto& right) {
        const auto leftIdentity = ParseLayerIdentity(left);
        const auto rightIdentity = ParseLayerIdentity(right);
        if (leftIdentity.worldNumber != rightIdentity.worldNumber) {
            return leftIdentity.worldNumber < rightIdentity.worldNumber;
        }
        if (leftIdentity.layerNumber != rightIdentity.layerNumber) {
            return leftIdentity.layerNumber < rightIdentity.layerNumber;
        }
        return left < right;
    });
    return properties;
}

fs::path ResolveLibraryRoot(const fs::path& outputPath) {
    const auto absolute = fs::absolute(outputPath).lexically_normal();
    return EqualsIgnoreCase(absolute.filename().wstring(), L"sky-library")
        ? absolute
        : absolute / L"sky-library";
}

std::string CreateCsv(const std::vector<PackResult>& results) {
    static const std::vector<std::string> headers = {
        "packId", "packName", "packType", "sourcePath", "packHash", "worldId",
        "layerId", "layout", "propertiesPath", "resolvedImagePath", "imageHash",
        "duplicateImageOf", "blend", "rotate", "speed", "startFadeIn", "endFadeIn",
        "endFadeOut", "weather", "days", "daysLoop", "biomes", "heights",
        "issueCount", "issues",
    };

    std::vector<std::vector<std::string>> rows{headers};
    for (const auto& pack : results) {
        if (pack.layers.empty()) {
            std::vector<std::string> issueMessages;
            for (const auto& issue : pack.issues) {
                issueMessages.push_back(issue.code + ": " + issue.message);
            }
            std::ostringstream issues;
            for (std::size_t index = 0; index < issueMessages.size(); ++index) {
                issues << (index == 0 ? "" : " | ") << issueMessages[index];
            }
            rows.push_back({
                pack.id, pack.name, PackKindName(pack.kind), PathToUtf8(pack.sourcePath),
                pack.hash, "", "", "", "", "", "", "", "", "", "", "", "", "", "",
                "", "", "", "", std::to_string(pack.issues.size()), issues.str(),
            });
            continue;
        }

        for (const auto& layer : pack.layers) {
            std::vector<const ScanIssue*> layerIssues;
            for (const auto& issue : pack.issues) {
                if (issue.layerPath == layer.propertiesPath) {
                    layerIssues.push_back(&issue);
                }
            }
            std::ostringstream issues;
            for (std::size_t index = 0; index < layerIssues.size(); ++index) {
                issues << (index == 0 ? "" : " | ") << layerIssues[index]->code << ": "
                       << layerIssues[index]->message;
            }
            rows.push_back({
                pack.id,
                pack.name,
                PackKindName(pack.kind),
                PathToUtf8(pack.sourcePath),
                pack.hash,
                layer.worldId,
                layer.layerId,
                layer.layout,
                layer.propertiesPath,
                layer.resolvedImagePath,
                layer.imageHash,
                layer.duplicateImageOf
                    ? layer.duplicateImageOf->packId + "/" + layer.duplicateImageOf->layerId
                    : "",
                NormalizedValue(layer, "blend"),
                NormalizedValue(layer, "rotate"),
                NormalizedValue(layer, "speed"),
                NormalizedValue(layer, "startFadeIn"),
                NormalizedValue(layer, "endFadeIn"),
                NormalizedValue(layer, "endFadeOut"),
                NormalizedValue(layer, "weather"),
                NormalizedValue(layer, "days"),
                NormalizedValue(layer, "daysLoop"),
                NormalizedValue(layer, "biomes"),
                NormalizedValue(layer, "heights"),
                std::to_string(layerIssues.size()),
                issues.str(),
            });
        }
    }

    std::ostringstream output;
    for (const auto& row : rows) {
        for (std::size_t index = 0; index < row.size(); ++index) {
            output << (index == 0 ? "" : ",") << CsvCell(row[index]);
        }
        output << "\n";
    }
    return output.str();
}

namespace {

struct CopyResult {
    std::string hash;
    std::uintmax_t size = 0;
};

class PackAdapter {
public:
    virtual ~PackAdapter() = default;
    [[nodiscard]] virtual const std::vector<std::string>& Paths() const = 0;
    [[nodiscard]] virtual const std::string& Hash() const = 0;
    [[nodiscard]] virtual std::string ReadText(
        const std::string& internalPath,
        const CancelToken& cancelToken) = 0;
    [[nodiscard]] virtual CopyResult CopyFile(
        const std::string& internalPath,
        const fs::path& destination,
        const CancelToken& cancelToken) = 0;
};

std::string ReadTextFileLimited(
    const fs::path& path,
    const CancelToken& cancelToken) {
    std::error_code error;
    const auto size = fs::file_size(path, error);
    if (error) {
        throw std::runtime_error("Could not inspect file: " + PathToUtf8(path));
    }
    if (size > kMaxPropertiesBytes) {
        throw std::runtime_error("Properties file is larger than 16 MiB: " + PathToUtf8(path));
    }
    ThrowIfCancelled(cancelToken);
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("Could not open file: " + PathToUtf8(path));
    }
    std::string value(static_cast<std::size_t>(size), '\0');
    if (size > 0) {
        input.read(value.data(), static_cast<std::streamsize>(value.size()));
    }
    if (!input && !input.eof()) {
        throw std::runtime_error("Could not read file: " + PathToUtf8(path));
    }
    return value;
}

class DirectoryAdapter final : public PackAdapter {
public:
    DirectoryAdapter(const fs::path& root, const CancelToken& cancelToken)
        : root_(root) {
        std::vector<std::pair<std::string, fs::path>> files;
        std::error_code error;
        fs::recursive_directory_iterator iterator(
            root_, fs::directory_options::skip_permission_denied, error);
        const fs::recursive_directory_iterator end;
        while (iterator != end) {
            ThrowIfCancelled(cancelToken);
            if (!error && iterator->is_regular_file(error)) {
                auto relative = iterator->path().lexically_relative(root_);
                auto internal = NormalizeInternalPath(PathToUtf8(relative));
                files.emplace_back(internal, iterator->path());
            }
            error.clear();
            iterator.increment(error);
        }

        std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) {
            return left.first < right.first;
        });

        Sha256 directoryHash;
        const char zero = '\0';
        for (const auto& [internal, physical] : files) {
            ThrowIfCancelled(cancelToken);
            paths_.push_back(internal);
            files_[LowerAscii(internal)] = physical;
            directoryHash.Update(internal);
            directoryHash.Update(&zero, 1);
            HashFileInto(physical, directoryHash, cancelToken);
            directoryHash.Update(&zero, 1);
        }
        hash_ = directoryHash.Finish();
    }

    const std::vector<std::string>& Paths() const override { return paths_; }
    const std::string& Hash() const override { return hash_; }

    std::string ReadText(
        const std::string& internalPath,
        const CancelToken& cancelToken) override {
        return ReadTextFileLimited(Find(internalPath), cancelToken);
    }

    CopyResult CopyFile(
        const std::string& internalPath,
        const fs::path& destination,
        const CancelToken& cancelToken) override {
        const auto source = Find(internalPath);
        EnsureDirectory(destination.parent_path());
        std::ifstream input(source, std::ios::binary);
        std::ofstream output(destination, std::ios::binary | std::ios::trunc);
        if (!input || !output) {
            throw std::runtime_error("Could not copy image to: " + PathToUtf8(destination));
        }

        Sha256 hash;
        std::uintmax_t total = 0;
        std::vector<char> buffer(kIoChunkSize);
        try {
            while (input) {
                ThrowIfCancelled(cancelToken);
                input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const auto count = input.gcount();
                if (count > 0) {
                    output.write(buffer.data(), count);
                    if (!output) {
                        throw std::runtime_error("Image write failed: " + PathToUtf8(destination));
                    }
                    hash.Update(buffer.data(), static_cast<std::size_t>(count));
                    total += static_cast<std::uintmax_t>(count);
                }
            }
            if (!input.eof()) {
                throw std::runtime_error("Image read failed: " + PathToUtf8(source));
            }
        } catch (...) {
            input.close();
            output.close();
            std::error_code ignored;
            fs::remove(destination, ignored);
            throw;
        }
        return {hash.Finish(), total};
    }

private:
    const fs::path& Find(const std::string& internalPath) const {
        const auto found = files_.find(LowerAscii(NormalizeInternalPath(internalPath)));
        if (found == files_.end()) {
            throw std::runtime_error("Missing file in folder pack: " + internalPath);
        }
        return found->second;
    }

    fs::path root_;
    std::vector<std::string> paths_;
    std::unordered_map<std::string, fs::path> files_;
    std::string hash_;
};

bool IsIgnoredZipEntry(const std::string& path) {
    return path.starts_with("__MACOSX/") || path.ends_with("/.DS_Store") ||
           path == ".DS_Store";
}

std::string DetectSingleZipRoot(const std::vector<std::string>& entryNames) {
    std::vector<std::string> normalized;
    for (const auto& entry : entryNames) {
        const auto path = NormalizeInternalPath(entry);
        if (!path.empty() && !IsIgnoredZipEntry(path)) {
            normalized.push_back(path);
        }
    }
    if (normalized.empty()) {
        return {};
    }

    const auto firstSlash = normalized.front().find('/');
    const auto first = normalized.front().substr(0, firstSlash);
    if (first.empty()) {
        return {};
    }
    for (const auto& entry : normalized) {
        const auto slash = entry.find('/');
        if (entry.substr(0, slash) != first) {
            return {};
        }
    }
    const auto lowerFirst = LowerAscii(first);
    if (lowerFirst == "assets" || lowerFirst == "terrain" ||
        lowerFirst == "pack.mcmeta") {
        return {};
    }

    const auto prefix = first + "/";
    for (const auto& entry : normalized) {
        if (!entry.starts_with(prefix)) {
            continue;
        }
        const auto stripped = LowerAscii(entry.substr(prefix.size()));
        if (stripped == "pack.mcmeta" ||
            stripped.starts_with("assets/minecraft/") ||
            stripped.starts_with("terrain/")) {
            return prefix;
        }
    }
    return {};
}

class ZipAdapter final : public PackAdapter {
public:
    ZipAdapter(const fs::path& path, const CancelToken& cancelToken)
        : sourcePath_(path), hash_(HashFile(path, cancelToken)) {
        errno_t openError = _wfopen_s(&file_, sourcePath_.c_str(), L"rb");
        if (openError != 0 || !file_) {
            throw std::runtime_error("Could not open ZIP: " + PathToUtf8(sourcePath_));
        }

        std::error_code sizeError;
        const auto archiveSize = fs::file_size(sourcePath_, sizeError);
        if (sizeError ||
            !mz_zip_reader_init_cfile(&archive_, file_, archiveSize, 0)) {
            const auto error = mz_zip_get_error_string(mz_zip_get_last_error(&archive_));
            std::fclose(file_);
            file_ = nullptr;
            throw std::runtime_error("Could not read ZIP " + PathToUtf8(sourcePath_) +
                                     ": " + (error ? error : "unknown ZIP error"));
        }
        initialized_ = true;

        try {
            std::vector<std::pair<std::string, mz_uint>> rawEntries;
            std::vector<std::string> names;
            const auto count = mz_zip_reader_get_num_files(&archive_);
            for (mz_uint index = 0; index < count; ++index) {
                ThrowIfCancelled(cancelToken);
                if (mz_zip_reader_is_file_a_directory(&archive_, index)) {
                    continue;
                }
                mz_zip_archive_file_stat stat{};
                if (!mz_zip_reader_file_stat(&archive_, index, &stat) ||
                    stat.m_filename[0] == '\0') {
                    continue;
                }
                auto normalized = NormalizeInternalPath(stat.m_filename);
                if (normalized.empty() || IsIgnoredZipEntry(normalized)) {
                    continue;
                }
                rawEntries.emplace_back(normalized, index);
                names.push_back(normalized);
            }

            const auto rootPrefix = DetectSingleZipRoot(names);
            for (const auto& [rawPath, index] : rawEntries) {
                auto internal = rawPath;
                if (!rootPrefix.empty() && internal.starts_with(rootPrefix)) {
                    internal = NormalizeInternalPath(internal.substr(rootPrefix.size()));
                }
                if (internal.empty() || IsIgnoredZipEntry(internal)) {
                    continue;
                }
                entries_[LowerAscii(internal)] = {internal, index};
            }
            paths_.reserve(entries_.size());
            for (const auto& [_, entry] : entries_) {
                paths_.push_back(entry.path);
            }
        } catch (...) {
            mz_zip_reader_end(&archive_);
            initialized_ = false;
            std::fclose(file_);
            file_ = nullptr;
            throw;
        }
    }

    ~ZipAdapter() override {
        if (initialized_) {
            mz_zip_reader_end(&archive_);
        }
        if (file_) {
            std::fclose(file_);
        }
    }

    const std::vector<std::string>& Paths() const override { return paths_; }
    const std::string& Hash() const override { return hash_; }

    std::string ReadText(
        const std::string& internalPath,
        const CancelToken& cancelToken) override {
        ThrowIfCancelled(cancelToken);
        const auto& entry = Find(internalPath);
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&archive_, entry.index, &stat)) {
            throw std::runtime_error("Could not inspect ZIP entry: " + entry.path);
        }
        if (stat.m_uncomp_size > kMaxPropertiesBytes) {
            throw std::runtime_error("Properties file is larger than 16 MiB: " + entry.path);
        }
        size_t size = 0;
        void* data = mz_zip_reader_extract_to_heap(&archive_, entry.index, &size, 0);
        if (!data && stat.m_uncomp_size != 0) {
            throw ZipError("Could not extract ZIP entry " + entry.path);
        }
        std::string value;
        if (data && size > 0) {
            value.assign(static_cast<const char*>(data), size);
        }
        mz_free(data);
        ThrowIfCancelled(cancelToken);
        return value;
    }

    CopyResult CopyFile(
        const std::string& internalPath,
        const fs::path& destination,
        const CancelToken& cancelToken) override {
        const auto& entry = Find(internalPath);
        EnsureDirectory(destination.parent_path());
        std::ofstream output(destination, std::ios::binary | std::ios::trunc);
        if (!output) {
            throw std::runtime_error("Could not create image: " + PathToUtf8(destination));
        }

        Sha256 hash;
        CallbackState state{&output, &hash, &cancelToken, 0};
        const auto extracted = mz_zip_reader_extract_to_callback(
            &archive_, entry.index, &ZipAdapter::WriteCallback, &state, 0);
        output.close();
        if (!extracted || !state.ok) {
            std::error_code ignored;
            fs::remove(destination, ignored);
            ThrowIfCancelled(cancelToken);
            throw ZipError("Could not extract ZIP image " + entry.path);
        }
        return {hash.Finish(), state.written};
    }

private:
    struct Entry {
        std::string path;
        mz_uint index = 0;
    };

    struct CallbackState {
        std::ofstream* output;
        Sha256* hash;
        const CancelToken* cancelToken;
        std::uintmax_t written;
        bool ok = true;
    };

    static size_t WriteCallback(
        void* opaque,
        mz_uint64 offset,
        const void* data,
        size_t size) {
        auto& state = *static_cast<CallbackState*>(opaque);
        if (state.cancelToken->IsCancelled() || offset != state.written) {
            state.ok = false;
            return 0;
        }
        state.output->write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        if (!*state.output) {
            state.ok = false;
            return 0;
        }
        state.hash->Update(data, size);
        state.written += size;
        return size;
    }

    const Entry& Find(const std::string& internalPath) const {
        const auto found = entries_.find(LowerAscii(NormalizeInternalPath(internalPath)));
        if (found == entries_.end()) {
            throw std::runtime_error("Missing file in ZIP pack: " + internalPath);
        }
        return found->second;
    }

    std::runtime_error ZipError(const std::string& prefix) const {
        const auto* detail = mz_zip_get_error_string(mz_zip_get_last_error(
            const_cast<mz_zip_archive*>(&archive_)));
        return std::runtime_error(prefix + ": " + (detail ? detail : "unknown ZIP error"));
    }

    fs::path sourcePath_;
    MZ_FILE* file_ = nullptr;
    mz_zip_archive archive_{};
    bool initialized_ = false;
    std::vector<std::string> paths_;
    std::unordered_map<std::string, Entry> entries_;
    std::string hash_;
};

struct PackCandidate {
    PackKind kind = PackKind::Folder;
    fs::path sourcePath;
    std::string name;
};

bool IsFolderPack(const fs::path& path) {
    std::error_code error;
    if (fs::is_regular_file(path / L"pack.mcmeta", error)) {
        return true;
    }
    const std::array<fs::path, 2> skyRoots = {
        path / L"assets" / L"minecraft" / L"mcpatcher" / L"sky",
        path / L"assets" / L"minecraft" / L"optifine" / L"sky",
    };
    for (const auto& root : skyRoots) {
        error.clear();
        if (fs::is_directory(root, error)) {
            return true;
        }
    }

    const auto terrain = path / L"terrain";
    fs::directory_iterator iterator(
        terrain, fs::directory_options::skip_permission_denied, error);
    const fs::directory_iterator end;
    while (!error && iterator != end) {
        if (iterator->is_directory(error) &&
            LowerAscii(PathToUtf8(iterator->path().filename())).starts_with("sky")) {
            return true;
        }
        iterator.increment(error);
    }
    return false;
}

bool IsZipPath(const fs::path& path) {
    return EqualsIgnoreCase(path.extension().wstring(), L".zip");
}

std::vector<PackCandidate> DiscoverPacks(
    const ScanRequest& request,
    const CancelToken& cancelToken,
    const ProgressCallback& progress) {
    const auto input = fs::absolute(request.inputPath).lexically_normal();
    std::error_code error;
    if (!fs::exists(input, error)) {
        throw std::runtime_error("Input path does not exist: " + PathToUtf8(input));
    }

    std::vector<PackCandidate> packs;
    std::set<std::string> seen;
    auto add = [&](PackKind kind, const fs::path& path) {
        const auto key = PackKindName(kind) + ":" + LowerAscii(PathToUtf8(path));
        if (seen.insert(key).second) {
            packs.push_back({kind, path, PathToUtf8(
                kind == PackKind::Zip ? path.stem() : path.filename())});
        }
    };

    if (fs::is_regular_file(input, error)) {
        if (request.includeZips && IsZipPath(input)) {
            add(PackKind::Zip, input);
        }
        return packs;
    }

    if (request.includeFolders && IsFolderPack(input)) {
        add(PackKind::Folder, input);
        return packs;
    }

    std::size_t visited = 0;
    fs::recursive_directory_iterator iterator(
        input, fs::directory_options::skip_permission_denied, error);
    const fs::recursive_directory_iterator end;
    while (iterator != end) {
        ThrowIfCancelled(cancelToken);
        ++visited;
        if (visited % 250 == 0) {
            Emit(progress, {
                ProgressKind::Discover,
                Severity::Info,
                "Discovering packs... " + std::to_string(visited) + " filesystem entries checked",
                "",
                packs.size(),
                0,
            });
        }

        error.clear();
        if (iterator->is_directory(error)) {
            if (request.includeFolders && IsFolderPack(iterator->path())) {
                add(PackKind::Folder, iterator->path());
                iterator.disable_recursion_pending();
            }
        } else if (request.includeZips && iterator->is_regular_file(error) &&
                   IsZipPath(iterator->path())) {
            add(PackKind::Zip, iterator->path());
        }
        error.clear();
        iterator.increment(error);
    }

    std::sort(packs.begin(), packs.end(), [](const auto& left, const auto& right) {
        return LowerAscii(PathToUtf8(left.sourcePath)) <
               LowerAscii(PathToUtf8(right.sourcePath));
    });
    return packs;
}

PathIndex BuildPathIndex(const std::vector<std::string>& paths) {
    PathIndex index;
    for (const auto& path : paths) {
        const auto normalized = NormalizeInternalPath(path);
        index[LowerAscii(normalized)] = normalized;
    }
    return index;
}

ScanIssue MakeIssue(
    std::string code,
    std::string message,
    const fs::path& packPath,
    std::string layerPath = {},
    Severity severity = Severity::Warning) {
    return {
        std::move(code),
        severity,
        std::move(message),
        packPath,
        std::move(layerPath),
    };
}

bool IsChildPath(const fs::path& root, const fs::path& child) {
    const auto relative = child.lexically_normal().lexically_relative(root.lexically_normal());
    if (relative.empty()) {
        return false;
    }
    for (const auto& component : relative) {
        if (component == L"..") {
            return false;
        }
    }
    return true;
}

void ResetPackOutput(const fs::path& libraryRoot, const fs::path& packOutput) {
    if (!IsChildPath(libraryRoot, packOutput)) {
        throw std::runtime_error(
            "Refusing to write outside library root: " + PathToUtf8(packOutput));
    }
    std::error_code error;
    fs::remove_all(packOutput, error);
    if (error) {
        throw std::runtime_error(
            "Could not reset pack output: " + PathToUtf8(packOutput) +
            " (" + error.message() + ")");
    }
    EnsureDirectory(packOutput);
}

PackResult ScanPack(
    const PackCandidate& candidate,
    const fs::path& libraryRoot,
    CancelToken& cancelToken,
    const ProgressCallback& progress,
    std::size_t completed,
    std::size_t total) {
    Emit(progress, {
        ProgressKind::Pack,
        Severity::Info,
        "Scanning " + candidate.name,
        "",
        completed,
        total,
    });
    ThrowIfCancelled(cancelToken);

    std::unique_ptr<PackAdapter> adapter;
    if (candidate.kind == PackKind::Zip) {
        adapter = std::make_unique<ZipAdapter>(candidate.sourcePath, cancelToken);
    } else {
        adapter = std::make_unique<DirectoryAdapter>(candidate.sourcePath, cancelToken);
    }

    const auto properties = DiscoverSkyProperties(adapter->Paths());
    const auto pathIndex = BuildPathIndex(adapter->Paths());
    PackResult result;
    result.name = candidate.name;
    result.kind = candidate.kind;
    result.sourcePath = candidate.sourcePath;
    result.hash = adapter->Hash();
    result.id = Slugify(result.name) + "_" + result.hash.substr(0, 12);
    result.outputDir = libraryRoot / L"packs" / Utf8ToWide(result.id);
    ResetPackOutput(libraryRoot, result.outputDir);

    try {
        if (properties.empty()) {
            result.issues.push_back(MakeIssue(
                "no-sky-properties",
                "No custom sky properties were found.",
                candidate.sourcePath));
        }

        for (const auto& propertyPath : properties) {
            ThrowIfCancelled(cancelToken);
            const auto identity = ParseLayerIdentity(propertyPath);
            const auto rawText = adapter->ReadText(propertyPath, cancelToken);
            auto settings = ParseProperties(rawText);
            for (const auto& duplicate : settings.duplicateKeys) {
                result.issues.push_back(MakeIssue(
                    "duplicate-key",
                    "Property key \"" + duplicate +
                        "\" appears more than once; the last value was used.",
                    candidate.sourcePath,
                    propertyPath));
            }

            std::string source;
            const auto sourceEntry = settings.normalized.find("source");
            if (sourceEntry != settings.normalized.end()) {
                source = sourceEntry->second;
            }
            auto texture = ResolveTexturePath(propertyPath, source, pathIndex);
            const auto layerDir =
                result.outputDir / L"layers" /
                Utf8ToWide(SafeFileName(identity.worldId, "world")) /
                Utf8ToWide(SafeFileName(identity.layerId, "layer"));
            EnsureDirectory(layerDir);

            SkyLayer layer;
            layer.id = identity.worldId + "/" + identity.layerId;
            layer.worldId = identity.worldId;
            layer.layerId = identity.layerId;
            layer.layout = identity.layout;
            layer.propertiesPath = propertyPath;
            layer.resolvedImagePath = texture.exists ? texture.path : "";
            layer.imageMissing = !texture.exists;
            layer.textureResolution = texture;
            layer.settings = std::move(settings);
            layer.outputPaths.layerDir = layerDir;
            layer.outputPaths.settingsProperties = layerDir / L"settings.properties";
            layer.outputPaths.settingsJson = layerDir / L"settings.json";
            WriteTextFile(layer.outputPaths.settingsProperties, rawText);

            if (texture.exists) {
                const auto imageName =
                    SafeFileName(InternalBasename(texture.path), "sky.png");
                layer.outputPaths.image = layerDir / Utf8ToWide(imageName);
                const auto copied = adapter->CopyFile(
                    texture.path, layer.outputPaths.image, cancelToken);
                layer.imageHash = copied.hash;
                layer.imageSizeBytes = copied.size;
            } else {
                result.issues.push_back(MakeIssue(
                    "missing-image",
                    "Could not resolve sky texture for " + propertyPath + ".",
                    candidate.sourcePath,
                    propertyPath));
            }
            result.layers.push_back(std::move(layer));
        }

        WritePackJson(result);
        for (const auto& layer : result.layers) {
            WriteLayerJson(result, layer);
        }
    } catch (...) {
        if (cancelToken.IsCancelled()) {
            std::error_code ignored;
            fs::remove_all(result.outputDir, ignored);
        }
        throw;
    }

    Emit(progress, {
        ProgressKind::Pack,
        Severity::Info,
        result.name + ": " + std::to_string(result.layers.size()) +
            (result.layers.size() == 1 ? " sky layer, " : " sky layers, ") +
            std::to_string(result.issues.size()) +
            (result.issues.size() == 1 ? " issue" : " issues"),
        result.id,
        completed + 1,
        total,
    });
    return result;
}

std::size_t MarkDuplicateImages(std::vector<PackResult>& results) {
    std::unordered_map<std::string, DuplicateImageRef> firstByHash;
    std::size_t duplicateCount = 0;
    for (auto& pack : results) {
        for (auto& layer : pack.layers) {
            if (layer.imageHash.empty()) {
                continue;
            }
            const auto found = firstByHash.find(layer.imageHash);
            if (found != firstByHash.end()) {
                layer.duplicateImageOf = found->second;
                ++duplicateCount;
            } else {
                firstByHash.emplace(layer.imageHash, DuplicateImageRef{
                    pack.id,
                    pack.name,
                    layer.id,
                });
            }
        }
    }
    return duplicateCount;
}

ScanSummary Summarize(const std::vector<PackResult>& results, bool cancelled) {
    ScanSummary summary;
    summary.cancelled = cancelled;
    summary.packsScanned = results.size();
    for (const auto& pack : results) {
        if (!pack.layers.empty()) {
            ++summary.packsWithSky;
        }
        summary.layers += pack.layers.size();
        for (const auto& layer : pack.layers) {
            summary.missingImages += layer.imageMissing ? 1 : 0;
            summary.duplicateImages += layer.duplicateImageOf ? 1 : 0;
        }
        for (const auto& issue : pack.issues) {
            summary.warnings += issue.severity == Severity::Warning ? 1 : 0;
            summary.errors += issue.severity == Severity::Error ? 1 : 0;
        }
    }
    return summary;
}

}  // namespace

ScanResult ScanAndExtract(
    const ScanRequest& request,
    CancelToken& cancelToken,
    const ProgressCallback& progress,
    const PackCompletedCallback& packCompleted) {
    if (request.inputPath.empty()) {
        throw std::invalid_argument("Choose an input folder or ZIP file.");
    }
    if (request.outputPath.empty()) {
        throw std::invalid_argument("Choose an output folder.");
    }

    ScanResult result;
    result.scannedAt = IsoTimestamp();
    result.inputPath = fs::absolute(request.inputPath).lexically_normal();
    result.outputPath = ResolveLibraryRoot(request.outputPath);
    result.catalogPath = result.outputPath / L"catalog.json";
    result.catalogCsvPath = result.outputPath / L"catalog.csv";
    result.request = request;
    result.request.inputPath = result.inputPath;
    result.request.outputPath = result.outputPath;

    EnsureDirectory(result.outputPath);
    Emit(progress, {
        ProgressKind::Start,
        Severity::Info,
        "Preparing scan in " + PathToUtf8(result.inputPath),
        "",
        0,
        0,
    });

    std::vector<PackCandidate> candidates;
    try {
        candidates = DiscoverPacks(result.request, cancelToken, progress);
    } catch (const Cancelled&) {
        // A cancelled discovery still produces a valid empty/partial catalog.
    }
    Emit(progress, {
        ProgressKind::Discover,
        Severity::Info,
        "Found " + std::to_string(candidates.size()) +
            (candidates.size() == 1 ? " candidate pack." : " candidate packs."),
        "",
        0,
        candidates.size(),
    });

    for (std::size_t index = 0;
         index < candidates.size() && !cancelToken.IsCancelled();
         ++index) {
        const auto& candidate = candidates[index];
        try {
            result.packs.push_back(ScanPack(
                candidate,
                result.outputPath,
                cancelToken,
                progress,
                index,
                candidates.size()));
            if (packCompleted) {
                packCompleted(result.packs.back());
            }
        } catch (const Cancelled&) {
            break;
        } catch (const std::exception& error) {
            PackResult failed;
            failed.name = candidate.name;
            failed.kind = candidate.kind;
            failed.sourcePath = candidate.sourcePath;
            failed.hash = HashString(PathToUtf8(candidate.sourcePath));
            failed.id = Slugify(failed.name) + "_" + failed.hash.substr(0, 12);
            failed.issues.push_back(MakeIssue(
                "scan-failed",
                error.what(),
                candidate.sourcePath,
                "",
                Severity::Error));
            Emit(progress, {
                ProgressKind::Pack,
                Severity::Error,
                candidate.name + ": " + error.what(),
                failed.id,
                index + 1,
                candidates.size(),
            });
            result.packs.push_back(std::move(failed));
            if (packCompleted) {
                packCompleted(result.packs.back());
            }
        }
        std::this_thread::yield();
    }

    MarkDuplicateImages(result.packs);
    for (const auto& pack : result.packs) {
        if (pack.outputDir.empty()) {
            continue;
        }
        WritePackJson(pack);
        for (const auto& layer : pack.layers) {
            WriteLayerJson(pack, layer);
        }
    }

    result.cancelled = cancelToken.IsCancelled();
    result.ok = !result.cancelled;
    result.summary = Summarize(result.packs, result.cancelled);
    WriteCatalogJson(result);
    WriteTextFile(result.catalogCsvPath, CreateCsv(result.packs));

    Emit(progress, {
        ProgressKind::Complete,
        result.cancelled ? Severity::Warning : Severity::Info,
        result.cancelled
            ? "Scan cancelled after " + std::to_string(result.summary.packsScanned) +
                  (result.summary.packsScanned == 1 ? " pack." : " packs.")
            : "Scan complete: " + std::to_string(result.summary.layers) +
                  (result.summary.layers == 1 ? " sky layer extracted."
                                              : " sky layers extracted."),
        "",
        result.summary.packsScanned,
        candidates.size(),
    });
    return result;
}

}  // namespace sky
