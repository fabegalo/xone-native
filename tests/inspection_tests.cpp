// SPDX-License-Identifier: BSD-3-Clause
#include "xboxone_native/inspection.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace {
void put16(std::vector<std::uint8_t>& b, std::size_t at, std::uint16_t v) {
    b[at] = static_cast<std::uint8_t>(v);
    b[at + 1] = static_cast<std::uint8_t>(v >> 8);
}
void put32(std::vector<std::uint8_t>& b, std::size_t at, std::uint32_t v) {
    put16(b, at, static_cast<std::uint16_t>(v));
    put16(b, at + 2, static_cast<std::uint16_t>(v >> 16));
}
void put64(std::vector<std::uint8_t>& b, std::size_t at, std::uint64_t v) {
    put32(b, at, static_cast<std::uint32_t>(v));
    put32(b, at + 4, static_cast<std::uint32_t>(v >> 32));
}

bool write_file(const fs::path& path, const std::vector<std::uint8_t>& b) {
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
    return static_cast<bool>(f);
}

std::vector<std::uint8_t> pe64() {
    std::vector<std::uint8_t> b(0x400);
    b[0] = 'M'; b[1] = 'Z';
    put32(b, 0x3c, 0x80);
    b[0x80] = 'P'; b[0x81] = 'E';
    put16(b, 0x84, 0x8664); // AMD64
    put16(b, 0x86, 1);      // one section
    put16(b, 0x94, 0xf0);   // PE32+ optional header size
    const std::size_t opt = 0x98;
    put16(b, opt, 0x20b);
    put32(b, opt + 0x10, 0x2000);
    put64(b, opt + 0x18, 0x140000000ULL);
    put32(b, opt + 0x3c, 0x200); // headers size
    put16(b, opt + 0x44, 3);     // console subsystem
    put32(b, opt + 0x6c, 16);
    put32(b, opt + 0x78, 0x2000); // import directory RVA
    put32(b, opt + 0x7c, 40);     // two descriptors including terminator
    const std::size_t section = opt + 0xf0;
    b[section] = '.'; b[section + 1] = 'r'; b[section + 2] = 'd';
    put32(b, section + 8, 0x200);  // virtual size
    put32(b, section + 12, 0x2000); // virtual address
    put32(b, section + 16, 0x200); // raw size
    put32(b, section + 20, 0x200); // raw address
    put32(b, 0x200, 0x2060);      // original thunk RVA
    put32(b, 0x20c, 0x2080);      // library name RVA
    put32(b, 0x210, 0x2060);      // first thunk RVA
    put64(b, 0x260, 0x20a0);      // hint/name RVA (second thunk is zero)
    const std::string dll = "example.dll";
    for (std::size_t i = 0; i < dll.size(); ++i) b[0x280 + i] = static_cast<std::uint8_t>(dll[i]);
    const std::string symbol = "Start";
    for (std::size_t i = 0; i < symbol.size(); ++i) b[0x2a2 + i] = static_cast<std::uint8_t>(symbol[i]);
    return b;
}

std::vector<std::uint8_t> xvd() {
    std::vector<std::uint8_t> b(0xe00);
    constexpr char magic[] = "msft-xvd";
    for (std::size_t i = 0; i < 8; ++i) b[0x200 + i] = static_cast<std::uint8_t>(magic[i]);
    put32(b, 0x20c, 3);        // format version
    put32(b, 0x208, 9);        // read-only, legacy sector size; encryption not disabled
    put64(b, 0x210, 123456789); // synthetic FILETIME
    put64(b, 0x218, 0x40000);  // declared drive size
    put32(b, 0x280, 1);        // dynamic type
    put32(b, 0x284, 1);        // content type
    put32(b, 0x288, 0);        // embedded xvd length
    put32(b, 0x28c, 0x1000);   // user data length
    put32(b, 0x290, 0);        // xvc data length (non-XVC)
    put32(b, 0x294, 0x200);    // dynamic header (BAT) length
    put32(b, 0x298, 0xaa000);  // block size
    const char sandbox[] = "RETAIL";
    for (std::size_t i = 0; i < 6; ++i) b[0x38c + i] = static_cast<std::uint8_t>(sandbox[i]);
    put64(b, 0x48c, 0x2a);     // sequence number
    put32(b, 0x49c, 0);        // ODK keyslot 0 (StandardOdk / retail, global)
    put64(b, 0x494, 10586);    // raw required system version
    put64(b, 0x3bc, 0x800a000065f425afULL); // synthetic opaque package version
    return b;
}

