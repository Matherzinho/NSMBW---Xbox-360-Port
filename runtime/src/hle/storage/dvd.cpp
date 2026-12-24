#include "hle_stubs.h"
#include "isa/big_endian.h"
#include <aurora/env.hpp>
#include "hle/dvd_contract.h"
#include "hle/runtime_parse_helpers.h"
#include "memory.h"

// Defined in hle/gx/gx_objects.cpp. DVD reads are DMA-class writes to guest
// RAM: the game brackets them with DCInvalidateRange (not a flush), so the GX
// layer's caches must be notified explicitly that these bytes changed.
extern "C" void GxNotifyGuestRamDmaWrite(uint32_t addr, uint32_t size);
#include "hle/storage/riivolution.h"
#include "dvd_generated_files.h"
#include "ppc_runtime.h"
#include "recomp_mod_loader.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "runtime_product.h"

#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <vector>
#include <string>
#include <map>
#include <unordered_set>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <mutex>
#include <sstream>
#include <utility>

namespace fs = std::filesystem;

// ============================================================================
// Configuration
// ============================================================================

// The extracted ISO "DATA" folder. We map its "files" subfolder to the DVD
// root "/" and its "sys" subfolder to "/sys/". The root is user-owned input:
// it is never embedded into or copied by the public runtime.
static fs::path g_dvdRoot;
static std::once_flag g_dvdRootOnce;

static uint32_t CurrentDiscGameCode() {
    return RuntimeHle::CurrentGameCode(0x524D4350u); // RMCP
}

// ============================================================================
// DVD Constants & Structures
// ============================================================================

#define DVD_STATE_FATAL_ERROR  -1
#define DVD_STATE_END           0
#define DVD_STATE_BUSY          1
#define DVD_STATE_WAITING       2
#define DVD_STATE_COVER_CLOSED  3
#define DVD_STATE_NO_DISK       4
#define DVD_STATE_COVER_OPEN    5

// Offsets in DVD Command Block (OS standard)
#define DVD_CB_OFFSET_STATE       0x0C
#define DVD_CB_OFFSET_TRANSFERRED 0x20
#define DVD_FILEINFO_OFFSET_ADDR  0x30
#define DVD_FILEINFO_OFFSET_LEN   0x34

struct DVDFileEntry {
    fs::path hostPath;
    std::string dvdPath;  // Virtual Wii path (e.g., "/Race/Course.szs")
    uint32_t size;
    uint32_t discOffsetWords = 0;
    bool isDirectory = false;
};

struct FstFileEntry {
    uint32_t start;
    uint32_t end;
    uint32_t size;
    std::string dvdPath;
    fs::path hostPath;
};

// Global State
static std::vector<DVDFileEntry> g_fileEntries;
static std::map<std::string, int32_t> g_pathToEntry;
// Maps each published file's disc range back to its runtime entry.
struct PublishedExtent {
    uint64_t startBytes = 0;
    uint64_t endBytes = 0;
    int32_t entryIndex = -1;
};
static std::vector<PublishedExtent> g_publishedExtents;
static bool g_dvdInitialized = false;
static std::vector<FstFileEntry> g_fstFiles;
static bool g_fstLoaded = false;
static std::unordered_set<std::string> g_loggedReadErrors;
static constexpr int32_t kDvdFatalError = -3;

#if defined(__PPC__)
// xenon_io.cpp: `bytes` of the file at `offset` into `dest`; false when they can't all be read.
bool XenonIoRead(const std::string& path, uint32_t fileSize, uint32_t offset, uint32_t bytes, uint8_t* dest);
#endif

extern "C" void DVDInit_8015EA1C();

// This MEM2 region is reserved at startup for the published FST.
extern "C" uint32_t g_dvdFstReservedBase;
extern "C" uint32_t g_dvdFstReservedSize;

// Byte-wise copy into guest RAM plus the DMA notification the GX caches need.
static void CopyToGuestAsDma(uint32_t dest, const uint8_t* data, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        Memory::Write8(dest + static_cast<uint32_t>(i), data[i]);
    }
    GxNotifyGuestRamDmaWrite(dest, static_cast<uint32_t>(size));
}

// Host path strings only ever leave this module as UTF-8 display text.
static std::string HostPathText(const fs::path& path) {
    return RuntimeConfigFile::PathToUtf8(path);
}

static bool IsDvdDataRoot(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec) && !ec &&
           fs::is_directory(path / "files", ec) && !ec &&
           fs::is_regular_file(path / "sys" / "fst.bin", ec) && !ec;
}

// Single fatal idiom for this module: crash artifacts under `reason`, the same
// text in the popup, a non-zero exit code, and no second generic report from
// the atexit handler.
[[noreturn]] static void FailDvd(const char* reason, const char* category,
                                 const std::string& details) {
    RuntimeCrash::WriteCrashArtifacts(reason, details);
    SetRuntimeExitCode(EXIT_FAILURE);
    ShowRuntimeFatalPopup(category, details);
    MarkFatalErrorReported();
    std::exit(EXIT_FAILURE);
}

[[noreturn]] static void FailDvdRoot(const char* source, const fs::path& path = {}) {
    RT_LOGF(RT_TAG_DVD, "ERROR: %s", source);
    if (!path.empty()) {
        std::fprintf(stderr, ": %s", HostPathText(path).c_str());
    }
#if defined(MKW_RUNTIME_PRODUCT_NSMBW)
    static constexpr char kGameData[] = "extracted New Super Mario Bros. Wii disc folder (sys + files)";
#else
    static constexpr char kGameData[] = "extracted Mario Kart Wii DATA directory";
#endif
    std::fprintf(stderr, "\n[dvd] Set [paths] dvd_root in Config.toml to your %s.\n", kGameData);
    std::string details = source ? source : "The configured DVD root could not be opened.";
    if (!path.empty()) {
        details += "\n\nPath: ";
        details += HostPathText(path);
    }
    details += "\n\nSet [paths] dvd_root in Config.toml to the ";
    details += kGameData;
    details += ".";
    FailDvd("dvd_root", "DVD data is unavailable", details);
}

static const fs::path& GetDvdRoot() {
    std::call_once(g_dvdRootOnce, []() {
        const fs::path path = RuntimeConfigFile::ResolvedDvdRoot();
        if (path.empty()) {
            FailDvdRoot("No DVD root is configured");
        }
        if (!IsDvdDataRoot(path)) {
            FailDvdRoot("Configured DVD root is not an extracted DATA directory", path);
        }
        g_dvdRoot = path;
    });

    return g_dvdRoot;
}

static std::string NormalizePath(const std::string& path);
static fs::path ResolveDvdMappedHostPath(const std::string& dvdPath, const fs::path& fallbackHostPath);

static void InvokeDvdCallback(uint32_t callbackPtr, int32_t result, uint32_t fileInfoPtr) {
    if (callbackPtr == 0) {
        return;
    }
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callbackPtr)) {
        return;
    }
    auto& cpu = GetPersistentCpuContext();
    cpu.gpr[3] = static_cast<uint32_t>(result);
    cpu.gpr[4] = fileInfoPtr;
    InvokeIndirectCpu(callbackPtr, &cpu);
}

// Same shape as InvokeDvdCallback minus the command block: the DVDLow callbacks
// take only a result, so r4 is deliberately left untouched here.
static void InvokeDvdLowCallback(uint32_t callbackPtr, int32_t result) {
    if (callbackPtr == 0) {
        return;
    }
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callbackPtr)) {
        return;
    }
    auto& cpu = GetPersistentCpuContext();
    cpu.gpr[3] = static_cast<uint32_t>(result);
    InvokeIndirectCpu(callbackPtr, &cpu);
}

static void ReportDvdReadError(const std::string& hostPath,
                               int64_t offset,
                               uint32_t length,
                               const char* reason) {
    const std::string key = hostPath + "\n" + std::to_string(offset);
    if (!g_loggedReadErrors.insert(key).second) {
        return;
    }

    RT_LOGF(RT_TAG_DVD,
                 "ERROR: DVD read failed: host=\"%s\" offset=%lld (0x%llx) "
                 "length=%u: %s\n",
                 hostPath.c_str(),
                 static_cast<long long>(offset),
                 static_cast<unsigned long long>(offset),
                 length,
                 reason ? reason : "unknown read error");
}

