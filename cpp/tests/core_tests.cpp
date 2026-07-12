#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "sky_extractor/core.hpp"
#include "miniz.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

int failures = 0;
int tests = 0;

void Expect(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename Left, typename Right>
void ExpectEqual(const Left& left, const Right& right, const std::string& message) {
    if (!(left == right)) {
        throw std::runtime_error(message);
    }
}

void Run(const std::string& name, const std::function<void()>& test) {
    ++tests;
    try {
        test();
        std::cout << "[PASS] " << name << "\n";
    } catch (const std::exception& error) {
        ++failures;
        std::cerr << "[FAIL] " << name << ": " << error.what() << "\n";
    }
}

class TempRoot {
public:
    TempRoot() {
        const auto unique =
            std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count());
        path = fs::temp_directory_path() / (L"sky-extractor-cpp-" + unique);
        fs::create_directories(path);
    }

    ~TempRoot() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }

    fs::path path;
};

void WriteFile(const fs::path& path, const std::string& value) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        throw std::runtime_error("Could not create test fixture.");
    }
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
}

std::string ReadFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(
        std::istreambuf_iterator<char>(input),
        std::istreambuf_iterator<char>());
}

void CreateZip(
    const fs::path& path,
    const std::vector<std::pair<std::string, std::string>>& entries) {
    fs::create_directories(path.parent_path());
    MZ_FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"w+b") != 0 || !file) {
        throw std::runtime_error("Could not create test ZIP.");
    }

    mz_zip_archive archive{};
    if (!mz_zip_writer_init_cfile(&archive, file, 0)) {
        std::fclose(file);
        throw std::runtime_error("Could not initialize test ZIP.");
    }
    for (const auto& [name, contents] : entries) {
        if (!mz_zip_writer_add_mem(
                &archive,
                name.c_str(),
                contents.data(),
                contents.size(),
                MZ_BEST_COMPRESSION)) {
            mz_zip_writer_end(&archive);
            std::fclose(file);
            throw std::runtime_error("Could not add test ZIP entry.");
        }
    }
    if (!mz_zip_writer_finalize_archive(&archive)) {
        mz_zip_writer_end(&archive);
        std::fclose(file);
        throw std::runtime_error("Could not finalize test ZIP.");
    }
    mz_zip_writer_end(&archive);
    std::fclose(file);
}

sky::PathIndex MakeIndex(const std::vector<std::string>& paths) {
    sky::PathIndex index;
    for (const auto& path : paths) {
        std::string lower = path;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        index[lower] = path;
    }
    return index;
}

void TestProperties() {
    const std::string raw =
        "# comment\n"
        "source = ./sky day.png\n"
        "blend=add\n"
        "blend : screen\n"
        "custom.key: value\\:with\\=escapes\n"
        "weather clear rain";
    const auto parsed = sky::ParseProperties(raw);
    ExpectEqual(parsed.rawText, raw, "Raw properties text changed.");
    ExpectEqual(parsed.normalized.at("source"), std::string("./sky day.png"),
                "Source was not normalized.");
    ExpectEqual(parsed.normalized.at("blend"), std::string("screen"),
                "Repeated key did not use the final value.");
    ExpectEqual(parsed.normalized.at("weather"), std::string("clear rain"),
                "Whitespace separator was not parsed.");
    ExpectEqual(parsed.duplicateKeys, std::vector<std::string>{"blend"},
                "Duplicate key was not tracked.");
    ExpectEqual(parsed.unknown.at("custom.key"),
                std::vector<std::string>{"value:with=escapes"},
                "Unknown escaped value was not preserved.");
    ExpectEqual(parsed.entries.size(), std::size_t(5), "Wrong property entry count.");
}

