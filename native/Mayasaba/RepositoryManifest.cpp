#include "RepositoryManifest.h"

#include "CanonicalJson.h"
#include "EvidenceEngine.h"
#include "Sha256Hex.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <iomanip>
#include <sstream>
#include <system_error>
#include <unordered_set>

namespace mayasaba::manifest
{
    namespace
    {
        namespace fs = std::filesystem;

        struct UniqueWinHandle
        {
#ifdef _WIN32
            HANDLE value{ INVALID_HANDLE_VALUE };
            ~UniqueWinHandle()
            {
                if (value != INVALID_HANDLE_VALUE && value != nullptr)
                    CloseHandle(value);
            }
            UniqueWinHandle() = default;
            explicit UniqueWinHandle(HANDLE h) noexcept : value(h) {}
            UniqueWinHandle(UniqueWinHandle const&) = delete;
            UniqueWinHandle& operator=(UniqueWinHandle const&) = delete;
#endif
        };

        std::string ToLowerAscii(std::string_view text)
        {
            std::string out;
            out.reserve(text.size());
            for (char ch : text)
            {
                if (ch >= 'A' && ch <= 'Z') out.push_back(static_cast<char>(ch - 'A' + 'a'));
                else out.push_back(ch);
            }
            return out;
        }

        std::wstring ToLowerWideAscii(std::wstring_view text)
        {
            std::wstring out;
            out.reserve(text.size());
            for (wchar_t ch : text)
            {
                if (ch >= L'A' && ch <= L'Z') out.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
                else out.push_back(ch);
            }
            return out;
        }

        bool IsExcludedDirectoryName(std::string_view dirNameUtf8, ManifestLimits const& limits)
        {
            std::string lower = ToLowerAscii(dirNameUtf8);
            for (auto const& excluded : limits.excludedDirectoryNames)
            {
                if (lower == ToLowerAscii(excluded))
                    return true;
            }
            return false;
        }

