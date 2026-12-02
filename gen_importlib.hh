#pragma once

// Define GEN_IMPORTLIB_IMPLEMENTATION before the first inclusion of this header
// in exactly one C++20 source file. Other source files use the declarations.

#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <span>
#include <string_view>

// Scan archives and/or AMD64 COFF objects in input order. Return true once
// both outputs are published. An optional count receives the number of distinct
// exports on success and zero on failure. Empty input lists are invalid.
// A failed call reports the cause on stderr.
// Concurrent calls must use disjoint output files. Read both outputs after success.
#ifdef GEN_IMPORTLIB_BUILD_DLL
__declspec(dllexport)
#endif
[[nodiscard]] bool gen_importlib(std::span<const std::filesystem::path> inputs,
                                 std::string_view dll_name,
                                 const std::filesystem::path& implib_path,
                                 const std::filesystem::path& def_path,
                                 std::size_t* export_count = nullptr);

[[nodiscard]] inline bool gen_importlib(const std::filesystem::path& input,
                                        std::string_view dll_name,
                                        const std::filesystem::path& implib_path,
                                        const std::filesystem::path& def_path,
                                        std::size_t* export_count = nullptr) {
    return gen_importlib(std::span(&input, 1), dll_name, implib_path, def_path, export_count);
}

[[nodiscard]] inline bool gen_importlib(std::initializer_list<std::filesystem::path> inputs,
                                        std::string_view dll_name,
                                        const std::filesystem::path& implib_path,
                                        const std::filesystem::path& def_path,
                                        std::size_t* export_count = nullptr) {
    return gen_importlib(std::span(inputs), dll_name, implib_path, def_path, export_count);
}

#ifdef GEN_IMPORTLIB_IMPLEMENTATION

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cassert>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include <windows.h>

namespace gen_importlib_detail {
namespace {
using std::size_t;
constexpr WORD amd64 = IMAGE_FILE_MACHINE_AMD64;
static_assert(sizeof(size_t) == 8 && sizeof(IMAGE_SYMBOL) == 18 &&
              sizeof(IMAGE_SYMBOL_EX) == 20 && sizeof(IMPORT_OBJECT_HEADER) == 20);

// Windows paths are UTF-16; stderr diagnostics use UTF-8 regardless of the process locale.
std::string utf8_path(const std::filesystem::path &path) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (!n) return "<invalid path>";
    std::string text(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, text.data(), n, nullptr, nullptr);
    text.pop_back();
    return text;
}

bool slice(std::string_view v, size_t pos, size_t n, std::string_view &out) {
    if (pos > v.size() || n > v.size() - pos) return false;
    out = v.substr(pos, n);
    return true;
}
// Caller has already checked the containing table, including its record width.
template<class T> T unpack(const char *record) {
    T value;
    std::memcpy(&value, record, sizeof(T));
    return value;
}
template<class T> void append(std::string &b, const T &v) {
    b.append(reinterpret_cast<const char *>(&v), sizeof v);
}
std::string_view field(const BYTE *p, size_t n) {
    auto s = reinterpret_cast<const char *>(p);
    const auto zero = static_cast<const char *>(std::memchr(s, 0, n));
    return {s, zero ? size_t(zero - s) : n};
}
bool coff_string(std::string_view table, size_t off, std::string_view &out) {
    // COFF counts the length prefix itself in string offsets.
    if (off < sizeof(DWORD) || off >= table.size()) return false;
    const auto end = table.find('\0', off);
    if (end == std::string_view::npos) return false;
    out = table.substr(off, end - off);
    return true;
}
bool decimal(std::string_view v, size_t &n) {
    if (v.empty()) return false;
    auto r = std::from_chars(v.data(), v.data() + v.size(), n);
    return r.ec == std::errc{} && r.ptr == v.data() + v.size();
}
bool section_name_offset(std::string_view name, size_t &offset) {
    if (!name.starts_with("//")) return decimal(name.substr(1), offset);
    constexpr std::string_view digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t result = 0;
    for (char c : name.substr(2)) {
        const size_t digit = digits.find(c);
        if (digit == std::string_view::npos) return false;
        result = result * 64 + digit;
    }
    offset = result;
    return true;
}
std::string_view trim_spaces(std::string_view v) {
    const auto end = v.find_last_not_of(' ');
    return end == std::string_view::npos ? std::string_view{} : v.substr(0, end + 1);
}
struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};
struct FileId {
    DWORD volume = 0, high = 0, low = 0;
    bool operator==(const FileId &) const = default;
    bool read(HANDLE handle) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info)) return false;
        volume = info.dwVolumeSerialNumber;
        high = info.nFileIndexHigh;
        low = info.nFileIndexLow;
        return true;
    }
};
// Different path spellings and hard links can designate the same file. Cache the
// two output IDs so checking a batch of objects does not reopen both outputs per input.
struct OutputFiles {
    std::array<FileId, 2> ids{};
    size_t count = 0;
    bool add(const std::filesystem::path &path) {
        Handle existing;
        existing.h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (existing.h == INVALID_HANDLE_VALUE) {
            auto e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return true;
            std::cerr << "OutputFiles::add: cannot inspect output: " << utf8_path(path) << " (Win32 " << e << ")\n";
            return false;
        }
        if (!ids[count].read(existing.h)) {
            const DWORD error = GetLastError();
            std::cerr << "OutputFiles::add: cannot read output file ID: " << utf8_path(path)
                      << " (Win32 " << error << ")\n";
            return false;
        }
        if (count && ids[0] == ids[count]) {
            std::cerr << "OutputFiles::add: outputs refer to the same file: " << utf8_path(path) << '\n';
            return false;
        }
        ++count;
        return true;
    }
    bool permits_input(HANDLE file, const std::filesystem::path &path) const {
        if (!count) return true;
        FileId id;
        if (!id.read(file)) {
            const DWORD error = GetLastError();
            std::cerr << "OutputFiles::permits_input: cannot read input file ID: " << utf8_path(path)
                      << " (Win32 " << error << ")\n";
            return false;
        }
        if (std::find(ids.begin(), ids.begin() + count, id) != ids.begin() + count) {
            std::cerr << "OutputFiles::permits_input: an output refers to the input file: " << utf8_path(path) << '\n';
            return false;
        }
        return true;
    }
};
struct Mapping {
    Handle file, mapping;
    std::string_view bytes;
    bool open(const std::filesystem::path &path, const OutputFiles &outputs) {
        if (path.empty() || path.native().find(L'\0') != std::wstring::npos) {
            std::cerr << "Mapping::open: input path is empty or contains NUL: " << utf8_path(path) << '\n';
            return false;
        }
        file.h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file.h == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            std::cerr << "Mapping::open: cannot open input: " << utf8_path(path) << " (Win32 " << error << ")\n";
            return false;
        }
        if (!outputs.permits_input(file.h, path)) return false;
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file.h, &size)) {
            const DWORD error = GetLastError();
            std::cerr << "Mapping::open: cannot read input size: " << utf8_path(path)
                      << " (Win32 " << error << ")\n";
            return false;
        }
        if (size.QuadPart <= 0) {
            std::cerr << "Mapping::open: empty input file: " << utf8_path(path) << '\n';
            return false;
        }
        mapping.h = CreateFileMappingW(file.h, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!mapping.h) {
            const DWORD error = GetLastError();
            std::cerr << "Mapping::open: cannot create input mapping: " << utf8_path(path)
                      << " (Win32 " << error << ")\n";
            return false;
        }
        auto p = static_cast<const char *>(MapViewOfFile(mapping.h, FILE_MAP_READ, 0, 0, 0));
        if (!p) {
            const DWORD error = GetLastError();
            std::cerr << "Mapping::open: cannot map input: " << utf8_path(path) << " (Win32 " << error << ")\n";
            return false;
        }
        bytes = std::string_view(p, static_cast<size_t>(size.QuadPart));
        return true;
    }
    ~Mapping() { if (bytes.data()) UnmapViewOfFile(bytes.data()); }
};