static int32_t DvdReadFatal(uint32_t fileInfoPtr,
                            const std::string& hostPath,
                            int64_t offset,
                            uint32_t length,
                            const char* reason) {
    ReportDvdReadError(hostPath, offset, length, reason);
    try {
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_STATE,
                        static_cast<uint32_t>(DVD_STATE_FATAL_ERROR));
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, 0);
    } catch (const Memory::AccessViolation&) {
    }
    return kDvdFatalError;
}

static void LoadFstIndex() {
    if (g_fstLoaded) {
        return;
    }
    g_fstLoaded = true;

    const fs::path fstPath = GetDvdRoot() / "sys" / "fst.bin";
    std::ifstream fstFile(fstPath, std::ios::binary);
    if (!fstFile.is_open()) {
        return;
    }

    fstFile.seekg(0, std::ios::end);
    const std::streamsize size = fstFile.tellg();
    fstFile.seekg(0, std::ios::beg);
    if (size < 12) {
        return;
    }

    std::vector<uint8_t> data(static_cast<size_t>(size));
    fstFile.read(reinterpret_cast<char*>(data.data()), size);
    if (!fstFile) {
        return;
    }

    const uint32_t entryCount = BigEndian::Read32(&data[8]);
    if (entryCount == 0 || entryCount > 0x10000) {
        return;
    }

    const size_t entriesSize = static_cast<size_t>(entryCount) * 12;
    if (entriesSize >= data.size()) {
        return;
    }

    const size_t stringBase = entriesSize;

    struct DirFrame {
        uint32_t endIndex;
        std::string path;
    };

    std::vector<DirFrame> stack;
    stack.push_back({entryCount, std::string()});

    g_fstFiles.clear();
    g_fstFiles.reserve(entryCount / 2);

    for (uint32_t i = 1; i < entryCount; ++i) {
        while (!stack.empty() && i >= stack.back().endIndex) {
            stack.pop_back();
        }
        if (stack.empty()) {
            break;
        }

        const size_t entryOff = static_cast<size_t>(i) * 12;
        const uint32_t nameWord = BigEndian::Read32(&data[entryOff]);
        const uint8_t type = static_cast<uint8_t>(nameWord >> 24);
        const uint32_t nameOffset = nameWord & 0x00FFFFFFu;
        if (stringBase + nameOffset >= data.size()) {
            break;
        }

        const char* namePtr = reinterpret_cast<const char*>(&data[stringBase + nameOffset]);
        std::string name(namePtr);

        if (type != 0) {
            const uint32_t nextIndex = BigEndian::Read32(&data[entryOff + 8]);
            std::string dirPath = stack.back().path;
            if (!dirPath.empty()) {
                dirPath += "/";
            }
            dirPath += name;
            stack.push_back({nextIndex, dirPath});
            continue;
        }

        const uint32_t fileOffset = BigEndian::Read32(&data[entryOff + 4]);
        const uint32_t fileSize = BigEndian::Read32(&data[entryOff + 8]);

        std::string relPath = stack.back().path;
        if (!relPath.empty()) {
            relPath += "/";
        }
        relPath += name;

        const uint64_t startBytes64 = static_cast<uint64_t>(fileOffset) * 4ull;
        if (startBytes64 > 0xFFFFFFFFu) {
            continue;
        }
        const uint32_t startBytes = static_cast<uint32_t>(startBytes64);
        const uint32_t endBytes = startBytes + fileSize;

        FstFileEntry entry;
        entry.start = startBytes;
        entry.end = endBytes;
        entry.size = fileSize;
        entry.dvdPath = "/" + relPath;
        const fs::path baseHostPath = GetDvdRoot() / "files" / fs::path(relPath);
        entry.hostPath = ResolveDvdMappedHostPath(entry.dvdPath, baseHostPath);
        g_fstFiles.push_back(std::move(entry));
    }

    std::sort(g_fstFiles.begin(), g_fstFiles.end(),
              [](const FstFileEntry& a, const FstFileEntry& b) { return a.start < b.start; });

}

static const PublishedExtent* FindPublishedExtentForByteOffset(uint64_t offset) {
    if (g_publishedExtents.empty()) {
        return nullptr;
    }

    auto it = std::upper_bound(
        g_publishedExtents.begin(), g_publishedExtents.end(), offset,
        [](uint64_t value, const PublishedExtent& extent) { return value < extent.startBytes; });
    if (it == g_publishedExtents.begin()) {
        return nullptr;
    }
    --it;
    if (offset >= it->startBytes && offset < it->endBytes) {
        return &(*it);
    }
    return nullptr;
}

struct AbsReadResult {
    const DVDFileEntry* entry = nullptr;
    uint32_t fileOffset = 0;
    uint32_t readLength = 0;
};

static bool ResolveAbsRead(uint32_t offset, uint32_t length, AbsReadResult& out) {
    // The extent table is available after DVDInit publishes the FST.
    DVDInit_8015EA1C();
    const PublishedExtent* extent = FindPublishedExtentForByteOffset(offset);
    uint64_t effectiveOffset = offset;

    if (!extent) {
        // Accept both byte offsets and the FST's four-byte word offsets.
        const uint64_t scaledOffset = static_cast<uint64_t>(offset) * 4ull;
        extent = FindPublishedExtentForByteOffset(scaledOffset);
        if (extent) {
            effectiveOffset = scaledOffset;
        }
    }

    if (!extent) {
        return false;
    }

    const DVDFileEntry& entry = g_fileEntries[extent->entryIndex];
    const uint32_t fileOffset = static_cast<uint32_t>(effectiveOffset - extent->startBytes);
    uint32_t readLength = length;
    if (readLength == 0 || fileOffset + readLength > entry.size) {
        readLength = entry.size - fileOffset;
    }

    out.entry = &entry;
    out.fileOffset = fileOffset;
    out.readLength = readLength;
    return true;
}

// Helper: Normalize paths (Windows backslash -> forward slash, lowercase for lookup)
static std::string NormalizePath(const std::string& path) {
    return DvdFstContract::NormalizeLookupPath(path);
}

static void RegisterFileEntry(std::string dvdPath, const fs::path& hostPath, uint32_t size) {
    dvdPath = DvdFstContract::CanonicalizePath(dvdPath);

    DVDFileEntry fileEntry;
    fileEntry.hostPath = hostPath;
    fileEntry.dvdPath = dvdPath;
    fileEntry.size = size;

    const int32_t entryNum = static_cast<int32_t>(g_fileEntries.size());
    g_fileEntries.push_back(std::move(fileEntry));
    g_pathToEntry[NormalizePath(dvdPath)] = entryNum;
}

// True when a disc path already has an entry (vanilla disc or an earlier
// overlay registration). Uses the same canonicalization as RegisterFileEntry.
static bool DvdEntryExists(const std::string& dvdPath) {
    return g_pathToEntry.find(NormalizePath(DvdFstContract::CanonicalizePath(dvdPath))) !=
           g_pathToEntry.end();
}

// Walk `root` and hand every entry to `visit`. Uses the error_code iterator forms so an
// unreadable entry doesn't abort the rest of the overlay. `announceErrors` keeps the
// disc-index scan noisy and the by-name mapping quiet, matching each caller's old behavior.
template <typename Visit>
static void WalkDirectory(const fs::path& root, bool recursive, bool announceErrors, Visit&& visit) {
    std::error_code ec;

    if (!recursive) {
        for (const auto& entry : fs::directory_iterator(
                 root, fs::directory_options::skip_permission_denied, ec)) {
            if (ec) {
                break;
            }
            visit(entry);
        }
        return;
    }

    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        if (announceErrors) {
            RT_LOG(RT_TAG_DVD) << "WARNING: cannot enumerate " << HostPathText(root) << ": "
                      << ec.message() << std::endl;
        }
        return;
    }

    const fs::recursive_directory_iterator end;
    while (it != end) {
        const fs::directory_entry entry = *it;

        it.increment(ec);
        if (ec) {
            if (announceErrors) {
                RT_LOG(RT_TAG_DVD) << "WARNING: stopped enumerating " << HostPathText(root) << ": "
                          << ec.message() << std::endl;
                return;
            }
            visit(entry);
            return;
        }

        visit(entry);
    }
}

