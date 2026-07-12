#pragma once

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky {

namespace fs = std::filesystem;

inline constexpr std::size_t kIoChunkSize = 1024 * 1024;

enum class PackKind { Folder, Zip };
enum class Severity { Info, Warning, Error };
enum class ProgressKind { Start, Discover, Pack, Complete };

struct ScanRequest {
    fs::path inputPath;
    fs::path outputPath;
    bool includeZips = true;
    bool includeFolders = true;
};

class CancelToken {
public:
    void Cancel() noexcept { cancelled_.store(true, std::memory_order_relaxed); }
    [[nodiscard]] bool IsCancelled() const noexcept {
        return cancelled_.load(std::memory_order_relaxed);
    }

private:
    std::atomic_bool cancelled_{false};
};

struct ProgressEvent {
    ProgressKind kind = ProgressKind::Pack;
    Severity level = Severity::Info;
    std::string message;
    std::string packId;
    std::size_t completed = 0;
    std::size_t total = 0;
};

using ProgressCallback = std::function<void(const ProgressEvent&)>;

struct ScanIssue {
    std::string code;
    Severity severity = Severity::Warning;
    std::string message;
    fs::path packPath;
    std::string layerPath;
};

struct PropertyEntry {
    std::size_t line = 0;
    std::string key;
    std::string value;
    std::string separator;
    std::string raw;
};

struct ParsedSkySettings {
    std::map<std::string, std::string> normalized;
    std::map<std::string, std::string> values;
    std::map<std::string, std::vector<std::string>> allValues;
    std::map<std::string, std::vector<std::string>> unknown;
    std::vector<PropertyEntry> entries;
    std::vector<std::string> duplicateKeys;
    std::string rawText;
};

struct TextureCandidate {
    std::string path;
    std::string reason;
};

struct TextureResolution {
    bool exists = false;
    std::string path;
    std::vector<TextureCandidate> candidates;
    std::string strategy = "unresolved";
};

struct DuplicateImageRef {
    std::string packId;
    std::string packName;
    std::string layerId;
};

struct LayerOutputPaths {
    fs::path layerDir;
    fs::path settingsProperties;
    fs::path settingsJson;
    fs::path image;
};

struct SkyLayer {
    std::string id;
    std::string worldId;
    std::string layerId;
    std::string layout;
    std::string propertiesPath;
    std::string resolvedImagePath;
    bool imageMissing = false;
    std::string imageHash;
    std::uintmax_t imageSizeBytes = 0;
    std::optional<DuplicateImageRef> duplicateImageOf;
    TextureResolution textureResolution;
    ParsedSkySettings settings;
    LayerOutputPaths outputPaths;
};

struct PackResult {
    std::string id;
    std::string name;
    PackKind kind = PackKind::Folder;
    fs::path sourcePath;
    std::string hash;
    fs::path outputDir;
    std::vector<SkyLayer> layers;
    std::vector<ScanIssue> issues;
};

using PackCompletedCallback = std::function<void(const PackResult&)>;

struct ScanSummary {
    bool cancelled = false;
    std::size_t packsScanned = 0;
    std::size_t packsWithSky = 0;
    std::size_t layers = 0;
    std::size_t missingImages = 0;
    std::size_t duplicateImages = 0;
    std::size_t warnings = 0;
    std::size_t errors = 0;
};

struct ScanResult {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::string scannedAt;
    fs::path inputPath;
    fs::path outputPath;
    fs::path catalogPath;
    fs::path catalogCsvPath;
    ScanRequest request;
    ScanSummary summary;
    std::vector<PackResult> packs;
};

using PathIndex = std::unordered_map<std::string, std::string>;

[[nodiscard]] ParsedSkySettings ParseProperties(std::string rawText);
[[nodiscard]] TextureResolution ResolveTexturePath(
    const std::string& propertyPath,
    const std::string& sourceValue,
    const PathIndex& pathIndex);
[[nodiscard]] std::vector<std::string> DiscoverSkyProperties(
    const std::vector<std::string>& internalPaths);
[[nodiscard]] fs::path ResolveLibraryRoot(const fs::path& outputPath);
[[nodiscard]] std::string CreateCsv(const std::vector<PackResult>& results);
[[nodiscard]] std::string NormalizeInternalPath(std::string value);
[[nodiscard]] std::string PathToUtf8(const fs::path& value);
[[nodiscard]] std::wstring Utf8ToWide(const std::string& value);
[[nodiscard]] std::string WideToUtf8(const std::wstring& value);

ScanResult ScanAndExtract(
    const ScanRequest& request,
    CancelToken& cancelToken,
    const ProgressCallback& progress = {},
    const PackCompletedCallback& packCompleted = {});

}  // namespace sky