enum class Kind : std::uint8_t { code, data };
using Symbols = std::unordered_map<std::string, Kind>;

void record_export(Symbols &all, std::string_view name, Kind kind) {
    if (name.empty() || name.ends_with(':') || name.starts_with('.')) return;
    // These prefixes are this project's export policy. Match the original spelling
    // so filtering and the names the linker resolves always use the same bytes.
    constexpr std::string_view excluded[] = {"__emutls", "_ZNSt", "_ZNKSt", "_ZSt", "_ZN9__gnu_cxx",
                                 "_ZNK9__gnu_cxx", "_ZN5boost", "_ZNK5boost"};
    if (name.front() == '_') {
        for (std::string_view prefix : excluded)
            if (name.starts_with(prefix)) return;
    }
    // Input order decides the kind on a duplicate. Own the name past the mapping's lifetime.
    all.try_emplace(std::string(name), kind);
}

Kind section_kind(std::string_view name, const IMAGE_SECTION_HEADER &sec) {
    // DATA controls the client's import kind. Linker metadata such as .pdata can
    // have initialized-data flags too, so these section names take precedence.
    constexpr std::string_view special[] = {".didat", ".drectve", ".edata", ".idata", ".pdata"};
    for (std::string_view base : special)
        if (name.starts_with(base) && (name.size() == base.size() ||
            std::string_view(".$0123456789").find(name[base.size()]) != std::string_view::npos)) return Kind::code;

    const auto flags = sec.Characteristics;
    if (flags & (IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE)) return Kind::code;
    const bool debug = name.starts_with(".debug") || name.starts_with(".zdebug") ||
        name.starts_with(".stab") || name.starts_with(".gnu.linkonce.wi.") ||
        name.starts_with(".gnu.linkonce.wt.") || name.starts_with(".gnu_debuglink") ||
        name.starts_with(".gnu_debugaltlink");
    if ((flags & IMAGE_SCN_CNT_INITIALIZED_DATA) && !debug) return Kind::data;
    return sec.PointerToRawData ? Kind::code : Kind::data;
}