// Helper: Scan directory and build file index.
// addNewFiles=false is Riivolution's create="false": only files already on
// the disc may be replaced, nothing new is added.
static void ScanDirectory(const fs::path& root, const std::string& virtualPrefix,
                          bool recursive = true, bool addNewFiles = true) {
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return;
    }

    const auto registerEntry = [&](const fs::directory_entry& entry) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) {
            return;
        }

        const std::uintmax_t size = fs::file_size(entry.path(), entryEc);
        if (entryEc) {
            RT_LOG(RT_TAG_DVD) << "WARNING: skipping " << HostPathText(entry.path()) << ": "
                      << entryEc.message() << std::endl;
            return;
        }

        const fs::path relative = fs::relative(entry.path(), root, entryEc);
        if (entryEc) {
            return;
        }

        std::string prefix = virtualPrefix.empty() ? "/" : virtualPrefix;
        if (prefix.back() != '/' && prefix.back() != '\\') {
            prefix += "/";
        }
        std::string dvdPath = prefix + HostPathText(relative);
        if (!addNewFiles && !DvdEntryExists(dvdPath)) {
            return;
        }
        RegisterFileEntry(std::move(dvdPath), entry.path(), static_cast<uint32_t>(size));
    };

    WalkDirectory(root, recursive, /*announceErrors=*/true, registerEntry);
}

// Riivolution <folder> without a disc path: replace disc files that share a
// filename with a file in the external folder (Dolphin's
// FindFilenameNodeInFST behavior, applied across the whole index).
static void ApplyFolderByNameMapping(const RuntimeRiivolution::Mapping& mapping) {
    // Snapshot the current index: matches by filename may only target entries
    // that exist before this mapping, and RegisterFileEntry appends.
    std::map<std::string, std::vector<std::string>> discPathsByName;
    const size_t entryCount = g_fileEntries.size();
    for (size_t i = 0; i < entryCount; ++i) {
        const std::string& dvdPath = g_fileEntries[i].dvdPath;
        const size_t lastSlash = dvdPath.rfind('/');
        std::string name = lastSlash == std::string::npos ? dvdPath : dvdPath.substr(lastSlash + 1);
        RuntimeHle::LowerInPlace(name);
        if (!name.empty()) {
            discPathsByName[name].push_back(dvdPath);
        }
    }

    uint32_t replaced = 0;
    const auto applyEntry = [&](const fs::directory_entry& entry) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) {
            return;
        }
        std::string name = HostPathText(entry.path().filename());
        RuntimeHle::LowerInPlace(name);
        const auto matches = discPathsByName.find(name);
        if (matches == discPathsByName.end()) {
            return;
        }
        const std::uintmax_t size = fs::file_size(entry.path(), entryEc);
        if (entryEc) {
            return;
        }
        for (const std::string& dvdPath : matches->second) {
            RegisterFileEntry(dvdPath, entry.path(), static_cast<uint32_t>(size));
            ++replaced;
        }
    };

    WalkDirectory(mapping.hostPath, mapping.recursive, /*announceErrors=*/false, applyEntry);

    RT_LOG(RT_TAG_DVD) << HostPathText(mapping.hostPath) << ": replaced " << replaced
              << " disc file(s) by filename" << std::endl;
}

static void ScanOverlayRoot(const RuntimeRiivolution::Overlay& overlay) {
    if (!overlay.patches) {
        // Fallback for mod roots that mirror the disc filesystem directly (not a
        // Riivolution pack, which wouldn't map anything useful this way).
        RT_LOG(RT_TAG_DVD) << HostPathText(overlay.root)
                  << ": no Riivolution XML found, treating the root as a disc-shaped overlay"
                  << std::endl;
        ScanDirectory(overlay.root, "/");
        return;
    }

    for (const auto& mapping : overlay.patches->mappings) {
        switch (mapping.kind) {
        case RuntimeRiivolution::Mapping::Kind::File: {
            if (!mapping.create && !DvdEntryExists(mapping.discPath)) {
                break;
            }
            std::error_code ec;
            const std::uintmax_t size = fs::file_size(mapping.hostPath, ec);
            if (!ec) {
                RegisterFileEntry(mapping.discPath, mapping.hostPath, static_cast<uint32_t>(size));
            }
            break;
        }
        case RuntimeRiivolution::Mapping::Kind::Folder:
            ScanDirectory(mapping.hostPath, mapping.discPath, mapping.recursive, mapping.create);
            break;
        case RuntimeRiivolution::Mapping::Kind::FolderByName:
            ApplyFolderByNameMapping(mapping);
            break;
        }
    }
}

static fs::path ResolveDvdMappedHostPath(const std::string& dvdPath, const fs::path& fallbackHostPath) {
    const std::string normalized = NormalizePath(dvdPath);
    const auto it = g_pathToEntry.find(normalized);
    if (it != g_pathToEntry.end() && it->second >= 0 &&
        it->second < static_cast<int32_t>(g_fileEntries.size())) {
        return g_fileEntries[it->second].hostPath;
    }

    for (const auto& overlay : RuntimeRiivolution::Overlays()) {
        const fs::path candidate = overlay.root / fs::path(normalized.substr(1));
        std::error_code ec;
        if (fs::is_regular_file(candidate, ec)) {
            return candidate;
        }
    }

    return fallbackHostPath;
}

[[noreturn]] static void FailRuntimeFst(const std::string& reason) {
    RT_LOGF(RT_TAG_DVD, "ERROR: cannot publish the runtime FST: %s\n", reason.c_str());
    FailDvd("dvd_fst", "DVD file table is unavailable", reason);
}

#if defined(__PPC__)
extern "C" void XnIoPreload(const char* path, uint32_t size);   // xenon_io.cpp
extern "C" const char* XnLangOverlay();   // xenon_lang.cpp
#endif
static RuntimeDvd::GeneratedFilesHook g_generatedFilesHook = nullptr;
#if defined(__PPC__)
// lang/PorEU is made here from the player's own disc (xenon_ptgen.cpp), the first time Portuguese is chosen and
// whenever the texts change (versao.txt).
bool XnPtMakeMessage(const std::vector<uint8_t>& engArc, std::vector<uint8_t>& out);
bool XnPtMakeFont(const std::vector<uint8_t>& spa, const std::vector<uint8_t>* fra, std::vector<uint8_t>& out);
extern "C" uint32_t XnPtStamp();
static bool XnReadDisc(const std::string& dvdPath, std::vector<uint8_t>& out) {
    const auto it = g_pathToEntry.find(NormalizePath(DvdFstContract::CanonicalizePath(dvdPath)));
    if (it == g_pathToEntry.end() || it->second < 0 || it->second >= static_cast<int32_t>(g_fileEntries.size())) return false;
    const DVDFileEntry& e = g_fileEntries[it->second];
    if (e.size == 0) return false;
    out.resize(e.size);
    return XenonIoRead(HostPathText(e.hostPath), e.size, 0, e.size, out.data());
}
static bool XnWriteHost(const fs::path& p, const std::vector<uint8_t>& d) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    FILE* f = std::fopen(HostPathText(p).c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(d.data(), 1, d.size(), f) == d.size();
    return std::fclose(f) == 0 && ok;
}
static void XnMakePortuguese(const fs::path& dir) {
    char stamp[16];
    std::snprintf(stamp, sizeof stamp, "%08X", XnPtStamp());
    const fs::path stampFile = dir / "versao.txt";
    if (FILE* f = std::fopen(HostPathText(stampFile).c_str(), "rb")) {
        char have[16] = {};
        const size_t n = std::fread(have, 1, 8, f);
        std::fclose(f);
        if (n == 8 && std::memcmp(have, stamp, 8) == 0) return;
    }
    std::vector<uint8_t> eng, spaMsg, fraMsg, spaMario, msg, fontMsg, fontMario;
    const bool read = XnReadDisc("/EU/EngEU/Message/Message.arc", eng) &&
                      XnReadDisc("/EU/SpaEU/Font/mj2d00_MessageFont_32_I4.brfnt", spaMsg) &&
                      XnReadDisc("/EU/SpaEU/Font/mj2d01_marioFont_64_IA4.brfnt", spaMario);
    const bool haveFra = XnReadDisc("/EU/FraEU/Font/mj2d00_MessageFont_32_I4.brfnt", fraMsg);
    if (!read || !XnPtMakeMessage(eng, msg) || !XnPtMakeFont(spaMsg, haveFra ? &fraMsg : nullptr, fontMsg) ||
        !XnPtMakeFont(spaMario, nullptr, fontMario)) {
        RT_LOG(RT_TAG_DVD) << "language PorEU: the disc's files could not be made into Portuguese; English stays" << std::endl;
        return;
    }
    std::vector<uint8_t> st(stamp, stamp + 8);
    st.push_back('\n');
    const bool ok = XnWriteHost(dir / "Message" / "Message.arc", msg) &&
                    XnWriteHost(dir / "Font" / "mj2d00_MessageFont_32_I4.brfnt", fontMsg) &&
                    XnWriteHost(dir / "Font" / "mj2d01_marioFont_64_IA4.brfnt", fontMario) &&
                    XnWriteHost(stampFile, st);
    RT_LOG(RT_TAG_DVD) << "language PorEU: made from the disc (" << msg.size() << " + " << fontMsg.size() << " + "
                       << fontMario.size() << " bytes) " << (ok ? "" : "but could not be written") << std::endl;
}
#endif