void TestSourceResolution() {
    const std::string property =
        "assets/minecraft/mcpatcher/sky/world0/sky1.properties";

    auto resolved = sky::ResolveTexturePath(
        property,
        "textures/sky/night.png",
        MakeIndex({"assets/minecraft/textures/sky/night.png"}));
    Expect(resolved.exists && resolved.strategy == "assets-minecraft",
           "Plain path did not resolve under assets/minecraft.");

    resolved = sky::ResolveTexturePath(
        property,
        "./sky1.png",
        MakeIndex({"assets/minecraft/mcpatcher/sky/world0/sky1.png"}));
    Expect(resolved.exists && resolved.strategy == "property-relative",
           "./ source did not resolve relative to the properties file.");

    resolved = sky::ResolveTexturePath(
        property,
        "~/sky/world0/clouds.png",
        MakeIndex({"assets/minecraft/mcpatcher/sky/world0/clouds.png"}));
    Expect(resolved.exists && resolved.strategy == "feature-root",
           "~/ source did not resolve relative to MCPatcher.");

    resolved = sky::ResolveTexturePath(
        property,
        "minecraft:environment/end_sky.png",
        MakeIndex({"assets/minecraft/environment/end_sky.png"}));
    Expect(resolved.exists && resolved.strategy == "namespace",
           "Namespace source did not resolve.");

    resolved = sky::ResolveTexturePath(
        property,
        "",
        MakeIndex({"assets/minecraft/mcpatcher/sky/world0/sky1.png"}));
    Expect(resolved.exists && resolved.strategy == "default-neighbor",
           "Missing source did not use the matching neighboring PNG.");

    resolved = sky::ResolveTexturePath(property, "./missing.png", {});
    Expect(!resolved.exists &&
               resolved.path == "assets/minecraft/mcpatcher/sky/world0/missing.png",
           "Missing image candidates were not returned.");
}

void TestPropertyDiscovery() {
    const auto properties = sky::DiscoverSkyProperties({
        "assets/minecraft/mcpatcher/sky/world0/sky1.properties",
        "assets/minecraft/optifine/sky/world1/sky2.properties",
        "terrain/sky0/sky3.properties",
        "assets/minecraft/textures/block/stone.properties",
    });
    ExpectEqual(properties, std::vector<std::string>({
        "assets/minecraft/mcpatcher/sky/world0/sky1.properties",
        "terrain/sky0/sky3.properties",
        "assets/minecraft/optifine/sky/world1/sky2.properties",
    }), "Sky property layouts or ordering are wrong.");
}

void TestFolderExtraction() {
    TempRoot temp;
    const auto input = temp.path / L"packs";
    const auto output = temp.path / L"out";
    const auto pack = input / L"Blue Sky Pack";
    WriteFile(pack / L"pack.mcmeta", R"({"pack":{"description":"Blue"}})");
    std::string properties = "source=./sky1.png\nblend=add\nrotate=true\ncustom=";
    properties.push_back(static_cast<char>(0xff));
    properties.push_back('\n');
    WriteFile(
        pack / L"assets" / L"minecraft" / L"mcpatcher" / L"sky" / L"world0" /
            L"sky1.properties",
        properties);
    WriteFile(
        pack / L"assets" / L"minecraft" / L"mcpatcher" / L"sky" / L"world0" /
            L"sky1.png",
        "blue sky");

    sky::CancelToken token;
    const auto result = sky::ScanAndExtract({input, output, true, true}, token);
    Expect(result.ok, "Folder scan did not complete.");
    ExpectEqual(result.summary.layers, std::size_t(1), "Folder sky layer was not extracted.");
    ExpectEqual(result.packs.front().layers.front().settings.normalized.at("blend"),
                std::string("add"), "Folder properties were not parsed.");
    Expect(fs::exists(result.catalogPath), "catalog.json was not written.");
    Expect(fs::exists(result.catalogCsvPath), "catalog.csv was not written.");
    Expect(fs::exists(result.packs.front().layers.front().outputPaths.image),
           "Folder image was not copied.");
    Expect(ReadFile(result.catalogPath).find("\\u00ff") != std::string::npos,
           "Invalid legacy property bytes did not receive JSON-safe escaping.");
}

void TestZipExtraction() {
    TempRoot temp;
    const auto input = temp.path / L"packs";
    const auto output = temp.path / L"out";
    const auto zipPath = input / L"Night Pack.zip";
    CreateZip(zipPath, {
        {"assets/minecraft/optifine/sky/world0/sky0.properties",
         "source=./night.png\nspeed=0.5\n"},
        {"assets/minecraft/optifine/sky/world0/night.png", "night sky"},
    });

    sky::CancelToken token;
    const auto result = sky::ScanAndExtract({input, output, true, true}, token);
    ExpectEqual(result.summary.layers, std::size_t(1), "ZIP sky layer was not extracted.");
    Expect(result.packs.front().kind == sky::PackKind::Zip, "ZIP pack kind was lost.");
    ExpectEqual(result.packs.front().layers.front().settings.normalized.at("speed"),
                std::string("0.5"), "ZIP settings were not parsed.");
    ExpectEqual(result.packs.front().layers.front().imageHash.size(), std::size_t(64),
                "ZIP image was not hashed with SHA-256.");
}