// Return a reason to the caller, which knows the path and archive member name.
template<class Sym>
const char *scan_coff(std::string_view obj, size_t section_pos, DWORD section_count, DWORD sym_pos,
               DWORD sym_count, Symbols &all) {
    std::string_view sections, syms, strings;
    if (!slice(obj, section_pos, size_t(section_count) * sizeof(IMAGE_SECTION_HEADER), sections) ||
        !slice(obj, sym_pos, size_t(sym_count) * sizeof(Sym), syms)) return "COFF section or symbol table extends past the object";
    if (sym_pos) {
        const size_t pos = sym_pos + syms.size();
        std::string_view length_field;
        if (!slice(obj, pos, sizeof(DWORD), length_field)) return "missing COFF string table length";
        const DWORD len = unpack<DWORD>(length_field.data());
        if (len < sizeof(DWORD) || !slice(obj, pos, len, strings)) return "invalid COFF string table length";
    } else if (sym_count) return "missing COFF symbol table offset";

    std::vector<Kind> section_kinds(section_count + size_t(1));
    for (size_t i = 0; i < section_count; ++i) {
        auto sec = unpack<IMAGE_SECTION_HEADER>(sections.data() + i * sizeof(IMAGE_SECTION_HEADER));
        std::string_view name = field(sec.Name, 8);
        if (name.starts_with("/")) {
            size_t offset;
            if (!section_name_offset(name, offset) || !coff_string(strings, offset, name))
                return "invalid COFF section name offset";
        }
        if (name.starts_with(".gnu.lto_") || name == ".llvmbc") return "LTO objects are unsupported";
        if (name == ".idata$4" || name == ".idata$5") return "expected native definitions, found an import object";
        section_kinds[i + 1] = section_kind(name, sec);
    }

    for (size_t i = 0; i < sym_count;) {
        const auto record = syms.data() + i * sizeof(Sym);
        const auto s = unpack<Sym>(record);
        const size_t next = i + 1 + s.NumberOfAuxSymbols;
        if (next > sym_count) return "COFF auxiliary records extend past the symbol table";
        i = next;
        constexpr BYTE gnu_weak_external = 127; // GNU COFF C_WEAKEXT also occurs in input objects.
        const bool weak = s.StorageClass == IMAGE_SYM_CLASS_WEAK_EXTERNAL || s.StorageClass == gnu_weak_external;
        if (s.StorageClass != IMAGE_SYM_CLASS_EXTERNAL && !weak) continue;
        Kind kind;
        if (s.SectionNumber == IMAGE_SYM_UNDEFINED) {
            if (!s.Value) continue;
            kind = Kind::data; // COMMON symbol
        } else if (s.SectionNumber == IMAGE_SYM_ABSOLUTE) {
            kind = Kind::code; // Absolute symbols use plain imports.
        } else {
            if (s.SectionNumber == IMAGE_SYM_DEBUG) continue;
            size_t section = s.SectionNumber;
            if constexpr (std::is_same_v<Sym, IMAGE_SYMBOL>) section = static_cast<WORD>(s.SectionNumber);
            if (section >= section_kinds.size()) return "invalid COFF symbol section number";
            kind = weak ? Kind::code : section_kinds[section];
        }
        std::string_view name;
        if (s.N.Name.Short) name = field(reinterpret_cast<const BYTE *>(record), 8);
        else if (!coff_string(strings, s.N.Name.Long, name)) return "invalid COFF symbol name offset";
        record_export(all, name, kind);
    }
    return nullptr;
}

const char *scan_object(std::string_view obj, Symbols &all) {
    if (obj.size() < sizeof(IMAGE_FILE_HEADER)) return "truncated COFF object header";
    auto h = unpack<IMAGE_FILE_HEADER>(obj.data());
    // BigObj and short imports share this signature; only the BigObj class has a native symbol table.
    if (!h.Machine && h.NumberOfSections == IMPORT_OBJECT_HDR_SIG2) {
        if (obj.size() < sizeof(ANON_OBJECT_HEADER_BIGOBJ)) return "expected AMD64 BigObj, found a short import or truncated header";
        const auto big = unpack<ANON_OBJECT_HEADER_BIGOBJ>(obj.data());
        constexpr BYTE bigobj_class_id[] = {0xc7,0xa1,0xba,0xd1,0xee,0xba,0xa9,0x4b,
                               0xaf,0x20,0xfa,0xf6,0x6a,0xa4,0xdc,0xb8};
        if (big.Version < 2 || big.Machine != amd64 ||
            std::memcmp(&big.ClassID, bigobj_class_id, sizeof bigobj_class_id))
            return "invalid AMD64 BigObj header or unsupported import object";
        return scan_coff<IMAGE_SYMBOL_EX>(obj, sizeof big, big.NumberOfSections,
                                   big.PointerToSymbolTable, big.NumberOfSymbols, all);
    }
    if (h.Machine != amd64 || h.SizeOfOptionalHeader != 0) return "expected an AMD64 COFF object";
    return scan_coff<IMAGE_SYMBOL>(obj, sizeof h, h.NumberOfSections,
                                  h.PointerToSymbolTable, h.NumberOfSymbols, all);
}