namespace RuntimeDvd {
void SetGeneratedFilesHook(GeneratedFilesHook hook) noexcept { g_generatedFilesHook = hook; }

fs::path HostPathFor(const std::string& dvdPath) {
    const auto it = g_pathToEntry.find(NormalizePath(DvdFstContract::CanonicalizePath(dvdPath)));
    if (it == g_pathToEntry.end() || it->second < 0 || it->second >= static_cast<int32_t>(g_fileEntries.size())) {
        return {};
    }
    return g_fileEntries[it->second].hostPath;
}

bool ServeFile(const std::string& dvdPath, const fs::path& hostPath) {
    std::error_code ec;
    const auto size = fs::file_size(hostPath, ec);
    if (ec) {
        RT_LOG(RT_TAG_DVD) << "generated file " << HostPathText(hostPath) << " is unreadable; keeping "
                           << dvdPath << std::endl;
        return false;
    }
    RegisterFileEntry(dvdPath, hostPath, static_cast<uint32_t>(size));
    RT_LOG(RT_TAG_DVD) << "serving generated " << dvdPath << " (" << size << " bytes)" << std::endl;
#if defined(__PPC__)
    XnIoPreload(HostPathText(hostPath).c_str(), static_cast<uint32_t>(size));   // an earlier build
#endif
    return true;
}
} // namespace RuntimeDvd

static void BuildAndPublishRuntimeFst() {
    // Preserve real disc offsets where a runtime entry replaces a file from the
    // extracted image. Created Riivolution paths have no physical disc extent;
    // they are opened by their shared FST/SDK entry number instead.
    for (const FstFileEntry& fstFile : g_fstFiles) {
        const auto mapped = g_pathToEntry.find(NormalizePath(fstFile.dvdPath));
        if (mapped == g_pathToEntry.end() || mapped->second < 0 ||
            mapped->second >= static_cast<int32_t>(g_fileEntries.size())) {
            continue;
        }
        // A replacement larger than the disc file can't keep the disc range: its tail would
        // overlap the next file's extent, and absolute reads there would resolve to that file.
        // It gets a synthetic range below instead.
        if (g_fileEntries[mapped->second].size > fstFile.size) {
            continue;
        }
        g_fileEntries[mapped->second].discOffsetWords = fstFile.start / 4u;
    }

    // Give runtime-added files unique synthetic disc ranges so reads can find them.
    uint64_t nextFreeBytes = 0;
    for (const FstFileEntry& fstFile : g_fstFiles) {
        nextFreeBytes = std::max(nextFreeBytes, static_cast<uint64_t>(fstFile.end));
    }
    for (const DVDFileEntry& entry : g_fileEntries) {
        if (entry.discOffsetWords != 0) {
            nextFreeBytes = std::max(
                nextFreeBytes, static_cast<uint64_t>(entry.discOffsetWords) * UINT64_C(4) +
                                   static_cast<uint64_t>(entry.size));
        }
    }
    for (DVDFileEntry& entry : g_fileEntries) {
        if (entry.isDirectory || entry.discOffsetWords != 0) {
            continue;
        }
        nextFreeBytes = (nextFreeBytes + 31ull) & ~31ull;
        if (nextFreeBytes / 4ull > 0xFFFFFFFFull) {
            FailRuntimeFst("synthetic disc extents exceed the 32-bit FST word offset range");
        }
        entry.discOffsetWords = static_cast<uint32_t>(nextFreeBytes / 4ull);
        nextFreeBytes += std::max<uint32_t>(entry.size, 4u);
    }

    std::vector<DvdFstContract::RegisteredFile> registrations;
    registrations.reserve(g_fileEntries.size());
    for (const DVDFileEntry& entry : g_fileEntries) {
        registrations.push_back({entry.hostPath, entry.dvdPath, entry.size, entry.discOffsetWords});
    }

    DvdFstContract::Image image;
    try {
        image = DvdFstContract::BuildImage(registrations);
    } catch (const std::exception& error) {
        FailRuntimeFst(error.what());
    }

    std::vector<DVDFileEntry> indexedEntries;
    indexedEntries.reserve(image.entries.size());
    for (const DvdFstContract::IndexedEntry& entry : image.entries) {
        indexedEntries.push_back({entry.hostPath, entry.dvdPath, entry.size,
                                  entry.discOffsetWords, entry.isDirectory});
    }
    g_fileEntries = std::move(indexedEntries);
    g_pathToEntry = std::move(image.pathToEntry);

    g_publishedExtents.clear();
    g_publishedExtents.reserve(g_fileEntries.size());
    for (size_t i = 0; i < g_fileEntries.size(); ++i) {
        const DVDFileEntry& entry = g_fileEntries[i];
        if (entry.isDirectory || entry.discOffsetWords == 0) {
            continue;
        }
        const uint64_t startBytes = static_cast<uint64_t>(entry.discOffsetWords) * 4ull;
        // Give empty files a one-byte range so their handles still resolve.
        const uint64_t endBytes = startBytes + std::max<uint32_t>(entry.size, 1u);
        g_publishedExtents.push_back({startBytes, endBytes, static_cast<int32_t>(i)});
    }
    std::sort(g_publishedExtents.begin(), g_publishedExtents.end(),
              [](const PublishedExtent& a, const PublishedExtent& b) {
                  return a.startBytes < b.startBytes;
              });

    // Use the FST memory reserved before guest code can allocate over it.
    if (g_dvdFstReservedBase == 0 || image.bytes.size() > g_dvdFstReservedSize ||
        !Memory::Contains(g_dvdFstReservedBase, g_dvdFstReservedSize)) {
        std::ostringstream reason;
        reason << "The " << image.bytes.size() << "-byte runtime FST does not fit the "
               << g_dvdFstReservedSize << "-byte guest reservation at 0x" << std::hex
               << g_dvdFstReservedBase << ".";
        FailRuntimeFst(reason.str());
    }

    const uint32_t fstAddress = g_dvdFstReservedBase;
    for (size_t i = 0; i < image.bytes.size(); ++i) {
        Memory::Write8(fstAddress + static_cast<uint32_t>(i), image.bytes[i]);
    }

    Memory::Write32(0x80000038u, fstAddress);
    Memory::Write32(0x8000003Cu, static_cast<uint32_t>(image.bytes.size()));

    RT_LOG(RT_TAG_DVD) << "published " << image.entries.size() << " FST entries ("
              << image.bytes.size() << " bytes) at 0x" << std::hex << fstAddress
              << " inside the boot-time MEM2 reservation" << std::dec << std::endl;

    if (const char* dumpPath = AURORA_ENV("MKW_DUMP_FST")) {
        std::ofstream dump(dumpPath, std::ios::binary);
        dump.write(reinterpret_cast<const char*>(image.bytes.data()),
                   static_cast<std::streamsize>(image.bytes.size()));
        RT_LOG(RT_TAG_DVD) << "dumped published FST to " << dumpPath << std::endl;
    }
}

extern "C" const char* DVDResolveHostPathForTest(const char* dvdPath)
{
    static std::string resolved;
    resolved.clear();

    if (!dvdPath || dvdPath[0] == '\0') {
        return nullptr;
    }

    DVDInit_8015EA1C();
    const std::string normalized = NormalizePath(dvdPath);
    const auto it = g_pathToEntry.find(normalized);
    if (it == g_pathToEntry.end() ||
        it->second < 0 ||
        it->second >= static_cast<int32_t>(g_fileEntries.size()) ||
        g_fileEntries[it->second].isDirectory) {
        return nullptr;
    }

    resolved = HostPathText(g_fileEntries[it->second].hostPath);
    return resolved.c_str();
}

