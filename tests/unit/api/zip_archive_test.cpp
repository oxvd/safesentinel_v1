#include "api/zip_archive.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "core/result.hpp"

namespace {

using sentinel::api::build_zip;
using sentinel::api::build_zip_file;
using sentinel::api::read_zip;
using sentinel::api::ZipEntry;
using sentinel::api::ZipSource;
using sentinel::core::ErrorCode;

}  // namespace

TEST(ZipArchiveTest, RoundTripsStoredEntriesIncludingBinaryData) {
  const std::string binary("\x00\xFF\x10\x00", 4);
  const std::vector<ZipEntry> entries{
      {"config.json", "{\"ok\":true}\n"},
      {"logs/sentinel.log", "line1\nline2\n"},
      {"models/bin.dat", binary},
      {"empty.txt", ""},
  };
  const std::string archive = build_zip(entries);
  ASSERT_GT(archive.size(), 22U);
  const auto parsed = read_zip(archive);
  ASSERT_TRUE(parsed.ok()) << parsed.error().describe();
  ASSERT_EQ(parsed.value().size(), entries.size());
  for (std::size_t i = 0; i < entries.size(); ++i) {
    EXPECT_EQ(parsed.value()[i].name, entries[i].name);
    EXPECT_EQ(parsed.value()[i].data, entries[i].data);
    EXPECT_EQ(parsed.value()[i].data.size(), entries[i].data.size());
  }
  const std::string empty_archive = build_zip({});
  const auto empty_parsed = read_zip(empty_archive);
  ASSERT_TRUE(empty_parsed.ok());
  EXPECT_TRUE(empty_parsed.value().empty());
}

TEST(ZipArchiveTest, RejectsMalformedArchives) {
  EXPECT_EQ(read_zip("").error().code, ErrorCode::parse_error);
  EXPECT_EQ(read_zip("not a zip archive at all").error().code, ErrorCode::parse_error);
  std::string archive = build_zip({{"a.txt", "hello"}});
  // Truncated central directory / end of central directory.
  EXPECT_EQ(read_zip(archive.substr(0, archive.size() - 5)).error().code,
            ErrorCode::parse_error);
  // Corrupt end-of-central-directory signature.
  const std::size_t eocd = archive.rfind("PK\x05\x06", std::string::npos, 4);
  ASSERT_NE(eocd, std::string::npos);
  archive[eocd + 3] = 'X';
  EXPECT_EQ(read_zip(archive).error().code, ErrorCode::parse_error);

  // Corrupt entry payload: CRC from the central directory must reject it.
  std::string tampered = build_zip({{"a.txt", "hello"}});
  const std::size_t payload = tampered.find("hello");
  ASSERT_NE(payload, std::string::npos);
  tampered[payload] = 'j';
  const auto crc_result = read_zip(tampered);
  ASSERT_FALSE(crc_result.ok());
  EXPECT_EQ(crc_result.error().code, ErrorCode::parse_error);
  EXPECT_NE(crc_result.error().message.find("CRC"), std::string::npos);
}

TEST(ZipArchiveTest, BuildsZipFileFromFileAndMemorySources) {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / "sentinel_zip_stream_test";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  const std::filesystem::path payload = dir / "payload.bin";
  std::string binary;
  binary.reserve(300U * 1024U);
  for (int i = 0; i < 300 * 1024; ++i) {
    binary.push_back(static_cast<char>((i * 29) % 251));
  }
  {
    std::ofstream out(payload, std::ios::binary);
    ASSERT_TRUE(out.good());
    out.write(binary.data(), static_cast<std::streamsize>(binary.size()));
  }
  const std::filesystem::path archive_path = dir / "archive.zip";
  const std::vector<ZipSource> sources{
      {"sentinel.db", {}, payload},
      {"configs/sentinel.json", "{\"ok\":true}\n", {}},
      {"empty.txt", "", {}},
  };
  const auto built = build_zip_file(archive_path, sources);
  ASSERT_TRUE(built.ok()) << built.error().describe();
  EXPECT_GT(built.value(), binary.size());
  std::ifstream in(archive_path, std::ios::binary);
  const std::string archive((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
  EXPECT_EQ(static_cast<std::uint64_t>(archive.size()), built.value());
  const auto parsed = read_zip(archive);
  ASSERT_TRUE(parsed.ok()) << parsed.error().describe();
  ASSERT_EQ(parsed.value().size(), 3U);
  EXPECT_EQ(parsed.value()[0].name, "sentinel.db");
  EXPECT_EQ(parsed.value()[0].data, binary);
  EXPECT_EQ(parsed.value()[1].data, "{\"ok\":true}\n");
  EXPECT_EQ(parsed.value()[2].name, "empty.txt");
  EXPECT_TRUE(parsed.value()[2].data.empty());

  const auto bad_name = build_zip_file(
      dir / "bad.zip", {ZipSource{"../escape", "x", {}}});
  EXPECT_FALSE(bad_name.ok());
  const auto missing =
      build_zip_file(dir / "missing.zip", {ZipSource{"file.bin", {}, dir / "missing.bin"}});
  EXPECT_FALSE(missing.ok());
  std::filesystem::remove_all(dir, ec);
}
