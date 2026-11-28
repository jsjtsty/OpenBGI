#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include "bindings/arc_program_provider.hpp"
#include "resources/directory_index.hpp"
#include "resources/translation_detection.hpp"

using namespace obgi;

namespace {
struct Directory {
    std::filesystem::path path;
    Directory() {
        static std::atomic<unsigned> serial{};
        path = std::filesystem::temp_directory_path() /
            ("obgi_resources_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" + std::to_string(serial++));
        std::filesystem::create_directory(path);
    }
    ~Directory() { std::error_code ec; std::filesystem::remove_all(path, ec); }
};
void write(const std::filesystem::path& path, const std::string& data) {
    std::ofstream file(path, std::ios::binary);
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    REQUIRE(file.good());
}
void archive(const std::filesystem::path& path, const std::string& name, const std::string& data) {
    std::string file(16 + 128, '\0');
    std::memcpy(file.data(), "BURIKO ARC20", 12);
    file[12] = 1;
    std::memcpy(file.data() + 16, name.data(), name.size());
    const auto size = static_cast<std::uint32_t>(data.size());
    for (int i = 0; i < 4; ++i) file[16 + 0x64 + i] = static_cast<char>(size >> (i * 8));
    write(path, file + data);
}
std::string text(const Result<std::vector<std::uint8_t>>& bytes) {
    REQUIRE(bytes);
    return std::string(bytes->begin(), bytes->end());
}
} // namespace

TEST_CASE("resource search paths consistently override archives for media") {
    Directory dir;
    archive(dir.path / "data.arc", "same", "archive");
    write(dir.path / "same", "loose");
    std::filesystem::create_directory(dir.path / "override");
    write(dir.path / "override/same", "override");
    ArcResourceFinder resources(dir.path);
    CHECK(text(resources.read("data", "same")) == "loose");
    resources.add_search_path("override");
    CHECK(text(resources.read("data", "same")) == "override");
    CHECK(resources.exists("data", "same"));
    CHECK(resources.exists_in_archives("data", "same"));
    write(dir.path / "loose_only", "content");
    CHECK(resources.exists("data", "loose_only"));
    CHECK_FALSE(resources.exists_in_archives("data", "loose_only"));
    // Executable modules deliberately use exact archive lookup through the same store.
    ArcProgramProvider programs(resources);
    CHECK(text(programs.load("data.arc", "same")) == "archive");
    CHECK_FALSE(programs.load("missing.arc", "same"));
}

TEST_CASE("media views retain their archive and honor loose overrides") {
    Directory dir;
    archive(dir.path / "data.arc", "movie.mpg", "archive media");
    MediaResource held;
    {
        ArcResourceFinder resources(dir.path);
        auto media = resources.open_media("data", "movie.mpg"); REQUIRE(media);
        held = *media;
        write(dir.path / "movie.mpg", "loose media");
        auto loose = resources.open_media("data", "movie.mpg"); REQUIRE(loose);
        CHECK(std::string(loose->bytes.begin(), loose->bytes.end()) == "loose media");
    }
    CHECK(std::string(held.bytes.begin(), held.bytes.end()) == "archive media");
}

TEST_CASE("corrupt selected archives are reported instead of silently selecting another copy") {
    Directory dir;
    archive(dir.path / "other.arc", "same", "wrong copy");
    write(dir.path / "broken.arc", "bad");
    ArcResourceFinder resources(dir.path);
    auto result = resources.read("broken", "same");
    REQUIRE_FALSE(result);
    CHECK(result.error().code == Errc::Format);
}

TEST_CASE("directory negative index refreshes and supports explicit invalidation") {
    Directory dir;
    DirectoryIndex index;
    const auto file = dir.path / "new.sud";
    CHECK_FALSE(index.is_regular_file(file, 1));
    write(file, "x");
    CHECK_FALSE(index.is_regular_file(file, 1)); // external changes become visible on the next frame
    CHECK(index.is_regular_file(file, 2));
    std::filesystem::remove(file);
    CHECK_FALSE(index.is_regular_file(file, 2)); // positives still consult the filesystem
    write(dir.path / "later.sud", "x");
    CHECK_FALSE(index.is_regular_file(dir.path / "later.sud", 2));
    index.clear();
    CHECK(index.is_regular_file(dir.path / "later.sud", 2));
    CHECK(index.is_regular_file(file, 3) == false);
}

TEST_CASE("PackFile archives read members and reject malformed directories") {
    Directory dir;
    std::string bytes(16 + 2 * 32, '\0');
    std::memcpy(bytes.data(), "PackFile    ", 12);
    bytes[12] = 2;
    std::memcpy(bytes.data() + 16, "First", 5);
    bytes[16 + 20] = 3;
    std::memcpy(bytes.data() + 48, "second", 6);
    bytes[48 + 16] = 3;
    bytes[48 + 20] = 4;
    write(dir.path / "old.arc", bytes + "abcdefg");
    auto arc = Arc::open(dir.path / "old.arc"); REQUIRE(arc);
    auto first = arc->find("FIRST"); REQUIRE(first);
    auto second = arc->find("Second"); REQUIRE(second);
    auto data = arc->data(*second);
    CHECK(std::string(data.begin(), data.end()) == "defg");
    bytes[48 + 20] = 9;
    write(dir.path / "bad.arc", bytes + "abcdefg");
    CHECK_FALSE(Arc::open(dir.path / "bad.arc"));
    bytes[12] = static_cast<char>(0xff);
    write(dir.path / "short.arc", bytes);
    CHECK_FALSE(Arc::open(dir.path / "short.arc"));
}

TEST_CASE("Eustia GBK detection requires both translation signatures") {
    Directory dir;
    std::string script = "BurikoCompiledScriptVer1.00";
    script.resize(0x120, '\0');
    script += "\xc8\xcb\xc9\xfa\xb2\xbb\xc8\xe7\xd2\xe2\xca\xc2\xa3\xac\xca\xae";
    archive(dir.path / "data01000.arc", "aiy00010", script);
    { ArcResourceFinder resources(dir.path); CHECK_FALSE(has_gbk_story_patch(resources)); }
    script += "\xca\xc0\xbc\xe4\xb5\xc4\xcd\xf2\xce\xef\xbd\xd4\xb1\xbb\xd7\xb0";
    archive(dir.path / "data01000.arc", "aiy00010", script);
    { ArcResourceFinder resources(dir.path); CHECK(has_gbk_story_patch(resources)); }
}

TEST_CASE("Senmomo UTF-8 detection identifies the patched archive") {
    Directory dir;
    std::string script = "BurikoCompiledScriptVer1.00";
    script.resize(0x120, '\0');
    script += "我和艾尔莎已经同居一个月了。";
    archive(dir.path / "data01000.arc", "hatfd_000050", script);
    { ArcResourceFinder resources(dir.path); CHECK_FALSE(has_senmomo_utf8_patch(resources)); }
    script += "工作结束后的艾尔莎回来了。";
    archive(dir.path / "data01000.arc", "hatfd_000050", script);
    { ArcResourceFinder resources(dir.path); CHECK(has_senmomo_utf8_patch(resources)); }
}
