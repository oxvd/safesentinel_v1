#include "api/zip_archive.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace sentinel::api {
namespace {

constexpr std::uint32_t kLocalHeaderSignature = 0x04034b50U;
constexpr std::uint32_t kCentralHeaderSignature = 0x02014b50U;
constexpr std::uint32_t kEndOfCentralDirectorySignature = 0x06054b50U;
// 2026-01-01 00:00:00 in DOS format (date: ((year-1980)<<9)|(month<<5)|day).
constexpr std::uint16_t kDosTime = 0;
constexpr std::uint16_t kDosDate =
    static_cast<std::uint16_t>(((2026 - 1980) << 9) | (1 << 5) | 1);

const std::array<std::uint32_t, 256>& crc_table() {
  static const std::array<std::uint32_t, 256> kTable = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
      std::uint32_t value = i;
      for (int bit = 0; bit < 8; ++bit) {
        value = (value & 1U) != 0U ? (0xEDB88320U ^ (value >> 1U)) : (value >> 1U);
      }
      table[i] = value;
    }
    return table;
  }();
  return kTable;
}

std::uint32_t crc32_update(std::uint32_t crc, std::string_view data) {
  const auto& table = crc_table();
  for (const char ch : data) {
    crc = table[(crc ^ static_cast<unsigned char>(ch)) & 0xFFU] ^ (crc >> 8U);
  }
  return crc;
}

std::uint32_t crc32(std::string_view data) {
  return crc32_update(0xFFFFFFFFU, data) ^ 0xFFFFFFFFU;
}

void append_u16(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>(value & 0xFFU));
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
}

void append_u32(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>(value & 0xFFU));
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 16U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 24U) & 0xFFU));
}

bool safe_entry_name(std::string_view name) {
  if (name.empty() || name.front() == '/' || name.front() == '\\') {
    return false;
  }
  if (name.size() >= 2U && name[1] == ':') {
    return false;
  }
  if (name.find('\\') != std::string_view::npos) {
    return false;
  }
  std::size_t start = 0;
  while (start < name.size()) {
    const std::size_t slash = name.find('/', start);
    const std::size_t end = slash == std::string_view::npos ? name.size() : slash;
    const std::string_view component = name.substr(start, end - start);
    if (component.empty() || component == "." || component == "..") {
      return false;
    }
    if (slash == std::string_view::npos) {
      break;
    }
    start = slash + 1;
  }
  return true;
}

bool read_u16(std::string_view bytes, std::size_t offset, std::uint16_t& out) {
  if (offset + 2 > bytes.size()) {
    return false;
  }
  out = static_cast<std::uint16_t>(
      static_cast<unsigned char>(bytes[offset]) |
      (static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset + 1])) << 8U));
  return true;
}

bool read_u32(std::string_view bytes, std::size_t offset, std::uint32_t& out) {
  if (offset + 4 > bytes.size()) {
    return false;
  }
  out = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1])) << 8U) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2])) << 16U) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3])) << 24U);
  return true;
}

}  // namespace

std::string build_zip(const std::vector<ZipEntry>& entries) {
  std::string out;
  struct CentralRecord {
    std::size_t offset = 0;
  };
  std::vector<CentralRecord> records;
  records.reserve(entries.size());
  for (const ZipEntry& entry : entries) {
    const std::uint32_t crc = crc32(entry.data);
    const std::uint16_t name_length = static_cast<std::uint16_t>(entry.name.size());
    const std::uint32_t size = static_cast<std::uint32_t>(entry.data.size());
    records.push_back(CentralRecord{out.size()});
    append_u32(out, kLocalHeaderSignature);
    append_u16(out, 20);  // version needed
    append_u16(out, 0x0800);  // UTF-8 names
    append_u16(out, 0);  // method: store
    append_u16(out, kDosTime);
    append_u16(out, kDosDate);
    append_u32(out, crc);
    append_u32(out, size);
    append_u32(out, size);
    append_u16(out, name_length);
    append_u16(out, 0);
    out += entry.name;
    out += entry.data;
  }
  const std::size_t central_offset = out.size();
  for (std::size_t i = 0; i < entries.size(); ++i) {
    const ZipEntry& entry = entries[i];
    const std::uint32_t crc = crc32(entry.data);
    const std::uint16_t name_length = static_cast<std::uint16_t>(entry.name.size());
    const std::uint32_t size = static_cast<std::uint32_t>(entry.data.size());
    append_u32(out, kCentralHeaderSignature);
    append_u16(out, 20);  // version made by
    append_u16(out, 20);  // version needed
    append_u16(out, 0x0800);
    append_u16(out, 0);
    append_u16(out, kDosTime);
    append_u16(out, kDosDate);
    append_u32(out, crc);
    append_u32(out, size);
    append_u32(out, size);
    append_u16(out, name_length);
    append_u16(out, 0);
    append_u16(out, 0);
    append_u16(out, 0);
    append_u16(out, 0);
    append_u32(out, 0);
    append_u32(out, static_cast<std::uint32_t>(records[i].offset));
    out += entry.name;
  }
  const std::size_t central_size = out.size() - central_offset;
  append_u32(out, kEndOfCentralDirectorySignature);
  append_u16(out, 0);
  append_u16(out, 0);
  append_u16(out, static_cast<std::uint16_t>(entries.size()));
  append_u16(out, static_cast<std::uint16_t>(entries.size()));
  append_u32(out, static_cast<std::uint32_t>(central_size));
  append_u32(out, static_cast<std::uint32_t>(central_offset));
  append_u16(out, 0);
  return out;
}