bool archive_header(std::string_view file, size_t pos, std::string_view &name, size_t &size) {
    std::string_view header;
    if (!slice(file, pos, sizeof(IMAGE_ARCHIVE_MEMBER_HEADER), header) ||
        header.substr(offsetof(IMAGE_ARCHIVE_MEMBER_HEADER, EndHeader)) != IMAGE_ARCHIVE_END) return false;
    name = trim_spaces(header.substr(0, sizeof(IMAGE_ARCHIVE_MEMBER_HEADER::Name)));
    return decimal(trim_spaces(header.substr(offsetof(IMAGE_ARCHIVE_MEMBER_HEADER, Size),
                                             sizeof(IMAGE_ARCHIVE_MEMBER_HEADER::Size))), size);
}
bool unpack_bsd_name(std::string_view &member, std::string_view &name) {
    size_t len;
    if (!decimal(name.substr(3), len) || len > member.size()) return false;
    name = member.substr(0, len);
    name = name.substr(0, name.find('\0'));
    member.remove_prefix(len);
    return true;
}
bool scan_thin_member(const std::filesystem::path &archive, std::string_view name, size_t nested_offset,
                      const OutputFiles &outputs, Symbols &all) {
    if (name.empty() || name.size() > INT_MAX) {
        std::cerr << "scan_thin_member: invalid thin archive member name length: " << utf8_path(archive) << '\n';
        return false;
    }
    std::wstring wide(name.size(), L'\0'); // UTF-8 never expands in UTF-16 code units.
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
            static_cast<int>(name.size()), wide.data(), static_cast<int>(wide.size()));
    if (!length) {
        const DWORD error = GetLastError();
        std::cerr << "scan_thin_member: invalid UTF-8 thin archive member name: " << utf8_path(archive)
                  << " (Win32 " << error << ")\n";
        return false;
    }
    wide.resize(length);
    Mapping external;
    const auto path = archive.parent_path() / wide;
    if (!external.open(path, outputs)) return false;
    std::string_view object = external.bytes;
    if (nested_offset) {
        std::string_view nested_name;
        size_t size;
        if (!object.starts_with(IMAGE_ARCHIVE_START) ||
            !archive_header(object, nested_offset, nested_name, size) ||
            !slice(object, nested_offset + sizeof(IMAGE_ARCHIVE_MEMBER_HEADER), size, object)) {
            std::cerr << "scan_thin_member: invalid nested archive member offset or size: " << utf8_path(path) << '\n';
            return false;
        }
        if (nested_name.starts_with("#1/") && !unpack_bsd_name(object, nested_name)) {
            std::cerr << "scan_thin_member: invalid nested BSD archive member name: " << utf8_path(path) << '\n';
            return false;
        }
    }
    if (const char *reason = scan_object(object, all)) {
        std::cerr << "scan_thin_member: " << reason << ": " << utf8_path(path) << '\n';
        return false;
    }
    return true;
}
bool scan_input(const std::filesystem::path &path, const OutputFiles &outputs, Symbols &all) {
    Mapping input;
    if (!input.open(path, outputs)) return false;
    const std::string_view file = input.bytes;
    const bool thin = file.starts_with("!<thin>\n");
    if (!thin && !file.starts_with(IMAGE_ARCHIVE_START)) {
        if (const char *reason = scan_object(file, all)) {
            std::cerr << "scan_input: " << reason << ": " << utf8_path(path) << '\n';
            return false;
        }
        return true;
    }
    std::string_view long_names;
    // Our own archives can omit both '/' (symbol index) and '//' (long names).
    // Export discovery needs each object's COFF table, so visit members in file order.
    for (size_t pos = IMAGE_ARCHIVE_START_SIZE; pos < file.size();) {
        std::string_view name, member;
        size_t size;
        if (!archive_header(file, pos, name, size)) {
            std::cerr << "scan_input: invalid archive member header at byte " << pos << ": " << utf8_path(path) << '\n';
            return false;
        }
        pos += sizeof(IMAGE_ARCHIVE_MEMBER_HEADER);
        const bool meta = name == "/" || name == "//" || name == "/SYM64/" ||
                          name == "/<ECSYMBOLS>/" || name.starts_with("__.SYMDEF");
        if (!thin || meta) {
            if (!slice(file, pos, size, member)) {
                std::cerr << "scan_input: archive member extends past end of file: " << utf8_path(path) << '\n';
                return false;
            }
            pos += size + (size & 1);
            if (pos > file.size()) {
                std::cerr << "scan_input: missing archive member padding: " << utf8_path(path) << '\n';
                return false;
            }
        }
        if (name == "//") long_names = member;
        if (meta) continue;
        size_t nested_offset = 0;
        if (name.starts_with("#1/")) {
            if (thin || !unpack_bsd_name(member, name)) {
                std::cerr << "scan_input: invalid BSD archive member name: " << utf8_path(path) << '\n';
                return false;
            }
        } else if (name.starts_with("/")) {
            auto offset = name.substr(1);
            const auto colon = offset.find(':');
            if (colon != std::string_view::npos) {
                if (!thin || !decimal(offset.substr(colon + 1), nested_offset) || nested_offset < IMAGE_ARCHIVE_START_SIZE) {
                    std::cerr << "scan_input: invalid nested archive member offset: " << utf8_path(path) << '\n';
                    return false;
                }
                offset = offset.substr(0, colon);
            }
            size_t start;
            if (!decimal(offset, start) || start >= long_names.size()) {
                std::cerr << "scan_input: invalid archive long-name offset: " << utf8_path(path) << '\n';
                return false;
            }
            auto tail = long_names.substr(start);
            auto end = tail.find_first_of(std::string_view("\n\0", 2));
            if (end == std::string_view::npos) {
                std::cerr << "scan_input: unterminated archive member name: " << utf8_path(path) << '\n';
                return false;
            }
            name = tail.substr(0, end);
        }
        if (name.ends_with('/')) name.remove_suffix(1);
        if (name.starts_with("__.SYMDEF")) continue;
        if (thin) {
            if (!scan_thin_member(path, name, nested_offset, outputs, all)) return false;
        } else if (const char *reason = scan_object(member, all)) {
            std::cerr << "scan_input: member '" << name << "': " << reason << ": " << utf8_path(path) << '\n';
            return false;
        }
    }
    return true;
}

