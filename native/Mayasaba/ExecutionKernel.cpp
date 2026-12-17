#include "ExecutionKernel.h"

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <userenv.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "userenv.lib")

namespace mayasaba::kernel
{
    namespace
    {
        // Owning wrapper for a kernel handle. Every failure path below returns
        // through one of these, so no handle leaks when a later stage fails.
        struct UniqueHandle
        {
            HANDLE value{ nullptr };
            UniqueHandle() = default;
            explicit UniqueHandle(HANDLE h) noexcept : value(h) {}
            ~UniqueHandle() { if (value) CloseHandle(value); }
            UniqueHandle(UniqueHandle const&) = delete;
            UniqueHandle& operator=(UniqueHandle const&) = delete;
            UniqueHandle(UniqueHandle&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
            UniqueHandle& operator=(UniqueHandle&& other) noexcept
            {
                if (this != &other) { if (value) CloseHandle(value); value = std::exchange(other.value, nullptr); }
                return *this;
            }
            HANDLE release() noexcept { return std::exchange(value, nullptr); }
            void reset(HANDLE h = nullptr) noexcept
            {
                if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
                value = h;
            }
            explicit operator bool() const noexcept { return value != nullptr && value != INVALID_HANDLE_VALUE; }
        };

        std::wstring Win32Message(DWORD code)
        {
            wchar_t buffer[512]{};
            DWORD const length = FormatMessageW(
                FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                buffer, static_cast<DWORD>(std::size(buffer)), nullptr);
            std::wstring text;
            if (length > 0)
            {
                text.assign(buffer, length);
                while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' '))
                    text.pop_back();
            }
            wchar_t prefix[64]{};
            swprintf_s(prefix, L" (Win32 %lu)", code);
            text += prefix;
            return text;
        }

        // A redirected stream and the thread draining it.
        //
        // The thread exists because a synchronous read would block the caller on
        // a child that has not written yet, and leaving the pipe unread would
        // block the *child* once the pipe buffer filled. Reading on its own
        // thread is what lets the wall-clock bound in `Limits` be the thing that
        // decides when observation stops.
        struct StreamCapture
        {
            HANDLE readEnd{ nullptr };
            std::size_t maxBytes{ 0 };
            std::string bytes;
            bool truncated{ false };
            std::atomic<bool> finished{ false };
            std::thread worker;

            void Start(HANDLE read)
            {
                readEnd = read;
                worker = std::thread([this]
                {
                    Run();
                    finished.store(true, std::memory_order_release);
                });
            }

            void Run()
            {
                char buffer[4096];
                for (;;)
                {
                    DWORD got = 0;
                    if (!ReadFile(readEnd, buffer, static_cast<DWORD>(std::size(buffer)), &got, nullptr) || got == 0)
                        return;
                    // Beyond the bound the stream is still drained but no longer
                    // stored: an unread pipe would deadlock the child, so the
                    // byte bound must not be implemented as "stop reading".
                    std::size_t const room = maxBytes > bytes.size() ? maxBytes - bytes.size() : 0;
                    std::size_t const keep = std::min<std::size_t>(room, got);
                    if (keep > 0) bytes.append(buffer, keep);
                    if (keep < got) truncated = true;
                }
            }

            // Bounded join.
            //
            // A plain `join()` is not bounded by anything this module controls:
            // the direct child can exit while a grandchild still holds the write
            // end, and the read then waits for a process the wall-clock bound has
            // already given up on. Waiting forever there would turn the bound
            // into a suggestion. So the join waits, and if the thread is still
            // blocked it cancels that thread's synchronous IO and joins.
            void Join(std::chrono::milliseconds bound)
            {
                if (worker.joinable())
                {
                    auto const deadline = std::chrono::steady_clock::now() + bound;
                    while (!finished.load(std::memory_order_acquire) &&
                           std::chrono::steady_clock::now() < deadline)
                    {
                        Sleep(2);
                    }
                    if (!finished.load(std::memory_order_acquire))
                        CancelSynchronousIo(worker.native_handle());
                    worker.join();
                }
                if (readEnd) { CloseHandle(readEnd); readEnd = nullptr; }
            }
        };

        std::wstring FoldCase(std::wstring value)
        {
            std::transform(value.begin(), value.end(), value.begin(), towlower);
            return value;
        }

        std::wstring StripExtendedPrefix(std::wstring path)
        {
            if (path.rfind(L"\\\\?\\UNC\\", 0) == 0)
            {
                path = L"\\\\" + path.substr(8);
            }
            else if (path.rfind(L"\\\\?\\", 0) == 0)
            {
                path.erase(0, 4);
            }
            while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/'))
                path.pop_back();
            return path;
        }

        bool IsSubpathOrEqual(std::wstring const& parentDir, std::wstring const& childDir)
        {
            std::wstring const p = FoldCase(parentDir);
            std::wstring const c = FoldCase(childDir);
            if (c.size() < p.size()) return false;
            if (c.compare(0, p.size(), p) != 0) return false;
            return c.size() == p.size() || c[p.size()] == L'\\' || c[p.size()] == L'/';
        }