core::Result<std::uint64_t> build_zip_file(const std::filesystem::path& output_path,
                                           const std::vector<ZipSource>& sources) {
  if (output_path.empty()) {
    return core::Error{core::ErrorCode::invalid_argument, "zip output path must not be empty",
                       "zip"};
  }
  if (sources.size() > 0xFFFFU) {
    return core::Error{core::ErrorCode::invalid_argument, "too many zip entries", "zip"};
  }
  std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
  const auto fail = [&out, &output_path](core::ErrorCode code, std::string message,
                                         std::string context) {
    out.close();
    std::error_code ec;
    std::filesystem::remove(output_path, ec);
    return core::Result<std::uint64_t>::failure(code, std::move(message), std::move(context));
  };
  if (!out) {
    return fail(core::ErrorCode::io_error, "cannot open zip output file", "zip");
  }
  std::array<char, 64U * 1024U> buffer{};
  struct CentralRecord {
    std::string name;
    std::uint32_t crc = 0;
    std::uint32_t size = 0;
    std::uint32_t offset = 0;
  };
  std::vector<CentralRecord> records;
  records.reserve(sources.size());
  std::uint64_t offset = 0;
  const auto write_raw = [&out, &offset](std::string_view bytes) {
    if (!bytes.empty()) {
      out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      if (!out) {
        return false;
      }
      offset += bytes.size();
    }
    return true;
  };
  // Computes CRC and size for a file source in bounded chunks.
  const auto scan_file = [&buffer](const std::filesystem::path& path, std::uint32_t& crc_out,
                                   std::uint32_t& size_out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      return false;
    }
    std::uint32_t crc = 0xFFFFFFFFU;
    std::uint64_t size = 0;
    for (;;) {
      in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
      const std::streamsize got = in.gcount();
      if (got > 0) {
        crc = crc32_update(crc, std::string_view(buffer.data(), static_cast<std::size_t>(got)));
        size += static_cast<std::uint64_t>(got);
        if (size > std::numeric_limits<std::uint32_t>::max()) {
          return false;
        }
      }
      if (in.bad() || (in.fail() && !in.eof())) {
        return false;
      }
      if (!in) {
        break;
      }
    }
    crc_out = crc ^ 0xFFFFFFFFU;
    size_out = static_cast<std::uint32_t>(size);
    return true;
  };

  for (const ZipSource& source : sources) {
    if (!safe_entry_name(source.name)) {
      return fail(core::ErrorCode::invalid_argument,
                  "zip entry name is empty or unsafe", "zip");
    }
    if (source.name.size() > 0xFFFFU) {
      return fail(core::ErrorCode::invalid_argument, "zip entry name is too long", "zip");
    }
    const bool from_file = !source.file_path.empty();
    std::uint32_t crc = 0;
    std::uint32_t size = 0;
    if (from_file) {
      if (!scan_file(source.file_path, crc, size)) {
        return fail(core::ErrorCode::io_error,
                    "cannot read zip source file '" + source.file_path.string() + "'", "zip");
      }
    } else {
      if (source.data.size() > std::numeric_limits<std::uint32_t>::max()) {
        return fail(core::ErrorCode::invalid_argument, "zip entry is too large", "zip");
      }
      crc = crc32(source.data);
      size = static_cast<std::uint32_t>(source.data.size());
    }
    if (offset > std::numeric_limits<std::uint32_t>::max()) {
      return fail(core::ErrorCode::invalid_argument, "zip archive is too large", "zip");
    }
    CentralRecord record;
    record.name = source.name;
    record.crc = crc;
    record.size = size;
    record.offset = static_cast<std::uint32_t>(offset);
    records.push_back(std::move(record));

    std::string header;
    header.reserve(30U + source.name.size());
    append_u32(header, kLocalHeaderSignature);
    append_u16(header, 20);
    append_u16(header, 0x0800);
    append_u16(header, 0);
    append_u16(header, kDosTime);
    append_u16(header, kDosDate);
    append_u32(header, crc);
    append_u32(header, size);
    append_u32(header, size);
    append_u16(header, static_cast<std::uint16_t>(source.name.size()));
    append_u16(header, 0);
    header += source.name;
    if (!write_raw(header)) {
      return fail(core::ErrorCode::io_error, "cannot write zip local header", "zip");
    }
    if (!from_file) {
      if (!write_raw(source.data)) {
        return fail(core::ErrorCode::io_error, "cannot write zip entry data", "zip");
      }
      continue;
    }
    std::ifstream in(source.file_path, std::ios::binary);
    if (!in) {
      return fail(core::ErrorCode::io_error,
                  "cannot reopen zip source file '" + source.file_path.string() + "'", "zip");
    }
    std::uint32_t verify_crc = 0xFFFFFFFFU;
    std::uint64_t copied = 0;
    for (;;) {
      in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
      const std::streamsize got = in.gcount();
      if (got > 0) {
        const std::string_view chunk(buffer.data(), static_cast<std::size_t>(got));
        verify_crc = crc32_update(verify_crc, chunk);
        copied += static_cast<std::uint64_t>(got);
        if (copied > size || !write_raw(chunk)) {
          return fail(core::ErrorCode::io_error, "zip source changed while archiving", "zip");
        }
      }
      if (in.bad() || (in.fail() && !in.eof())) {
        return fail(core::ErrorCode::io_error, "cannot stream zip source file", "zip");
      }
      if (!in) {
        break;
      }
    }
    if (copied != size || (verify_crc ^ 0xFFFFFFFFU) != crc) {
      return fail(core::ErrorCode::io_error, "zip source changed while archiving", "zip");
    }
  }

  if (offset > std::numeric_limits<std::uint32_t>::max()) {
    return fail(core::ErrorCode::invalid_argument, "zip archive is too large", "zip");
  }
  const std::uint32_t central_offset = static_cast<std::uint32_t>(offset);
  for (const CentralRecord& record : records) {
    std::string header;
    header.reserve(46U + record.name.size());
    append_u32(header, kCentralHeaderSignature);
    append_u16(header, 20);
    append_u16(header, 20);
    append_u16(header, 0x0800);
    append_u16(header, 0);
    append_u16(header, kDosTime);
    append_u16(header, kDosDate);
    append_u32(header, record.crc);
    append_u32(header, record.size);
    append_u32(header, record.size);
    append_u16(header, static_cast<std::uint16_t>(record.name.size()));
    append_u16(header, 0);
    append_u16(header, 0);
    append_u16(header, 0);
    append_u16(header, 0);
    append_u32(header, 0);
    append_u32(header, record.offset);
    header += record.name;
    if (!write_raw(header)) {
      return fail(core::ErrorCode::io_error, "cannot write zip central directory", "zip");
    }
  }
  if (offset - central_offset > std::numeric_limits<std::uint32_t>::max() ||
      offset > std::numeric_limits<std::uint32_t>::max()) {
    return fail(core::ErrorCode::invalid_argument, "zip archive is too large", "zip");
  }
  std::string tail;
  tail.reserve(22);
  append_u32(tail, kEndOfCentralDirectorySignature);
  append_u16(tail, 0);
  append_u16(tail, 0);
  append_u16(tail, static_cast<std::uint16_t>(records.size()));
  append_u16(tail, static_cast<std::uint16_t>(records.size()));
  append_u32(tail, static_cast<std::uint32_t>(offset - central_offset));
  append_u32(tail, central_offset);
  append_u16(tail, 0);
  if (!write_raw(tail)) {
    return fail(core::ErrorCode::io_error, "cannot write zip trailer", "zip");
  }
  out.flush();
  if (!out.good()) {
    return fail(core::ErrorCode::io_error, "cannot flush zip archive", "zip");
  }
  out.close();
  if (!out) {
    return fail(core::ErrorCode::io_error, "cannot close zip archive", "zip");
  }
  return offset;
}