// ============================================================================
// High-Level DVD API
// ============================================================================

static void InitDvdWaitingQueues()
{
    constexpr uint32_t kQueueBase = 0x80343230;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t queue = kQueueBase + (i * 8);
        Memory::Write32(queue + 0, queue);
        Memory::Write32(queue + 4, queue);
    }
}

static void CompleteDvdCancelState()
{
#if defined(MKW_RUNTIME_PRODUCT_NSMBW)
    return;   // the addresses below are Mario Kart Wii's: in NSMBW they are other data
#endif
    InitDvdWaitingQueues();

    // These are the SDK DVD globals used by DVDCancelAll/__DVDPrepareReset.
    // The actual drive work is HLE'd, so complete pending cancel/reset waits.
    Memory::Write32(0x80386664, 0); // Canceling
    Memory::Write32(0x80386668, 0); // ResumeFromHere
    Memory::Write32(0x80386670, 0); // PausingFlag
    Memory::Write32(0x8038667C, 1); // CancelAllSync complete
    Memory::Write32(0x803866A8, 1); // PrepareReset complete
    Memory::Write32(0x803866F0, 0); // executing command block
}

// 0x8015EA1C -> DVDInit
extern "C" void DVDInit_8015EA1C()
{
    if (g_dvdInitialized) return;
    // The scan below builds g_fileEntries incrementally, so a re-entrant call
    // must not start a second scan on top of a half-built index and duplicate
    // every entry.
    static bool initializing = false;
    if (initializing) return;
    initializing = true;


    // 1. Initialize Global Flags (Emulate OS state)
    // These addresses are standard OS globals for DVD context
    Memory::Write8(0x80386724, 1);   // Contexts initialized
    Memory::Write8(0x80386725, 1);   // LowInit called
    Memory::Write32(0x80386720, 0);  // Current context index
    Memory::Write8(0x803866a0, 1);   // DVDInit called flag
    CompleteDvdCancelState();

    // 2. Initialize DVD Context structures (prevent crashes in callbacks)
    constexpr uint32_t kContextBase = 0x803434e0;
    constexpr uint32_t kMagicValue = 0xFEEBDAED;
    for (int i = 0; i < 4; i++) {
        uint32_t ctx = kContextBase + i * 0x20;
        Memory::Write32(ctx + 0x0C, kMagicValue);
        Memory::Write32(ctx + 0x10, i);
    }

    // 3. Set Low Memory Globals (The "Magic" Identification)
    // This tells the game "Yes, I am Mario Kart Wii"
    uint32_t diskHeader = 0x80000000;
    Memory::Write32(diskHeader + 0x00, CurrentDiscGameCode());
    Memory::Write16(diskHeader + 0x04, 0x3031);     // '01' (Maker)
    Memory::Write8(diskHeader + 0x06, 0x01);        // Disk #1
    // 4. Scan Files
    const fs::path& rootPath = GetDvdRoot();
    
    // Map "<dvd_root>/files" -> "/"
    ScanDirectory(rootPath / "files", "/");

    // Map "<dvd_root>/sys" -> "/sys/" (e.g. main.dol, bi2.bin)
    ScanDirectory(rootPath / "sys", "/sys/");

    const auto& overlays = RuntimeRiivolution::Overlays();
    if (overlays.empty() && RuntimeProduct::IsRetroRewind()) {
        RT_LOG(RT_TAG_DVD) << "WARNING: no Retro Rewind overlay root was found. "
                     "File replacements (menu archives, karts, drivers, courses) will not apply "
                     "and the game will look and play like the unmodded disc. Set "
                     "[paths] retro_rewind_root in Config.toml "
                     "with the RetroRewind6 folder."
                  << std::endl;
    }
    // RegisterFileEntry lets the last registration win, so apply the roots in
    // reverse discovery order: the explicitly configured root outranks the mod
    // manifest.
    const size_t vanillaEntryCount = g_fileEntries.size();
    for (auto overlay = overlays.rbegin(); overlay != overlays.rend(); ++overlay) {
        ScanOverlayRoot(*overlay);
    }
    RT_LOG(RT_TAG_DVD) << "disc index: " << vanillaEntryCount << " disc file(s), "
              << (g_fileEntries.size() - vanillaEntryCount) << " overlay registration(s) from "
              << overlays.size() << " root(s)" << std::endl;

#if defined(__PPC__)
    // Portuguese (xenon_lang.cpp): <dvd root>/lang/PorEU in place of the English files, the ones it has.
    if (const char* lang = XnLangOverlay()) {
        // lang/PorEU beside the .xex (made from the disc if it isn't there yet), else inside the DVD root
        std::error_code langEc;
        if (std::strcmp(lang, "PorEU") == 0) XnMakePortuguese(fs::path("lang") / lang);
        fs::path langDir = fs::path("lang") / lang;
        if (!fs::is_directory(langDir, langEc)) langDir = rootPath / "lang" / lang;
        const bool there = fs::is_directory(langDir, langEc);
        if (there) ScanDirectory(langDir, "/EU/EngEU", /*recursive=*/true, /*addNewFiles=*/false);
        RT_LOG(RT_TAG_DVD) << "language " << lang << ": " << (there ? langDir.string() : std::string("no lang folder, English stays")) << std::endl;
    }
#endif
    if (g_generatedFilesHook != nullptr) {
        g_generatedFilesHook();
    }

    // Load FST mapping so real files keep their physical disc extents.
    LoadFstIndex();
    BuildAndPublishRuntimeFst();

    // Initialize the translated DVD filesystem so it can use the published FST.
    constexpr uint32_t kDvdFsInitAddress = 0x8015DF1C;
    if (TranslatedFunctionRegistry::FindByAddressPtr(kDvdFsInitAddress)) {
        InvokeIndirectCpu(kDvdFsInitAddress, &GetPersistentCpuContext());
    }

    g_dvdInitialized = true;
    initializing = false;
}
PPC_NATIVE_OVERRIDE_VOID(8015EA1C, DVDInit_8015EA1C, (), ());

// FST-only DVD functions run translated so mods can override them safely.

#if defined(__PPC__)
// a synchronous read that sleeps. On the Wii DVDReadPrio puts the calling thread to sleep until the drive's
// interrupt; the main thread draws the fade meanwhile. Here the read ran right inside the call, and the game's loading
// thread (priority 15, above the main thread's 16) then held the CPU for 100-300 ms at every scene change.
// Now big reads go to a host thread and the caller sleeps on a queue on its own stack; the scheduler's idle loop
// (DVD_HLE_PollCompletions) wakes it when the bytes are in place. The caller still returns only once the data is
// there, so for the game it is the same synchronous read. zdvdsleep0.txt: off.
struct CpuContext;
CpuContext& GetPersistentCpuContext();
extern "C" void OSSleepThread_HLE_801aa9b8(CpuContext* ctx);
void OS_HLE_WakeupThreadNoReschedule(CpuContext* ctx, uint32_t waitQueue);
bool DvdSleepRead(const std::string& path, uint32_t fileSize, uint32_t offset, uint32_t bytes, uint8_t* dest, uint32_t cmdBlock);
#endif
// 0x8015E834 -> DVDReadPrio
extern "C" int32_t DVDReadPrio_8015E834(uint32_t fileInfoPtr, uint32_t bufferPtr, int32_t length, int32_t offset, int32_t prio)
{
    (void)prio;

    uint32_t startWords = 0;
    try {
        startWords = Memory::Read32(fileInfoPtr + DVD_FILEINFO_OFFSET_ADDR);
    } catch (const Memory::AccessViolation&) {
        return DvdReadFatal(fileInfoPtr, "<invalid DVD file info>", offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "DVD file info is outside guest memory");
    }

    // Treat startAddr as an FST offset, including offsets inside a file.
    const uint64_t startBytes = static_cast<uint64_t>(startWords) * 4ull;
    const PublishedExtent* extent = FindPublishedExtentForByteOffset(startBytes);
    if (!extent) {
        return DvdReadFatal(fileInfoPtr, "<unresolved DVD file handle>", offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "DVD file info does not reference a published FST extent");
    }

    const DVDFileEntry& entry = g_fileEntries[extent->entryIndex];

    if (offset < 0 || length < 0) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "negative DVD read offset or length");
    }

    const uint64_t extentBias = startBytes - extent->startBytes;
    const uint64_t requestedOffset = extentBias + static_cast<uint32_t>(offset);
    uint32_t uLength = (uint32_t)length;

    if (requestedOffset >= entry.size) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, uLength,
                            "read offset is outside the indexed DVD file");
    }
    const uint32_t uOffset = static_cast<uint32_t>(requestedOffset);

    if (uLength > entry.size - uOffset) {
        uLength = entry.size - uOffset;
    }

    if (uLength != 0 && !Memory::Contains(bufferPtr, uLength)) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, uLength,
                            "DVD read destination is outside guest memory");
    }