// Emit the three ordinary COFF members that describe one DLL. All remaining
// members use the compact, documented IMPORT_OBJECT_HEADER representation.
struct Section { std::string_view name, contents; DWORD alignment; std::initializer_list<IMAGE_RELOCATION> relocs; };
struct CoffSymbol { std::string_view name; SHORT section; BYTE storage; };
std::string descriptor_object(std::initializer_list<Section> sections,
                        std::initializer_list<CoffSymbol> symbols) {
    IMAGE_FILE_HEADER h{};
    h.Machine = amd64;
    h.NumberOfSections = static_cast<WORD>(sections.size());
    h.NumberOfSymbols = static_cast<DWORD>(symbols.size());
    std::string out(sizeof h + sections.size() * sizeof(IMAGE_SECTION_HEADER), '\0');
    size_t pos = sizeof h;
    for (const Section &s : sections) {
        IMAGE_SECTION_HEADER sh{};
        std::memcpy(sh.Name, s.name.data(), s.name.size());
        sh.Characteristics = s.alignment | IMAGE_SCN_CNT_INITIALIZED_DATA |
                             IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE;
        sh.PointerToRawData = static_cast<DWORD>(out.size());
        sh.SizeOfRawData = static_cast<DWORD>(s.contents.size());
        out.append(s.contents);
        if (s.relocs.size()) {
            sh.PointerToRelocations = static_cast<DWORD>(out.size());
            sh.NumberOfRelocations = static_cast<WORD>(s.relocs.size());
            out.append(reinterpret_cast<const char *>(s.relocs.begin()),
                       s.relocs.size() * sizeof(IMAGE_RELOCATION));
        }
        std::memcpy(out.data() + pos, &sh, sizeof sh);
        pos += sizeof sh;
    }
    h.PointerToSymbolTable = static_cast<DWORD>(out.size());
    std::memcpy(out.data(), &h, sizeof h);
    std::string strings(sizeof(DWORD), '\0');
    for (auto s : symbols) {
        IMAGE_SYMBOL sym{};
        if (s.name.size() <= 8) std::memcpy(sym.N.ShortName, s.name.data(), s.name.size());
        else {
            sym.N.Name.Long = static_cast<DWORD>(strings.size());
            strings.append(s.name).push_back('\0');
        }
        sym.SectionNumber = s.section;
        sym.StorageClass = s.storage;
        append(out, sym);
    }
    DWORD size = static_cast<DWORD>(strings.size());
    std::memcpy(strings.data(), &size, sizeof size);
    out.append(strings);
    return out;
}

constexpr std::string_view null_descriptor = "__NULL_IMPORT_DESCRIPTOR";
std::array<std::string, 3> descriptor_members(const std::string &dll, std::string_view head, std::string_view tail) {
    constexpr char zero_bytes[sizeof(IMAGE_IMPORT_DESCRIPTOR)]{};
    const std::string_view zeros(zero_bytes, sizeof zero_bytes), word = zeros.substr(0, sizeof(IMAGE_THUNK_DATA64));
    const std::string_view dll_z(dll.c_str(), dll.size() + 1);
    const auto ext = IMAGE_SYM_CLASS_EXTERNAL, sec = IMAGE_SYM_CLASS_SECTION;
    constexpr WORD rva = IMAGE_REL_AMD64_ADDR32NB;
    // The linker assigns final RVAs. The symbol indices below refer to the first
    // object's symbol list: 2 = DLL name, 3 = lookup table, 4 = address table.
    const std::initializer_list<IMAGE_RELOCATION> relocs = {
        {{offsetof(IMAGE_IMPORT_DESCRIPTOR, Name)}, 2, rva},
        {{offsetof(IMAGE_IMPORT_DESCRIPTOR, OriginalFirstThunk)}, 3, rva},
        {{offsetof(IMAGE_IMPORT_DESCRIPTOR, FirstThunk)}, 4, rva}
    };
    // MinGW ld collects these literal section names. $2 is the DLL descriptor,
    // $3 terminates the descriptor array; $4 and $5 each need a null thunk per DLL.
    // This descriptor keeps its DLL name in $6. Short imports supply the individual symbol names.
    return {
        descriptor_object({{".idata$2", zeros, IMAGE_SCN_ALIGN_4BYTES, relocs},
                           {".idata$6", dll_z, IMAGE_SCN_ALIGN_2BYTES, {}}},
                          {{head,1,ext}, {".idata$2",1,sec}, {".idata$6",2,IMAGE_SYM_CLASS_STATIC},
                           {".idata$4",0,sec}, {".idata$5",0,sec}, {null_descriptor,0,ext}, {tail,0,ext}}),
        descriptor_object({{".idata$3", zeros, IMAGE_SCN_ALIGN_4BYTES, {}}},
                          {{null_descriptor,1,ext}}),
        descriptor_object({{".idata$5", word, IMAGE_SCN_ALIGN_8BYTES, {}},
                           {".idata$4", word, IMAGE_SCN_ALIGN_8BYTES, {}}},
                          {{tail,1,ext}})
    };
}