        std::string NormalizeSlashes(std::string_view rel)
        {
            std::string out(rel);
            for (char& ch : out)
            {
                if (ch == '\\') ch = '/';
            }
            return out;
        }

#ifdef _WIN32
        bool QueryFinalPath(HANDLE handle, std::wstring& outPath)
        {
            DWORD needed = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            if (needed == 0) return false;
            std::wstring buf(needed, L'\0');
            DWORD written = GetFinalPathNameByHandleW(handle, buf.data(), needed, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            if (written == 0 || written >= needed) return false;
            buf.resize(written);
            outPath = std::move(buf);
            return true;
        }

        bool IsContainedInRoot(std::wstring const& canonicalRoot, std::wstring const& candidate)
        {
            std::wstring rootLower = ToLowerWideAscii(canonicalRoot);
            std::wstring candLower = ToLowerWideAscii(candidate);
            while (rootLower.size() > 3 && rootLower.back() == L'\\')
                rootLower.pop_back();
            if (candLower == rootLower) return true;
            if (candLower.size() <= rootLower.size()) return false;
            if (candLower.compare(0, rootLower.size(), rootLower) != 0) return false;
            return candLower[rootLower.size()] == L'\\';
        }

        bool ValidateAndCanonicalizeDirectory(fs::path const& dirPath,
                                              std::wstring const* requiredRoot,
                                              bool rejectReparsePoints,
                                              std::wstring& outCanonicalPath,
                                              bool& outWasReparse,
                                              std::string& outErrorEn)
        {
            outWasReparse = false;
            outCanonicalPath.clear();
            outErrorEn.clear();

            DWORD attrs = GetFileAttributesW(dirPath.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES)
            {
                outErrorEn = "Directory does not exist or attributes cannot be read.";
                return false;
            }
            if (!(attrs & FILE_ATTRIBUTE_DIRECTORY))
            {
                outErrorEn = "Target path is not a directory.";
                return false;
            }
            if (rejectReparsePoints && (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            {
                outWasReparse = true;
                outErrorEn = "Directory is a reparse point, junction, or symlink and is rejected.";
                return false;
            }

            UniqueWinHandle handle(CreateFileW(
                dirPath.c_str(),
                0,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr));
            if (handle.value == INVALID_HANDLE_VALUE)
            {
                outErrorEn = "Failed to open directory handle (Win32 " + std::to_string(GetLastError()) + ").";
                return false;
            }

            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(handle.value, &info))
            {
                outErrorEn = "Failed to query directory handle metadata.";
                return false;
            }
            if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                outErrorEn = "Directory changed to non-directory during inspection.";
                return false;
            }
            if (rejectReparsePoints && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            {
                outWasReparse = true;
                outErrorEn = "Directory handle is a reparse point or junction and is rejected.";
                return false;
            }

            if (!QueryFinalPath(handle.value, outCanonicalPath))
            {
                outErrorEn = "Failed to resolve canonical final path for directory.";
                return false;
            }

            if (requiredRoot != nullptr && !IsContainedInRoot(*requiredRoot, outCanonicalPath))
            {
                outWasReparse = true;
                outErrorEn = "Resolved directory path escapes canonical project root.";
                return false;
            }
            return true;
        }

        bool InspectRegularFileSafe(fs::path const& filePath,
                                    std::wstring const& canonicalRoot,
                                    bool rejectReparsePoints,
                                    std::uint64_t& byteSizeOut,
                                    std::string& fileIdentityOut,
                                    bool& outWasReparse,
                                    std::string& outErrorEn)
        {
            outWasReparse = false;
            byteSizeOut = 0;
            fileIdentityOut.clear();
            outErrorEn.clear();

            DWORD attrs = GetFileAttributesW(filePath.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES)
            {
                outErrorEn = "File attributes could not be read.";
                return false;
            }
            if (attrs & FILE_ATTRIBUTE_DIRECTORY)
            {
                outErrorEn = "Expected regular file but found directory.";
                return false;
            }
            if (rejectReparsePoints && (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            {
                outWasReparse = true;
                outErrorEn = "File is a reparse point or symlink and is rejected.";
                return false;
            }

            UniqueWinHandle handle(CreateFileW(
                filePath.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr));
            if (handle.value == INVALID_HANDLE_VALUE)
            {
                outErrorEn = "Could not open file for manifest inspection (Win32 " + std::to_string(GetLastError()) + ").";
                return false;
            }

            BY_HANDLE_FILE_INFORMATION basic{};
            if (!GetFileInformationByHandle(handle.value, &basic))
            {
                outErrorEn = "Could not query file metadata handle.";
                return false;
            }
            if (basic.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                outErrorEn = "File changed to directory during inspection.";
                return false;
            }
            if (rejectReparsePoints && (basic.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            {
                outWasReparse = true;
                outErrorEn = "File handle is a reparse point or symlink and is rejected.";
                return false;
            }

            std::wstring finalFilePath;
            if (!QueryFinalPath(handle.value, finalFilePath) || !IsContainedInRoot(canonicalRoot, finalFilePath))
            {
                outWasReparse = true;
                outErrorEn = "Resolved file path escapes canonical project root.";
                return false;
            }

            LARGE_INTEGER sz{};
            if (!GetFileSizeEx(handle.value, &sz) || sz.QuadPart < 0)
            {
                outErrorEn = "Could not read exact file byte size.";
                return false;
            }
            byteSizeOut = static_cast<std::uint64_t>(sz.QuadPart);

            FILE_ID_INFO idInfo{};
            if (GetFileInformationByHandleEx(handle.value, FileIdInfo, &idInfo, sizeof(idInfo)))
            {
                std::ostringstream oss;
                oss << std::hex << idInfo.VolumeSerialNumber << ":";
                for (unsigned char b : idInfo.FileId.Identifier)
                    oss << std::setw(2) << std::setfill('0') << static_cast<unsigned>(b);
                fileIdentityOut = oss.str();
            }
            else
            {
                std::ostringstream oss;
                oss << std::hex << basic.dwVolumeSerialNumber << ":"
                    << basic.nFileIndexHigh << ":" << basic.nFileIndexLow;
                fileIdentityOut = oss.str();
            }
            return true;
        }
#endif

        void FinalizeCanonicalJsonAndDigest(RepositoryManifest& m)
        {
            std::ostringstream raw;
            raw << "{";
            raw << "\"approved_epoch\":\"" << m.approvedEpoch << "\",";
            raw << "\"canonical_root\":" << evidence::JsonEscape(m.canonicalRootUtf8) << ",";
            raw << "\"coverage_status\":" << evidence::JsonEscape(ManifestCoverageStatusText(m.coverageStatus)) << ",";
            raw << "\"entries\":[";
            for (std::size_t i = 0; i < m.entries.size(); ++i)
            {
                if (i > 0) raw << ",";
                auto const& e = m.entries[i];
                raw << "{"
                    << "\"byte_size\":\"" << e.byteSize << "\","
                    << "\"coverage_state\":" << evidence::JsonEscape(FileCoverageStateText(e.coverageState)) << ","
                    << "\"file_identity\":" << evidence::JsonEscape(e.fileIdentity) << ","
                    << "\"relative_path\":" << evidence::JsonEscape(e.relativePath) << ","
                    << "\"sha256\":" << evidence::JsonEscape(e.sha256)
                    << "}";
            }
            raw << "],";
            raw << "\"excluded_directories\":[";
            for (std::size_t i = 0; i < m.excludedDirectories.size(); ++i)
            {
                if (i > 0) raw << ",";
                raw << evidence::JsonEscape(m.excludedDirectories[i]);
            }
            raw << "],";
            raw << "\"project_id\":" << evidence::JsonEscape(m.projectId) << ",";
            raw << "\"reparse_points_rejected\":\"" << m.reparsePointsRejected << "\",";
            raw << "\"root_valid\":" << (m.rootValid ? "true" : "false") << ",";
            raw << "\"truncated\":" << (m.truncated ? "true" : "false");
            raw << "}";

            auto canon = canonical::Canonicalize(raw.str());
            if (!canon.ok())
            {
                m.manifestJson.clear();
                m.manifestDigest.clear();
                m.coverageStatus = ManifestCoverageStatus::Blocked;
                m.diagnosticEn = "Failed to canonicalize RepositoryManifest JSON.";
                return;
            }
            m.manifestJson = std::move(canon.bytes);
            m.manifestDigest = Sha256Hex(m.manifestJson).value_or("");
            if (m.manifestDigest.size() != 64)
            {
                m.manifestDigest.clear();
                m.coverageStatus = ManifestCoverageStatus::Blocked;
                m.diagnosticEn = "Failed to compute SHA-256 digest of RepositoryManifest.";
            }
        }
    }

    char const* FileCoverageStateText(FileCoverageState state) noexcept
    {
        switch (state)
        {
        case FileCoverageState::Inventoried:      return "INVENTORIED";
        case FileCoverageState::ContentInspected: return "CONTENT_INSPECTED";
        case FileCoverageState::Analyzed:         return "ANALYZED";
        case FileCoverageState::Excluded:         return "EXCLUDED";
        case FileCoverageState::Unreadable:       return "UNREADABLE";
        case FileCoverageState::Unsupported:      return "UNSUPPORTED";
        case FileCoverageState::TooLarge:         return "TOO_LARGE";
        case FileCoverageState::Stale:            return "STALE";
        }
        return "UNREADABLE";
    }

    char const* ManifestCoverageStatusText(ManifestCoverageStatus status) noexcept
    {
        switch (status)
        {
        case ManifestCoverageStatus::Complete:         return "COMPLETE";
        case ManifestCoverageStatus::Partial:          return "PARTIAL";
        case ManifestCoverageStatus::BoundedTruncated: return "BOUNDED_TRUNCATED";
        case ManifestCoverageStatus::Blocked:          return "BLOCKED";
        }
        return "BLOCKED";
    }

    RepositoryManifest RepositoryManifestBuilder::Build(
        std::string const& projectId,
        std::uint64_t approvedEpoch,
        fs::path const& projectRoot,
        ManifestLimits const& limits)
    {
        RepositoryManifest m;
        m.projectId = projectId;
        m.approvedEpoch = approvedEpoch;

        if (projectRoot.empty())
        {
            m.rootValid = false;
            m.coverageStatus = ManifestCoverageStatus::Blocked;
            m.diagnosticEn = "Project root path is empty.";
            FinalizeCanonicalJsonAndDigest(m);
            return m;
        }

#ifdef _WIN32
        std::wstring canonicalRoot;
        bool rootReparse = false;
        std::string rootErr;
        if (!ValidateAndCanonicalizeDirectory(
                projectRoot, nullptr, limits.rejectReparsePoints, canonicalRoot, rootReparse, rootErr))
        {
            m.rootValid = false;
            if (rootReparse) ++m.reparsePointsRejected;
            m.coverageStatus = ManifestCoverageStatus::Blocked;
            m.diagnosticEn = rootErr;
            FinalizeCanonicalJsonAndDigest(m);
            return m;
        }
        m.rootValid = true;
        m.canonicalRootUtf8 = evidence::PathToUtf8(fs::path(canonicalRoot));

        struct DirWorkItem
        {
            fs::path fullPath;
            std::string relPrefix;
            std::size_t depth;
        };

        std::vector<DirWorkItem> stack;
        stack.push_back({ fs::path(canonicalRoot), "", 0 });

        while (!stack.empty())
        {
            DirWorkItem current = std::move(stack.back());
            stack.pop_back();

            std::error_code ec;
            fs::directory_iterator it(current.fullPath, fs::directory_options::skip_permission_denied, ec);
            if (ec)
            {
                ++m.unreadableCount;
                continue;
            }

            struct ChildEntry
            {
                fs::path path;
                std::string nameUtf8;
                std::string relUtf8;
                bool isDir{ false };
                bool isReparse{ false };
            };
            std::vector<ChildEntry> children;
            for (; it != fs::directory_iterator(); it.increment(ec))
            {
                if (ec)
                {
                    ++m.unreadableCount;
                    break;
                }
                fs::path childPath = it->path();
                std::string nameUtf8 = evidence::PathToUtf8(childPath.filename());
                std::string relUtf8 = current.relPrefix.empty()
                    ? nameUtf8
                    : (current.relPrefix + "/" + nameUtf8);
                relUtf8 = NormalizeSlashes(relUtf8);

                DWORD attrs = GetFileAttributesW(childPath.c_str());
                bool isReparse = (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
                bool isDir = (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);

                children.push_back({ std::move(childPath), std::move(nameUtf8), std::move(relUtf8), isDir, isReparse });
            }

            std::sort(children.begin(), children.end(), [](ChildEntry const& a, ChildEntry const& b)
            {
                return a.relUtf8 < b.relUtf8;
            });

            // Push subdirectories in reverse order onto DFS stack so lexicographical order is preserved.
            std::vector<DirWorkItem> subdirs;
            for (auto const& child : children)
            {
                if (child.isReparse && limits.rejectReparsePoints)
                {
                    ++m.reparsePointsRejected;
                    RepositoryManifestEntry blockedEntry;
                    blockedEntry.relativePath = child.relUtf8;
                    blockedEntry.coverageState = FileCoverageState::Excluded;
                    blockedEntry.diagnosticEn = "Reparse point, junction, or symlink rejected.";
                    m.entries.push_back(std::move(blockedEntry));
                    continue;
                }

                if (child.isDir)
                {
                    if (IsExcludedDirectoryName(child.nameUtf8, limits))
                    {
                        m.excludedDirectories.push_back(child.relUtf8);
                        continue;
                    }
                    if (current.depth + 1 > limits.maxDepth)
                    {
                        m.truncated = true;
                        if (m.truncationReasonEn.empty())
                        {
                            m.truncationReasonEn = "Directory traversal depth exceeded maxDepth (" +
                                std::to_string(limits.maxDepth) + ").";
                        }
                        continue;
                    }

                    std::wstring subCanon;
                    bool subReparse = false;
                    std::string subErr;
                    if (!ValidateAndCanonicalizeDirectory(
                            child.path, &canonicalRoot, limits.rejectReparsePoints, subCanon, subReparse, subErr))
                    {
                        if (subReparse) ++m.reparsePointsRejected;
                        else ++m.unreadableCount;
                        continue;
                    }
                    subdirs.push_back({ fs::path(subCanon), child.relUtf8, current.depth + 1 });
                    continue;
                }

                if (m.entries.size() >= limits.maxFiles)
                {
                    m.truncated = true;
                    if (m.truncationReasonEn.empty())
                    {
                        m.truncationReasonEn = "File count exceeded maxFiles (" +
                            std::to_string(limits.maxFiles) + ").";
                    }
                    break;
                }

                RepositoryManifestEntry entry;
                entry.relativePath = child.relUtf8;

                std::uint64_t byteSize = 0;
                std::string fileId;
                bool fileReparse = false;
                std::string fileErr;
                if (!InspectRegularFileSafe(
                        child.path, canonicalRoot, limits.rejectReparsePoints, byteSize, fileId, fileReparse, fileErr))
                {
                    if (fileReparse)
                    {
                        ++m.reparsePointsRejected;
                        entry.coverageState = FileCoverageState::Excluded;
                    }
                    else
                    {
                        ++m.unreadableCount;
                        entry.coverageState = FileCoverageState::Unreadable;
                    }
                    entry.diagnosticEn = fileErr;
                    m.entries.push_back(std::move(entry));
                    continue;
                }

                entry.byteSize = byteSize;
                entry.fileIdentity = std::move(fileId);

                if (byteSize > limits.maxFileBytes)
                {
                    ++m.tooLargeCount;
                    entry.coverageState = FileCoverageState::TooLarge;
                    entry.diagnosticEn = "File exceeds maxFileBytes (" + std::to_string(limits.maxFileBytes) + ").";
                    m.entries.push_back(std::move(entry));
                    continue;
                }

                if (m.totalBytesHashed + byteSize > limits.maxTotalBytes)
                {
                    m.truncated = true;
                    if (m.truncationReasonEn.empty())
                    {
                        m.truncationReasonEn = "Aggregate byte budget exceeded maxTotalBytes (" +
                            std::to_string(limits.maxTotalBytes) + ").";
                    }
                    break;
                }

                auto sha = Sha256HexFile(child.path);
                if (!sha.has_value() || sha->size() != 64)
                {
                    ++m.unreadableCount;
                    entry.coverageState = FileCoverageState::Unreadable;
                    entry.diagnosticEn = "Failed to compute SHA-256 over file bytes.";
                    m.entries.push_back(std::move(entry));
                    continue;
                }

                entry.sha256 = *sha;
                entry.coverageState = FileCoverageState::ContentInspected;
                m.totalBytesHashed += byteSize;
                m.entries.push_back(std::move(entry));
            }

            for (auto rIt = subdirs.rbegin(); rIt != subdirs.rend(); ++rIt)
            {
                stack.push_back(std::move(*rIt));
            }
            if (m.truncated)
                break;
        }
#else
        m.rootValid = false;
        m.coverageStatus = ManifestCoverageStatus::Blocked;
        m.diagnosticEn = "RepositoryManifest requires Windows Win32 handle inspection.";
#endif

        std::sort(m.entries.begin(), m.entries.end(), [](RepositoryManifestEntry const& a, RepositoryManifestEntry const& b)
        {
            return a.relativePath < b.relativePath;
        });
        std::sort(m.excludedDirectories.begin(), m.excludedDirectories.end());
        m.excludedDirectories.erase(
            std::unique(m.excludedDirectories.begin(), m.excludedDirectories.end()),
            m.excludedDirectories.end());

        // Compute provisional coverage, finalize canonical JSON & digest, then
        // recompute coverage fail-closed via the controller rule.
        std::string reason;
        if (!m.rootValid || m.reparsePointsRejected > 0)
            m.coverageStatus = ManifestCoverageStatus::Blocked;
        else if (m.truncated)
            m.coverageStatus = ManifestCoverageStatus::BoundedTruncated;
        else if (m.unreadableCount > 0 || m.tooLargeCount > 0 || m.entries.empty())
            m.coverageStatus = ManifestCoverageStatus::Partial;
        else
            m.coverageStatus = ManifestCoverageStatus::Complete;

        FinalizeCanonicalJsonAndDigest(m);
        m.coverageStatus = RecomputeCoverage(m, reason);
        if (m.diagnosticEn.empty()) m.diagnosticEn = reason;
        return m;
    }

    ManifestCoverageStatus RepositoryManifestBuilder::RecomputeCoverage(
        RepositoryManifest const& manifest,
        std::string& reasonEn)
    {
        if (!manifest.rootValid)
        {
            reasonEn = "Project root is invalid or failed containment validation.";
            return ManifestCoverageStatus::Blocked;
        }
        if (manifest.reparsePointsRejected > 0)
        {
            reasonEn = "Reparse point, junction, or symlink encountered and rejected.";
            return ManifestCoverageStatus::Blocked;
        }
        if (manifest.manifestJson.empty() || manifest.manifestDigest.size() != 64)
        {
            reasonEn = "RepositoryManifest canonical JSON or digest is missing.";
            return ManifestCoverageStatus::Blocked;
        }
        auto recomputedDigest = Sha256Hex(manifest.manifestJson);
        if (!recomputedDigest.has_value() || *recomputedDigest != manifest.manifestDigest)
        {
            reasonEn = "RepositoryManifest digest does not match canonical JSON.";
            return ManifestCoverageStatus::Blocked;
        }
        if (manifest.truncated)
        {
            reasonEn = manifest.truncationReasonEn.empty()
                ? "RepositoryManifest was truncated by configured bounds."
                : manifest.truncationReasonEn;
            return ManifestCoverageStatus::BoundedTruncated;
        }
        if (manifest.entries.empty())
        {
            reasonEn = "No in-scope files were observed in the repository.";
            return ManifestCoverageStatus::Partial;
        }
        for (auto const& entry : manifest.entries)
        {
            if (entry.coverageState != FileCoverageState::ContentInspected &&
                entry.coverageState != FileCoverageState::Analyzed)
            {
                reasonEn = "At least one file entry is not content-inspected (" +
                    std::string(FileCoverageStateText(entry.coverageState)) + ").";
                return ManifestCoverageStatus::Partial;
            }
            if (entry.sha256.size() != 64 || entry.fileIdentity.empty())
            {
                reasonEn = "A content-inspected entry is missing SHA-256 or FILE_ID_INFO identity.";
                return ManifestCoverageStatus::Partial;
            }
        }

        reasonEn = "All in-scope files were content-inspected with verified SHA-256 and file identity.";
        return ManifestCoverageStatus::Complete;
    }

    std::vector<FrozenCliManifestAssignment> RepositoryManifestBuilder::FreezeAllThreeAssignments(
        RepositoryManifest const& manifest)
    {
        static char const* const kCliKeys[3] = { "hermes", "kilo-code", "claude-code" };
        std::string reason;
        ManifestCoverageStatus recomputed = RecomputeCoverage(manifest, reason);

        std::vector<FrozenCliManifestAssignment> out;
        out.reserve(3);
        for (char const* cliKey : kCliKeys)
        {
            FrozenCliManifestAssignment a;
            a.cliKey = cliKey;
            a.projectId = manifest.projectId;
            a.approvedEpoch = manifest.approvedEpoch;
            a.manifestDigest = manifest.manifestDigest;
            a.coverageStatus = recomputed;
            a.canonicalManifestJson = manifest.manifestJson;
            out.push_back(std::move(a));
        }
        return out;
    }
}