#if defined(__PPC__)
    // the synchronous read too through xenon_io.cpp (nsmbw.pak, small files in memory), straight into place.
    if (uint8_t* const direct = uLength != 0 ? Memory::GetPointer(bufferPtr, uLength) : nullptr;
        direct != nullptr && DvdSleepRead(HostPathText(entry.hostPath), entry.size, uOffset, uLength, direct, fileInfoPtr)) {
        GxNotifyGuestRamDmaWrite(bufferPtr, uLength);
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, uLength);
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
        CompleteDvdCancelState();
        return static_cast<int32_t>(uLength);
    }
#endif
    std::vector<uint8_t> tempBuf;
    DvdReadContract::HostReadFailure failure;
    if (!DvdReadContract::ReadExact(entry.hostPath, uOffset, uLength, tempBuf, failure)) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, uLength,
                            DvdReadContract::Describe(failure));
    }

    CopyToGuestAsDma(bufferPtr, tempBuf.data(), uLength);

    Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, uLength);
    Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
    CompleteDvdCancelState();

    return static_cast<int32_t>(uLength);
}
PPC_NATIVE_OVERRIDE(8015E834, DVDReadPrio_8015E834, int32_t, (uint32_t f, uint32_t b, int32_t l, int32_t o, int32_t p), (f, b, l, o, p));

// 0x8015E74C -> DVDReadAsyncPrio (internal)
// HLE: perform synchronous read and invoke callback immediately.
extern "C" int32_t DVD__ReadAsyncPrio_HLE_8015e74c(uint32_t fileInfoPtr,
                                                   uint32_t bufferPtr,
                                                   int32_t length,
                                                   int32_t offset,
                                                   uint32_t callbackPtr,
                                                   int32_t prio)
{
    const int32_t bytesRead = DVDReadPrio_8015E834(fileInfoPtr, bufferPtr, length, offset, prio);

    InvokeDvdCallback(callbackPtr, bytesRead, fileInfoPtr);
    CompleteDvdCancelState();
    return bytesRead >= 0 ? 1 : 0;
}
PPC_NATIVE_OVERRIDE(8015E74C, DVD__ReadAsyncPrio_HLE_8015e74c, int32_t,
         (uint32_t f, uint32_t b, int32_t l, int32_t o, uint32_t cb, int32_t p),
         (f, b, l, o, cb, p));

