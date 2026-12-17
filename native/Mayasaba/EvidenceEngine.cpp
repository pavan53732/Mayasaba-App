#include "EvidenceEngine.h"

#include "CanonicalJson.h"
#include "NativeIds.h"
#include "Sha256Hex.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <unordered_set>

namespace mayasaba::evidence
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

        bool IsReservedWindowsSegment(std::string_view segment)
        {
            auto dot = segment.find('.');
            std::string base = ToLowerAscii(dot == std::string_view::npos ? segment : segment.substr(0, dot));
            static char const* const kReserved[] = {
                "con", "prn", "aux", "nul",
                "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
                "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"
            };
            for (auto const* res : kReserved)
            {
                if (base == res) return true;
            }
            return false;
        }

        std::string ClassifyArtifactKind(std::string_view normalizedRelPath, std::string_view sampleBytes)
        {
            std::string lower = ToLowerAscii(normalizedRelPath);
            auto endsWith = [&](std::string_view suffix) -> bool
            {
                return lower.size() >= suffix.size() &&
                       lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
            };

            if (endsWith(".md") || endsWith(".markdown")) return "MARKDOWN";
            if (endsWith(".json")) return "JSON";
            if (endsWith(".csv") || endsWith(".tsv")) return "CSV";
            if (endsWith(".cpp") || endsWith(".cc") || endsWith(".c") || endsWith(".h") ||
                endsWith(".hpp") || endsWith(".py") || endsWith(".ps1") || endsWith(".cmd") ||
                endsWith(".bat") || endsWith(".vcxproj") || endsWith(".cmake"))
            {
                return "SOURCE_CODE";
            }
            if (endsWith(".txt") || endsWith(".log") || endsWith(".xml") || endsWith(".yaml") || endsWith(".yml"))
                return "TEXT";

            for (unsigned char byte : sampleBytes)
            {
                if (byte == 0) return "BINARY";
            }
            return "TEXT";
        }

        bool InspectRegularFile(fs::path const& targetPath,
                                std::uint64_t& byteSizeOut,
                                std::string& fileIdentityOut,
                                std::string& sampleBytesOut,
                                std::string& errorEn)
        {
#ifdef _WIN32
            DWORD attrs = GetFileAttributesW(targetPath.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES)
            {
                errorEn = "Target file does not exist or attributes cannot be read.";
                return false;
            }
            if (attrs & FILE_ATTRIBUTE_DIRECTORY)
            {
                errorEn = "Target path refers to a directory rather than a regular file.";
                return false;
            }
            if (attrs & FILE_ATTRIBUTE_REPARSE_POINT)
            {
                errorEn = "Target file is a reparse point or symbolic link and is rejected.";
                return false;
            }

            UniqueWinHandle handle(CreateFileW(
                targetPath.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr));
            if (handle.value == INVALID_HANDLE_VALUE)
            {
                errorEn = "Could not open target file for evidence inspection (Win32 " +
                          std::to_string(GetLastError()) + ").";
                return false;
            }

            BY_HANDLE_FILE_INFORMATION basic{};
            if (!GetFileInformationByHandle(handle.value, &basic))
            {
                errorEn = "Could not query file metadata handle.";
                return false;
            }
            if (basic.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
            {
                errorEn = "Target file changed to directory or reparse point during inspection.";
                return false;
            }

            LARGE_INTEGER sz{};
            if (!GetFileSizeEx(handle.value, &sz) || sz.QuadPart < 0)
            {
                errorEn = "Could not read exact byte size.";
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

            sampleBytesOut.clear();
            std::size_t const toRead = static_cast<std::size_t>(std::min<std::uint64_t>(byteSizeOut, 4096));
            if (toRead > 0)
            {
                sampleBytesOut.resize(toRead);
                DWORD got = 0;
                if (ReadFile(handle.value, sampleBytesOut.data(), static_cast<DWORD>(toRead), &got, nullptr))
                    sampleBytesOut.resize(got);
                else
                    sampleBytesOut.clear();
            }
            return true;
#else
            std::error_code ec;
            if (!fs::exists(targetPath, ec) || !fs::is_regular_file(targetPath, ec))
            {
                errorEn = "Target file is missing or not a regular file.";
                return false;
            }
            byteSizeOut = fs::file_size(targetPath, ec);
            if (ec)
            {
                errorEn = "Could not read file size.";
                return false;
            }
            fileIdentityOut.clear();
            sampleBytesOut.clear();
            return true;
#endif
        }

        bool IsIgnoredRelativeSegment(std::string_view firstSegment)
        {
            return firstSegment == ".git" ||
                   firstSegment == ".staging" ||
                   firstSegment == ".mayasaba-journal";
        }

        // Explicit bounds for canonicalizing the manifest. The document is
        // generated locally, so bytes are the meaningful limit; the depth and
        // member limits only have to sit above any real manifest.
        constexpr std::size_t kManifestMaxBytes = 64u << 20;
        constexpr std::size_t kManifestMaxDepth = 24;
        constexpr std::size_t kManifestMaxCollectionMembers = 1000000;
    }

    std::string CurrentUtcTimestampMs()
    {
#ifdef _WIN32
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        SYSTEMTIME st{};
        if (!FileTimeToSystemTime(&ft, &st))
            return "1970-01-01T00:00:00.000Z";
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                      static_cast<unsigned>(st.wYear),
                      static_cast<unsigned>(st.wMonth),
                      static_cast<unsigned>(st.wDay),
                      static_cast<unsigned>(st.wHour),
                      static_cast<unsigned>(st.wMinute),
                      static_cast<unsigned>(st.wSecond),
                      static_cast<unsigned>(st.wMilliseconds));
        return std::string(buf);
#else
        return "1970-01-01T00:00:00.000Z";
#endif
    }

    std::string JsonEscape(std::string_view input)
    {
        std::string out;
        out.reserve(input.size() + 2);
        out.push_back('"');
        for (unsigned char c : input)
        {
            switch (c)
            {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20)
                {
                    char hex[7]{};
                    std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned>(c));
                    out += hex;
                }
                else
                {
                    out.push_back(static_cast<char>(c));
                }
                break;
            }
        }
        out.push_back('"');
        return out;
    }

    std::string PathToUtf8(fs::path const& path)
    {
        auto u8 = path.u8string();
        return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
    }

    fs::path Utf8ToPath(std::string_view utf8)
    {
        std::u8string u8(reinterpret_cast<char8_t const*>(utf8.data()), utf8.size());
        return fs::path(u8);
    }

    bool EvidenceManifest::allObserved() const noexcept
    {
        if (artifacts.empty()) return false;
        for (auto const& art : artifacts)
        {
            if (!art.isObserved || art.sha256.size() != 64) return false;
        }
        return true;
    }

    std::optional<ArtifactEvidence> EvidenceManifest::findByRelativePath(std::string_view relPath) const
    {
        for (auto const& art : artifacts)
        {
            if (art.provenance.relativePath == relPath) return art;
        }
        return std::nullopt;
    }

    char const* VerificationStatusText(VerificationStatus status) noexcept
    {
        switch (status)
        {
        case VerificationStatus::Verified:           return "VERIFIED";
        case VerificationStatus::Missing:            return "MISSING";
        case VerificationStatus::SizeMismatch:       return "SIZE_MISMATCH";
        case VerificationStatus::DigestMismatch:     return "DIGEST_MISMATCH";
        case VerificationStatus::ReadError:          return "READ_ERROR";
        case VerificationStatus::UnsafePathOrReparse: return "UNSAFE_PATH_OR_REPARSE";
        }
        return "READ_ERROR";
    }

    bool EvidenceEngine::ValidateRelativePath(std::string_view raw,
                                              std::string& normalizedOut,
                                              std::string& errorEn)
    {
        normalizedOut.clear();
        errorEn.clear();

        if (raw.empty())
        {
            errorEn = "Relative path must not be empty.";
            return false;
        }
        if (raw.find('\0') != std::string_view::npos)
        {
            errorEn = "Relative path contains a NUL byte.";
            return false;
        }
        if (raw.front() == '/' || raw.front() == '\\')
        {
            errorEn = "Relative path must not start with a path separator.";
            return false;
        }
        if (raw.find(':') != std::string_view::npos)
        {
            errorEn = "Relative path must not contain a drive letter or colon.";
            return false;
        }

        std::vector<std::string> segments;
        std::size_t start = 0;
        while (start < raw.size())
        {
            std::size_t sep = raw.find_first_of("/\\", start);
            std::string_view seg = (sep == std::string_view::npos)
                ? raw.substr(start)
                : raw.substr(start, sep - start);
            if (seg.empty())
            {
                errorEn = "Relative path contains empty or trailing path segments.";
                return false;
            }
            if (seg == "." || seg == "..")
            {
                errorEn = "Relative path must not contain '.' or '..' traversal segments.";
                return false;
            }
            for (unsigned char c : seg)
            {
                if (c < 32 || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*')
                {
                    errorEn = "Relative path contains invalid Windows filename characters.";
                    return false;
                }
            }
            if (seg.back() == ' ' || seg.back() == '.')
            {
                errorEn = "Path segment cannot end with a space or period.";
                return false;
            }
            if (IsReservedWindowsSegment(seg))
            {
                errorEn = "Path segment uses a reserved Windows device name.";
                return false;
            }
            segments.emplace_back(seg);
            if (sep == std::string_view::npos) break;
            start = sep + 1;
        }

        if (segments.empty())
        {
            errorEn = "Relative path contains no segments.";
            return false;
        }

        for (std::size_t i = 0; i < segments.size(); ++i)
        {
            if (i > 0) normalizedOut.push_back('/');
            normalizedOut += segments[i];
        }
        return true;
    }

    bool EvidenceEngine::CheckSafeWorkspacePath(fs::path const& workspaceRoot,
                                                std::string_view normalizedRelPath,
                                                fs::path& resolvedOut,
                                                std::string& errorEn)
    {
        resolvedOut.clear();
        errorEn.clear();

        if (workspaceRoot.empty())
        {
            errorEn = "Workspace root path is empty.";
            return false;
        }

#ifdef _WIN32
        DWORD rootAttrs = GetFileAttributesW(workspaceRoot.c_str());
        if (rootAttrs == INVALID_FILE_ATTRIBUTES || !(rootAttrs & FILE_ATTRIBUTE_DIRECTORY))
        {
            errorEn = "Workspace root directory does not exist or is inaccessible.";
            return false;
        }
        if (rootAttrs & FILE_ATTRIBUTE_REPARSE_POINT)
        {
            errorEn = "Workspace root is a reparse point and cannot be admitted.";
            return false;
        }
#else
        std::error_code ec;
        if (!fs::exists(workspaceRoot, ec) || !fs::is_directory(workspaceRoot, ec))
        {
            errorEn = "Workspace root directory does not exist.";
            return false;
        }
#endif

        std::string verifiedRel;
        if (!ValidateRelativePath(normalizedRelPath, verifiedRel, errorEn))
            return false;

        fs::path current = workspaceRoot;
        std::size_t pos = 0;
        while (pos < verifiedRel.size())
        {
            std::size_t slash = verifiedRel.find('/', pos);
            std::string seg = (slash == std::string::npos)
                ? verifiedRel.substr(pos)
                : verifiedRel.substr(pos, slash - pos);
            current /= Utf8ToPath(seg);

#ifdef _WIN32
            DWORD attrs = GetFileAttributesW(current.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            {
                errorEn = "Path component traverses a reparse point or symbolic link: " + verifiedRel;
                return false;
            }
            if (slash != std::string::npos && attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
            {
                errorEn = "Intermediate path component is not a directory: " + verifiedRel;
                return false;
            }
#endif
            if (slash == std::string::npos) break;
            pos = slash + 1;
        }

        resolvedOut = current;
        return true;
    }

    ArtifactEvidence EvidenceEngine::CollectWorkspaceFile(std::string const& projectId,
                                                          std::string const& taskId,
                                                          std::string const& attemptId,
                                                          std::uint64_t fencingVersion,
                                                          fs::path const& workspaceRoot,
                                                          std::string_view relativePath)
    {
        ArtifactEvidence ev;
        ev.evidenceId = NewUuid();
        ev.provenance.projectId = projectId;
        ev.provenance.taskId = taskId;
        ev.provenance.attemptId = attemptId;
        ev.provenance.fencingVersion = fencingVersion;
        ev.provenance.workspacePath = PathToUtf8(workspaceRoot);
        ev.provenance.observedUtc = CurrentUtcTimestampMs();

        std::string normalizedRel;
        std::string err;
        if (!ValidateRelativePath(relativePath, normalizedRel, err))
        {
            ev.provenance.relativePath = std::string(relativePath);
            ev.artifactKind = "MISSING";
            ev.isObserved = false;
            ev.diagnosticEn = err;
            return ev;
        }
        ev.provenance.relativePath = normalizedRel;

        fs::path resolved;
        if (!CheckSafeWorkspacePath(workspaceRoot, normalizedRel, resolved, err))
        {
            ev.artifactKind = "MISSING";
            ev.isObserved = false;
            ev.diagnosticEn = err;
            return ev;
        }

        std::uint64_t byteSize = 0;
        std::string fileIdentity;
        std::string sampleBytes;
        if (!InspectRegularFile(resolved, byteSize, fileIdentity, sampleBytes, err))
        {
            ev.artifactKind = "MISSING";
            ev.isObserved = false;
            ev.diagnosticEn = err;
            return ev;
        }

        auto digest = mayasaba::Sha256HexFile(resolved);
        if (!digest.has_value())
        {
            ev.artifactKind = "MISSING";
            ev.isObserved = false;
            ev.diagnosticEn = "Failed to compute SHA-256 digest over file bytes.";
            return ev;
        }

        ev.sha256 = *digest;
        ev.byteSize = byteSize;
        ev.fileIdentity = std::move(fileIdentity);
        ev.artifactKind = ClassifyArtifactKind(normalizedRel, sampleBytes);
        ev.isObserved = true;
        ev.diagnosticEn = "Observed " + std::to_string(byteSize) + " bytes at " + normalizedRel + ".";
        return ev;
    }

    EvidenceManifest EvidenceEngine::CollectManifest(CollectionRequest const& request,
                                                       std::vector<CitationRecord> const& citations)
    {
        // Every entry the enumeration cannot read is recorded as unobserved
        // evidence with an English diagnostic. Dropping it would let the
        // manifest silently claim coverage it never had (AGENTS.md §11).
        std::vector<ArtifactEvidence> enumerationFailures;
        auto recordUnreadable = [&request, &enumerationFailures](fs::path const& path,
                                                                 std::string const& relativePath,
                                                                 std::error_code const& error)
        {
            ArtifactEvidence ev;
            ev.evidenceId = NewUuid();
            ev.provenance.projectId = request.projectId;
            ev.provenance.taskId = request.taskId;
            ev.provenance.attemptId = request.attemptId;
            ev.provenance.fencingVersion = request.fencingVersion;
            ev.provenance.workspacePath = PathToUtf8(request.workspaceRoot);
            ev.provenance.relativePath = relativePath;
            ev.provenance.observedUtc = CurrentUtcTimestampMs();
            ev.artifactKind = "MISSING";
            ev.isObserved = false;
            ev.diagnosticEn = "Workspace enumeration could not read '" + relativePath + "' (" +
                              (path == request.workspaceRoot ? std::string("workspace root") : std::string("entry")) +
                              "): " + error.category().name() + " error " + std::to_string(error.value()) + ".";
            enumerationFailures.push_back(std::move(ev));
        };

        std::vector<std::string> targets = request.relativePaths;
        if (targets.empty())
        {
            fs::path const root = request.workspaceRoot;
            std::error_code ec;

            struct PendingDirectory
            {
                fs::directory_iterator iterator;
                fs::directory_iterator end;
                std::string relativePrefix; // no trailing slash; empty at the root
            };

            bool const rootExists = fs::exists(root, ec);
            if (ec || !rootExists)
            {
                recordUnreadable(root, ".",
                    ec ? ec : std::make_error_code(std::errc::no_such_file_or_directory));
            }
            else if (bool const rootIsDirectory = fs::is_directory(root, ec); ec || !rootIsDirectory)
            {
                recordUnreadable(root, ".", ec ? ec : std::make_error_code(std::errc::not_a_directory));
            }
            else
            {
                // An explicit stack instead of recursive_directory_iterator:
                // each directory open is a step we can attribute, refuse to
                // follow, and record when it fails. No skip_permission_denied.
                fs::directory_iterator first(root, ec);
                if (ec)
                {
                    recordUnreadable(root, ".", ec);
                    ec.clear();
                }
                else
                {
                    std::vector<PendingDirectory> stack;
                    stack.push_back(PendingDirectory{ std::move(first), fs::directory_iterator{}, std::string{} });
                    while (!stack.empty())
                    {
                        PendingDirectory& frame = stack.back();
                        if (frame.iterator == frame.end)
                        {
                            stack.pop_back();
                            continue;
                        }

                        fs::directory_entry const entry = *frame.iterator;
                        std::string const relativePrefix = frame.relativePrefix;

                        // Advance before processing the entry, so every branch
                        // below makes progress. A failed increment leaves the
                        // iterator untrustworthy, so that frame is abandoned -
                        // but the failure itself is recorded, not skipped.
                        frame.iterator.increment(ec);
                        if (ec)
                        {
                            recordUnreadable(entry.path(),
                                relativePrefix.empty() ? PathToUtf8(entry.path().filename())
                                                       : relativePrefix + "/" + PathToUtf8(entry.path().filename()),
                                ec);
                            ec.clear();
                            stack.pop_back();
                            continue;
                        }

                        std::string const relativePath = relativePrefix.empty()
                            ? PathToUtf8(entry.path().filename())
                            : relativePrefix + "/" + PathToUtf8(entry.path().filename());

                        bool const isSymlink = entry.is_symlink(ec);
                        if (ec)
                        {
                            recordUnreadable(entry.path(), relativePath, ec);
                            ec.clear();
                            continue;
                        }
                        if (isSymlink)
                        {
                            continue; // never follow a link during enumeration
                        }

                        // Internal directories are excluded exactly as before:
                        // by the first relative segment, for entries of any type.
                        std::string_view const firstSeg = std::string_view(relativePath).substr(
                            0, relativePath.find('/'));
                        if (IsIgnoredRelativeSegment(firstSeg))
                        {
                            continue;
                        }

                        bool const isDirectory = entry.is_directory(ec);
                        if (ec)
                        {
                            recordUnreadable(entry.path(), relativePath, ec);
                            ec.clear();
                            continue;
                        }
                        if (isDirectory)
                        {
                            fs::directory_iterator child(entry.path(), ec);
                            if (ec)
                            {
                                recordUnreadable(entry.path(), relativePath, ec);
                                ec.clear();
                                continue;
                            }
                            stack.push_back(PendingDirectory{
                                std::move(child), fs::directory_iterator{}, relativePath });
                            continue;
                        }

                        bool const isRegular = entry.is_regular_file(ec);
                        if (ec)
                        {
                            recordUnreadable(entry.path(), relativePath, ec);
                            ec.clear();
                            continue;
                        }
                        if (isRegular)
                        {
                            targets.push_back(relativePath);
                        }
                    }
                    if (ec)
                    {
                        // Defensive: an increment that fails and lands on the
                        // end never enters the loop body, so check once after.
                        recordUnreadable(root, ".", ec);
                        ec.clear();
                    }
                }
            }
        }

        std::vector<ArtifactEvidence> collected;
        collected.reserve(targets.size() + enumerationFailures.size());
        for (auto& failure : enumerationFailures)
        {
            collected.push_back(std::move(failure));
        }
        for (auto const& rel : targets)
        {
            collected.push_back(CollectWorkspaceFile(
                request.projectId,
                request.taskId,
                request.attemptId,
                request.fencingVersion,
                request.workspaceRoot,
                rel));
        }

        return BuildManifest(
            request.projectId,
            request.taskId,
            request.attemptId,
            request.fencingVersion,
            request.workspaceRoot,
            std::move(collected),
            citations);
    }

    EvidenceManifest EvidenceEngine::BuildManifest(std::string const& projectId,
                                                     std::string const& taskId,
                                                     std::string const& attemptId,
                                                     std::uint64_t fencingVersion,
                                                     fs::path const& workspaceRoot,
                                                     std::vector<ArtifactEvidence> artifacts,
                                                     std::vector<CitationRecord> citations)
    {
        EvidenceManifest manifest;
        manifest.manifestId = NewUuid();
        manifest.projectId = projectId;
        manifest.taskId = taskId;
        manifest.attemptId = attemptId;
        manifest.fencingVersion = fencingVersion;
        manifest.workspacePath = PathToUtf8(workspaceRoot);
        manifest.createdAtUtc = CurrentUtcTimestampMs();

        // Sort deterministically by relativePath, then sha256, then observed state.
        std::sort(artifacts.begin(), artifacts.end(),
                  [](ArtifactEvidence const& a, ArtifactEvidence const& b)
                  {
                      if (a.provenance.relativePath != b.provenance.relativePath)
                          return a.provenance.relativePath < b.provenance.relativePath;
                      if (a.sha256 != b.sha256)
                          return a.sha256 < b.sha256;
                      return a.isObserved > b.isObserved;
                  });

        // Deduplicate by (relativePath, sha256) so duplicate references do not double-count evidence.
        std::unordered_set<std::string> seenArtifacts;
        for (auto& art : artifacts)
        {
            std::string key = art.provenance.relativePath + "|" + art.sha256 + "|" + (art.isObserved ? "1" : "0");
            if (seenArtifacts.insert(key).second)
            {
                manifest.artifacts.push_back(std::move(art));
            }
        }

        std::sort(citations.begin(), citations.end(),
                  [](CitationRecord const& a, CitationRecord const& b)
                  {
                      if (a.relativePath != b.relativePath) return a.relativePath < b.relativePath;
                      if (a.startLine != b.startLine) return a.startLine < b.startLine;
                      if (a.endLine != b.endLine) return a.endLine < b.endLine;
                      return a.sha256 < b.sha256;
                  });

        std::unordered_set<std::string> seenCitations;
        for (auto& cit : citations)
        {
            std::string key = cit.relativePath + "|" + cit.sha256 + "|" +
                              std::to_string(cit.startLine) + ":" + std::to_string(cit.endLine);
            if (seenCitations.insert(key).second)
            {
                manifest.citations.push_back(std::move(cit));
            }
        }

        std::ostringstream json;
        json << "{";
        json << "\"attempt_id\":" << JsonEscape(manifest.attemptId) << ",";
        json << "\"artifacts\":[";
        for (std::size_t i = 0; i < manifest.artifacts.size(); ++i)
        {
            auto const& a = manifest.artifacts[i];
            if (i > 0) json << ",";
            json << "{";
            json << "\"artifact_kind\":" << JsonEscape(a.artifactKind) << ",";
            json << "\"byte_size\":" << a.byteSize << ",";
            json << "\"diagnostic_en\":" << JsonEscape(a.diagnosticEn) << ",";
            json << "\"evidence_id\":" << JsonEscape(a.evidenceId) << ",";
            json << "\"file_identity\":" << JsonEscape(a.fileIdentity) << ",";
            json << "\"is_observed\":" << (a.isObserved ? "true" : "false") << ",";
            json << "\"observed_utc\":" << JsonEscape(a.provenance.observedUtc) << ",";
            json << "\"relative_path\":" << JsonEscape(a.provenance.relativePath) << ",";
            json << "\"sha256\":" << JsonEscape(a.sha256);
            json << "}";
        }
        json << "],";
        json << "\"citations\":[";
        for (std::size_t i = 0; i < manifest.citations.size(); ++i)
        {
            auto const& c = manifest.citations[i];
            if (i > 0) json << ",";
            json << "{";
            json << "\"citation_id\":" << JsonEscape(c.citationId) << ",";
            json << "\"end_line\":" << c.endLine << ",";
            json << "\"evidence_id\":" << JsonEscape(c.evidenceId) << ",";
            json << "\"relative_path\":" << JsonEscape(c.relativePath) << ",";
            json << "\"sha256\":" << JsonEscape(c.sha256) << ",";
            json << "\"start_line\":" << c.startLine << ",";
            json << "\"verified\":" << (c.verified ? "true" : "false");
            json << "}";
        }
        json << "],";
        json << "\"created_at_utc\":" << JsonEscape(manifest.createdAtUtc) << ",";
        json << "\"fencing_version\":" << manifest.fencingVersion << ",";
        json << "\"manifest_id\":" << JsonEscape(manifest.manifestId) << ",";
        json << "\"project_id\":" << JsonEscape(manifest.projectId) << ",";
        json << "\"task_id\":" << JsonEscape(manifest.taskId) << ",";
        json << "\"workspace_path\":" << JsonEscape(manifest.workspacePath);
        json << "}";

        canonical::Limits limits;
        limits.maxBytes = kManifestMaxBytes;
        limits.maxDepth = kManifestMaxDepth;
        limits.maxCollectionMembers = kManifestMaxCollectionMembers;
        limits.maxStringBytes = kManifestMaxBytes;
        auto canon = mayasaba::canonical::Canonicalize(json.str(), limits);
        if (!canon.ok())
        {
            // Never keep the raw bytes: a manifest that is not canonical has no
            // authoritative hash, and hashing a near-miss would certify it.
            throw std::runtime_error("Evidence manifest could not be canonicalized as mayasaba-jcs-1: " +
                                     std::string(mayasaba::canonical::ErrorCodeText(canon.error)) + ".");
        }
        manifest.manifestJson = std::move(canon.bytes);
        auto digest = mayasaba::Sha256Hex(manifest.manifestJson);
        if (!digest.has_value())
        {
            throw std::runtime_error("Evidence manifest SHA-256 digest could not be computed; "
                                     "the manifest is refused rather than emitted with an unverified digest.");
        }
        manifest.manifestDigest = std::move(*digest);

        std::size_t observedCount = 0;
        for (auto const& a : manifest.artifacts)
        {
            if (a.isObserved) ++observedCount;
        }
        std::size_t verifiedCitations = 0;
        for (auto const& c : manifest.citations)
        {
            if (c.verified) ++verifiedCitations;
        }

        std::ostringstream summary;
        summary << "Evidence manifest for task " << (manifest.taskId.empty() ? "unspecified" : manifest.taskId)
                << " (attempt " << (manifest.attemptId.empty() ? "unspecified" : manifest.attemptId)
                << ", fence " << manifest.fencingVersion << "): "
                << observedCount << " of " << manifest.artifacts.size() << " artifact(s) observed and SHA-256 verified";
        if (!manifest.citations.empty())
        {
            summary << "; " << verifiedCitations << " of " << manifest.citations.size() << " citation(s) verified";
        }
        summary << ".";
        manifest.englishSummaryEn = summary.str();

        return manifest;
    }

    CitationRecord EvidenceEngine::CreateLineCitation(fs::path const& workspaceRoot,
                                                        ArtifactEvidence const& evidence,
                                                        std::size_t startLine,
                                                        std::size_t endLine,
                                                        std::string_view expectedSubstring)
    {
        CitationRecord cit;
        cit.citationId = NewUuid();
        cit.evidenceId = evidence.evidenceId;
        cit.relativePath = evidence.provenance.relativePath;
        cit.sha256 = evidence.sha256;
        cit.startLine = startLine;
        cit.endLine = endLine;

        if (!evidence.isObserved || evidence.sha256.size() != 64)
        {
            cit.verified = false;
            cit.diagnosticEn = "Cannot cite unobserved artifact " + cit.relativePath + ".";
            cit.citationTextEn = "Unverified citation for " + cit.relativePath + ".";
            return cit;
        }
        if (startLine == 0 || endLine < startLine)
        {
            cit.verified = false;
            cit.diagnosticEn = "Citation line range is invalid (" + std::to_string(startLine) +
                               ".." + std::to_string(endLine) + ").";
            cit.citationTextEn = "Invalid citation range for " + cit.relativePath + ".";
            return cit;
        }

        fs::path resolved;
        std::string err;
        if (!CheckSafeWorkspacePath(workspaceRoot, cit.relativePath, resolved, err))
        {
            cit.verified = false;
            cit.diagnosticEn = err;
            cit.citationTextEn = "Unsafe citation path " + cit.relativePath + ".";
            return cit;
        }

        auto verify = VerifyEvidenceBytes(evidence, resolved);
        if (!verify.ok())
        {
            cit.verified = false;
            cit.diagnosticEn = verify.diagnosticEn;
            cit.citationTextEn = "Stale or missing citation target " + cit.relativePath + ".";
            return cit;
        }

        std::ifstream file(resolved, std::ios::binary);
        if (!file.is_open())
        {
            cit.verified = false;
            cit.diagnosticEn = "Could not open cited file " + cit.relativePath + ".";
            cit.citationTextEn = "Unreadable citation target " + cit.relativePath + ".";
            return cit;
        }

        std::vector<std::string> lines;
        std::string line;
        while (std::getline(file, line))
        {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line));
        }

        if (endLine > lines.size())
        {
            cit.verified = false;
            cit.diagnosticEn = "Cited range lines " + std::to_string(startLine) + "-" + std::to_string(endLine) +
                               " exceeds file line count (" + std::to_string(lines.size()) + ").";
            cit.citationTextEn = "Out-of-range citation for " + cit.relativePath + ".";
            return cit;
        }

        if (!expectedSubstring.empty())
        {
            bool found = false;
            for (std::size_t idx = startLine - 1; idx < endLine; ++idx)
            {
                if (lines[idx].find(expectedSubstring) != std::string::npos)
                {
                    found = true;
                    break;
                }
            }
            if (!found)
            {
                cit.verified = false;
                cit.diagnosticEn = "Expected cited content was not observed within lines " +
                                   std::to_string(startLine) + "-" + std::to_string(endLine) + ".";
                cit.citationTextEn = "Unverified content citation for " + cit.relativePath + ".";
                return cit;
            }
        }

        cit.verified = true;
        cit.diagnosticEn = "Citation verified against SHA-256 " + evidence.sha256.substr(0, 12) + "...";
        cit.citationTextEn = "Observed source " + cit.relativePath + " lines " +
                             std::to_string(startLine) + "-" + std::to_string(endLine) +
                             " (sha256:" + evidence.sha256.substr(0, 12) + ").";
        return cit;
    }

    EvidenceVerificationResult EvidenceEngine::VerifyEvidenceBytes(ArtifactEvidence const& expected,
                                                                     fs::path const& filePath)
    {
        EvidenceVerificationResult res;
        if (!expected.isObserved || expected.sha256.size() != 64)
        {
            res.status = VerificationStatus::ReadError;
            res.diagnosticEn = "Expected evidence record has no valid observed SHA-256 digest.";
            return res;
        }

#ifdef _WIN32
        DWORD attrs = GetFileAttributesW(filePath.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
        {
            res.status = VerificationStatus::Missing;
            res.diagnosticEn = "Evidence artifact is missing at " + PathToUtf8(filePath) + ".";
            return res;
        }
        if (attrs & FILE_ATTRIBUTE_REPARSE_POINT)
        {
            res.status = VerificationStatus::UnsafePathOrReparse;
            res.diagnosticEn = "Evidence path is a reparse point and cannot be verified.";
            return res;
        }
#endif

        std::uint64_t actualSize = 0;
        std::string actualIdentity;
        std::string sample;
        std::string err;
        if (!InspectRegularFile(filePath, actualSize, actualIdentity, sample, err))
        {
            std::error_code ec;
            if (!fs::exists(filePath, ec))
                res.status = VerificationStatus::Missing;
            else
                res.status = VerificationStatus::ReadError;
            res.diagnosticEn = err;
            return res;
        }

        res.observedByteSize = actualSize;
        auto actualDigest = mayasaba::Sha256HexFile(filePath);
        if (!actualDigest.has_value())
        {
            res.status = VerificationStatus::ReadError;
            res.diagnosticEn = "Failed to hash file bytes during evidence verification.";
            return res;
        }
        res.observedSha256 = *actualDigest;

        if (actualSize != expected.byteSize)
        {
            res.status = VerificationStatus::SizeMismatch;
            res.diagnosticEn = "Byte size mismatch for " + expected.provenance.relativePath +
                               ": expected " + std::to_string(expected.byteSize) +
                               ", observed " + std::to_string(actualSize) + ".";
            return res;
        }

        if (*actualDigest != expected.sha256)
        {
            res.status = VerificationStatus::DigestMismatch;
            res.diagnosticEn = "SHA-256 mismatch for " + expected.provenance.relativePath +
                               ": expected " + expected.sha256 +
                               ", observed " + *actualDigest + ".";
            return res;
        }

        res.status = VerificationStatus::Verified;
        res.diagnosticEn = "Verified " + std::to_string(actualSize) + " bytes matching SHA-256 " +
                           actualDigest->substr(0, 12) + "...";
        return res;
    }
}