int failures = 0;
void check(bool condition, std::string message) {
    if (!condition) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
}
} // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() /
        ("xboxone_native_m0_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const auto pe = pe64();
    const auto x = xvd();
    check(write_file(dir / "sample.exe", pe), "write PE fixture");
    check(write_file(dir / "system.xvd", x), "write XVD fixture");
    xboxone::inspection::Report report;
    std::string err;
    check(xboxone::inspection::inspect(dir / "sample.exe", report, err), "valid synthetic PE32+ parses: " + err);
    check(report.kind == xboxone::inspection::Kind::pe64, "PE classification");
    check(report.pe.machine == 0x8664 && report.pe.sections == 1, "PE machine and sections");
    check(report.pe.imports.size() == 1, "PE import library count");
    if (report.pe.imports.size() == 1) {
        check(report.pe.imports[0].library == "example.dll", "PE import name");
        check(report.pe.imports[0].functions.size() == 1 &&
              report.pe.imports[0].functions[0] == "Start", "PE imported symbol");
    }
    // An export-directory module name can be an executable filename with spaces.
    for (const std::string name : {"Owned Game.exe", "../Owned Game.exe", "C:\\Owned Game.exe", "Owned\nGame.exe"}) {
        auto exported = pe;
        put32(exported, 0x98 + 0x70, 0x2100);
        put32(exported, 0x98 + 0x74, 40);
        put32(exported, 0x300 + 12, 0x2140);
        std::copy(name.begin(), name.end(), exported.begin() + 0x340);
        check(write_file(dir / "exported.exe", exported), "write export module name fixture");
        const bool accepted = xboxone::inspection::inspect(dir / "exported.exe", report, err);
        check(accepted == (name == "Owned Game.exe"), "export module filename validation: " + name);
    }
    for (const auto length : {354u, 4095u, 4096u}) {
        auto exported = pe;
        exported.resize(0x1800);
        put32(exported, 0x98 + 0xf0 + 8, 0x1600);
        put32(exported, 0x98 + 0xf0 + 16, 0x1600);
        put32(exported, 0x98 + 0x70, 0x2100);
        put32(exported, 0x98 + 0x74, 40);
        put32(exported, 0x30c, 0x2080); // Existing module name.
        put32(exported, 0x310, 1);
        put32(exported, 0x314, 1);
        put32(exported, 0x318, 1);
        put32(exported, 0x31c, 0x2130);
        put32(exported, 0x320, 0x2134);
        put32(exported, 0x324, 0x2138);
        put32(exported, 0x330, 0x2000);
        put32(exported, 0x334, 0x2200);
        std::fill_n(exported.begin() + 0x400, length, 'A');
        check(write_file(dir / "long-export.exe", exported), "write long export name fixture");
        const bool accepted = xboxone::inspection::inspect(dir / "long-export.exe", report, err);
        check(accepted == (length < 4096), "export symbol length retains bounded termination");
        if (accepted) check(report.pe.exports.size() == 1 && report.pe.exports[0].names[0].size() == length,
                            "long export symbol is preserved intact");
    }
    check(xboxone::inspection::inspect(dir / "system.xvd", report, err), "valid synthetic XVD parses: " + err);
    check(report.kind == xboxone::inspection::Kind::xvd, "XVD classification");
    check(report.xvd.block_size == 0xaa000 && report.xvd.format_version == 3, "XVD metadata");
    check(report.xvd.required_system_version == 10586, "XVD required version field");
    check(report.xvd.volume_flags == 9 && report.xvd.created_filetime_raw == 123456789 &&
          report.xvd.package_version_raw == 0x800a000065f425afULL, "XVD provenance metadata");
    check(report.xvd.xvd_type == 1 && report.xvd.odk_keyslot == 0 &&
          report.xvd.user_data_length == 0x1000 && report.xvd.xvc_data_length == 0 &&
          report.xvd.dynamic_header_length == 0x200 && report.xvd.sequence_number == 0x2a &&
          report.xvd.sandbox_id == "RETAIL", "XVD layout, keyslot and sandbox fields");
    check(xboxone::inspection::inspect_xvd_prefix(x, 0x100000000ULL, report, err) &&
          report.file_size == 0x100000000ULL, "in-memory prefix preserves caller-declared 64-bit size");
    {
        // Independent SHA-256 vectors for a zero page and its 20-byte leaf entry.
        std::vector<std::uint8_t> volume(5 * 4096);
        std::copy_n(x.begin(), 0x300, volume.begin());
        put32(volume, 0x280, 1);
        put64(volume, 0x218, 4096);
        put32(volume, 0x28c, 0); // this fixture uses no persistent-local-storage region
        put32(volume, 0x294, 4);
        const std::uint8_t leaf[] = {0xad, 0x7f, 0xac, 0xb2, 0x58, 0x6f, 0xc6, 0xe9, 0x66, 0xc0, 0x04, 0xd7, 0xd1, 0xd1, 0x6b, 0x02, 0x4f, 0x58, 0x05, 0xff};
        const std::uint8_t root[] = {0x7b, 0xee, 0x8b, 0xce, 0xb7, 0x8e, 0xc7, 0x81, 0xfe, 0x88, 0x68, 0x63, 0xc9, 0x65, 0xc6, 0x36, 0x2d, 0x45, 0x0c, 0xe5, 0x1a, 0x12, 0x96, 0xdf, 0xcb, 0x7e, 0x69, 0x63, 0xb8, 0x6b, 0x26, 0x03};
        std::copy_n(leaf, sizeof leaf, volume.begin() + 0x3000);
        std::copy_n(root, sizeof root, volume.begin() + 0x240);
        const auto file = dir / "metadata.xvd";
        xboxone::inspection::XvdMetadata layout;
        const auto verify = [&] {
            return write_file(file, volume) && xboxone::inspection::verify_xvd_metadata(file, layout, err);
        };
        check(verify() && layout.sector_bytes == 512 && layout.tree_pages == 1 &&
              layout.data_offset == volume.size(), "stored XVD metadata verifies");
        for (auto offset : {0x240, 0x3000, 0x4000, 0x294, 0x470, 0x288}) {
            volume[offset] ^= 1;
            check(!verify() && !layout.data_offset, "reject altered tree, metadata or invalid layout");
            volume[offset] ^= 1;
        }
        volume.pop_back();
        check(!verify(), "reject truncated metadata");
    }
    check(!xboxone::inspection::inspect_xvd_prefix(x, 100, report, err), "reject inconsistent archive size");
    check(!xboxone::inspection::inspect_xvd_prefix(std::span(x).first(0x400), 0x1000, report, err), "reject short archive prefix");
    {
        auto invalid = x;
        const std::string uppercase = "MSFT-XVD";
        for (std::size_t i = 0; i < uppercase.size(); ++i) invalid[0x200 + i] = static_cast<std::uint8_t>(uppercase[i]);
        write_file(dir / "uppercase.xvd", invalid);
        check(!xboxone::inspection::inspect(dir / "uppercase.xvd", report, err), "reject incorrect uppercase XVD magic");
    }
    {
        auto invalid = pe;
        put16(invalid, 0x84, 0x14c);
        write_file(dir / "x86.exe", invalid);
        check(!xboxone::inspection::inspect(dir / "x86.exe", report, err), "reject 32-bit machine");
    }
    {
        auto invalid = pe;
        put64(invalid, 0x260, 0x70000000ULL);
        write_file(dir / "bad_import.exe", invalid);
        check(!xboxone::inspection::inspect(dir / "bad_import.exe", report, err), "reject invalid import RVA");
    }
    {
        auto invalid = x;
        invalid.resize(0x400);
        write_file(dir / "truncated.xvd", invalid);
        check(!xboxone::inspection::inspect(dir / "truncated.xvd", report, err), "reject truncated XVD");
    }
    {
        std::vector<std::uint8_t> unknown = {1, 2, 3, 4};
        write_file(dir / "unknown.dat", unknown);
        check(!xboxone::inspection::inspect(dir / "unknown.dat", report, err), "reject unknown format");
    }
    {
        std::vector<std::uint8_t> catalog(6 * 12);
        const std::uint32_t ids[]{69, 7, 69, 0x3fffffff, 0xffffffff, 0x01020304};
        for (std::size_t i = 0; i < 6; ++i) {
            put64(catalog, i * 12, 0x123456789abcdef0ull + i);
            put32(catalog, i * 12 + 8, ids[i]);
        }
        check(write_file(dir / "chunks.manifest", catalog), "write chunk catalog fixture");
        std::vector<std::uint32_t> chunks;
        check(xboxone::inspection::inspect_chunk_catalog(dir / "chunks.manifest", chunks, err) &&
              chunks == std::vector<std::uint32_t>{7, 69, 0x01020304}, "little-endian chunk IDs sorted, unique and reserved IDs excluded");
        catalog.pop_back();
        check(write_file(dir / "truncated.manifest", catalog), "write truncated chunk catalog");
        check(!xboxone::inspection::inspect_chunk_catalog(dir / "truncated.manifest", chunks, err) && chunks.empty(),
              "partial record rejected and stale results cleared");
        check(write_file(dir / "empty.manifest", {}), "write empty chunk catalog");
        check(!xboxone::inspection::inspect_chunk_catalog(dir / "empty.manifest", chunks, err), "empty catalog rejected");
        check(!xboxone::inspection::inspect_chunk_catalog(dir / "absent.manifest", chunks, err), "missing catalog rejected");
        {
            std::ofstream out(dir / "oversized.manifest", std::ios::binary);
            out.seekp((16u << 20) + 7);
            out.put('\0'); // Whole records beyond the cap must still be rejected.
        }
        check(!xboxone::inspection::inspect_chunk_catalog(dir / "oversized.manifest", chunks, err), "oversized catalog rejected");
    }
    check(!xboxone::inspection::inspect(dir / "missing.xvd", report, err), "reject missing file");
    std::vector<std::uint8_t> after(x.size());
    {
        std::ifstream in(dir / "system.xvd", std::ios::binary);
        in.read(reinterpret_cast<char*>(after.data()), static_cast<std::streamsize>(after.size()));
    }
    check(after == x, "inspector leaves input unchanged");
    fs::remove_all(dir);
    if (failures) return 1;
    std::cout << "All M0 inspection regressions passed\n";
    return 0;
}