// 0x801628CC -> DVDReadAbsAsyncPrio (internal)
// HLE: resolve the absolute disc offset to a host file and read it.
#if defined(__PPC__)
// the game sat inside this "async" read for whole scene changes (83% of the samples in frames past 40 ms), so
// fades and the map froze while files came off the drive. Now a host thread reads and the command block stays BUSY;
// the guest scheduler's idle loop (os_scheduler.cpp) finishes it - state END, the callback - as the hardware's
// interrupt would. Every XenonIoRead goes through that one thread, as xenon_io.cpp expects. zdvdsync.txt: as before.
#include <condition_variable>
#include <deque>
#include <chrono>
#include <thread>
#include <atomic>
namespace {
struct AsyncRead {
    uint32_t cmdBlock, buffer, requested, readLength, fileOffset, fileSize, callback;
    std::string path;
    fs::path hostPath;
    bool ok;
    uint32_t wakeQueue = 0;              // a sleeping synchronous read: wake this queue, no callback
    std::atomic<int>* done = nullptr;
    uint8_t* direct = nullptr;
};
std::mutex g_arMutex;
std::condition_variable g_arWake;
std::deque<AsyncRead> g_arTodo, g_arDone;
std::atomic<uint32_t> g_arPending{0};
bool DvdAsyncOn() {
    static const bool on = [] { FILE* f = std::fopen("game:/zdvdasync1.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();   // an earlier build crashed at frame 2 with it on: off unless asked
    if (!on) return false;
    // boot reads stay synchronous (an earlier build crashed at frame 3 with them async); after 20 s of reads, async.
    static const auto t0 = std::chrono::steady_clock::now();
    static bool late = false;
    if (!late && std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) late = true;
    return late;
}
void DvdAsyncWorker() {
    for (;;) {
        AsyncRead r;
        {
            std::unique_lock<std::mutex> lock(g_arMutex);
            g_arWake.wait(lock, [] { return !g_arTodo.empty(); });
            r = std::move(g_arTodo.front());
            g_arTodo.pop_front();
        }
        uint8_t* const direct = r.direct != nullptr ? r.direct : r.readLength != 0 ? Memory::GetPointer(r.buffer, r.requested) : nullptr;
        r.ok = r.readLength == 0 || (direct != nullptr && XenonIoRead(r.path, r.fileSize, r.fileOffset, r.readLength, direct));
        std::lock_guard<std::mutex> lock(g_arMutex);
        g_arDone.push_back(std::move(r));
    }
}
void DvdAsyncPost(AsyncRead&& r) {
    static std::once_flag started;
    std::call_once(started, [] { std::thread(DvdAsyncWorker).detach(); });
    g_arPending.fetch_add(1, std::memory_order_acq_rel);
    { std::lock_guard<std::mutex> lock(g_arMutex); g_arTodo.push_back(std::move(r)); }
    g_arWake.notify_one();
}
} // namespace
extern "C" void DVD_HLE_PollCompletions(CpuContext*);
extern "C" volatile unsigned int g_xnScene;
static bool XnSchedRunning() {   // a guest thread runs and the scheduler may switch away from it
    return Memory::Read32(0x800000E4u) != 0 && Memory::Read32(0x8042A9E0u) == 0;
}
bool DvdSleepRead(const std::string& path, uint32_t fileSize, uint32_t offset, uint32_t bytes, uint8_t* dest, uint32_t cmdBlock) {
    static int on = -1;
    if (on < 0) { FILE* f = std::fopen("game:/zdvdsleep1.txt", "rb"); if (f) std::fclose(f); on = f ? 1 : 0; }   // off unless asked (crash at the movie's end, earlier builds)
    // Small reads stay in place (the idle loop's wakeup would cost more than they do), and so do the boot's.
    // the timebase, not steady_clock (earlier builds crashed with this path on even without a single sleep)
    static uint32_t t0 = 0; static bool late = false;
    { uint32_t tb; __asm__ volatile("mftb %0" : "=r"(tb)); if (t0 == 0) t0 = tb | 1; if (!late && tb - t0 > 400000000u) late = true; }
    // not in the opening movie's scene (profile 8) nor in the restart after it (6): it builds its layouts while its arcs load and crashed
    if (!on || !late || bytes < 32768 || cmdBlock == 0 || !Memory::Contains(cmdBlock, 8) || !XnSchedRunning())
        return XenonIoRead(path, fileSize, offset, bytes, dest);
    CpuContext& cpu = GetPersistentCpuContext();
    uint32_t* const gpr = reinterpret_cast<uint32_t*>(&cpu);   // gpr[0..31] first (CpuContext layout)
    const uint32_t saved3 = gpr[3];
    // the queue is the command block's own next/prev links (the drive queue's, unused by this HLE), kept and
    // put back: an earlier build had it under r1, which with the register ABI is not this thread's live stack (crash at frame 1506).
    const uint32_t queue = cmdBlock, keep0 = Memory::Read32(cmdBlock), keep1 = Memory::Read32(cmdBlock + 4);
    Memory::Write32(queue, 0); Memory::Write32(queue + 4, 0);
    // BUSY while the bytes are on their way, as the drive's: whoever polls this block's state must not see the
    // END of its last read (earlier builds crashed on a layout built from a buffer not read yet).
    Memory::Write32(cmdBlock + DVD_CB_OFFSET_STATE, DVD_STATE_BUSY);
    std::atomic<int> done{0};
    AsyncRead r{};
    r.readLength = bytes; r.requested = bytes; r.fileOffset = offset; r.fileSize = fileSize; r.path = path;
    r.buffer = 0; r.ok = false; r.wakeQueue = queue; r.done = &done;
    r.direct = dest;
    static uint32_t sleeps = 0;
    if (sleeps < 200) { std::fprintf(stderr, "nsmbw360: dvd: sleeping read by thread %08X: %s +%u, %u bytes, block %08X, lr-ish %08X\n",
                                     Memory::Read32(0x800000E4u), path.c_str(), offset, bytes, cmdBlock, reinterpret_cast<uint32_t*>(&cpu)[32 + 1]); std::fflush(stderr); }
    DvdAsyncPost(std::move(r));
    // `done` is set only from DVD_HLE_PollCompletions, on the guest side, right before the wakeup: the queue on this
    // stack is never touched after this function returns.
    for (;;) {
        DVD_HLE_PollCompletions(&cpu);
        if (done.load(std::memory_order_acquire) != 0) break;
        if (XnSchedRunning()) { gpr[3] = queue; OSSleepThread_HLE_801aa9b8(&cpu); }
        else std::this_thread::yield();
    }
    if ((++sleeps % 100) == 0) std::fprintf(stderr, "nsmbw360: dvd: %u reads slept the thread\n", sleeps);

    gpr[3] = saved3;
    Memory::Write32(cmdBlock, keep0); Memory::Write32(cmdBlock + 4, keep1);
    Memory::Write32(cmdBlock + DVD_CB_OFFSET_STATE, DVD_STATE_END);
    return done.load() == 1;
}
static void InvokeDvdCallback(uint32_t callbackPtr, int32_t result, uint32_t fileInfoPtr);
// From the guest scheduler's idle loop: the reads the host thread has finished, in order.
extern "C" void DVD_HLE_PollCompletions(CpuContext*) {
    if (g_arPending.load(std::memory_order_acquire) == 0) return;
    for (;;) {
        AsyncRead r;
        {
            std::lock_guard<std::mutex> lock(g_arMutex);
            if (g_arDone.empty()) return;
            r = std::move(g_arDone.front());
            g_arDone.pop_front();
        }
        g_arPending.fetch_sub(1, std::memory_order_acq_rel);
        if (r.done != nullptr) {
            r.done->store(r.ok ? 1 : 2, std::memory_order_release);
            OS_HLE_WakeupThreadNoReschedule(nullptr, r.wakeQueue);
            continue;
        }
        int32_t bytesRead;
        if (r.ok) {
            if (r.readLength < r.requested)
                std::memset(Memory::GetPointer(r.buffer, r.requested) + r.readLength, 0, r.requested - r.readLength);
            bytesRead = static_cast<int32_t>(r.requested);
        } else {
            std::vector<uint8_t> tempBuf;
            DvdReadContract::HostReadFailure failure;
            if (!DvdReadContract::ReadExact(r.hostPath, r.fileOffset, r.readLength, tempBuf, failure)) {
                bytesRead = DvdReadFatal(r.cmdBlock, r.path, r.fileOffset, r.readLength, DvdReadContract::Describe(failure));
            } else {
                if (tempBuf.size() < r.requested) tempBuf.resize(r.requested, 0u);
                CopyToGuestAsDma(r.buffer, tempBuf.data(), tempBuf.size());
                bytesRead = static_cast<int32_t>(tempBuf.size());
            }
        }
        if (r.ok && r.requested != 0) GxNotifyGuestRamDmaWrite(r.buffer, r.requested);
        if (bytesRead >= 0) {
            try {
                Memory::Write32(r.cmdBlock + DVD_CB_OFFSET_STATE, DVD_STATE_END);
                Memory::Write32(r.cmdBlock + DVD_CB_OFFSET_TRANSFERRED, static_cast<uint32_t>(bytesRead));
            } catch (const Memory::AccessViolation&) {
            }
        }
        InvokeDvdCallback(r.callback, bytesRead, r.cmdBlock);
        CompleteDvdCancelState();
    }
}
#else
extern "C" void DVD_HLE_PollCompletions(CpuContext*) {}
#endif

extern "C" int32_t DVD__ReadAbsAsyncPrio_HLE_801628cc(uint32_t cmdBlockPtr,
                                                      uint32_t bufferPtr,
                                                      int32_t length,
                                                      int32_t offset,
                                                      uint32_t callbackPtr,
                                                      int32_t prio)
{
    (void)prio;
    int32_t bytesRead = -1;
    {
        AbsReadResult readInfo;
        const uint32_t requestedLength = length > 0 ? static_cast<uint32_t>(length) : 0;
        const uint32_t absoluteOffset = static_cast<uint32_t>(offset);
        if (length < 0) {
            bytesRead = DvdReadFatal(cmdBlockPtr, "<unmapped DVD offset>", absoluteOffset, 0,
                                     "negative absolute DVD read length");
        } else if (!ResolveAbsRead(absoluteOffset, requestedLength, readInfo)) {
            bytesRead = DvdReadFatal(cmdBlockPtr, "<unmapped DVD offset>", absoluteOffset,
                                     requestedLength,
                                     "absolute DVD read offset is not mapped to a host file");
        // A DVD transfer length must be a multiple of 32 bytes, so the final read of any file
        // whose size is not already aligned asks for up to 31 bytes more than the file holds.
        // On a real disc those bytes are the padding the file is stored with and the read
        // succeeds; the game only consumes the first `size` bytes. Tolerate exactly that much
        // overrun and zero-fill it below. Anything past the padded extent is still a real
        // out-of-range read and stays fatal.
        } else if (requestedLength != 0 && readInfo.readLength != requestedLength &&
                   requestedLength > ((readInfo.readLength + 31u) & ~31u)) {
            bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                     readInfo.fileOffset, requestedLength,
                                     "requested range extends beyond the indexed DVD file");
        } else if (requestedLength != 0 && !Memory::Contains(bufferPtr, requestedLength)) {
            bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                     readInfo.fileOffset, requestedLength,
                                     "DVD read destination is outside guest memory");
        } else {
#if defined(__PPC__)
            if (DvdAsyncOn() && (requestedLength == 0 || Memory::GetPointer(bufferPtr, requestedLength) != nullptr)) {
                try {
                    Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_STATE, DVD_STATE_BUSY);
                    Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_TRANSFERRED, 0);
                } catch (const Memory::AccessViolation&) {
                }
                DvdAsyncPost(AsyncRead{cmdBlockPtr, bufferPtr, requestedLength, readInfo.readLength,
                                       static_cast<uint32_t>(readInfo.fileOffset), static_cast<uint32_t>(readInfo.entry->size),
                                       callbackPtr, HostPathText(readInfo.entry->hostPath), readInfo.entry->hostPath, false});
                return 1;
            }
            // Straight into the game's memory; anything unusual takes the checked way below.
            uint8_t* const direct = requestedLength != 0 ? Memory::GetPointer(bufferPtr, requestedLength) : nullptr;
            if (direct != nullptr &&
                DvdSleepRead(HostPathText(readInfo.entry->hostPath), readInfo.entry->size,
                            static_cast<uint32_t>(readInfo.fileOffset), readInfo.readLength, direct, cmdBlockPtr)) {
                if (readInfo.readLength < requestedLength)
                    std::memset(direct + readInfo.readLength, 0, requestedLength - readInfo.readLength);
                GxNotifyGuestRamDmaWrite(bufferPtr, requestedLength);
                bytesRead = static_cast<int32_t>(requestedLength);
            } else
#endif
            {
            std::vector<uint8_t> tempBuf;
            DvdReadContract::HostReadFailure failure;
            if (!DvdReadContract::ReadExact(readInfo.entry->hostPath,
                                            readInfo.fileOffset,
                                            readInfo.readLength,
                                            tempBuf,
                                            failure)) {
                bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                         readInfo.fileOffset, readInfo.readLength,
                                         DvdReadContract::Describe(failure));
            } else {
                // Zero the alignment padding rather than leaving the guest buffer untouched, so
                // the transfer is deterministic and reports the length the hardware would.
                if (tempBuf.size() < requestedLength) {
                    tempBuf.resize(requestedLength, 0u);
                }
                CopyToGuestAsDma(bufferPtr, tempBuf.data(), tempBuf.size());
                bytesRead = static_cast<int32_t>(tempBuf.size());
            }
            }
        }

        if (bytesRead >= 0) {
            try {
                Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
                Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_TRANSFERRED,
                                static_cast<uint32_t>(bytesRead));
            } catch (const Memory::AccessViolation&) {
            }
        }
    }

    InvokeDvdCallback(callbackPtr, bytesRead, cmdBlockPtr);
    CompleteDvdCancelState();
    return bytesRead >= 0 ? 1 : 0;
}
PPC_NATIVE_OVERRIDE(801628CC, DVD__ReadAbsAsyncPrio_HLE_801628cc, int32_t,
         (uint32_t cb, uint32_t b, int32_t l, int32_t o, uint32_t cbfn, int32_t p),
         (cb, b, l, o, cbfn, p));


