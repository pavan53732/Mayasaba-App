#include "WorkspaceManager.h"
#include "Sha256Hex.h"

#include <windows.h>
#include <winternl.h>

#include <algorithm>
#include <cwctype>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <utility>

namespace mayasaba::workspace
{
    namespace
    {
        namespace fs = std::filesystem;

        struct UniqueHandle
        {
            HANDLE value{ INVALID_HANDLE_VALUE };
            UniqueHandle() = default;
            explicit UniqueHandle(HANDLE h) noexcept : value(h) {}
            ~UniqueHandle()
            {
                if (value != INVALID_HANDLE_VALUE && value != nullptr)
                {
                    CloseHandle(value);
                }
            }
            UniqueHandle(UniqueHandle const&) = delete;
            UniqueHandle& operator=(UniqueHandle const&) = delete;
            UniqueHandle(UniqueHandle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
            UniqueHandle& operator=(UniqueHandle&& other) noexcept
            {
                if (this != &other)
                {
                    if (value != INVALID_HANDLE_VALUE && value != nullptr) CloseHandle(value);
                    value = std::exchange(other.value, INVALID_HANDLE_VALUE);
                }
                return *this;
            }
            explicit operator bool() const noexcept { return value != INVALID_HANDLE_VALUE && value != nullptr; }
        };