        bool InspectDirectoryNoReparse(
            std::wstring const& path,
            std::wstring& canonicalOut,
            std::wstring& errorOut)
        {
            if (path.empty())
            {
                errorOut = L"Directory path is empty.";
                return false;
            }
            UniqueHandle handle(CreateFileW(
                path.c_str(),
                FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr));
            if (!handle)
            {
                errorOut = L"Directory does not exist or cannot be opened: " + path + Win32Message(GetLastError());
                return false;
            }
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(handle.value, &info))
            {
                errorOut = L"Failed to inspect directory attributes for " + path + Win32Message(GetLastError());
                return false;
            }
            if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            {
                errorOut = L"Reparse point (symlink/junction) rejected in execution target: " + path;
                return false;
            }
            if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            {
                errorOut = L"Target path is not a directory: " + path;
                return false;
            }
            DWORD const needed = GetFinalPathNameByHandleW(handle.value, nullptr, 0, FILE_NAME_NORMALIZED);
            if (needed == 0)
            {
                errorOut = L"Failed to canonicalize directory path: " + path + Win32Message(GetLastError());
                return false;
            }
            std::wstring resolved(needed + 1, L'\0');
            DWORD const got = GetFinalPathNameByHandleW(
                handle.value, resolved.data(), static_cast<DWORD>(resolved.size()), FILE_NAME_NORMALIZED);
            if (got == 0 || got >= resolved.size())
            {
                errorOut = L"Failed to resolve normalized directory path: " + path;
                return false;
            }
            resolved.resize(got);
            canonicalOut = StripExtendedPrefix(std::move(resolved));
            return !canonicalOut.empty();
        }

        bool CheckNoReparseInRelativeChain(
            std::wstring const& rootDir,
            std::wstring const& targetDir,
            std::wstring& errorOut)
        {
            if (!IsSubpathOrEqual(rootDir, targetDir)) return true;
            std::size_t pos = rootDir.size();
            while (pos < targetDir.size())
            {
                while (pos < targetDir.size() && (targetDir[pos] == L'\\' || targetDir[pos] == L'/')) ++pos;
                if (pos >= targetDir.size()) break;
                auto const next = targetDir.find_first_of(L"\\/", pos);
                std::wstring const prefix = (next == std::wstring::npos)
                    ? targetDir
                    : targetDir.substr(0, next);
                DWORD const attr = GetFileAttributesW(prefix.c_str());
                if (attr == INVALID_FILE_ATTRIBUTES)
                {
                    errorOut = L"Intermediate execution directory is inaccessible: " + prefix;
                    return false;
                }
                if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                {
                    errorOut = L"Reparse point (symlink/junction) rejected inside execution target: " + prefix;
                    return false;
                }
                if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0)
                {
                    errorOut = L"Execution path component is not a directory: " + prefix;
                    return false;
                }
                if (next == std::wstring::npos) break;
                pos = next;
            }
            return true;
        }

        std::wstring CanonicalizeExistingPath(std::wstring const& rawPath, bool& isDirOut)
        {
            isDirOut = false;
            DWORD const attr = GetFileAttributesW(rawPath.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES) return {};
            isDirOut = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
            DWORD const flags = FILE_FLAG_OPEN_REPARSE_POINT | (isDirOut ? FILE_FLAG_BACKUP_SEMANTICS : 0);
            UniqueHandle h(CreateFileW(
                rawPath.c_str(),
                FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                flags,
                nullptr));
            if (!h) return {};
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(h.value, &info)) return {};
            if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return {};
            DWORD const needed = GetFinalPathNameByHandleW(h.value, nullptr, 0, FILE_NAME_NORMALIZED);
            if (needed == 0) return {};
            std::wstring resolved(needed + 1, L'\0');
            DWORD const got = GetFinalPathNameByHandleW(h.value, resolved.data(), static_cast<DWORD>(resolved.size()), FILE_NAME_NORMALIZED);
            if (got == 0 || got >= resolved.size()) return {};
            resolved.resize(got);
            return StripExtendedPrefix(std::move(resolved));
        }

        std::wstring ResolveLocalAppDataMayasaba()
        {
            PWSTR raw = nullptr;
            std::wstring base;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw)) && raw != nullptr)
            {
                base = raw;
                CoTaskMemFree(raw);
            }
            else
            {
                wchar_t buf[MAX_PATH]{};
                DWORD const n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, static_cast<DWORD>(std::size(buf)));
                if (n > 0 && n < std::size(buf)) base.assign(buf, n);
            }
            if (base.empty()) return {};
            return StripExtendedPrefix(base + L"\\Mayasaba");
        }

        bool IsSystemInstalledBinaryPath(std::wstring const& canonicalFile)
        {
            wchar_t winDir[MAX_PATH]{};
            UINT const winLen = GetSystemWindowsDirectoryW(winDir, static_cast<UINT>(std::size(winDir)));
            if (winLen > 0 && winLen < std::size(winDir))
            {
                if (IsSubpathOrEqual(StripExtendedPrefix(std::wstring(winDir, winLen)), canonicalFile))
                    return true;
            }
            for (KNOWNFOLDERID const& kf : { FOLDERID_ProgramFiles, FOLDERID_ProgramFilesX86 })
            {
                PWSTR raw = nullptr;
                if (SUCCEEDED(SHGetKnownFolderPath(kf, KF_FLAG_DEFAULT, nullptr, &raw)) && raw != nullptr)
                {
                    std::wstring pf = StripExtendedPrefix(raw);
                    CoTaskMemFree(raw);
                    if (IsSubpathOrEqual(pf, canonicalFile)) return true;
                }
            }
            return false;
        }

        struct UniqueSid
        {
            PSID sid{ nullptr };
            ~UniqueSid() { if (sid) FreeSid(sid); }
            UniqueSid() = default;
            UniqueSid(UniqueSid const&) = delete;
            UniqueSid& operator=(UniqueSid const&) = delete;
            UniqueSid(UniqueSid&& o) noexcept : sid(std::exchange(o.sid, nullptr)) {}
            UniqueSid& operator=(UniqueSid&& o) noexcept
            {
                if (this != &o) { if (sid) FreeSid(sid); sid = std::exchange(o.sid, nullptr); }
                return *this;
            }
            PSID release() noexcept { return std::exchange(sid, nullptr); }
        };

        struct AclGrantRecord
        {
            std::wstring path;
            bool daclModified{ false };
            bool daclProtectedRestore{ false };
            bool wasDaclProtected{ false };
            std::vector<BYTE> origDaclBytes;
            bool labelModified{ false };
            bool hadOrigSacl{ false };
            std::vector<BYTE> origSaclBytes;
        };

        struct ConfinementState
        {
            ConfinementMode mode{ ConfinementMode::None };
            std::wstring appContainerProfileName;
            PSID ownedSid{ nullptr };
            std::vector<AclGrantRecord> aclRecords;
            bool cleaned{ false };

            ~ConfinementState()
            {
                Cleanup();
            }

            void Cleanup() noexcept
            {
                if (cleaned) return;
                cleaned = true;

                // Revoke in reverse order so child/file grants are undone before parent directories.
                for (auto it = aclRecords.rbegin(); it != aclRecords.rend(); ++it)
                {
                    if (it->daclModified && it->daclProtectedRestore)
                    {
                        SECURITY_INFORMATION si = DACL_SECURITY_INFORMATION |
                            (it->wasDaclProtected
                                ? PROTECTED_DACL_SECURITY_INFORMATION
                                : UNPROTECTED_DACL_SECURITY_INFORMATION);
                        PACL restoreDacl = it->origDaclBytes.empty()
                            ? nullptr
                            : reinterpret_cast<PACL>(it->origDaclBytes.data());
                        SetNamedSecurityInfoW(
                            const_cast<LPWSTR>(it->path.c_str()),
                            SE_FILE_OBJECT,
                            si,
                            nullptr, nullptr, restoreDacl, nullptr);
                    }
                    else if (it->daclModified && ownedSid)
                    {
                        PACL oldDacl = nullptr;
                        PSECURITY_DESCRIPTOR sd = nullptr;
                        if (GetNamedSecurityInfoW(
                                it->path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                nullptr, nullptr, &oldDacl, nullptr, &sd) == ERROR_SUCCESS)
                        {
                            EXPLICIT_ACCESSW ea{};
                            ea.grfAccessMode = REVOKE_ACCESS;
                            ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
                            ea.Trustee.ptstrName = static_cast<LPWSTR>(ownedSid);
                            PACL newDacl = nullptr;
                            if (SetEntriesInAclW(1, &ea, oldDacl, &newDacl) == ERROR_SUCCESS && newDacl)
                            {
                                SetNamedSecurityInfoW(
                                    const_cast<LPWSTR>(it->path.c_str()),
                                    SE_FILE_OBJECT,
                                    DACL_SECURITY_INFORMATION,
                                    nullptr, nullptr, newDacl, nullptr);
                                LocalFree(newDacl);
                            }
                            if (sd) LocalFree(sd);
                        }
                    }
                    if (it->labelModified)
                    {
                        if (it->hadOrigSacl && !it->origSaclBytes.empty())
                        {
                            SetNamedSecurityInfoW(
                                const_cast<LPWSTR>(it->path.c_str()),
                                SE_FILE_OBJECT,
                                LABEL_SECURITY_INFORMATION,
                                nullptr, nullptr, nullptr,
                                reinterpret_cast<PACL>(it->origSaclBytes.data()));
                        }
                        else
                        {
                            ACL emptyAcl{};
                            if (InitializeAcl(&emptyAcl, sizeof(emptyAcl), ACL_REVISION))
                            {
                                SetNamedSecurityInfoW(
                                    const_cast<LPWSTR>(it->path.c_str()),
                                    SE_FILE_OBJECT,
                                    LABEL_SECURITY_INFORMATION | UNPROTECTED_SACL_SECURITY_INFORMATION,
                                    nullptr, nullptr, nullptr, &emptyAcl);
                            }
                        }
                    }
                }
                aclRecords.clear();

                if (!appContainerProfileName.empty())
                {
                    DeleteAppContainerProfile(appContainerProfileName.c_str());
                    appContainerProfileName.clear();
                }
                if (ownedSid)
                {
                    FreeSid(ownedSid);
                    ownedSid = nullptr;
                }
            }
        };

        bool ApplyDaclEntryForSid(
            std::wstring const& path,
            PSID sid,
            DWORD accessPermissions,
            ACCESS_MODE accessMode,
            bool isDirectory,
            std::vector<AclGrantRecord>& records,
            std::wstring& errorOut)
        {
            PACL oldDacl = nullptr;
            PSECURITY_DESCRIPTOR sd = nullptr;
            DWORD const getRc = GetNamedSecurityInfoW(
                path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                nullptr, nullptr, &oldDacl, nullptr, &sd);
            if (getRc != ERROR_SUCCESS)
            {
                errorOut = L"Reading DACL failed for " + path + Win32Message(getRc);
                return false;
            }
            struct SdGuard { PSECURITY_DESCRIPTOR ptr; ~SdGuard() { if (ptr) LocalFree(ptr); } } sdGuard{ sd };

            EXPLICIT_ACCESSW ea{};
            ea.grfAccessPermissions = accessPermissions;
            ea.grfAccessMode = accessMode;
            ea.grfInheritance = isDirectory ? (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) : NO_INHERITANCE;
            ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
            ea.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
            ea.Trustee.ptstrName = static_cast<LPWSTR>(sid);

            PACL newDacl = nullptr;
            DWORD const setEntryRc = SetEntriesInAclW(1, &ea, oldDacl, &newDacl);
            if (setEntryRc != ERROR_SUCCESS || !newDacl)
            {
                errorOut = L"Updating ACL entries failed for " + path + Win32Message(setEntryRc);
                return false;
            }
            struct AclGuard { PACL ptr; ~AclGuard() { if (ptr) LocalFree(ptr); } } aclGuard{ newDacl };

            DWORD const setRc = SetNamedSecurityInfoW(
                const_cast<LPWSTR>(path.c_str()),
                SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION,
                nullptr, nullptr, newDacl, nullptr);
            if (setRc != ERROR_SUCCESS)
            {
                errorOut = L"Applying DACL failed for " + path + Win32Message(setRc);
                return false;
            }

            AclGrantRecord rec;
            rec.path = path;
            rec.daclModified = true;
            records.push_back(std::move(rec));
            return true;
        }

        // For AppContainer, Windows AccessCheck stops evaluating a path if an
        // inherited ACCESS_ALLOWED_ACE for the AppContainer SID is present unless
        // DACL inheritance is blocked and that SID's ALLOW ACE is stripped.
        bool ApplyProtectedAppContainerDeny(
            std::wstring const& path,
            PSID acSid,
            bool isDirectory,
            std::vector<AclGrantRecord>& records,
            std::wstring& errorOut)
        {
            PACL oldDacl = nullptr;
            PSECURITY_DESCRIPTOR sd = nullptr;
            DWORD const getRc = GetNamedSecurityInfoW(
                path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                nullptr, nullptr, &oldDacl, nullptr, &sd);
            if (getRc != ERROR_SUCCESS)
            {
                errorOut = L"Reading DACL for forbidden path failed for " + path + Win32Message(getRc);
                return false;
            }
            struct SdGuard { PSECURITY_DESCRIPTOR ptr; ~SdGuard() { if (ptr) LocalFree(ptr); } } sdGuard{ sd };

            SECURITY_DESCRIPTOR_CONTROL ctrl = 0;
            DWORD rev = 0;
            bool wasProtected = false;
            if (GetSecurityDescriptorControl(sd, &ctrl, &rev))
            {
                wasProtected = (ctrl & SE_DACL_PROTECTED) != 0;
            }

            ACL_SIZE_INFORMATION info{};
            if (oldDacl && !GetAclInformation(oldDacl, &info, sizeof(info), AclSizeInformation))
            {
                errorOut = L"Inspecting DACL size failed for " + path + Win32Message(GetLastError());
                return false;
            }

            DWORD const bufBytes = (oldDacl ? info.AclBytesInUse : sizeof(ACL)) + 512;
            std::vector<BYTE> newDaclBuf(bufBytes, 0);
            PACL cleanDacl = reinterpret_cast<PACL>(newDaclBuf.data());
            std::vector<BYTE> origExplicitBuf(bufBytes, 0);
            PACL origExplicitDacl = reinterpret_cast<PACL>(origExplicitBuf.data());
            if (!InitializeAcl(cleanDacl, bufBytes, ACL_REVISION) ||
                !InitializeAcl(origExplicitDacl, bufBytes, ACL_REVISION))
            {
                errorOut = L"Initializing clean DACL failed for " + path + Win32Message(GetLastError());
                return false;
            }

            if (oldDacl)
            {
                for (DWORD i = 0; i < info.AceCount; ++i)
                {
                    PACE_HEADER hdr = nullptr;
                    if (!GetAce(oldDacl, i, reinterpret_cast<LPVOID*>(&hdr)) || !hdr) continue;
                    bool const isInherited = (hdr->AceFlags & INHERITED_ACE) != 0;
                    if (wasProtected || !isInherited)
                    {
                        AddAce(origExplicitDacl, ACL_REVISION, MAXDWORD, hdr, hdr->AceSize);
                    }
                    PSID aceSid = nullptr;
                    if (hdr->AceType == ACCESS_ALLOWED_ACE_TYPE)
                        aceSid = &reinterpret_cast<ACCESS_ALLOWED_ACE*>(hdr)->SidStart;
                    else if (hdr->AceType == ACCESS_DENIED_ACE_TYPE)
                        aceSid = &reinterpret_cast<ACCESS_DENIED_ACE*>(hdr)->SidStart;
                    if (aceSid && EqualSid(aceSid, acSid)) continue;
                    if (!AddAce(cleanDacl, ACL_REVISION, MAXDWORD, hdr, hdr->AceSize))
                    {
                        errorOut = L"Copying ACE failed for " + path + Win32Message(GetLastError());
                        return false;
                    }
                }
            }

            EXPLICIT_ACCESSW denyEa{};
            denyEa.grfAccessPermissions = FILE_ALL_ACCESS;
            denyEa.grfAccessMode = DENY_ACCESS;
            denyEa.grfInheritance = isDirectory ? (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) : NO_INHERITANCE;
            denyEa.Trustee.TrusteeForm = TRUSTEE_IS_SID;
            denyEa.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
            denyEa.Trustee.ptstrName = static_cast<LPWSTR>(acSid);

            PACL finalDacl = nullptr;
            DWORD const setEntryRc = SetEntriesInAclW(1, &denyEa, cleanDacl, &finalDacl);
            if (setEntryRc != ERROR_SUCCESS || !finalDacl)
            {
                errorOut = L"Adding DENY ACE failed for " + path + Win32Message(setEntryRc);
                return false;
            }
            struct AclGuard { PACL ptr; ~AclGuard() { if (ptr) LocalFree(ptr); } } aclGuard{ finalDacl };

            DWORD const setRc = SetNamedSecurityInfoW(
                const_cast<LPWSTR>(path.c_str()),
                SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                nullptr, nullptr, finalDacl, nullptr);
            if (setRc != ERROR_SUCCESS)
            {
                errorOut = L"Applying protected DENY DACL failed for " + path + Win32Message(setRc);
                return false;
            }

            AclGrantRecord rec;
            rec.path = path;
            rec.daclModified = true;
            rec.daclProtectedRestore = true;
            rec.wasDaclProtected = wasProtected;
            origExplicitBuf.resize(origExplicitDacl->AclSize);
            rec.origDaclBytes = std::move(origExplicitBuf);
            records.push_back(std::move(rec));
            return true;
        }

        bool ApplyLowIntegrityLabel(
            std::wstring const& path,
            PSID lowLabelSid,
            bool isDirectory,
            std::vector<AclGrantRecord>& records,
            std::wstring& errorOut)
        {
            PACL origSacl = nullptr;
            PSECURITY_DESCRIPTOR origSd = nullptr;
            DWORD const getRc = GetNamedSecurityInfoW(
                path.c_str(), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION,
                nullptr, nullptr, nullptr, &origSacl, &origSd);
            if (getRc != ERROR_SUCCESS)
            {
                errorOut = L"Reading mandatory integrity label failed for " + path + Win32Message(getRc);
                return false;
            }
            struct SdGuard { PSECURITY_DESCRIPTOR ptr; ~SdGuard() { if (ptr) LocalFree(ptr); } } sdGuard{ origSd };

            bool hadOrig = false;
            std::vector<BYTE> origBytes;
            if (origSacl != nullptr && origSacl->AceCount > 0 && origSacl->AclSize >= sizeof(ACL))
            {
                hadOrig = true;
                origBytes.resize(origSacl->AclSize);
                std::memcpy(origBytes.data(), origSacl, origSacl->AclSize);
            }

            DWORD const aclSize = static_cast<DWORD>(
                sizeof(ACL) + sizeof(SYSTEM_MANDATORY_LABEL_ACE) - sizeof(DWORD) + GetLengthSid(lowLabelSid));
            std::vector<BYTE> saclBuf(aclSize, 0);
            PACL lowSacl = reinterpret_cast<PACL>(saclBuf.data());
            if (!InitializeAcl(lowSacl, aclSize, ACL_REVISION))
            {
                errorOut = L"Initializing Low-IL SACL failed" + Win32Message(GetLastError());
                return false;
            }
            DWORD const inheritFlags = isDirectory ? (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) : 0;
            if (!AddMandatoryAce(lowSacl, ACL_REVISION, inheritFlags, SYSTEM_MANDATORY_LABEL_NO_WRITE_UP, lowLabelSid))
            {
                errorOut = L"Adding Low-IL mandatory ACE failed" + Win32Message(GetLastError());
                return false;
            }
            DWORD const setRc = SetNamedSecurityInfoW(
                const_cast<LPWSTR>(path.c_str()),
                SE_FILE_OBJECT,
                LABEL_SECURITY_INFORMATION,
                nullptr, nullptr, nullptr, lowSacl);
            if (setRc != ERROR_SUCCESS)
            {
                errorOut = L"Applying Low-IL mandatory label failed for " + path + Win32Message(setRc);
                return false;
            }

            AclGrantRecord rec;
            rec.path = path;
            rec.labelModified = true;
            rec.hadOrigSacl = hadOrig;
            rec.origSaclBytes = std::move(origBytes);
            records.push_back(std::move(rec));
            return true;
        }

        bool QueryTokenTelemetry(
            HANDLE processHandle,
            std::uint32_t& integrityRidOut,
            bool& isRestrictedOut,
            bool& isAppContainerOut,
            std::wstring& errorOut)
        {
            integrityRidOut = 0;
            isRestrictedOut = false;
            isAppContainerOut = false;

            HANDLE rawToken = nullptr;
            if (!OpenProcessToken(processHandle, TOKEN_QUERY, &rawToken))
            {
                errorOut = L"OpenProcessToken failed when inspecting child confinement" + Win32Message(GetLastError());
                return false;
            }
            UniqueHandle token(rawToken);

            isRestrictedOut = (IsTokenRestricted(token.value) != FALSE);

            DWORD isAc = 0;
            DWORD acLen = sizeof(isAc);
            if (GetTokenInformation(token.value, TokenIsAppContainer, &isAc, sizeof(isAc), &acLen))
            {
                isAppContainerOut = (isAc != 0);
            }

            DWORD ilLen = 0;
            GetTokenInformation(token.value, TokenIntegrityLevel, nullptr, 0, &ilLen);
            if (ilLen > 0)
            {
                std::vector<BYTE> ilBuf(ilLen);
                if (GetTokenInformation(token.value, TokenIntegrityLevel, ilBuf.data(), ilLen, &ilLen))
                {
                    auto const* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL const*>(ilBuf.data());
                    if (tml->Label.Sid && IsValidSid(tml->Label.Sid))
                    {
                        UCHAR const count = *GetSidSubAuthorityCount(tml->Label.Sid);
                        if (count > 0)
                        {
                            integrityRidOut = *GetSidSubAuthority(tml->Label.Sid, count - 1);
                        }
                    }
                }
            }
            return true;
        }

        // Quote one argument for CommandLineToArgvW's parsing rules. The kernel
        // builds the whole command line, so a path containing a space must not
        // silently split into two arguments.
        std::wstring QuoteArgument(std::wstring const& value)
        {
            if (!value.empty() && value.find_first_of(L" \t\"") == std::wstring::npos)
                return value;

            std::wstring out = L"\"";
            for (wchar_t const c : value)
            {
                if (c == L'"') out += L'\\';
                out += c;
            }
            out += L'"';
            return out;
        }
    }

    char const* ConfinementModeText(ConfinementMode mode) noexcept
    {
        switch (mode)
        {
        case ConfinementMode::None: return "None";
        case ConfinementMode::AppContainer: return "AppContainer";
        case ConfinementMode::RestrictedLowIntegrity: return "RestrictedLowIntegrity";
        }
        return "Unknown";
    }

    char const* ErrorText(Error error) noexcept
    {
        switch (error)
        {
        case Error::None: return "none";
        case Error::EmptyApplicationPath: return "empty application path";
        case Error::ApplicationNotFound: return "application not found";
        case Error::PipeFailed: return "pipe creation failed";
        case Error::JobCreateFailed: return "job object creation failed";
        case Error::AttributeListFailed: return "attribute list failed";
        case Error::CreateProcessFailed: return "process creation failed";
        case Error::JobAssignFailed: return "job assignment failed";
        case Error::ResumeFailed: return "thread resume failed";
        case Error::TimedOut: return "timed out";
        case Error::Cancelled: return "cancelled";
        case Error::CaptureFailed: return "stream capture failed";
        case Error::UnsafeWorkingDirectory: return "unsafe working directory";
        case Error::ConfinementSetupFailed: return "confinement setup failed";
        }
        return "unknown";
    }

    DirectorySafetyCheck ValidateExecutionDirectory(
        std::wstring const& directory,
        std::wstring const& confinedRoot)
    {
        DirectorySafetyCheck check;
        std::wstring canonicalExec;
        if (!InspectDirectoryNoReparse(directory, canonicalExec, check.diagnostic))
        {
            return check;
        }

        if (!confinedRoot.empty())
        {
            std::wstring canonicalRoot;
            if (!InspectDirectoryNoReparse(confinedRoot, canonicalRoot, check.diagnostic))
            {
                return check;
            }
            if (!IsSubpathOrEqual(canonicalRoot, canonicalExec))
            {
                check.diagnostic = L"Execution directory escapes the authorized project root boundary: " + canonicalExec;
                return check;
            }
            if (!CheckNoReparseInRelativeChain(canonicalRoot, canonicalExec, check.diagnostic))
            {
                return check;
            }
            // Also inspect the raw path if it is lexically nested under confinedRoot
            // so intermediate junctions that resolve back inside the root are rejected too.
            std::wstring cleanRawRoot = confinedRoot;
            while (cleanRawRoot.size() > 3 && (cleanRawRoot.back() == L'\\' || cleanRawRoot.back() == L'/'))
                cleanRawRoot.pop_back();
            std::wstring cleanRawExec = directory;
            while (cleanRawExec.size() > 3 && (cleanRawExec.back() == L'\\' || cleanRawExec.back() == L'/'))
                cleanRawExec.pop_back();
            if (IsSubpathOrEqual(cleanRawRoot, cleanRawExec) &&
                !CheckNoReparseInRelativeChain(cleanRawRoot, cleanRawExec, check.diagnostic))
            {
                return check;
            }
        }

        check.safe = true;
        check.canonicalPath = std::move(canonicalExec);
        return check;
    }

    struct Process::Impl
    {
        UniqueHandle process;
        UniqueHandle job;
        Limits limits;
        std::uint32_t processId{ 0 };
        std::atomic<bool> cancelRequested{ false };
        // The observed peak, shared between the wait loop and any direct
        // `activeProcessCount()` call. Atomic because a cancel may be issued from
        // another thread while the loop samples.
        std::atomic<std::size_t> peakProcesses{ 0 };
        std::uint32_t resumePreviousSuspendCount{ 0 };
        ConfinementMode confinementApplied{ ConfinementMode::None };
        std::uint32_t effectiveIntegrityRid{ 0 };
        bool isRestrictedToken{ false };
        bool isAppContainer{ false };
        ConfinementState confinement;
        bool completed{ false };
        Outcome result;
        StreamCapture out;
        StreamCapture err;
        std::thread stdinWriter;

        void ReleaseResources() noexcept
        {
            // Ownership has to hold on every path, including a caller that drops the
            // Process without waiting. Kill the job, then let the capture threads see
            // EOF, then join them: releasing the pipe handles while a thread is still
            // reading them is a use-after-close.
            if (job) TerminateJobObject(job.value, 1);
            if (process) WaitForSingleObject(process.value, 5000);
            if (stdinWriter.joinable()) stdinWriter.join();
            out.Join(std::chrono::milliseconds(1000));
            err.Join(std::chrono::milliseconds(1000));
            confinement.Cleanup();
        }
    };

    Process::Process(Process&& other) noexcept : impl_(std::exchange(other.impl_, nullptr)) {}

    Process& Process::operator=(Process&& other) noexcept
    {
        if (this != &other)
        {
            if (impl_)
            {
                impl_->ReleaseResources();
                delete impl_;
            }
            impl_ = std::exchange(other.impl_, nullptr);
        }
        return *this;
    }

    Process::~Process()
    {
        if (!impl_) return;
        impl_->ReleaseResources();
        delete impl_;
    }

    bool Process::valid() const noexcept { return impl_ != nullptr; }

    std::uint32_t Process::processId() const noexcept { return impl_ ? impl_->processId : 0; }

    std::size_t Process::activeProcessCount() const noexcept
    {
        if (!impl_ || !impl_->job) return 0;
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
        if (!QueryInformationJobObject(impl_->job.value, JobObjectBasicAccountingInformation,
                &accounting, sizeof(accounting), nullptr))
            return 0;
        auto const active = static_cast<std::size_t>(accounting.ActiveProcesses);
        // The peak is recorded here rather than only in the wait loop, because a
        // caller that observes the tree and then cancels would otherwise lose the
        // peak: cancel terminates the job immediately, and the first sample the
        // wait loop takes afterwards is already zero. An observer that reported a
        // count and then lost it would make the tree-size claim unverifiable at
        // exactly the moment it matters.
        impl_->peakProcesses.store(
            std::max(impl_->peakProcesses.load(std::memory_order_relaxed), active),
            std::memory_order_relaxed);
        return active;
    }

    void Process::cancel() noexcept
    {
        if (!impl_ || impl_->completed) return;
        impl_->cancelRequested.store(true, std::memory_order_release);
        // Terminate here rather than only flagging: `wait()` may be blocked in a
        // wait, and a cancel that takes effect only at the next poll interval is
        // not an immediate control. TerminateJobObject is idempotent and safe to
        // call concurrently with the wait.
        if (impl_->job) TerminateJobObject(impl_->job.value, 1);
    }

    Outcome Process::wait()
    {
        if (!impl_)
        {
            Outcome missing;
            missing.error = Error::CreateProcessFailed;
            missing.diagnostic = L"No process was created.";
            return missing;
        }

        Impl& state = *impl_;
        if (state.completed) return state.result;

        auto const started = std::chrono::steady_clock::now();
        auto const elapsed = [&started]
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
        };

        bool terminated = false;
        for (;;)
        {
            // Sampled every iteration rather than once at the end: the tree's peak
            // is unrecoverable after exit, and reporting only the final count
            // would understate ownership for exactly the shim case that needs it.
            activeProcessCount();

            if (state.cancelRequested.load(std::memory_order_acquire))
            {
                if (state.job) { TerminateJobObject(state.job.value, 1); terminated = true; }
                break;
            }

            auto const spent = elapsed();
            if (spent >= state.limits.wallClock)
            {
                if (state.job) { TerminateJobObject(state.job.value, 1); terminated = true; }
                state.result.timedOut = true;
                state.result.error = Error::TimedOut;
                break;
            }

            auto const remaining = state.limits.wallClock - spent;
            DWORD const slice = static_cast<DWORD>(
                std::clamp<std::chrono::milliseconds::rep>(remaining.count(), 1, 25));
            DWORD const observed = WaitForSingleObject(state.process.value, slice);
            if (observed == WAIT_OBJECT_0) break;
            if (observed == WAIT_FAILED)
            {
                state.result.error = Error::CreateProcessFailed;
                state.result.diagnostic = L"Waiting for the process failed" + Win32Message(GetLastError());
                state.completed = true;
                return state.result;
            }
        }

        // TerminateJobObject has already been issued when we get here by that
        // route, so this wait cannot outlast the kill.
        WaitForSingleObject(state.process.value, 5000);

        // ---- reap the remainder of the tree -------------------------------
        //
        // A root process can exit while processes it started are still running:
        // a launcher script exits after starting its runtime, a wrapper exits
        // after starting a helper. Leaving those behind would mean the "owned
        // tree" claim held only for the lifetime of the direct child, and §14
        // prototype 2 asks specifically for cleanup across the tree. So when the
        // root is gone and the job still accounts for members, the job is
        // terminated and the outcome records that it was — separately from a
        // caller cancel and separately from a timeout, because neither of those
        // happened.
        //
        // This is a deliberate contract, not a side effect: a Mayasaba-issued
        // process may not outlive the process Mayasaba launched. A caller that
        // wants a detached child must not get one through this kernel.
        if (!terminated)
        {
            std::size_t const survivors = activeProcessCount();
            if (survivors > 0)
            {
                if (state.job) TerminateJobObject(state.job.value, 1);
                state.result.reapedAfterExit = true;
                state.result.survivorsReaped = survivors;
            }
        }

        DWORD exitCode = 0;
        if (GetExitCodeProcess(state.process.value, &exitCode))
            state.result.exitCode = exitCode;

        // Closing our own copies of the write ends happened at launch, so the
        // reads end once the tree's copies close. Join before reading the
        // buffers: a buffer read from another thread is a data race. The join is
        // bounded, because a grandchild that outlived the terminated tree can
        // still hold the write end and must not extend the bound indefinitely.
        if (state.stdinWriter.joinable()) state.stdinWriter.join();
        state.out.Join(std::chrono::milliseconds(2000));
        state.err.Join(std::chrono::milliseconds(2000));

        state.result.standardOutput = std::move(state.out.bytes);
        state.result.standardError = std::move(state.err.bytes);
        state.result.outputTruncated = state.out.truncated || state.err.truncated;
        state.result.peakTreeProcesses = state.peakProcesses.load(std::memory_order_acquire);
        state.result.resumePreviousSuspendCount = state.resumePreviousSuspendCount;
        state.result.confinementApplied = state.confinementApplied;
        state.result.effectiveIntegrityRid = state.effectiveIntegrityRid;
        state.result.isRestrictedToken = state.isRestrictedToken;
        state.result.isAppContainer = state.isAppContainer;
        state.result.elapsed = elapsed();
        state.result.processId = state.processId;

        // Child and all job descendants are dead now; clean up ephemeral ACLs and
        // AppContainer profile immediately rather than waiting for ~Process().
        state.confinement.Cleanup();

        if (terminated)
        {
            state.result.terminated = true;
            if (state.cancelRequested.load(std::memory_order_acquire) && !state.result.timedOut)
            {
                state.result.cancelled = true;
                state.result.error = Error::Cancelled;
                state.result.diagnostic = L"The owned process tree was terminated by a controller cancel.";
            }
            else if (state.result.timedOut)
            {
                state.result.diagnostic = L"The owned process tree exceeded its wall-clock bound and was terminated.";
            }
        }
        else
        {
            state.result.exited = true;
            state.result.error = Error::None;
        }

        state.completed = true;
        return state.result;
    }

    Process Launch(Spec const& spec, Limits const& limits)
    {
        // Qualified: `Impl` is a private nested type, and friendship grants
        // access to it without putting its unqualified name in this scope.
        auto state = std::make_unique<Process::Impl>();
        state->limits = limits;

        auto fail = [&](Error error, std::wstring diagnostic)
        {
            state->confinement.Cleanup();
            Outcome outcome;
            outcome.error = error;
            outcome.diagnostic = std::move(diagnostic);
            state->result = std::move(outcome);
            state->completed = true;
            // Returning the Process keeps the diagnostic reachable through
            // wait(); `valid()` stays true so a caller can read the reason
            // rather than having to treat "invalid" as the only signal.
            Process process;
            process.impl_ = state.release();
            return process;
        };

        if (spec.requireConfinement && spec.confinementMode == ConfinementMode::None)
        {
            return fail(Error::ConfinementSetupFailed,
                L"Unconfined launch refused: execution confinement is mandatory for this operation.");
        }

        if (spec.applicationPath.empty())
            return fail(Error::EmptyApplicationPath, L"No application path was supplied.");

        if (spec.requireSafeWorkingDirectory || !spec.confinedRootDirectory.empty())
        {
            auto const dirCheck = ValidateExecutionDirectory(spec.workingDirectory, spec.confinedRootDirectory);
            if (!dirCheck.safe)
            {
                return fail(Error::UnsafeWorkingDirectory, dirCheck.diagnostic);
            }
        }

        // The image must exist before we build a command line around it: a
        // CreateProcess failure on a missing file and on a malformed command line
        // are different diagnoses, and only the first is a resolution problem.
        DWORD const attributes = GetFileAttributesW(spec.applicationPath.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            return fail(Error::ApplicationNotFound,
                L"The application path does not name an existing file: " + spec.applicationPath);
        }

        // ---- OS-level confinement boundary setup -------------------------
        std::wstring const localAppDataMayasaba = ResolveLocalAppDataMayasaba();
        std::wstring canonicalProtectedRoot;
        if (!spec.protectedCanonicalRoot.empty())
        {
            std::wstring err;
            if (!InspectDirectoryNoReparse(spec.protectedCanonicalRoot, canonicalProtectedRoot, err))
            {
                return fail(Error::ConfinementSetupFailed,
                    L"Protected canonical project root inspection failed: " + err);
            }
        }

        auto isProtectedPath = [&](std::wstring const& candidate) -> bool
        {
            if (candidate.empty()) return false;
            if (!localAppDataMayasaba.empty() &&
                (IsSubpathOrEqual(localAppDataMayasaba, candidate) ||
                 IsSubpathOrEqual(candidate, localAppDataMayasaba)))
            {
                return true;
            }
            if (!canonicalProtectedRoot.empty() &&
                (IsSubpathOrEqual(canonicalProtectedRoot, candidate) ||
                 IsSubpathOrEqual(candidate, canonicalProtectedRoot)))
            {
                return true;
            }
            return false;
        };

        UniqueHandle restrictedToken;
        SECURITY_CAPABILITIES securityCaps{};
        std::vector<std::vector<BYTE>> capabilitySidBuffers;
        std::vector<SID_AND_ATTRIBUTES> capabilityAttrs;
        bool useSecurityCapabilities = false;

        if (spec.confinementMode == ConfinementMode::AppContainer)
        {
            state->confinement.mode = ConfinementMode::AppContainer;
            static std::atomic<std::uint64_t> s_acSeq{ 1 };
            std::uint64_t const seq = s_acSeq.fetch_add(1, std::memory_order_relaxed);
            wchar_t profileName[64]{};
            swprintf_s(profileName, L"mayasaba.ac.%lu.%llu",
                static_cast<unsigned long>(GetCurrentProcessId()),
                static_cast<unsigned long long>(seq));

            PSID acSid = nullptr;
            HRESULT hr = CreateAppContainerProfile(
                profileName,
                L"Mayasaba Execution Sandbox",
                L"Mayasaba ephemeral AppContainer confinement",
                nullptr, 0, &acSid);
            if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
            {
                DeleteAppContainerProfile(profileName);
                hr = CreateAppContainerProfile(
                    profileName,
                    L"Mayasaba Execution Sandbox",
                    L"Mayasaba ephemeral AppContainer confinement",
                    nullptr, 0, &acSid);
            }
            if (FAILED(hr) || !acSid)
            {
                return fail(Error::ConfinementSetupFailed,
                    L"CreateAppContainerProfile failed" + Win32Message(static_cast<DWORD>(hr)));
            }
            state->confinement.appContainerProfileName = profileName;
            state->confinement.ownedSid = acSid;

            std::vector<std::wstring> canonForbidden;
            for (auto const& rawForb : spec.forbiddenPaths)
            {
                bool isDir = false;
                std::wstring const canon = CanonicalizeExistingPath(rawForb, isDir);
                if (!canon.empty()) canonForbidden.push_back(canon);
            }

            std::wstring aclErr;
            for (auto const& rawRead : spec.allowedReadRoots)
            {
                bool isDir = false;
                std::wstring const canon = CanonicalizeExistingPath(rawRead, isDir);
                if (canon.empty())
                    return fail(Error::ConfinementSetupFailed, L"Invalid or reparse-tainted allowedReadRoot: " + rawRead);
                if (isProtectedPath(canon))
                    return fail(Error::ConfinementSetupFailed, L"Refused ACL mutation on protected controller/project path: " + canon);
                if (!ApplyDaclEntryForSid(canon, acSid, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE,
                        GRANT_ACCESS, isDir, state->confinement.aclRecords, aclErr))
                {
                    return fail(Error::ConfinementSetupFailed, aclErr);
                }
            }

            for (auto const& rawWrite : spec.allowedWriteRoots)
            {
                bool isDir = false;
                std::wstring const canon = CanonicalizeExistingPath(rawWrite, isDir);
                if (canon.empty() || !isDir)
                    return fail(Error::ConfinementSetupFailed, L"Invalid or non-directory allowedWriteRoot: " + rawWrite);
                if (isProtectedPath(canon))
                    return fail(Error::ConfinementSetupFailed, L"Refused write grant on protected canonical/controller path: " + canon);
                if (!ApplyDaclEntryForSid(canon, acSid, FILE_ALL_ACCESS,
                        GRANT_ACCESS, true, state->confinement.aclRecords, aclErr))
                {
                    return fail(Error::ConfinementSetupFailed, aclErr);
                }
            }

            bool appIsDir = false;
            std::wstring const canonApp = CanonicalizeExistingPath(spec.applicationPath, appIsDir);
            if (!canonApp.empty() && !appIsDir && !IsSystemInstalledBinaryPath(canonApp) && !isProtectedPath(canonApp))
            {
                bool appForbidden = false;
                for (auto const& f : canonForbidden)
                {
                    if (IsSubpathOrEqual(f, canonApp)) { appForbidden = true; break; }
                }
                if (!appForbidden)
                {
                    if (!ApplyDaclEntryForSid(canonApp, acSid, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE,
                            GRANT_ACCESS, false, state->confinement.aclRecords, aclErr))
                    {
                        return fail(Error::ConfinementSetupFailed, aclErr);
                    }
                }
            }

            for (auto const& rawForb : spec.forbiddenPaths)
            {
                bool isDir = false;
                std::wstring const canon = CanonicalizeExistingPath(rawForb, isDir);
                if (canon.empty()) continue;
                // Never mutate ACLs on canonical project root or %LOCALAPPDATA%\Mayasaba.
                if (isProtectedPath(canon)) continue;
                if (!ApplyProtectedAppContainerDeny(canon, acSid, isDir, state->confinement.aclRecords, aclErr))
                {
                    return fail(Error::ConfinementSetupFailed, aclErr);
                }
            }

            if (spec.allowNetwork)
            {
                for (WELL_KNOWN_SID_TYPE const capType : {
                    WinCapabilityInternetClientSid,
                    WinCapabilityPrivateNetworkClientServerSid })
                {
                    DWORD sidSize = SECURITY_MAX_SID_SIZE;
                    std::vector<BYTE> buf(sidSize);
                    if (!CreateWellKnownSid(capType, nullptr, buf.data(), &sidSize))
                    {
                        return fail(Error::ConfinementSetupFailed,
                            L"Creating AppContainer network capability SID failed" + Win32Message(GetLastError()));
                    }
                    buf.resize(sidSize);
                    capabilitySidBuffers.push_back(std::move(buf));
                }
                for (auto& buf : capabilitySidBuffers)
                {
                    SID_AND_ATTRIBUTES cap{};
                    cap.Sid = buf.data();
                    cap.Attributes = SE_GROUP_ENABLED;
                    capabilityAttrs.push_back(cap);
                }
            }

            securityCaps.AppContainerSid = acSid;
            securityCaps.Capabilities = capabilityAttrs.empty() ? nullptr : capabilityAttrs.data();
            securityCaps.CapabilityCount = static_cast<DWORD>(capabilityAttrs.size());
            securityCaps.Reserved = 0;
            useSecurityCapabilities = true;
        }
        else if (spec.confinementMode == ConfinementMode::RestrictedLowIntegrity)
        {
            state->confinement.mode = ConfinementMode::RestrictedLowIntegrity;

            static std::atomic<std::uint64_t> s_restrictSeq{ 1 };
            std::uint64_t const seq = s_restrictSeq.fetch_add(1, std::memory_order_relaxed);
            SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
            PSID rawSandboxSid = nullptr;
            if (!AllocateAndInitializeSid(
                    &ntAuth,
                    4,
                    88,
                    GetCurrentProcessId(),
                    static_cast<DWORD>(seq >> 32),
                    static_cast<DWORD>(seq & 0xFFFFFFFFu),
                    0, 0, 0, 0,
                    &rawSandboxSid))
            {
                return fail(Error::ConfinementSetupFailed,
                    L"Allocating restricted sandbox SID failed" + Win32Message(GetLastError()));
            }
            state->confinement.ownedSid = rawSandboxSid;

            HANDLE rawSelfToken = nullptr;
            if (!OpenProcessToken(
                    GetCurrentProcess(),
                    TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY,
                    &rawSelfToken))
            {
                return fail(Error::ConfinementSetupFailed,
                    L"OpenProcessToken failed when preparing restricted token" + Win32Message(GetLastError()));
            }
            UniqueHandle selfToken(rawSelfToken);

            DWORD userBufLen = 0;
            GetTokenInformation(selfToken.value, TokenUser, nullptr, 0, &userBufLen);
            std::vector<BYTE> userBuf(userBufLen);
            if (userBufLen == 0 || !GetTokenInformation(selfToken.value, TokenUser, userBuf.data(), userBufLen, &userBufLen))
            {
                return fail(Error::ConfinementSetupFailed,
                    L"Reading TokenUser failed when preparing restricted token" + Win32Message(GetLastError()));
            }
            PSID userSid = reinterpret_cast<TOKEN_USER const*>(userBuf.data())->User.Sid;

            DWORD groupsBufLen = 0;
            GetTokenInformation(selfToken.value, TokenGroups, nullptr, 0, &groupsBufLen);
            std::vector<BYTE> groupsBuf(groupsBufLen);
            PSID logonSid = nullptr;
            if (groupsBufLen > 0 && GetTokenInformation(selfToken.value, TokenGroups, groupsBuf.data(), groupsBufLen, &groupsBufLen))
            {
                auto const* groups = reinterpret_cast<TOKEN_GROUPS const*>(groupsBuf.data());
                for (DWORD i = 0; i < groups->GroupCount; ++i)
                {
                    if ((groups->Groups[i].Attributes & SE_GROUP_LOGON_ID) != 0 &&
                        groups->Groups[i].Sid != nullptr &&
                        IsValidSid(groups->Groups[i].Sid))
                    {
                        logonSid = groups->Groups[i].Sid;
                        break;
                    }
                }
            }

            DWORD usersSidSize = SECURITY_MAX_SID_SIZE;
            std::vector<BYTE> usersSidBuf(usersSidSize);
            PSID usersSid = nullptr;
            if (CreateWellKnownSid(WinBuiltinUsersSid, nullptr, usersSidBuf.data(), &usersSidSize))
            {
                usersSid = usersSidBuf.data();
            }

            DWORD worldSidSize = SECURITY_MAX_SID_SIZE;
            std::vector<BYTE> worldSidBuf(worldSidSize);
            PSID worldSid = nullptr;
            if (CreateWellKnownSid(WinWorldSid, nullptr, worldSidBuf.data(), &worldSidSize))
            {
                worldSid = worldSidBuf.data();
            }

            std::vector<SID_AND_ATTRIBUTES> restrictSids;
            restrictSids.push_back(SID_AND_ATTRIBUTES{ userSid, 0 });
            restrictSids.push_back(SID_AND_ATTRIBUTES{ rawSandboxSid, 0 });
            if (logonSid != nullptr)
            {
                restrictSids.push_back(SID_AND_ATTRIBUTES{ logonSid, 0 });
            }
            if (usersSid != nullptr)
            {
                restrictSids.push_back(SID_AND_ATTRIBUTES{ usersSid, 0 });
            }
            if (worldSid != nullptr)
            {
                restrictSids.push_back(SID_AND_ATTRIBUTES{ worldSid, 0 });
            }

            HANDLE rawRestricted = nullptr;
            if (!CreateRestrictedToken(
                    selfToken.value,
                    DISABLE_MAX_PRIVILEGE | WRITE_RESTRICTED,
                    0, nullptr,
                    0, nullptr,
                    static_cast<DWORD>(restrictSids.size()), restrictSids.data(),
                    &rawRestricted))
            {
                return fail(Error::ConfinementSetupFailed,
                    L"CreateRestrictedToken failed" + Win32Message(GetLastError()));
            }
            restrictedToken.reset(rawRestricted);

            SID_IDENTIFIER_AUTHORITY mlAuth = SECURITY_MANDATORY_LABEL_AUTHORITY;
            PSID rawLowSid = nullptr;
            if (!AllocateAndInitializeSid(
                    &mlAuth, 1, SECURITY_MANDATORY_LOW_RID,
                    0, 0, 0, 0, 0, 0, 0, &rawLowSid))
            {
                return fail(Error::ConfinementSetupFailed,
                    L"Allocating Low Mandatory Integrity SID failed" + Win32Message(GetLastError()));
            }
            UniqueSid lowSid;
            lowSid.sid = rawLowSid;

            TOKEN_MANDATORY_LABEL tml{};
            tml.Label.Attributes = SE_GROUP_INTEGRITY;
            tml.Label.Sid = lowSid.sid;
            if (!SetTokenInformation(restrictedToken.value, TokenIntegrityLevel, &tml, sizeof(tml)))
            {
                return fail(Error::ConfinementSetupFailed,
                    L"Setting Low Mandatory Integrity level on restricted token failed" + Win32Message(GetLastError()));
            }

            std::wstring aclErr;
            for (auto const& rawWrite : spec.allowedWriteRoots)
            {
                bool isDir = false;
                std::wstring const canon = CanonicalizeExistingPath(rawWrite, isDir);
                if (canon.empty() || !isDir)
                {
                    return fail(Error::ConfinementSetupFailed,
                        L"Invalid or non-directory allowedWriteRoot: " + rawWrite);
                }
                if (isProtectedPath(canon))
                {
                    return fail(Error::ConfinementSetupFailed,
                        L"Refused write grant on protected canonical/controller path: " + canon);
                }
                if (!ApplyDaclEntryForSid(canon, rawSandboxSid, FILE_ALL_ACCESS,
                        GRANT_ACCESS, true, state->confinement.aclRecords, aclErr))
                {
                    return fail(Error::ConfinementSetupFailed, aclErr);
                }
                if (!ApplyLowIntegrityLabel(canon, lowSid.sid, true, state->confinement.aclRecords, aclErr))
                {
                    return fail(Error::ConfinementSetupFailed, aclErr);
                }
            }

            for (auto const& rawForb : spec.forbiddenPaths)
            {
                bool isDir = false;
                std::wstring const canon = CanonicalizeExistingPath(rawForb, isDir);
                if (canon.empty()) continue;
                if (isProtectedPath(canon)) continue;
                if (!ApplyDaclEntryForSid(canon, rawSandboxSid, FILE_ALL_ACCESS,
                        DENY_ACCESS, isDir, state->confinement.aclRecords, aclErr))
                {
                    return fail(Error::ConfinementSetupFailed, aclErr);
                }
            }
        }

        SECURITY_ATTRIBUTES inheritable{};
        inheritable.nLength = sizeof(inheritable);
        inheritable.bInheritHandle = TRUE;

        UniqueHandle childStdoutWrite, childStderrWrite, childStdoutRead, childStderrRead;

        HANDLE stdoutRead = nullptr, stdoutWrite = nullptr;
        if (!CreatePipe(&stdoutRead, &stdoutWrite, &inheritable, 0))
            return fail(Error::PipeFailed, L"Creating the standard output pipe failed" + Win32Message(GetLastError()));
        childStdoutRead.reset(stdoutRead);
        childStdoutWrite.reset(stdoutWrite);

        HANDLE stderrRead = nullptr, stderrWrite = nullptr;
        if (!CreatePipe(&stderrRead, &stderrWrite, &inheritable, 0))
            return fail(Error::PipeFailed, L"Creating the standard error pipe failed" + Win32Message(GetLastError()));
        childStderrRead.reset(stderrRead);
        childStderrWrite.reset(stderrWrite);

        // The read ends must not be inherited, or the child would hold a handle
        // that keeps its own output pipe open and the capture thread would never
        // see EOF.
        if (!SetHandleInformation(childStdoutRead.value, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(childStderrRead.value, HANDLE_FLAG_INHERIT, 0))
        {
            return fail(Error::PipeFailed, L"Restricting pipe inheritance failed" + Win32Message(GetLastError()));
        }

        UniqueHandle childStdinRead, childStdinWrite;
        HANDLE stdinHandle = nullptr;
        if (!spec.standardInput.empty())
        {
            HANDLE sr = nullptr, sw = nullptr;
            if (!CreatePipe(&sr, &sw, &inheritable, 0))
                return fail(Error::PipeFailed, L"Creating the standard input pipe failed" + Win32Message(GetLastError()));
            childStdinRead.reset(sr);
            childStdinWrite.reset(sw);
            if (!SetHandleInformation(childStdinWrite.value, HANDLE_FLAG_INHERIT, 0))
                return fail(Error::PipeFailed, L"Restricting standard input handle failed" + Win32Message(GetLastError()));
            stdinHandle = childStdinRead.value;
        }
        else
        {
            UniqueHandle nul(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, 0, nullptr));
            if (!nul)
                return fail(Error::PipeFailed, L"Opening the null device for standard input failed" + Win32Message(GetLastError()));
            childStdinRead = std::move(nul);
            stdinHandle = childStdinRead.value;
        }

        // ---- restricted handle inheritance & security capabilities --------
        //
        // Only these three handles cross into the child. `STARTUPINFOEX` with
        // PROC_THREAD_ATTRIBUTE_HANDLE_LIST is the restriction; setting
        // bInheritHandles alone would hand the child every inheritable handle in
        // the process, which on a WinUI process is a large and growing set.
        HANDLE const inherited[] = { stdinHandle, childStdoutWrite.value, childStderrWrite.value };
        DWORD const attrCount = useSecurityCapabilities ? 2 : 1;

        SIZE_T attributeBytes = 0;
        InitializeProcThreadAttributeList(nullptr, attrCount, 0, &attributeBytes);
        std::vector<unsigned char> attributeStorage(attributeBytes);
        auto* attributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeStorage.data());
        if (!InitializeProcThreadAttributeList(attributeList, attrCount, 0, &attributeBytes))
            return fail(Error::AttributeListFailed, L"Initializing the attribute list failed" + Win32Message(GetLastError()));

        struct AttributeListCloser
        {
            LPPROC_THREAD_ATTRIBUTE_LIST list;
            ~AttributeListCloser() { if (list) DeleteProcThreadAttributeList(list); }
        } attributeCloser{ attributeList };

        if (!UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                const_cast<HANDLE*>(inherited), sizeof(inherited), nullptr, nullptr))
        {
            return fail(Error::AttributeListFailed, L"Restricting handle inheritance failed" + Win32Message(GetLastError()));
        }

        if (useSecurityCapabilities)
        {
            if (!UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
                    &securityCaps, sizeof(securityCaps), nullptr, nullptr))
            {
                return fail(Error::ConfinementSetupFailed,
                    L"Applying AppContainer SECURITY_CAPABILITIES failed" + Win32Message(GetLastError()));
            }
        }

        // ---- job object --------------------------------------------------
        //
        // Created before the process so the child can be assigned while still
        // suspended. KILL_ON_JOB_CLOSE makes the job handle itself the ownership
        // token: when this module drops it, the tree dies, which is what "owned"
        // has to mean for a crash path that never runs a destructor.
        // A handle whose close is the ownership token: this is the value that
        // is passed to AssignProcessToJobObject, so it is held as a plain
        // HANDLE rather than through the unique wrapper's implicit conversion.
        UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
        if (!job)
            return fail(Error::JobCreateFailed, L"Creating the job object failed" + Win32Message(GetLastError()));
        HANDLE const jobHandle = job.value;

        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jobLimits{};
        jobLimits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(jobHandle, JobObjectExtendedLimitInformation, &jobLimits, sizeof(jobLimits)))
            return fail(Error::JobCreateFailed, L"Configuring the job object failed" + Win32Message(GetLastError()));

        if (spec.confinementMode != ConfinementMode::None)
        {
            JOBOBJECT_BASIC_UI_RESTRICTIONS uiLimits{};
            uiLimits.UIRestrictionsClass =
                JOB_OBJECT_UILIMIT_HANDLES |
                JOB_OBJECT_UILIMIT_READCLIPBOARD |
                JOB_OBJECT_UILIMIT_WRITECLIPBOARD |
                JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
                JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                JOB_OBJECT_UILIMIT_GLOBALATOMS |
                JOB_OBJECT_UILIMIT_EXITWINDOWS |
                JOB_OBJECT_UILIMIT_DESKTOP;
            if (!SetInformationJobObject(jobHandle, JobObjectBasicUIRestrictions, &uiLimits, sizeof(uiLimits)))
            {
                return fail(Error::ConfinementSetupFailed,
                    L"Configuring Job Object UI restrictions failed" + Win32Message(GetLastError()));
            }
        }

        // ---- command line and launch -------------------------------------
        std::wstring commandLine = QuoteArgument(spec.applicationPath);
        if (!spec.arguments.empty()) { commandLine += L' '; commandLine += spec.arguments; }
        std::vector<wchar_t> mutableCommandLine(commandLine.begin(), commandLine.end());
        mutableCommandLine.push_back(L'\0');

        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = stdinHandle;
        startup.StartupInfo.hStdOutput = childStdoutWrite.value;
        startup.StartupInfo.hStdError = childStderrWrite.value;
        startup.lpAttributeList = attributeList;

        PROCESS_INFORMATION info{};
        // CREATE_SUSPENDED is the whole ordering guarantee: the image is mapped
        // but no instruction runs, so it cannot act before it is in the job.
        // CREATE_NO_WINDOW keeps a console child from taking a console this
        // process does not own.
        DWORD const flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
        std::wstring const directory = spec.workingDirectory;
        BOOL created = FALSE;
        if (spec.confinementMode == ConfinementMode::RestrictedLowIntegrity)
        {
            created = CreateProcessAsUserW(
                restrictedToken.value,
                spec.applicationPath.c_str(),
                mutableCommandLine.data(),
                nullptr, nullptr,
                TRUE, flags, nullptr,
                directory.empty() ? nullptr : directory.c_str(),
                &startup.StartupInfo, &info);
        }
        else
        {
            created = CreateProcessW(
                spec.applicationPath.c_str(),
                mutableCommandLine.data(),
                nullptr, nullptr,
                TRUE, flags, nullptr,
                directory.empty() ? nullptr : directory.c_str(),
                &startup.StartupInfo, &info);
        }
        if (!created)
        {
            return fail(Error::CreateProcessFailed,
                L"Creating the process failed" + Win32Message(GetLastError()) + L" for " + spec.applicationPath);
        }

        UniqueHandle processHandle(info.hProcess);
        UniqueHandle threadHandle(info.hThread);
        state->process = std::move(processHandle);
        state->processId = info.dwProcessId;

        // The child holds the read end of stdin and write ends of stdout/stderr now.
        // Closing our copies immediately ensures EOF works cleanly on all pipes.
        childStdinRead = UniqueHandle{};
        childStdoutWrite = UniqueHandle{};
        childStderrWrite = UniqueHandle{};

        // ---- assignment, before any instruction runs ---------------------
        if (!AssignProcessToJobObject(jobHandle, static_cast<HANDLE>(state->process.value)))
        {
            DWORD const error = GetLastError();
            // Refuse the launch: a process we cannot supervise must not run.
            TerminateProcess(state->process.value, 1);
            WaitForSingleObject(state->process.value, 5000);
            childStdinWrite = UniqueHandle{};
            childStdoutRead = UniqueHandle{};
            childStderrRead = UniqueHandle{};
            return fail(Error::JobAssignFailed,
                L"Assigning the process to its job failed, so the launch was refused and the "
                L"suspended process was terminated" + Win32Message(error));
        }

        state->job = std::move(job);

        // ---- verify actual child token telemetry before resume -----------
        {
            std::wstring tokenErr;
            if (!QueryTokenTelemetry(
                    state->process.value,
                    state->effectiveIntegrityRid,
                    state->isRestrictedToken,
                    state->isAppContainer,
                    tokenErr))
            {
                TerminateJobObject(state->job.value, 1);
                WaitForSingleObject(state->process.value, 5000);
                childStdinWrite = UniqueHandle{};
                childStdoutRead = UniqueHandle{};
                childStderrRead = UniqueHandle{};
                return fail(Error::ConfinementSetupFailed, tokenErr);
            }
            if (spec.confinementMode == ConfinementMode::AppContainer && !state->isAppContainer)
            {
                TerminateJobObject(state->job.value, 1);
                WaitForSingleObject(state->process.value, 5000);
                childStdinWrite = UniqueHandle{};
                childStdoutRead = UniqueHandle{};
                childStderrRead = UniqueHandle{};
                return fail(Error::ConfinementSetupFailed,
                    L"Launched process token did not verify as an AppContainer.");
            }
            if (spec.confinementMode == ConfinementMode::RestrictedLowIntegrity &&
                (!state->isRestrictedToken || state->effectiveIntegrityRid != SECURITY_MANDATORY_LOW_RID))
            {
                TerminateJobObject(state->job.value, 1);
                WaitForSingleObject(state->process.value, 5000);
                childStdinWrite = UniqueHandle{};
                childStdoutRead = UniqueHandle{};
                childStderrRead = UniqueHandle{};
                return fail(Error::ConfinementSetupFailed,
                    L"Launched process token did not verify as Restricted + Low Mandatory Integrity.");
            }
            state->confinementApplied = spec.confinementMode;
        }

        // ---- resume ------------------------------------------------------
        //
        // ResumeThread returns the thread's *previous* suspend count. It must be
        // 1 here: a count of 0 would mean the process was never suspended and so
        // had been running since CreateProcessW returned, before it was in its
        // job. Recording it makes the ordering guarantee falsifiable instead of
        // a comment about the flags.
        DWORD const previousSuspendCount = ResumeThread(threadHandle.value);
        if (previousSuspendCount == static_cast<DWORD>(-1))
        {
            DWORD const error = GetLastError();
            TerminateJobObject(state->job.value, 1);
            WaitForSingleObject(state->process.value, 5000);
            childStdinWrite = UniqueHandle{};
            childStdoutRead = UniqueHandle{};
            childStderrRead = UniqueHandle{};
            return fail(Error::ResumeFailed, L"Resuming the process failed" + Win32Message(error));
        }
        state->resumePreviousSuspendCount = previousSuspendCount;

        // ---- capture -----------------------------------------------------
        state->out.maxBytes = limits.maxCaptureBytes;
        state->err.maxBytes = limits.maxCaptureBytes;
        state->out.Start(childStdoutRead.release());
        state->err.Start(childStderrRead.release());

        if (childStdinWrite)
        {
            HANDLE writeHandle = childStdinWrite.release();
            std::string payload = spec.standardInput;
            state->stdinWriter = std::thread([writeHandle, payload = std::move(payload)]() mutable
            {
                std::size_t offset = 0;
                while (offset < payload.size())
                {
                    DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(payload.size() - offset, 65536));
                    DWORD written = 0;
                    if (!WriteFile(writeHandle, payload.data() + offset, chunk, &written, nullptr) || written == 0)
                        break;
                    offset += written;
                }
                CloseHandle(writeHandle);
            });
        }

        Process process;
        process.impl_ = state.release();
        return process;
    }
}