// ============================================================================
// Low-Level / Core DVD (The "Magic" Handlers)
// ============================================================================

// 0x80164848 -> DVDLowInit
extern "C" int32_t DVDLowInit_80164848() {
    // Just ensure init is done
    DVDInit_8015EA1C(); 
    return 1;
}
PPC_NATIVE_OVERRIDE(80164848, DVDLowInit_80164848, int32_t, (), ());

extern "C" int32_t DVDLowInquiry_80165A30(uint32_t cmdBlockPtr, uint32_t callback)
{
    // HLE: acknowledge the drive is present. Must mark the command block complete
    // (State = 0) or callers polling this address hang waiting for "Busy" to clear.
    if (cmdBlockPtr) {
        Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
    }
    CompleteDvdCancelState();

    return 1; // Return 1 to indicate the command was successfully issued.
}
PPC_NATIVE_OVERRIDE(80165A30, DVDLowInquiry_80165A30, int32_t, (uint32_t b, uint32_t c), (b, c));

// NSMBW's DVDLowInquiry completion. Same operation as DVDLowInquiry_80165A30 above - report that
// the drive is present and finish the command - but shaped for NSMBW's caller and left separate
// so MKW's binding is untouched.
//
// Two differences, both forced by the caller rather than chosen:
//
//  - MKW's version writes DVD_STATE_END into its first argument at +0x0C because its callers pass
//    a DVD command block and poll that word. NSMBW passes the drive-info output buffer instead
//    (`lwz r3, 0x18(r29)` at 0x801CE130 loads the block's buffer field), so the same write would
//    land inside DVDDriveInfo. It is omitted here.
//  - NSMBW is callback-driven, not poll-driven, so completion has to be signalled the way
//    DVDLowRead_80166330 signals it, with the transfer-complete interrupt type.
//
// The drive-info buffer is left as the caller supplied it, exactly as MKW's binding leaves it -
// no drive identity is invented here.
extern "C" int32_t DVDLowInquiry_Completing(uint32_t driveInfoPtr, uint32_t callback)
{
    (void)driveInfoPtr;
    CompleteDvdCancelState();
    InvokeDvdLowCallback(callback, DvdReadContract::CompletionFor(true).callbackResult);
    return 1;
}

// 0x80164AAC -> DVDLowReadDiskID
extern "C" int32_t DVDLowReadDiskID_80164AAC(uint32_t diskIdPtr, uint32_t callback) {
    if (diskIdPtr) {
        Memory::Write32(diskIdPtr + 0x00, CurrentDiscGameCode());
        Memory::Write16(diskIdPtr + 0x04, 0x3031);
        Memory::Write8 (diskIdPtr + 0x06, 0x01);
    }
    CompleteDvdCancelState();
    return 1; // Success
}
PPC_NATIVE_OVERRIDE(80164AAC, DVDLowReadDiskID_80164AAC, int32_t, (uint32_t p, uint32_t c), (p, c));

// Same fill as above, plus the low-level completion callback.
//
// MKW's callers poll the command block, so the binding above never has to signal anything.
// NSMBW instead drives its DVD state machine off the low callback: OSInit issues
// DVDReadDiskID, the block goes to DVD_STATE_BUSY (1), and it only leaves that state when the
// DVDLowCallback registered with the transaction runs. Without it the block stays BUSY forever,
// DVDGetDriveStatus keeps reporting BUSY, and dDvd::loader_c::request never completes.
//
// The completion value is the same one DVDLowRead_80166330 reports for a successful transfer
// (DvdReadContract::kInterruptTransferComplete), and the disc identity written above comes from
// the configured disc, not a fabricated one - so this signals a transfer that genuinely happened
// rather than faking a result.
extern "C" int32_t DVDLowReadDiskID_Completing(uint32_t diskIdPtr, uint32_t callback) {
    const int32_t result = DVDLowReadDiskID_80164AAC(diskIdPtr, callback);
    InvokeDvdLowCallback(callback, DvdReadContract::CompletionFor(true).callbackResult);
    return result;
}

// 0x80166330 -> DVDLowRead (And 0x80165708 UnencryptedRead)
// The game calls this to read the Disk Header (offset 0) or raw data.
extern "C" int32_t DVDLowRead_80166330(uint32_t buffer, uint32_t length, uint32_t offset, uint32_t callback)
{
    const auto finish = [callback](bool succeeded) {
        const auto completion = DvdReadContract::CompletionFor(succeeded);
        InvokeDvdLowCallback(callback, completion.callbackResult);
        CompleteDvdCancelState();
        return completion.returnValue;
    };

    if (length == 0) {
        return finish(true);
    }

    if (offset == 0 && length >= 0x20) {
        if (!Memory::Contains(buffer, length)) {
            ReportDvdReadError("<synthetic disc header>", offset, length,
                               "DVD read destination is outside guest memory");
            return finish(false);
        }
        Memory::Write32(buffer + 0x00, CurrentDiscGameCode());
        Memory::Write16(buffer + 0x04, 0x3031);     // 01
        GxNotifyGuestRamDmaWrite(buffer, length);
        return finish(true);
    }

    AbsReadResult readInfo;
    if (!ResolveAbsRead(offset, length, readInfo)) {
        ReportDvdReadError("<unmapped DVD offset>", offset, length,
                           "absolute DVD read offset is not mapped to a host file");
        return finish(false);
    }
    if (readInfo.readLength != length) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset, length,
                           "requested range extends beyond the indexed DVD file");
        return finish(false);
    }
    if (!Memory::Contains(buffer, length)) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset, length,
                           "DVD read destination is outside guest memory");
        return finish(false);
    }

    std::vector<uint8_t> tempBuf;
    DvdReadContract::HostReadFailure failure;
    if (!DvdReadContract::ReadExact(readInfo.entry->hostPath,
                                    readInfo.fileOffset,
                                    readInfo.readLength,
                                    tempBuf,
                                    failure)) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset,
                           readInfo.readLength, DvdReadContract::Describe(failure));
        return finish(false);
    }

    CopyToGuestAsDma(buffer, tempBuf.data(), tempBuf.size());
    return finish(true);
}
PPC_NATIVE_OVERRIDE(80166330, DVDLowRead_80166330, int32_t, (uint32_t b, uint32_t l, uint32_t o, uint32_t c), (b, l, o, c));

// UnencryptedRead has the same completion and failure contract as DVDLowRead.
extern "C" int32_t DVDLowUnencryptedRead_80165708(uint32_t b, uint32_t l, uint32_t o, uint32_t c) {
    return DVDLowRead_80166330(b, l, o, c);
}
PPC_NATIVE_OVERRIDE(80165708, DVDLowUnencryptedRead_80165708, int32_t, (uint32_t b, uint32_t l, uint32_t o, uint32_t c), (b, l, o, c));

// ============================================================================
// Other Necessary Stubs
// ============================================================================

extern "C" int32_t DVDCheckDevice_801643FC() { return 1; } // Ready
PPC_NATIVE_OVERRIDE(801643FC, DVDCheckDevice_801643FC, int32_t, (), ());

extern "C" int32_t DVDLowClearCoverInterrupt_80166964(uint32_t cb) { return 1; }
PPC_NATIVE_OVERRIDE(80166964, DVDLowClearCoverInterrupt_80166964, int32_t, (uint32_t cb), (cb));