        std::string WideToUtf8(std::wstring const& input)
        {
            if (input.empty()) return {};
            int const needed = WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);
            if (needed <= 0) return {};
            std::string out(static_cast<std::size_t>(needed), '\0');
            WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), out.data(), needed, nullptr, nullptr);
            return out;
        }

        std::wstring NormalizeRelativeKey(std::wstring rel)
        {
            std::replace(rel.begin(), rel.end(), L'/', L'\\');
            while (!rel.empty() && rel.front() == L'\\') rel.erase(rel.begin());
            while (!rel.empty() && rel.back() == L'\\') rel.pop_back();
            for (wchar_t& ch : rel) ch = static_cast<wchar_t>(std::towlower(ch));
            return rel;
        }

        bool IsRelativePathWithinScope(std::wstring const& relFileKey, std::vector<std::wstring> const& scopes)
        {
            for (auto const& rawScope : scopes)
            {
                std::wstring scope = NormalizeRelativeKey(rawScope);
                if (scope.empty() || scope == L"." || scope == L"*")
                {
                    if (scope == L".") return true;
                    continue;
                }
                if (relFileKey == scope) return true;
                if (relFileKey.size() > scope.size() &&
                    relFileKey.rfind(scope, 0) == 0 &&
                    relFileKey[scope.size()] == L'\\')
                {
                    return true;
                }
            }
            return false;
        }

        bool IsValidSingleRelativeComponent(std::wstring const& part)
        {
            if (part.empty() || part == L"." || part == L"..") return false;
            if (part.find(L':') != std::wstring::npos ||
                part.find(L'/') != std::wstring::npos ||
                part.find(L'\\') != std::wstring::npos)
            {
                return false;
            }
            for (wchar_t ch : part)
            {
                if (ch < 32 || ch == L'<' || ch == L'>' || ch == L'"' || ch == L'|' || ch == L'?' || ch == L'*')
                {
                    return false;
                }
            }
            if (part.back() == L'.' || part.back() == L' ') return false;
            std::wstring stem = part;
            auto const dot = stem.find(L'.');
            if (dot != std::wstring::npos) stem.resize(dot);
            for (wchar_t& ch : stem) ch = static_cast<wchar_t>(std::towupper(ch));
            static wchar_t const* const kReserved[] = {
                L"CON", L"PRN", L"AUX", L"NUL",
                L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6", L"COM7", L"COM8", L"COM9",
                L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9"
            };
            for (auto const* res : kReserved)
            {
                if (stem == res) return false;
            }
            return true;
        }

        bool QueryFinalPath(HANDLE handle, std::wstring& outPath, std::string& outError)
        {
            DWORD const chars = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
            if (chars == 0)
            {
                outError = "GetFinalPathNameByHandleW failed to measure canonical path.";
                return false;
            }
            std::wstring buf(static_cast<std::size_t>(chars) + 1, L'\0');
            DWORD const actual = GetFinalPathNameByHandleW(handle, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED);
            if (actual == 0 || actual >= buf.size())
            {
                outError = "GetFinalPathNameByHandleW failed to read canonical path.";
                return false;
            }
            buf.resize(actual);
            if (buf.rfind(L"\\\\?\\UNC\\", 0) == 0)
            {
                outError = "Remote UNC path rejected by workspace policy.";
                return false;
            }
            if (buf.rfind(L"\\\\?\\", 0) == 0)
            {
                buf.erase(0, 4);
            }
            outPath = std::move(buf);
            return true;
        }

        bool QueryWindowsFileIdentity(HANDLE handle, std::string& outId)
        {
            FILE_ID_INFO id{};
            if (!GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof(id)))
            {
                return false;
            }
            std::ostringstream oss;
            oss << std::hex << id.VolumeSerialNumber << ":";
            for (unsigned char byte : id.FileId.Identifier)
            {
                oss << std::setw(2) << std::setfill('0') << static_cast<unsigned>(byte);
            }
            outId = oss.str();
            return true;
        }

        // Checks every existing component from drive root down to `dirPath` without
        // following reparse points, and returns the canonical normalized path.
        PathValidationResult ValidateNoReparseChainForDirectory(std::wstring const& dirPath)
        {
            PathValidationResult res;
            if (policy::PolicyEngine::HasUnsafeLexicalPathSyntax(dirPath))
            {
                res.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                res.messageEn = "Directory path contains unsafe syntax, relative traversal, UNC prefix, or reserved device name.";
                return res;
            }

            wchar_t volumePath[MAX_PATH]{};
            if (!GetVolumePathNameW(dirPath.c_str(), volumePath, MAX_PATH) ||
                GetDriveTypeW(volumePath) != DRIVE_FIXED)
            {
                res.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                res.messageEn = "Directory must reside on a local fixed Windows volume.";
                return res;
            }

            fs::path const pathObj(dirPath);
            fs::path current = pathObj.root_path();
            for (auto const& part : pathObj.relative_path())
            {
                if (part.empty()) continue;
                current /= part;
                UniqueHandle h(CreateFileW(
                    current.c_str(),
                    FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                    nullptr));
                if (!h)
                {
                    res.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                    res.messageEn = "Directory component is missing or inaccessible: " + WideToUtf8(current.wstring());
                    return res;
                }
                BY_HANDLE_FILE_INFORMATION info{};
                if (!GetFileInformationByHandle(h.value, &info))
                {
                    res.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                    res.messageEn = "Failed to inspect file attributes on directory component.";
                    return res;
                }
                if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                {
                    res.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                    res.messageEn = "Directory traverses a Windows reparse point, junction, or symlink: " + WideToUtf8(current.wstring());
                    return res;
                }
                if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
                {
                    res.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                    res.messageEn = "Path component is not a directory: " + WideToUtf8(current.wstring());
                    return res;
                }
            }

            // Re-open target resolving normally to compare final canonical path.
            UniqueHandle leaf(CreateFileW(
                dirPath.c_str(),
                FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS,
                nullptr));
            if (!leaf)
            {
                res.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                res.messageEn = "Could not open target directory handle.";
                return res;
            }
            std::wstring canonical;
            std::string err;
            if (!QueryFinalPath(leaf.value, canonical, err))
            {
                res.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                res.messageEn = std::move(err);
                return res;
            }

            // Re-verify ancestor chain of the canonical path to catch any alias surprises.
            fs::path canonObj(canonical);
            for (fs::path cur = canonObj; !cur.empty() && cur != cur.root_path(); cur = cur.parent_path())
            {
                DWORD const attrs = GetFileAttributesW(cur.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                {
                    res.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                    res.messageEn = "Canonical directory ancestor contains a reparse point or is inaccessible.";
                    return res;
                }
            }

            res.valid = true;
            res.errorCode = policy::ErrorCode::None;
            res.canonicalBoundaryRoot = canonical;
            res.canonicalTargetPath = canonical;
            res.messageEn = "Directory root verified.";
            return res;
        }

        bool InspectSingleFileMetadata(
            std::wstring const& fullPath,
            std::wstring const& relativeKey,
            FileSnapshotEntry& outEntry,
            std::string& outError)
        {
            UniqueHandle h(CreateFileW(
                fullPath.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr));
            if (!h)
            {
                outError = "Failed to open file for snapshot: " + WideToUtf8(fullPath);
                return false;
            }
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(h.value, &info))
            {
                outError = "GetFileInformationByHandle failed for: " + WideToUtf8(fullPath);
                return false;
            }
            if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            {
                outError = "Refused reparse point / symlink inside workspace: " + WideToUtf8(fullPath);
                return false;
            }
            if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            {
                outError = "Expected regular file but encountered directory: " + WideToUtf8(fullPath);
                return false;
            }

            auto sha = mayasaba::Sha256HexFile(fs::path(fullPath));
            if (!sha.has_value())
            {
                outError = "SHA-256 computation failed for: " + WideToUtf8(fullPath);
                return false;
            }

            std::string fileId;
            if (!QueryWindowsFileIdentity(h.value, fileId))
            {
                fileId = "unavailable";
            }

            ULARGE_INTEGER size{};
            size.LowPart = info.nFileSizeLow;
            size.HighPart = info.nFileSizeHigh;

            ULARGE_INTEGER mtime{};
            mtime.LowPart = info.ftLastWriteTime.dwLowDateTime;
            mtime.HighPart = info.ftLastWriteTime.dwHighDateTime;

            outEntry.relativePath = relativeKey;
            outEntry.sha256 = std::move(*sha);
            outEntry.byteLength = size.QuadPart;
            outEntry.lastWriteTicks = mtime.QuadPart;
            outEntry.windowsFileIdentity = std::move(fileId);
            return true;
        }

        bool WalkDirectorySnapshot(
            std::wstring const& rootDir,
            std::wstring const& currentDir,
            std::wstring const& relPrefix,
            std::map<std::wstring, FileSnapshotEntry>& outFiles,
            std::string& outError)
        {
            std::wstring pattern = currentDir;
            if (!pattern.empty() && pattern.back() != L'\\') pattern.push_back(L'\\');
            pattern += L"*";

            WIN32_FIND_DATAW ffd{};
            HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, 0);
            if (find == INVALID_HANDLE_VALUE)
            {
                DWORD const err = GetLastError();
                if (err == ERROR_FILE_NOT_FOUND) return true;
                outError = "FindFirstFileExW failed while scanning workspace directory.";
                return false;
            }

            struct FindCloser
            {
                HANDLE h;
                ~FindCloser() { if (h != INVALID_HANDLE_VALUE) FindClose(h); }
            } closer{ find };

            do
            {
                std::wstring const name(ffd.cFileName);
                if (name == L"." || name == L"..") continue;

                if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                {
                    outError = "Workspace contains a prohibited reparse point, junction, or symlink: " + WideToUtf8(name);
                    return false;
                }

                std::wstring const childFull = currentDir + L"\\" + name;
                std::wstring const childRel = relPrefix.empty() ? name : (relPrefix + L"\\" + name);

                if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
                {
                    if (!WalkDirectorySnapshot(rootDir, childFull, childRel, outFiles, outError))
                    {
                        return false;
                    }
                }
                else
                {
                    std::wstring const key = NormalizeRelativeKey(childRel);
                    FileSnapshotEntry entry;
                    if (!InspectSingleFileMetadata(childFull, key, entry, outError))
                    {
                        return false;
                    }
                    outFiles.emplace(key, std::move(entry));
                }
            } while (FindNextFileW(find, &ffd));

            DWORD const lastErr = GetLastError();
            if (lastErr != ERROR_NO_MORE_FILES)
            {
                outError = "Directory enumeration interrupted before completion.";
                return false;
            }
            return true;
        }

        bool EnsureDirectoryTreeNoReparse(std::wstring const& dirPath, std::string& outError)
        {
            if (policy::PolicyEngine::HasUnsafeLexicalPathSyntax(dirPath))
            {
                outError = "Target directory path has unsafe syntax.";
                return false;
            }
            fs::path pathObj(dirPath);
            fs::path current = pathObj.root_path();
            for (auto const& part : pathObj.relative_path())
            {
                if (part.empty()) continue;
                current /= part;
                DWORD attrs = GetFileAttributesW(current.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES)
                {
                    if (!CreateDirectoryW(current.c_str(), nullptr))
                    {
                        DWORD const err = GetLastError();
                        if (err != ERROR_ALREADY_EXISTS)
                        {
                            outError = "Failed to create directory: " + WideToUtf8(current.wstring());
                            return false;
                        }
                    }
                    attrs = GetFileAttributesW(current.c_str());
                }
                if (attrs == INVALID_FILE_ATTRIBUTES ||
                    (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
                    (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                {
                    outError = "Directory component is invalid or a reparse point: " + WideToUtf8(current.wstring());
                    return false;
                }
            }
            return true;
        }

        bool CopyFileVerified(
            std::wstring const& srcPath,
            std::wstring const& dstPath,
            std::string const& expectedSha256,
            std::string& outError)
        {
            fs::path dstParent = fs::path(dstPath).parent_path();
            if (!EnsureDirectoryTreeNoReparse(dstParent.wstring(), outError))
            {
                return false;
            }
            if (!CopyFileW(srcPath.c_str(), dstPath.c_str(), FALSE))
            {
                outError = "CopyFileW failed copying baseline file to staging.";
                return false;
            }
            // Verify destination is not a reparse point and matches baseline digest.
            DWORD const attrs = GetFileAttributesW(dstPath.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            {
                outError = "Staged destination file failed attribute verification.";
                return false;
            }
            auto copiedSha = mayasaba::Sha256HexFile(fs::path(dstPath));
            if (!copiedSha.has_value() || *copiedSha != expectedSha256)
            {
                outError = "Staged file SHA-256 verification mismatch.";
                return false;
            }
            return true;
        }
    }

    PathValidationResult WorkspaceManager::ValidateDirectoryRoot(std::wstring const& directoryPath)
    {
        return ValidateNoReparseChainForDirectory(directoryPath);
    }

    PathValidationResult WorkspaceManager::ValidateContainedPath(
        std::wstring const& boundaryRoot,
        std::wstring const& candidatePath,
        bool mustExist)
    {
        PathValidationResult result;

        // 1. Verify boundary root itself is valid, fixed-volume, and reparse-free.
        PathValidationResult boundaryCheck = ValidateNoReparseChainForDirectory(boundaryRoot);
        if (!boundaryCheck.valid)
        {
            result.errorCode = boundaryCheck.errorCode;
            result.messageEn = "Workspace boundary root is unsafe: " + boundaryCheck.messageEn;
            return result;
        }
        result.canonicalBoundaryRoot = boundaryCheck.canonicalBoundaryRoot;

        // 2. Reject lexical syntax escapes before touching the filesystem.
        if (policy::PolicyEngine::HasUnsafeLexicalPathSyntax(candidatePath))
        {
            result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
            result.messageEn = "Target path rejected due to relative traversal ('..'), UNC/device prefix, ADS, or reserved device name.";
            return result;
        }

        // 3. Reject lexical sibling-prefix escape immediately (e.g., C:\proj2 vs C:\proj).
        if (!policy::PolicyEngine::IsPathWithinPrefix(candidatePath, result.canonicalBoundaryRoot))
        {
            result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
            result.messageEn = "Target path is outside the authorized workspace boundary (prefix containment failed).";
            return result;
        }

        // 4. Inspect EVERY path component from the boundary root downwards with
        //    FILE_FLAG_OPEN_REPARSE_POINT to catch junctions/symlinks inside the workspace.
        fs::path const rootObj(result.canonicalBoundaryRoot);
        fs::path const candObj(candidatePath);

        std::vector<std::wstring> rootParts;
        for (auto const& p : rootObj.relative_path())
        {
            if (!p.empty()) rootParts.push_back(p.wstring());
        }
        std::vector<std::wstring> candParts;
        for (auto const& p : candObj.relative_path())
        {
            if (!p.empty()) candParts.push_back(p.wstring());
        }

        if (candParts.size() < rootParts.size())
        {
            result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
            result.messageEn = "Target path is shorter than workspace boundary root.";
            return result;
        }

        fs::path cur = rootObj;
        std::wstring relAccum;
        bool missingEncountered = false;

        for (std::size_t i = rootParts.size(); i < candParts.size(); ++i)
        {
            std::wstring const& segment = candParts[i];
            if (!IsValidSingleRelativeComponent(segment))
            {
                result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                result.messageEn = "Target path contains an invalid filename or traversal segment.";
                return result;
            }
            cur /= segment;
            relAccum = relAccum.empty() ? segment : (relAccum + L"\\" + segment);

            if (missingEncountered)
            {
                // Cannot traverse further beneath a missing segment if mustExist, or check remaining segments only lexically.
                continue;
            }

            DWORD const attrs = GetFileAttributesW(cur.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES)
            {
                DWORD const err = GetLastError();
                if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
                {
                    if (mustExist)
                    {
                        result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                        result.messageEn = "Target path does not exist inside workspace: " + WideToUtf8(cur.wstring());
                        return result;
                    }
                    missingEncountered = true;
                    continue;
                }
                result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                result.messageEn = "Inaccessible path component inside workspace: " + WideToUtf8(cur.wstring());
                return result;
            }

            if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            {
                result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                result.messageEn = "Path component is a Windows reparse point, junction, or symbolic link: " + WideToUtf8(cur.wstring());
                return result;
            }

            // Also open handle with FILE_FLAG_OPEN_REPARSE_POINT to verify attributes atomically
            // and resolve final path without reparse traversal.
            UniqueHandle hReparse(CreateFileW(
                cur.c_str(),
                FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr));
            if (!hReparse)
            {
                result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                result.messageEn = "Failed to open handle to path component: " + WideToUtf8(cur.wstring());
                return result;
            }
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(hReparse.value, &info))
            {
                result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                result.messageEn = "Failed to query file information on path component.";
                return result;
            }
            if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            {
                result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                result.messageEn = "Handle attribute check detected a Windows reparse point or junction: " + WideToUtf8(cur.wstring());
                return result;
            }

            // Verify GetFinalPathNameByHandleW stays strictly inside canonicalBoundaryRoot.
            UniqueHandle hResolved(CreateFileW(
                cur.c_str(),
                FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS,
                nullptr));
            if (!hResolved)
            {
                result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                result.messageEn = "Failed to open resolved handle for canonicalization.";
                return result;
            }
            std::wstring resolvedPath;
            std::string err;
            if (!QueryFinalPath(hResolved.value, resolvedPath, err))
            {
                result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                result.messageEn = std::move(err);
                return result;
            }
            if (!policy::PolicyEngine::IsPathWithinPrefix(resolvedPath, result.canonicalBoundaryRoot))
            {
                result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                result.messageEn = "Canonical path escaped workspace boundary: " + WideToUtf8(resolvedPath);
                return result;
            }

            bool const isLast = (i + 1 == candParts.size());
            if (!isLast && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            {
                result.errorCode = policy::ErrorCode::PathIdentityUnsafe;
                result.messageEn = "Intermediate path component is not a directory.";
                return result;
            }
            if (isLast)
            {
                result.canonicalTargetPath = resolvedPath;
            }
        }

        if (missingEncountered || result.canonicalTargetPath.empty())
        {
            // Target (or leaf parent) does not exist yet, while deepest existing ancestor is verified inside root.
            result.canonicalTargetPath = (rootObj / relAccum).wstring();
        }

        result.valid = true;
        result.errorCode = policy::ErrorCode::None;
        result.relativePath = NormalizeRelativeKey(relAccum);
        result.messageEn = "Path validated inside workspace boundary.";
        return result;
    }

    PathValidationResult WorkspaceManager::BindProjectRoot(
        std::string const& projectId,
        std::wstring const& canonicalProjectRoot,
        std::wstring const& stagingBaseRoot)
    {
        PathValidationResult res;
        if (projectId.empty())
        {
            res.errorCode = policy::ErrorCode::AuthorityMissing;
            res.messageEn = "Project identity cannot be empty.";
            return res;
        }

        PathValidationResult rootCheck = ValidateDirectoryRoot(canonicalProjectRoot);
        if (!rootCheck.valid) return rootCheck;

        PathValidationResult stagingCheck = ValidateDirectoryRoot(stagingBaseRoot);
        if (!stagingCheck.valid)
        {
            stagingCheck.messageEn = "Staging base root unsafe: " + stagingCheck.messageEn;
            return stagingCheck;
        }

        // Enforce strict physical separation between canonical root and staging base root.
        if (policy::PolicyEngine::IsPathWithinPrefix(stagingCheck.canonicalBoundaryRoot, rootCheck.canonicalBoundaryRoot) ||
            policy::PolicyEngine::IsPathWithinPrefix(rootCheck.canonicalBoundaryRoot, stagingCheck.canonicalBoundaryRoot))
        {
            res.errorCode = policy::ErrorCode::ConfinementUnproven;
            res.messageEn = "Staging base directory must be strictly separate from the canonical project root.";
            return res;
        }

        bindings_[projectId] = ProjectBinding{
            projectId,
            rootCheck.canonicalBoundaryRoot,
            stagingCheck.canonicalBoundaryRoot
        };

        res.valid = true;
        res.errorCode = policy::ErrorCode::None;
        res.canonicalBoundaryRoot = rootCheck.canonicalBoundaryRoot;
        res.canonicalTargetPath = rootCheck.canonicalBoundaryRoot;
        res.messageEn = "Project workspace root and isolated staging base bound successfully.";
        return res;
    }

    bool WorkspaceManager::ComputeSnapshot(
        std::wstring const& rootDir,
        WorkspaceSnapshot& outSnapshot,
        std::string& outErrorEn)
    {
        PathValidationResult rootCheck = ValidateDirectoryRoot(rootDir);
        if (!rootCheck.valid)
        {
            outErrorEn = rootCheck.messageEn;
            return false;
        }

        WorkspaceSnapshot snap;
        snap.rootCanonicalPath = rootCheck.canonicalBoundaryRoot;
        if (!WalkDirectorySnapshot(snap.rootCanonicalPath, snap.rootCanonicalPath, L"", snap.files, outErrorEn))
        {
            return false;
        }

        std::ostringstream manifest;
        for (auto const& [key, entry] : snap.files)
        {
            manifest << WideToUtf8(key) << "|" << entry.sha256 << "|" << entry.byteLength << "\n";
        }
        auto digest = mayasaba::Sha256Hex(manifest.str());
        if (!digest.has_value())
        {
            outErrorEn = "Failed to compute workspace manifest SHA-256.";
            return false;
        }
        snap.manifestDigest = std::move(*digest);
        outSnapshot = std::move(snap);
        return true;
    }

    bool WorkspaceManager::CreateStagingWorkspace(
        std::string const& projectId,
        std::string const& taskId,
        std::string const& attemptId,
        std::vector<std::wstring> const& allowedWriteScopeRelative,
        std::vector<std::wstring> const& forbiddenPathsRelative,
        WorkspaceRecord& outRecord,
        std::string& outErrorEn)
    {
        if (projectId.empty() || taskId.empty() || attemptId.empty())
        {
            outErrorEn = "Project, task, and attempt IDs are required to create a staging workspace.";
            return false;
        }
        auto it = bindings_.find(projectId);
        if (it == bindings_.end())
        {
            outErrorEn = "Project root is not bound in WorkspaceManager.";
            return false;
        }

        ProjectBinding const& binding = it->second;

        // Re-verify canonical project root and compute fresh baseline snapshot.
        WorkspaceSnapshot baseline;
        if (!ComputeSnapshot(binding.canonicalRoot, baseline, outErrorEn))
        {
            return false;
        }

        std::string const workspaceId = projectId + ":" + taskId + ":" + attemptId;
        if (workspaces_.find(workspaceId) != workspaces_.end())
        {
            outErrorEn = "Staging workspace already exists for this task attempt.";
            return false;
        }

        std::wstring const folderName(taskId.begin(), taskId.end());
        std::wstring const attemptName(attemptId.begin(), attemptId.end());
        std::wstring const safeFolder = folderName + L"_" + attemptName;
        if (!IsValidSingleRelativeComponent(safeFolder))
        {
            outErrorEn = "Task/attempt identifier produces an invalid staging directory name.";
            return false;
        }

        std::wstring const stagingPath = binding.stagingBaseRoot + L"\\" + safeFolder;
        if (!EnsureDirectoryTreeNoReparse(stagingPath, outErrorEn))
        {
            return false;
        }

        PathValidationResult stagingCheck = ValidateDirectoryRoot(stagingPath);
        if (!stagingCheck.valid)
        {
            outErrorEn = stagingCheck.messageEn;
            return false;
        }

        // Copy baseline files into isolated staging workspace.
        for (auto const& [relKey, entry] : baseline.files)
        {
            std::wstring const src = baseline.rootCanonicalPath + L"\\" + relKey;
            std::wstring const dst = stagingCheck.canonicalBoundaryRoot + L"\\" + relKey;
            if (!CopyFileVerified(src, dst, entry.sha256, outErrorEn))
            {
                return false;
            }
        }

        WorkspaceRecord rec;
        rec.workspaceId = workspaceId;
        rec.projectId = projectId;
        rec.taskId = taskId;
        rec.attemptId = attemptId;
        rec.canonicalProjectRoot = binding.canonicalRoot;
        rec.stagingRoot = stagingCheck.canonicalBoundaryRoot;
        rec.allowedWriteScopeRelative = allowedWriteScopeRelative;
        rec.forbiddenPathsRelative = forbiddenPathsRelative;
        rec.baselineSnapshot = std::move(baseline);
        rec.active = true;

        workspaces_[workspaceId] = rec;
        outRecord = std::move(rec);
        return true;
    }

    std::optional<WorkspaceRecord> WorkspaceManager::GetWorkspace(std::string const& workspaceId) const
    {
        auto it = workspaces_.find(workspaceId);
        if (it == workspaces_.end()) return std::nullopt;
        return it->second;
    }

    StagingDiffReport WorkspaceManager::InspectStagingDiff(std::string const& workspaceId) const
    {
        StagingDiffReport report;
        auto it = workspaces_.find(workspaceId);
        if (it == workspaces_.end())
        {
            report.errorCode = policy::ErrorCode::AuthorityMissing;
            report.messageEn = "Unknown staging workspace ID.";
            return report;
        }

        WorkspaceRecord const& rec = it->second;
        WorkspaceSnapshot current;
        std::string snapErr;
        if (!ComputeSnapshot(rec.stagingRoot, current, snapErr))
        {
            report.errorCode = policy::ErrorCode::PathIdentityUnsafe;
            report.messageEn = "Staging workspace snapshot failed: " + snapErr;
            return report;
        }

        auto checkScope = [&](std::wstring const& relKey)
        {
            if (!rec.forbiddenPathsRelative.empty() &&
                IsRelativePathWithinScope(relKey, rec.forbiddenPathsRelative))
            {
                report.hasOutOfScopeChanges = true;
                report.outOfScopeFiles.push_back(relKey);
                return;
            }
            if (!rec.allowedWriteScopeRelative.empty() &&
                !IsRelativePathWithinScope(relKey, rec.allowedWriteScopeRelative))
            {
                report.hasOutOfScopeChanges = true;
                report.outOfScopeFiles.push_back(relKey);
            }
        };

        for (auto const& [relKey, curEntry] : current.files)
        {
            auto baseIt = rec.baselineSnapshot.files.find(relKey);
            if (baseIt == rec.baselineSnapshot.files.end())
            {
                report.addedFiles.push_back(relKey);
                checkScope(relKey);
            }
            else if (baseIt->second.sha256 != curEntry.sha256 ||
                     baseIt->second.byteLength != curEntry.byteLength)
            {
                report.modifiedFiles.push_back(relKey);
                checkScope(relKey);
            }
        }

        for (auto const& [relKey, baseEntry] : rec.baselineSnapshot.files)
        {
            (void)baseEntry;
            if (current.files.find(relKey) == current.files.end())
            {
                report.deletedFiles.push_back(relKey);
                checkScope(relKey);
            }
        }

        report.currentStagingSnapshot = std::move(current);
        if (report.hasOutOfScopeChanges)
        {
            report.valid = false;
            report.errorCode = policy::ErrorCode::PolicyDenied;
            report.messageEn = "Staging workspace contains modifications outside the task writeScope.";
            return report;
        }

        report.valid = true;
        report.errorCode = policy::ErrorCode::None;
        report.messageEn = "Staging diff verified within authorized writeScope.";
        return report;
    }

    PublicationResult WorkspaceManager::PublishStagingToRoot(
        std::string const& workspaceId,
        policy::PolicyStateSnapshot const& policyState,
        std::string const& leaseId,
        std::uint64_t fencingVersion,
        bool validationPassed,
        std::uint64_t nowActiveMs,
        std::uint64_t nowUtcMs)
    {
        PublicationResult pub;
        auto it = workspaces_.find(workspaceId);
        if (it == workspaces_.end())
        {
            pub.errorCode = policy::ErrorCode::AuthorityMissing;
            pub.messageEn = "Unknown staging workspace ID; cannot publish.";
            return pub;
        }
        WorkspaceRecord const& rec = it->second;

        // 1. Inspect staging diff and ensure all changes stay strictly in writeScope & reparse-free.
        StagingDiffReport diff = InspectStagingDiff(workspaceId);
        if (!diff.valid || !diff.currentStagingSnapshot.has_value())
        {
            pub.errorCode = diff.errorCode;
            pub.messageEn = diff.messageEn;
            return pub;
        }

        // UXE-03 capture boundary: the staged diff is verified and nothing in the
        // canonical root has been mutated yet, so baseline and proposed bytes both
        // still exist. A hook failure is recorded and never changes the
        // publication decision.
        if (diffCaptureHook_)
        {
            try
            {
                pub.diffCaptureDiagnosticEn = diffCaptureHook_(rec, diff);
            }
            catch (std::exception const& ex)
            {
                pub.diffCaptureDiagnosticEn = std::string("Diff capture did not complete: ") + ex.what();
            }
            catch (...)
            {
                pub.diffCaptureDiagnosticEn = "Diff capture did not complete: an unknown failure occurred.";
            }
        }

        // 2. Snapshot canonical project root BEFORE touching any file to detect concurrent edits (B6).
        WorkspaceSnapshot currentCanonical;
        std::string canonErr;
        if (!ComputeSnapshot(rec.canonicalProjectRoot, currentCanonical, canonErr))
        {
            pub.errorCode = policy::ErrorCode::PathIdentityUnsafe;
            pub.messageEn = "Canonical project root validation failed before publication: " + canonErr;
            return pub;
        }

        // 3. Build B6 journal entries and evaluate PolicyEngine::PublishToRoot per target.
        auto prepareTarget = [&](std::wstring const& relKey, JournalOperationKind op) -> bool
        {
            policy::ActionRequest req;
            req.action = policy::MaterialAction::PublishToRoot;
            req.actor = policy::ActorKind::Controller;
            req.projectId = rec.projectId;
            req.expectedEpoch = policyState.approvedEpoch;
            req.taskId = rec.taskId;
            req.attemptId = rec.attemptId;
            req.leaseId = leaseId;
            req.fencingVersion = fencingVersion;
            req.requireLease = true;
            req.targetPath = rec.canonicalProjectRoot + L"\\" + relKey;
            req.validationPassed = validationPassed;
            req.nowActiveMs = nowActiveMs;
            req.nowUtcMs = nowUtcMs;

            policy::PolicyDecision decision = policy::PolicyEngine::Evaluate(req, policyState);
            if (!decision.allowed)
            {
                pub.errorCode = decision.errorCode;
                pub.messageEn = "Publication denied by PolicyEngine: " + decision.messageEn;
                return false;
            }

            PathValidationResult targetCheck = ValidateContainedPath(rec.canonicalProjectRoot, req.targetPath, false);
            if (!targetCheck.valid)
            {
                pub.errorCode = targetCheck.errorCode;
                pub.messageEn = "Canonical target failed containment check: " + targetCheck.messageEn;
                return false;
            }

            PublicationJournalEntry entry;
            entry.relativePath = relKey;
            entry.operation = op;
            entry.fencingVersion = fencingVersion;

            auto baseIt = rec.baselineSnapshot.files.find(relKey);
            auto curIt = currentCanonical.files.find(relKey);

            if (op == JournalOperationKind::Create)
            {
                if (curIt != currentCanonical.files.end())
                {
                    entry.status = JournalEntryStatus::Conflict;
                    entry.diagnosticEn = "Destination file was created concurrently in canonical root.";
                    pub.entries.push_back(entry);
                    pub.errorCode = policy::ErrorCode::ConflictingUserEdit;
                    pub.messageEn = entry.diagnosticEn;
                    return false;
                }
                entry.intendedAfterSha256 = diff.currentStagingSnapshot->files.at(relKey).sha256;
            }
            else
            {
                if (baseIt == rec.baselineSnapshot.files.end() ||
                    curIt == currentCanonical.files.end() ||
                    curIt->second.sha256 != baseIt->second.sha256)
                {
                    entry.status = JournalEntryStatus::Conflict;
                    entry.diagnosticEn = "Canonical file changed or disappeared since baseline snapshot; concurrent user edit preserved.";
                    pub.entries.push_back(entry);
                    pub.errorCode = policy::ErrorCode::ConflictingUserEdit;
                    pub.messageEn = entry.diagnosticEn;
                    return false;
                }
                entry.beforeSha256 = baseIt->second.sha256;
                if (op == JournalOperationKind::Update)
                {
                    entry.intendedAfterSha256 = diff.currentStagingSnapshot->files.at(relKey).sha256;
                }
            }

            entry.status = JournalEntryStatus::Prepared;
            pub.entries.push_back(std::move(entry));
            return true;
        };

        for (auto const& rel : diff.addedFiles)
        {
            if (!prepareTarget(rel, JournalOperationKind::Create)) return pub;
        }
        for (auto const& rel : diff.modifiedFiles)
        {
            if (!prepareTarget(rel, JournalOperationKind::Update)) return pub;
        }
        for (auto const& rel : diff.deletedFiles)
        {
            if (!prepareTarget(rel, JournalOperationKind::Delete)) return pub;
        }

        // 4. Execute each prepared B6 journal entry with verified temp staging & post-write hash check.
        for (auto& entry : pub.entries)
        {
            entry.status = JournalEntryStatus::EffectStarted;
            std::wstring const canonicalTarget = rec.canonicalProjectRoot + L"\\" + entry.relativePath;

            if (entry.operation == JournalOperationKind::Delete)
            {
                if (!DeleteFileW(canonicalTarget.c_str()))
                {
                    entry.status = JournalEntryStatus::Unknown;
                    entry.diagnosticEn = "DeleteFileW failed during publication; outcome requires reconciliation.";
                    pub.errorCode = policy::ErrorCode::InternalError;
                    pub.messageEn = entry.diagnosticEn;
                    return pub;
                }
                if (GetFileAttributesW(canonicalTarget.c_str()) != INVALID_FILE_ATTRIBUTES)
                {
                    entry.status = JournalEntryStatus::Unknown;
                    entry.diagnosticEn = "Deleted target still present after DeleteFileW.";
                    pub.errorCode = policy::ErrorCode::InternalError;
                    pub.messageEn = entry.diagnosticEn;
                    return pub;
                }
                entry.status = JournalEntryStatus::Verified;
                continue;
            }

            std::wstring const stagedSource = rec.stagingRoot + L"\\" + entry.relativePath;
            std::wstring const tempTarget = canonicalTarget + L".mayasaba_pub.tmp";

            std::string copyErr;
            if (!CopyFileVerified(stagedSource, tempTarget, entry.intendedAfterSha256, copyErr))
            {
                DeleteFileW(tempTarget.c_str());
                entry.status = JournalEntryStatus::Unknown;
                entry.diagnosticEn = "Failed to stage temporary publication file: " + copyErr;
                pub.errorCode = policy::ErrorCode::InternalError;
                pub.messageEn = entry.diagnosticEn;
                return pub;
            }

            if (!MoveFileExW(tempTarget.c_str(), canonicalTarget.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            {
                DeleteFileW(tempTarget.c_str());
                entry.status = JournalEntryStatus::Unknown;
                entry.diagnosticEn = "Atomic MoveFileExW replacement failed during publication.";
                pub.errorCode = policy::ErrorCode::InternalError;
                pub.messageEn = entry.diagnosticEn;
                return pub;
            }

            entry.status = JournalEntryStatus::EffectObserved;

            auto observedSha = mayasaba::Sha256HexFile(fs::path(canonicalTarget));
            if (!observedSha.has_value() || *observedSha != entry.intendedAfterSha256)
            {
                entry.status = JournalEntryStatus::Unknown;
                entry.diagnosticEn = "Post-publication canonical file SHA-256 mismatch.";
                pub.errorCode = policy::ErrorCode::InternalError;
                pub.messageEn = entry.diagnosticEn;
                return pub;
            }
            entry.observedAfterSha256 = *observedSha;
            entry.status = JournalEntryStatus::Verified;
        }

        pub.succeeded = true;
        pub.errorCode = policy::ErrorCode::None;
        pub.messageEn = "All staged changes published and verified via B6 journal.";
        return pub;
    }

    bool WorkspaceManager::CleanupStagingWorkspace(std::string const& workspaceId, std::string& outErrorEn)
    {
        auto it = workspaces_.find(workspaceId);
        if (it == workspaces_.end())
        {
            outErrorEn = "Unknown staging workspace ID.";
            return false;
        }
        // The guard runs before the bytes are touched: a refusal keeps the
        // staging workspace so uncaptured content cannot be destroyed.
        if (stagingCleanupGuard_)
        {
            std::string refusal;
            try
            {
                refusal = stagingCleanupGuard_(it->second);
            }
            catch (std::exception const& ex)
            {
                refusal = std::string("Staging cleanup guard failed: ") + ex.what();
            }
            catch (...)
            {
                refusal = "Staging cleanup guard failed: an unknown failure occurred.";
            }
            if (!refusal.empty())
            {
                outErrorEn = refusal;
                return false;
            }
        }
        PathValidationResult check = ValidateDirectoryRoot(it->second.stagingRoot);
        if (check.valid)
        {
            std::error_code ec;
            fs::remove_all(fs::path(check.canonicalBoundaryRoot), ec);
            if (ec)
            {
                outErrorEn = "Failed to remove staging workspace directory: " + ec.message();
                return false;
            }
        }
        workspaces_.erase(it);
        return true;
    }
}