void TestNestedZipExtraction() {
    TempRoot temp;
    const auto input = temp.path / L"packs";
    const auto output = temp.path / L"out";
    CreateZip(input / L"Nested Root Pack.zip", {
        {"Nested Root/pack.mcmeta", "{}"},
        {"Nested Root/assets/minecraft/mcpatcher/sky/world0/sky2.properties",
         "blend=screen\n"},
        {"Nested Root/assets/minecraft/mcpatcher/sky/world0/sky2.png", "nested sky"},
    });

    sky::CancelToken token;
    const auto result = sky::ScanAndExtract({input, output, true, true}, token);
    ExpectEqual(result.summary.layers, std::size_t(1),
                "Nested-root ZIP sky layer was not extracted.");
    const auto& layer = result.packs.front().layers.front();
    ExpectEqual(layer.propertiesPath,
                std::string("assets/minecraft/mcpatcher/sky/world0/sky2.properties"),
                "Nested ZIP root was not removed.");
    Expect(!layer.imageMissing, "Nested ZIP image was not resolved.");
}

void TestCsvEscaping() {
    sky::PackResult pack;
    pack.id = "pack_123";
    pack.name = "Quote \"Pack\", One";
    pack.kind = sky::PackKind::Zip;
    pack.sourcePath = L"C:\\packs\\quote.zip";
    pack.hash = "abc";
    sky::SkyLayer layer;
    layer.worldId = "world0";
    layer.layerId = "sky1";
    layer.layout = "mcpatcher";
    layer.propertiesPath = "assets/minecraft/mcpatcher/sky/world0/sky1.properties";
    layer.resolvedImagePath = "assets/minecraft/mcpatcher/sky/world0/sky1.png";
    layer.imageHash = "hash";
    layer.settings.normalized["blend"] = "add";
    layer.duplicateImageOf = sky::DuplicateImageRef{"pack_000", "First", "world0/sky1"};
    pack.layers.push_back(layer);

    const auto csv = sky::CreateCsv({pack});
    Expect(csv.find("\"Quote \"\"Pack\"\", One\"") != std::string::npos,
           "CSV quotes and commas were not escaped.");
    Expect(csv.find("pack_000/world0/sky1") != std::string::npos,
           "CSV duplicate reference was omitted.");
}

void TestDuplicateImages() {
    TempRoot temp;
    const auto input = temp.path / L"packs";
    const auto output = temp.path / L"out";
    for (const auto* name : {L"First Pack", L"Second Pack"}) {
        const auto pack = input / name;
        WriteFile(pack / L"pack.mcmeta", "{}");
        WriteFile(
            pack / L"assets" / L"minecraft" / L"mcpatcher" / L"sky" / L"world0" /
                L"sky1.properties",
            "blend=add\n");
        WriteFile(
            pack / L"assets" / L"minecraft" / L"mcpatcher" / L"sky" / L"world0" /
                L"sky1.png",
            "same sky bytes");
    }

    sky::CancelToken token;
    const auto result = sky::ScanAndExtract({input, output, true, true}, token);
    ExpectEqual(result.summary.duplicateImages, std::size_t(1),
                "Duplicate sky image was not flagged.");
    Expect(result.packs[1].layers[0].duplicateImageOf.has_value(),
           "Duplicate reference was not added to the second pack.");
}

void TestCancellation() {
    TempRoot temp;
    const auto input = temp.path / L"packs";
    fs::create_directories(input);
    sky::CancelToken token;
    token.Cancel();
    const auto result = sky::ScanAndExtract(
        {input, temp.path / L"out", true, true}, token);
    Expect(result.cancelled && !result.ok, "Pre-cancelled scan did not stop.");
    Expect(fs::exists(result.catalogPath), "Cancelled scan did not write a catalog.");
}

}  // namespace

int main() {
    Run("properties preserve comments, repeats, whitespace, and custom keys", TestProperties);
    Run("source resolution handles all supported path forms", TestSourceResolution);
    Run("sky discovery matches MCPatcher, OptiFine, and terrain layouts", TestPropertyDiscovery);
    Run("unzipped pack extraction", TestFolderExtraction);
    Run("ZIP pack extraction", TestZipExtraction);
    Run("single nested ZIP root extraction", TestNestedZipExtraction);
    Run("catalog CSV escaping and duplicate references", TestCsvEscaping);
    Run("duplicate image hashes are linked across packs", TestDuplicateImages);
    Run("cooperative cancellation writes a partial catalog", TestCancellation);

    std::cout << "\n" << (tests - failures) << "/" << tests << " tests passed.\n";
    return failures == 0 ? 0 : 1;
}