IMAGE_ARCHIVE_MEMBER_HEADER ar_header(std::string_view name) {
    IMAGE_ARCHIVE_MEMBER_HEADER h;
    std::memset(&h, ' ', sizeof h);
    assert(name.size() <= sizeof h.Name);
    std::memcpy(h.Name, name.data(), name.size());
    // ar stores these fields as space-padded text; import members need no host timestamps or ownership.
    h.Date[0] = h.UserID[0] = h.GroupID[0] = '0';
    std::memcpy(h.Mode, "644", 3);
    std::memcpy(h.EndHeader, IMAGE_ARCHIVE_END, sizeof h.EndHeader);
    return h;
}
void begin_member(std::string &out, const IMAGE_ARCHIVE_MEMBER_HEADER &base, size_t n) {
    auto h = base;
    // Total archive size was checked against UINT32_MAX; ten decimal digits suffice.
    char *size_field = reinterpret_cast<char *>(h.Size);
    std::to_chars(size_field, size_field + sizeof h.Size, static_cast<DWORD>(n));
    append(out, h);
}
void pad_member(std::string &out) { if (out.size() & 1) out.push_back('\n'); }
void member(std::string &out, const IMAGE_ARCHIVE_MEMBER_HEADER &h, std::string_view content) {
    begin_member(out, h, content.size());
    out.append(content);
    pad_member(out);
}
void put_be32(char *p, size_t n) {
    // The archive linker index uses big-endian offsets even though its AMD64 COFF members are little-endian.
    const DWORD v = static_cast<DWORD>(n);
    p[0] = char(v >> 24); p[1] = char(v >> 16); p[2] = char(v >> 8); p[3] = char(v);
}

bool make_definition(std::string_view dll, const Symbols &exports, std::string &out) {
    out = "LIBRARY \"";
    out.append(dll).append("\"\nEXPORTS\n");
    for (const auto &[name, kind] : exports) {
        // GNU ld accepts either quote delimiter and has no in-string escape.
        const char quote = name.find('"') == std::string_view::npos ? '"' : '\'';
        if ((quote == '\'' && name.find('\'') != std::string_view::npos) ||
            name.find_first_of("\r\n") != std::string_view::npos) {
            std::cerr << "make_definition: export name contains a newline or both quote delimiters; cannot represent it in a DEF\n";
            return false;
        }
        out.append("  ").push_back(quote);
        out.append(name).push_back(quote);
        if (kind == Kind::data) out.append(" DATA");
        out.push_back('\n');
    }
    return true;
}