core::Result<std::vector<ZipEntry>> read_zip(std::string_view bytes) {
  if (bytes.size() < 22U) {
    return core::Error{core::ErrorCode::parse_error, "archive too small", "zip"};
  }
  // Locate end-of-central-directory record.
  const std::size_t min_pos = bytes.size() > 22U + 65535U ? bytes.size() - 22U - 65535U : 0;
  std::size_t eocd = std::string_view::npos;
  for (std::size_t pos = bytes.size() - 22U + 1; pos-- > min_pos;) {
    std::uint32_t signature = 0;
    if (read_u32(bytes, pos, signature) && signature == kEndOfCentralDirectorySignature) {
      eocd = pos;
      break;
    }
    if (pos == 0) {
      break;
    }
  }
  if (eocd == std::string_view::npos) {
    return core::Error{core::ErrorCode::parse_error, "end of central directory not found", "zip"};
  }
  std::uint16_t entry_count = 0;
  std::uint32_t central_size = 0;
  std::uint32_t central_offset = 0;
  if (!read_u16(bytes, eocd + 10, entry_count) || !read_u32(bytes, eocd + 12, central_size) ||
      !read_u32(bytes, eocd + 16, central_offset)) {
    return core::Error{core::ErrorCode::parse_error, "truncated central directory", "zip"};
  }
  if (static_cast<std::size_t>(central_offset) + central_size > bytes.size()) {
    return core::Error{core::ErrorCode::parse_error, "central directory out of range", "zip"};
  }
  std::vector<ZipEntry> entries;
  std::size_t cursor = central_offset;
  for (std::uint16_t i = 0; i < entry_count; ++i) {
    std::uint32_t signature = 0;
    if (!read_u32(bytes, cursor, signature) || signature != kCentralHeaderSignature) {
      return core::Error{core::ErrorCode::parse_error, "invalid central directory header", "zip"};
    }
    std::uint16_t method = 0;
    std::uint32_t expected_crc = 0;
    std::uint32_t compressed_size = 0;
    std::uint32_t uncompressed_size = 0;
    std::uint16_t name_length = 0;
    std::uint16_t extra_length = 0;
    std::uint16_t comment_length = 0;
    std::uint32_t local_offset = 0;
    if (!read_u16(bytes, cursor + 10, method) ||
        !read_u32(bytes, cursor + 16, expected_crc) ||
        !read_u32(bytes, cursor + 20, compressed_size) ||
        !read_u32(bytes, cursor + 24, uncompressed_size) ||
        !read_u16(bytes, cursor + 28, name_length) ||
        !read_u16(bytes, cursor + 30, extra_length) ||
        !read_u16(bytes, cursor + 32, comment_length) ||
        !read_u32(bytes, cursor + 42, local_offset)) {
      return core::Error{core::ErrorCode::parse_error, "truncated central directory entry", "zip"};
    }
    if (method != 0 || compressed_size != uncompressed_size) {
      return core::Error{core::ErrorCode::parse_error,
                         "only uncompressed (store) zip entries are supported", "zip"};
    }
    if (cursor + 46U + name_length > bytes.size()) {
      return core::Error{core::ErrorCode::parse_error, "entry name out of range", "zip"};
    }
    const std::string name(bytes.substr(cursor + 46U, name_length));
    if (!safe_entry_name(name)) {
      return core::Error{core::ErrorCode::parse_error,
                         "archive contains an unsafe entry name", "zip"};
    }
    cursor += 46U + name_length + extra_length + comment_length;

    std::uint32_t local_signature = 0;
    std::uint16_t local_name_length = 0;
    std::uint16_t local_extra_length = 0;
    if (!read_u32(bytes, local_offset, local_signature) ||
        local_signature != kLocalHeaderSignature ||
        !read_u16(bytes, static_cast<std::size_t>(local_offset) + 26U, local_name_length) ||
        !read_u16(bytes, static_cast<std::size_t>(local_offset) + 28U, local_extra_length)) {
      return core::Error{core::ErrorCode::parse_error, "invalid local file header", "zip"};
    }
    const std::size_t data_offset =
        static_cast<std::size_t>(local_offset) + 30U + local_name_length + local_extra_length;
    if (data_offset + uncompressed_size > bytes.size()) {
      return core::Error{core::ErrorCode::parse_error, "entry data out of range", "zip"};
    }
    ZipEntry entry;
    entry.name = name;
    entry.data = std::string(bytes.substr(data_offset, uncompressed_size));
    if (crc32(entry.data) != expected_crc) {
      return core::Error{core::ErrorCode::parse_error,
                         "archive entry CRC mismatch for '" + name + "'", "zip"};
    }
    entries.push_back(std::move(entry));
  }
  return entries;
}

}  // namespace sentinel::api