bool make_library(const std::string &dll, const Symbols &exports, std::string &out) {
    const std::string stem = dll.substr(0, dll.rfind('.'));
    const std::string head = "__IMPORT_DESCRIPTOR_" + stem;
    const std::string tail = "\x7f" + stem + "_NULL_THUNK_DATA";
    const auto descriptors = descriptor_members(dll, head, tail);
    constexpr std::string_view import_prefix = "__imp_";
    size_t index_count = descriptors.size();
    size_t names_size = head.size() + null_descriptor.size() + tail.size() + 3;
    size_t imports_size = 0;
    for (const auto &[name, kind] : exports) {
        ++index_count;
        names_size += import_prefix.size() + name.size() + 1;
        if (kind == Kind::code) { ++index_count; names_size += name.size() + 1; }
        // A short import carries two NUL-terminated strings: the symbol and its DLL.
        size_t n = sizeof(IMPORT_OBJECT_HEADER) + name.size() + dll.size() + 2;
        imports_size += sizeof(IMAGE_ARCHIVE_MEMBER_HEADER) + n + (n & 1);
        if (imports_size > UINT32_MAX || names_size > UINT32_MAX) {
            std::cerr << "make_library: import library exceeds the 32-bit archive index limit\n";
            return false;
        }
        // A plain import exposes both 'f' and '__imp_f'; either archive index key
        // must identify just one member, including the DLL descriptor members.
        if (kind == Kind::code &&
            ((name.starts_with(import_prefix) && exports.contains(name.substr(import_prefix.size()))) ||
             name == head || name == null_descriptor || name == tail)) {
            std::cerr << "make_library: import library symbol collision: " << name << '\n';
            return false;
        }
    }
    const size_t index_size = 4 + 4 * index_count + names_size;
    size_t total = IMAGE_ARCHIVE_START_SIZE + sizeof(IMAGE_ARCHIVE_MEMBER_HEADER) + index_size + (index_size & 1) + imports_size;
    for (const auto &m : descriptors) total += sizeof(IMAGE_ARCHIVE_MEMBER_HEADER) + m.size() + (m.size() & 1);
    // A short ar name shares its fixed-width field with a trailing slash.
    const bool long_name = dll.size() >= sizeof(IMAGE_ARCHIVE_MEMBER_HEADER::Name) || dll.find(' ') != std::string::npos;
    if (long_name) total += sizeof(IMAGE_ARCHIVE_MEMBER_HEADER) + dll.size() + 2 + (dll.size() & 1);
    if (total > UINT32_MAX) {
        std::cerr << "make_library: import library exceeds the 32-bit archive index limit\n";
        return false;
    }
    out.reserve(total);
    out.append(IMAGE_ARCHIVE_START);
    begin_member(out, ar_header("/"), index_size);
    const size_t count_pos = out.size();
    out.resize(out.size() + 4 + 4 * index_count, '\0');
    put_be32(out.data() + count_pos, index_count);
    for (std::string_view name : {std::string_view(head), null_descriptor, std::string_view(tail)})
        out.append(name).push_back('\0');
    for (const auto &[name, kind] : exports) {
        out.append(import_prefix).append(name).push_back('\0');
        if (kind == Kind::code) out.append(name).push_back('\0');
    }
    pad_member(out);
    if (long_name) member(out, ar_header("//"), dll + "/\n");
    const auto h = ar_header(long_name ? "/0" : dll + "/");
    size_t offset_pos = count_pos + 4;
    auto index_current = [&] {
        put_be32(out.data() + offset_pos, out.size());
        offset_pos += 4;
    };
    for (const auto &m : descriptors) { index_current(); member(out, h, m); }
    IMPORT_OBJECT_HEADER ih{};
    ih.Sig2 = IMPORT_OBJECT_HDR_SIG2;
    ih.Machine = amd64;
    ih.NameType = IMPORT_OBJECT_NAME;
    // Imports resolve by name. Leave Hint at zero since the DLL's export order is unknown.
    for (const auto &[name, kind] : exports) {
        index_current();
        if (kind == Kind::code) index_current();
        ih.Type = kind == Kind::code ? IMPORT_OBJECT_CODE : IMPORT_OBJECT_DATA;
        ih.SizeOfData = static_cast<DWORD>(name.size() + dll.size() + 2);
        begin_member(out, h, sizeof ih + ih.SizeOfData);
        append(out, ih);
        out.append(name).push_back('\0');
        out.append(dll).push_back('\0');
        pad_member(out);
    }
    return true;
}

// Temporary files and the rollback copy reside beside their respective targets.
struct ScratchFile {
    std::filesystem::path path;
    bool owns = false;
    ~ScratchFile() { if (owns) DeleteFileW(path.c_str()); }
};
std::filesystem::path unique_sibling(const std::filesystem::path &dst) {
    static std::atomic<unsigned long long> sequence{0};
    std::filesystem::path p = dst;
    p += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." +
         std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed));
    return p;
}
bool stage(ScratchFile &tmp, const std::filesystem::path &dst, std::string_view bytes) {
    Handle file;
    for (;;) {
        tmp.path = unique_sibling(dst);
        file.h = CreateFileW(tmp.path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file.h != INVALID_HANDLE_VALUE) { tmp.owns = true; break; }
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS) {
            std::cerr << "stage: cannot create temporary output: " << utf8_path(tmp.path)
                      << " (Win32 " << error << ")\n";
            return false;
        }
    }
    while (!bytes.empty()) {
        DWORD wrote = 0;
        // WriteFile takes a DWORD; a 256 MiB chunk fits even for a multi-GiB library.
        constexpr size_t max_write_bytes = 256u * 1024 * 1024;
        const auto n = static_cast<DWORD>((std::min)(bytes.size(), max_write_bytes));
        if (!WriteFile(file.h, bytes.data(), n, &wrote, nullptr)) {
            const DWORD error = GetLastError();
            std::cerr << "stage: cannot write temporary output: " << utf8_path(tmp.path)
                      << " (Win32 " << error << ")\n";
            return false;
        }
        if (!wrote) {
            std::cerr << "stage: zero-byte write to temporary output: " << utf8_path(tmp.path) << '\n';
            return false;
        }
        bytes.remove_prefix(wrote);
    }
    return true;
}
bool replace(ScratchFile &tmp, const std::filesystem::path &dst) {
    constexpr unsigned max_retries = 6; // A transient reader gets 63 ms in total before we report failure.
    for (unsigned attempt = 0;; ++attempt) {
        if (MoveFileExW(tmp.path.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) break;
        auto e = GetLastError();
        if ((e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION) || attempt == max_retries) {
            std::cerr << "replace: cannot replace output: " << utf8_path(dst) << " (Win32 " << e << ")\n";
            return false;
        }
        Sleep(1u << attempt); // A reader may briefly hold the destination open.
    }
    tmp.owns = false;
    return true;
}
bool snapshot_definition(const std::filesystem::path &dst, ScratchFile &old) {
    const DWORD attr = GetFileAttributesW(dst.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) return true;
        std::cerr << "snapshot_definition: cannot inspect existing DEF: " << utf8_path(dst)
                  << " (Win32 " << error << ")\n";
        return false;
    }
    if (attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)) {
        std::cerr << "snapshot_definition: existing DEF is a directory or read-only: " << utf8_path(dst) << '\n';
        return false;
    }
    for (;;) {
        old.path = unique_sibling(dst);
        if (CreateHardLinkW(old.path.c_str(), dst.c_str(), nullptr)) break;
        if (GetLastError() == ERROR_ALREADY_EXISTS) continue;
        if (CopyFileW(dst.c_str(), old.path.c_str(), TRUE)) break;
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS) {
            std::cerr << "snapshot_definition: cannot back up existing DEF: " << utf8_path(dst)
                      << " (Win32 " << error << ")\n";
            return false;
        }
    }
    old.owns = true;
    return true;
}

bool publish(const std::filesystem::path &implib, std::string_view library,
             const std::filesystem::path &def, std::string_view definition) {
    ScratchFile next_lib, next_def;
    if (!stage(next_lib, implib, library) || !stage(next_def, def, definition)) return false;
    ScratchFile old_def;
    // Each output has a single writer. Only the DEF needs a backup: the old
    // import library is still in place if the second replacement fails.
    if (!snapshot_definition(def, old_def) || !replace(next_def, def)) return false;
    if (replace(next_lib, implib)) return true;

    if (old_def.owns) {
        // If an external process also blocks restoration, keep the backup.
        old_def.owns = false;
        if (!replace(old_def, def)) {
            std::cerr << "publish: rollback failed; previous DEF backup retained: " << utf8_path(old_def.path) << '\n';
        }
    } else {
        if (!DeleteFileW(def.c_str())) {
            const DWORD error = GetLastError();
            std::cerr << "publish: rollback could not remove new DEF: " << utf8_path(def)
                      << " (Win32 " << error << ")\n";
        }
    }
    return false;
}

bool resolved_path(const std::filesystem::path &path, std::filesystem::path &result) {
    if (path.empty() || path.native().find(L'\0') != std::wstring::npos) {
        std::cerr << "resolved_path: output path is empty or contains NUL: " << utf8_path(path) << '\n';
        return false;
    }
    std::wstring full(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetFullPathNameW(path.c_str(), static_cast<DWORD>(full.size()),
                                         full.data(), nullptr);
        if (!n) {
            const DWORD error = GetLastError();
            std::cerr << "resolved_path: cannot resolve output path: " << utf8_path(path)
                      << " (Win32 " << error << ")\n";
            return false;
        }
        if (n < full.size()) { full.resize(n); break; }
        full.resize(n);
    }
    std::error_code ec;
    result = std::filesystem::weakly_canonical(std::filesystem::path(full), ec);
    if (ec) {
        std::cerr << "resolved_path: cannot canonicalize output path: " << utf8_path(path)
                  << " (" << ec.category().name() << " error " << ec.value() << ")\n";
        return false;
    }
    return true;
}

} // namespace
} // namespace gen_importlib_detail

bool gen_importlib(std::span<const std::filesystem::path> inputs, std::string_view dll_name,
                   const std::filesystem::path& implib_path, const std::filesystem::path& def_path,
                   std::size_t* export_count) {
    if (export_count) *export_count = 0;
    if (inputs.empty()) {
        std::cerr << "gen_importlib: no input files\n";
        return false;
    }
    if (dll_name.empty() || dll_name.size() > UINT32_MAX ||
        dll_name.back() == '.' || dll_name.back() == ' ' ||
        dll_name.find_first_of("\\/:*\"?<>|") != std::string_view::npos ||
        std::any_of(dll_name.begin(), dll_name.end(), [](unsigned char c){ return c < 32 || c > 126; })) {
        std::cerr << "gen_importlib: invalid DLL name; expected a printable ASCII basename\n";
        return false;
    }

    namespace detail = gen_importlib_detail;
    std::filesystem::path lib, def;
    detail::OutputFiles outputs;
    if (!detail::resolved_path(implib_path, lib) || !detail::resolved_path(def_path, def)) return false;
    // Newly created outputs have no file IDs yet; two spellings of one destination still conflict.
    if (CompareStringOrdinal(lib.c_str(), -1, def.c_str(), -1, TRUE) == CSTR_EQUAL) {
        std::cerr << "gen_importlib: DEF and import library have the same output path: " << detail::utf8_path(def) << '\n';
        return false;
    }
    if (!outputs.add(lib) || !outputs.add(def)) return false;
    detail::Symbols exports;
    for (const std::filesystem::path &path : inputs) {
        if (!detail::scan_input(path, outputs, exports)) return false;
    }
    std::string library, definition;
    if (!detail::make_library(std::string(dll_name), exports, library) ||
        !detail::make_definition(dll_name, exports, definition) ||
        !detail::publish(lib, library, def, definition)) return false;
    if (export_count) *export_count = exports.size();
    return true;
}

#endif // GEN_IMPORTLIB_IMPLEMENTATION
