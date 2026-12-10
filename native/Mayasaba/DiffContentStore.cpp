// UXE-03 durable diff-content owner: managed, content-addressed, encrypted
// baseline/proposed bytes bound to immutable publication references.
//
// This translation unit is deliberately pch-free and Windows-facing: the bytes
// are protected with DPAPI in the current user's scope and the managed
// directory is restricted to that user, so the storage location is as
// protected as the content.

#include "DiffContentStore.h"
#include "NativeIds.h"
#include "Sha256Hex.h"

#include <windows.h>
#include <aclapi.h>
#include <dpapi.h>
#include <wincrypt.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace mayasaba::diffcontent
{
    namespace
    {
        namespace fs = std::filesystem;

        // ------------------------------------------------------------------
        // Text and path helpers.
        // ------------------------------------------------------------------
        std::wstring Utf8ToWide(std::string const& input)
        {
            if (input.empty()) return {};
            int const needed = MultiByteToWideChar(CP_UTF8, 0, input.data(),
                static_cast<int>(input.size()), nullptr, 0);
            if (needed <= 0) throw std::runtime_error("A recorded path is not valid UTF-8.");
            std::wstring out(static_cast<std::size_t>(needed), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()),
                out.data(), needed);
            return out;
        }

        std::string ToLowerAscii(std::string value)
        {
            for (char& c : value)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return value;
        }

        bool NormalizeRelativePath(std::string const& raw, std::string& out)
        {
            if (raw.empty()) return false;
            std::string s = raw;
            for (char& c : s) if (c == '\\') c = '/';
            if (s.find('\0') != std::string::npos) return false;
            if (s.size() >= 2 && s[1] == ':') return false; // drive-relative or absolute
            if (s.front() == '/') return false;              // root-relative or UNC

            std::string result;
            std::size_t start = 0;
            while (true)
            {
                std::size_t const end = s.find('/', start);
                std::string const part = s.substr(start, end == std::string::npos
                    ? std::string::npos : end - start);
                if (part.empty() || part == "." || part == "..") return false;
                if (part.find(':') != std::string::npos) return false; // alternate data stream
                for (unsigned char c : part)
                {
                    if (c < 32 || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*')
                        return false;
                }
                if (!result.empty()) result.push_back('/');
                result += part;
                if (end == std::string::npos) break;
                start = end + 1;
            }
            out = std::move(result);
            return !out.empty();
        }

        // ------------------------------------------------------------------
        // UTC timestamps in the same fixed-width form SQLite writes, so a
        // stored expiry can be compared lexicographically.
        // ------------------------------------------------------------------
        std::string FormatUtc(std::chrono::system_clock::time_point tp)
        {
            using namespace std::chrono;
            auto const ms = duration_cast<milliseconds>(tp.time_since_epoch());
            std::time_t const seconds = system_clock::to_time_t(tp);
            std::tm tm{};
            gmtime_s(&tm, &seconds);
            char buffer[40]{};
            std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                static_cast<int>(ms.count() % 1000));
            return buffer;
        }

        std::string NowUtc()
        {
            return FormatUtc(std::chrono::system_clock::now());
        }

        std::optional<std::chrono::system_clock::time_point> ParseUtc(std::string const& text)
        {
            int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0, ms = 0;
            int const fields = sscanf_s(text.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d.%3dZ",
                &y, &mo, &d, &h, &mi, &se, &ms);
            if (fields < 6) return std::nullopt;
            if (fields < 7) ms = 0;
            std::tm tm{};
            tm.tm_year = y - 1900;
            tm.tm_mon = mo - 1;
            tm.tm_mday = d;
            tm.tm_hour = h;
            tm.tm_min = mi;
            tm.tm_sec = se;
            std::time_t const seconds = _mkgmtime(&tm);
            if (seconds == static_cast<std::time_t>(-1)) return std::nullopt;
            return std::chrono::system_clock::from_time_t(seconds) + std::chrono::milliseconds(ms);
        }

        std::string OffsetUtc(std::string const& base, std::uint64_t hours)
        {
            auto const parsed = ParseUtc(base);
            if (!parsed) return {};
            return FormatUtc(*parsed + std::chrono::hours(static_cast<std::int64_t>(hours)));
        }

        // ------------------------------------------------------------------
        // Native LZNT1 compression, resolved from ntdll at run time so no new
        // import library is required. Absence of the API is not a failure:
        // the blob is then stored uncompressed, still encrypted.
        // ------------------------------------------------------------------
        using RtlGetCompressionWorkSpaceSizeFn = ULONG(NTAPI*)(USHORT, PULONG, PULONG);
        using RtlCompressBufferFn = ULONG(NTAPI*)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, ULONG, PULONG, PVOID);
        using RtlDecompressBufferFn = ULONG(NTAPI*)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, PULONG);

        struct CompressionApis
        {
            RtlGetCompressionWorkSpaceSizeFn workspaceSize{};
            RtlCompressBufferFn compress{};
            RtlDecompressBufferFn decompress{};
        };

        CompressionApis const& Compression()
        {
            static CompressionApis const apis = [] {
                CompressionApis a;
                HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
                if (!ntdll) ntdll = LoadLibraryW(L"ntdll.dll");
                if (ntdll)
                {
                    a.workspaceSize = reinterpret_cast<RtlGetCompressionWorkSpaceSizeFn>(
                        GetProcAddress(ntdll, "RtlGetCompressionWorkSpaceSize"));
                    a.compress = reinterpret_cast<RtlCompressBufferFn>(
                        GetProcAddress(ntdll, "RtlCompressBuffer"));
                    a.decompress = reinterpret_cast<RtlDecompressBufferFn>(
                        GetProcAddress(ntdll, "RtlDecompressBuffer"));
                }
                return a;
            }();
            return apis;
        }

        constexpr USHORT kLznt1 = 2;
        constexpr USHORT kEngineMaximum = 0x0100;

        std::optional<std::string> CompressBytes(std::string const& plain)
        {
            if (plain.empty()) return std::nullopt;
            auto const& apis = Compression();
            if (!apis.workspaceSize || !apis.compress) return std::nullopt;
            ULONG workspaceSize = 0;
            ULONG fragmentWorkspaceSize = 0; // for RtlCompressChunks; not used here
            if (apis.workspaceSize(kLznt1 | kEngineMaximum, &workspaceSize, &fragmentWorkspaceSize) != 0)
                return std::nullopt;
            std::vector<unsigned char> workspace(workspaceSize);
            std::string out(plain.size() + plain.size() / 8 + 4096, '\0');
            ULONG finalSize = 0;
            ULONG const rc = apis.compress(
                kLznt1 | kEngineMaximum,
                reinterpret_cast<PUCHAR>(const_cast<char*>(plain.data())),
                static_cast<ULONG>(plain.size()),
                reinterpret_cast<PUCHAR>(out.data()),
                static_cast<ULONG>(out.size()),
                4096, // uncompressed chunk size, as the compression API expects
                &finalSize, workspace.data());
            if (rc != 0 || finalSize == 0 || finalSize >= plain.size()) return std::nullopt;
            out.resize(finalSize);
            return out;
        }

        std::optional<std::string> DecompressBytes(std::string const& compressed, std::size_t plainSize)
        {
            if (plainSize == 0) return std::string{};
            auto const& apis = Compression();
            if (!apis.decompress) return std::nullopt;
            std::string out(plainSize, '\0');
            ULONG finalSize = 0;
            ULONG const rc = apis.decompress(
                kLznt1,
                reinterpret_cast<PUCHAR>(out.data()), static_cast<ULONG>(out.size()),
                reinterpret_cast<PUCHAR>(const_cast<char*>(compressed.data())),
                static_cast<ULONG>(compressed.size()), &finalSize);
            if (rc != 0 || finalSize != plainSize) return std::nullopt;
            return out;
        }

        // ------------------------------------------------------------------
        // DPAPI, current-user scope. The entropy binds a blob to its project,
        // so bytes cannot be decrypted through another project's context.
        // ------------------------------------------------------------------
        std::string EntropyFor(std::string const& projectId)
        {
            return "Mayasaba.DiffContent.v1|" + projectId;
        }

        std::optional<std::string> ProtectForUser(std::string const& plaintext, std::string const& projectId)
        {
            std::string const entropyText = EntropyFor(projectId);
            DATA_BLOB in{};
            in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));
            in.cbData = static_cast<DWORD>(plaintext.size());
            DATA_BLOB entropy{};
            entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(entropyText.data()));
            entropy.cbData = static_cast<DWORD>(entropyText.size());
            DATA_BLOB out{};
            if (!CryptProtectData(&in, L"Mayasaba diff content", &entropy, nullptr, nullptr,
                CRYPTPROTECT_UI_FORBIDDEN, &out))
            {
                return std::nullopt;
            }
            std::string result(reinterpret_cast<char const*>(out.pbData), out.cbData);
            LocalFree(out.pbData);
            return result;
        }

        std::optional<std::string> UnprotectForUser(std::string const& ciphertext, std::string const& projectId)
        {
            std::string const entropyText = EntropyFor(projectId);
            DATA_BLOB in{};
            in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(ciphertext.data()));
            in.cbData = static_cast<DWORD>(ciphertext.size());
            DATA_BLOB entropy{};
            entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(entropyText.data()));
            entropy.cbData = static_cast<DWORD>(entropyText.size());
            DATA_BLOB out{};
            if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr,
                CRYPTPROTECT_UI_FORBIDDEN, &out))
            {
                return std::nullopt;
            }
            std::string result(reinterpret_cast<char const*>(out.pbData), out.cbData);
            LocalFree(out.pbData);
            return result;
        }

        // ------------------------------------------------------------------
        // Managed directory protection: only the current user and SYSTEM get
        // access, and inheritance is severed so a permissive parent cannot
        // widen it later.
        // ------------------------------------------------------------------
        // The \\?\ form removes the MAX_PATH limit. A managed blob's temporary
        // sibling name can exceed 260 characters even when the final blob path
        // fits, and CreateFileW then reports ERROR_PATH_NOT_FOUND (measured).
        // The prefix disables normalization, so callers must pass an absolute,
        // already-normalized path - every path here is built from the store
        // root and canonical components.
        std::wstring LongPath(fs::path const& path)
        {
            // The prefix disables normalization, so the path must already use
            // native separators: a path built with '/' ('a' / "b/c") is refused
            // by the object manager once prefixed.
            fs::path preferred = path;
            preferred.make_preferred();
            std::wstring text = preferred.wstring();
            if (text.rfind(L"\\\\?\\", 0) == 0) return text;
            if (text.size() >= 2 && text[1] == L':' &&
                ((text[0] >= L'A' && text[0] <= L'Z') || (text[0] >= L'a' && text[0] <= L'z')))
            {
                return L"\\\\?\\" + text;
            }
            if (text.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + text.substr(2);
            return text;
        }

        bool EnsureUserOnlyDirectory(fs::path const& dir, std::string& errorEn)
        {
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (ec)
            {
                errorEn = "The managed diff-content directory could not be created (" + ec.message() + ").";
                return false;
            }

            HANDLE token = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
            {
                errorEn = "The current user token could not be opened to protect diff content.";
                return false;
            }
            DWORD needed = 0;
            GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
            std::vector<unsigned char> buffer(needed);
            bool const tokenRead = needed != 0 &&
                GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed);
            CloseHandle(token);
            if (!tokenRead)
            {
                errorEn = "The current user identity could not be read to protect diff content.";
                return false;
            }
            auto* const userSid = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;

            std::vector<EXPLICIT_ACCESSW> entries;
            EXPLICIT_ACCESSW userEntry{};
            userEntry.grfAccessPermissions = GENERIC_ALL;
            userEntry.grfAccessMode = SET_ACCESS;
            userEntry.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
            userEntry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
            userEntry.Trustee.TrusteeType = TRUSTEE_IS_USER;
            userEntry.Trustee.ptstrName = reinterpret_cast<LPWSTR>(userSid);
            entries.push_back(userEntry);

            // SYSTEM keeps access so service-invoked backup and recovery can
            // read what the user's protection still owns.
            BYTE systemSid[SECURITY_MAX_SID_SIZE]{};
            DWORD systemSize = sizeof(systemSid);
            if (CreateWellKnownSid(WinLocalSystemSid, nullptr, systemSid, &systemSize))
            {
                EXPLICIT_ACCESSW systemEntry{};
                systemEntry.grfAccessPermissions = GENERIC_ALL;
                systemEntry.grfAccessMode = SET_ACCESS;
                systemEntry.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
                systemEntry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
                systemEntry.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
                systemEntry.Trustee.ptstrName = reinterpret_cast<LPWSTR>(systemSid);
                entries.push_back(systemEntry);
            }

            PACL acl = nullptr;
            DWORD const aclRc = SetEntriesInAclW(static_cast<ULONG>(entries.size()), entries.data(), nullptr, &acl);
            if (aclRc != ERROR_SUCCESS)
            {
                errorEn = "The diff-content access list could not be built (Win32 " +
                          std::to_string(aclRc) + ").";
                return false;
            }
            std::wstring const path = dir.wstring();
            DWORD const setRc = SetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                nullptr, nullptr, acl, nullptr);
            LocalFree(acl);
            if (setRc != ERROR_SUCCESS)
            {
                errorEn = "The diff-content directory could not be restricted to the current user (Win32 " +
                          std::to_string(setRc) + ").";
                return false;
            }
            // A restriction that locks the current user out is a defect, not a
            // success: verify access through the same handle type the writer
            // will need before reporting the directory as prepared.
            HANDLE probe = CreateFileW(LongPath(path).c_str(), FILE_LIST_DIRECTORY | FILE_ADD_FILE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                       FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (probe == INVALID_HANDLE_VALUE)
            {
                errorEn = "The managed diff-content directory is not accessible to the current user "
                          "after restriction (Win32 " + std::to_string(GetLastError()) + ").";
                return false;
            }
            CloseHandle(probe);
            return true;
        }

        // ------------------------------------------------------------------
        // Blob file format: magic, flags, sizes, the plaintext digest, then the
        // DPAPI ciphertext. The digest in the header lets a mismatch be found
        // before decryption and again after it.
        // ------------------------------------------------------------------
        constexpr char kBlobMagic[8] = { 'M', 'D', 'F', 'C', '0', '0', '0', '1' };
        constexpr std::size_t kHeaderSize = 8 + 4 + 8 + 8 + 64;
        constexpr std::uint32_t kFlagCompressed = 1;

        void AppendU32(std::string& out, std::uint32_t value)
        {
            for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
        }
        void AppendU64(std::string& out, std::uint64_t value)
        {
            for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
        }
        std::uint32_t ReadU32(std::string_view in, std::size_t offset)
        {
            std::uint32_t value = 0;
            for (int i = 0; i < 4; ++i)
                value |= static_cast<std::uint32_t>(static_cast<unsigned char>(in[offset + i])) << (8 * i);
            return value;
        }
        std::uint64_t ReadU64(std::string_view in, std::size_t offset)
        {
            std::uint64_t value = 0;
            for (int i = 0; i < 8; ++i)
                value |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[offset + i])) << (8 * i);
            return value;
        }

        std::string SafeToken(std::string const& value)
        {
            std::string out;
            for (char c : value)
            {
                bool const safe = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                                  (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
                out.push_back(safe ? c : '_');
            }
            if (out.size() > 80) out.resize(80);
            return out;
        }

        struct BlobRead
        {
            enum class Kind { Ok, Missing, Failed };
            Kind kind{ Kind::Failed };
            std::string plaintext;
            std::string reasonEn;
        };

        BlobRead ReadBlob(fs::path const& path, std::string const& expectedHash,
                          std::uint64_t expectedSize, std::string const& projectId)
        {
            BlobRead result;
            std::ifstream file(LongPath(path).c_str(), std::ios::binary);
            if (!file.is_open())
            {
                std::error_code ec;
                bool const present = fs::exists(path, ec);
                if (!ec && !present)
                {
                    result.kind = BlobRead::Kind::Missing;
                    result.reasonEn = "The managed diff-content blob is no longer present.";
                }
                else
                {
                    result.reasonEn = "The managed diff-content blob could not be opened.";
                }
                return result;
            }
            std::ostringstream stream;
            stream << file.rdbuf();
            std::string const raw = stream.str();
            if (raw.size() < kHeaderSize || raw.compare(0, 8, kBlobMagic, 8) != 0)
            {
                result.reasonEn = "The managed diff-content blob has an unrecognised format.";
                return result;
            }
            std::string_view const view(raw);
            std::uint32_t const flags = ReadU32(view, 8);
            std::uint64_t const plainSize = ReadU64(view, 12);
            std::uint64_t const payloadSize = ReadU64(view, 20);
            std::string const storedHash(raw.substr(28, 64));
            if (storedHash != expectedHash)
            {
                result.reasonEn = "The stored diff-content identity does not match the recorded reference.";
                return result;
            }
            if (expectedSize != 0 && plainSize != expectedSize)
            {
                result.reasonEn = "The stored diff-content size does not match the recorded reference.";
                return result;
            }
            if (kHeaderSize + payloadSize != raw.size())
            {
                result.reasonEn = "The managed diff-content blob is truncated or has trailing bytes.";
                return result;
            }

            auto const payload = UnprotectForUser(raw.substr(kHeaderSize), projectId);
            if (!payload)
            {
                result.reasonEn = "The managed diff-content blob could not be decrypted for the current user.";
                return result;
            }
            std::optional<std::string> plain;
            if ((flags & kFlagCompressed) != 0)
            {
                plain = DecompressBytes(*payload, static_cast<std::size_t>(plainSize));
                if (!plain)
                {
                    result.reasonEn = "The managed diff-content blob could not be decompressed.";
                    return result;
                }
            }
            else
            {
                plain = *payload;
            }
            if (plain->size() != plainSize)
            {
                result.reasonEn = "The decrypted diff-content size does not match its header.";
                return result;
            }
            auto const digest = Sha256Hex(*plain);
            if (!digest || *digest != expectedHash)
            {
                result.reasonEn = "The decrypted diff-content bytes do not match their recorded digest.";
                return result;
            }
            result.kind = BlobRead::Kind::Ok;
            result.plaintext = std::move(*plain);
            return result;
        }

        bool WriteAllBytes(fs::path const& path, std::string const& bytes, std::string& errorEn)
        {
            // CreateFileW rather than std::ofstream: it reports the real Win32
            // cause instead of a mapped errno, and it handles long paths.
            HANDLE file = CreateFileW(LongPath(path).c_str(), GENERIC_WRITE, 0, nullptr,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE)
            {
                errorEn = "A managed diff-content file could not be created (Win32 " +
                          std::to_string(GetLastError()) + ").";
                return false;
            }
            DWORD written = 0;
            bool const wrote = bytes.size() <= 0xFFFFFFFFull &&
                WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                written == bytes.size();
            CloseHandle(file);
            if (!wrote)
            {
                errorEn = "A managed diff-content file could not be written completely (Win32 " +
                          std::to_string(GetLastError()) + ").";
                DeleteFileW(LongPath(path).c_str());
                return false;
            }
            return true;
        }

        bool StoreBlob(Storage& storage, std::string const& projectId, std::string const& contentHash,
                       std::string const& plaintext, std::string const& operationToken,
                       Storage::DiffContentBlobRecord& outBlob, std::string& errorEn)
        {
            fs::path const path = DiffContentStore::BlobPath(storage, projectId, contentHash);
            if (!EnsureUserOnlyDirectory(path.parent_path(), errorEn)) return false;

            std::uint32_t flags = 0;
            std::string payload = plaintext;
            std::string compressionName = "NONE";
            if (auto const compressed = CompressBytes(plaintext);
                compressed && compressed->size() < plaintext.size())
            {
                payload = *compressed;
                flags |= kFlagCompressed;
                compressionName = "LZNT1";
            }

            auto const protectedPayload = ProtectForUser(payload, projectId);
            if (!protectedPayload)
            {
                errorEn = "The diff content could not be encrypted for the current user; nothing was stored.";
                return false;
            }

            std::string fileBytes;
            fileBytes.append(kBlobMagic, 8);
            AppendU32(fileBytes, flags);
            AppendU64(fileBytes, plaintext.size());
            AppendU64(fileBytes, protectedPayload->size());
            fileBytes.append(contentHash);
            fileBytes.append(*protectedPayload);

            // Projected growth is admitted before a byte is copied, and the
            // reservation stays outstanding until the written blob has verified
            // itself, so a concurrent capacity scan cannot count the same bytes
            // twice and a failed verification can release the reservation.
            storage.ReserveManagedBytes(fileBytes.size());
            fs::path temp = path;
            temp += L".tmp-" + Utf8ToWide(SafeToken(operationToken));
            bool written = false;
            try
            {
                written = WriteAllBytes(temp, fileBytes, errorEn);
                if (written && !MoveFileExW(LongPath(temp).c_str(), LongPath(path).c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                {
                    errorEn = "The managed diff-content blob could not be moved into place (Win32 " +
                              std::to_string(GetLastError()) + ").";
                    written = false;
                }
            }
            catch (...)
            {
                DeleteFileW(LongPath(temp).c_str());
                storage.ReleaseManagedReservation(fileBytes.size());
                throw;
            }
            if (!written)
            {
                DeleteFileW(LongPath(temp).c_str());
                storage.ReleaseManagedReservation(fileBytes.size());
                return false;
            }

            BlobRead const verification = ReadBlob(path, contentHash, plaintext.size(), projectId);
            if (verification.kind != BlobRead::Kind::Ok || verification.plaintext != plaintext)
            {
                DeleteFileW(LongPath(path).c_str());
                storage.ReleaseManagedReservation(fileBytes.size());
                errorEn = "The stored diff-content blob failed its own digest verification; no reference was recorded.";
                return false;
            }
            storage.CommitManagedReservation(fileBytes.size());

            outBlob.projectId = projectId;
            outBlob.contentHash = contentHash;
            {
                // Stored as UTF-8 so it round-trips through Utf8ToWide on every
                // read, independent of the process's ANSI code page.
                auto const utf8 = path.u8string();
                outBlob.storedPath.assign(reinterpret_cast<char const*>(utf8.data()), utf8.size());
            }
            outBlob.plaintextSize = plaintext.size();
            outBlob.storedSize = fileBytes.size();
            outBlob.compression = compressionName;
            outBlob.encryption = "DPAPI_USER";
            outBlob.lastVerifiedAtUtc = NowUtc();
            return true;
        }

        std::string StateLimitation(DiffContentStatus status)
        {
            switch (status)
            {
            case DiffContentStatus::SensitiveExcluded:
                return "This path can hold credentials or key material, so its content was excluded by policy.";
            case DiffContentStatus::BinaryUnsupported:
                return "The file contains binary data; only its metadata is recorded.";
            case DiffContentStatus::SizeLimit:
                return "The file or publication exceeds the declared diff-content size limit, so this revision was not stored.";
            case DiffContentStatus::MetadataOnly:
                return "Only metadata was retained for this revision; no text is stored.";
            case DiffContentStatus::IntegrityFailed:
                return "The bytes did not match their recorded digest, so they were not treated as content.";
            case DiffContentStatus::Expired:
                return "The retention period for this diff content ended.";
            case DiffContentStatus::Missing:
                return "The exact content for this revision is not available.";
            case DiffContentStatus::Temporary:
                return "This content is available only for the bounded inspection window.";
            case DiffContentStatus::Available:
                return {};
            }
            return "The exact content for this revision is not available.";
        }
    }

    char const* DiffRetentionPolicyText(DiffRetentionPolicy policy) noexcept
    {
        switch (policy)
        {
        case DiffRetentionPolicy::BoundedDurable: return "BOUNDED_DURABLE";
        case DiffRetentionPolicy::TemporaryInspection: return "TEMPORARY_INSPECTION";
        case DiffRetentionPolicy::MetadataOnly: return "METADATA_ONLY";
        }
        return "BOUNDED_DURABLE";
    }

    bool ParseDiffRetentionPolicy(std::string const& text, DiffRetentionPolicy& out) noexcept
    {
        if (text == "BOUNDED_DURABLE") { out = DiffRetentionPolicy::BoundedDurable; return true; }
        if (text == "TEMPORARY_INSPECTION") { out = DiffRetentionPolicy::TemporaryInspection; return true; }
        if (text == "METADATA_ONLY") { out = DiffRetentionPolicy::MetadataOnly; return true; }
        return false;
    }

    char const* DiffReferenceRoleText(DiffReferenceRole role) noexcept
    {
        return role == DiffReferenceRole::Baseline ? "BASELINE" : "PROPOSED";
    }

    char const* DiffReferenceRoleText(std::string const& role) noexcept
    {
        if (role == "BASELINE") return "BASELINE";
        if (role == "PROPOSED") return "PROPOSED";
        return "PROPOSED";
    }

    char const* DiffContentStatusText(DiffContentStatus status) noexcept
    {
        switch (status)
        {
        case DiffContentStatus::Available: return "AVAILABLE";
        case DiffContentStatus::Temporary: return "TEMPORARY";
        case DiffContentStatus::MetadataOnly: return "METADATA_ONLY";
        case DiffContentStatus::SensitiveExcluded: return "SENSITIVE_EXCLUDED";
        case DiffContentStatus::BinaryUnsupported: return "BINARY_UNSUPPORTED";
        case DiffContentStatus::SizeLimit: return "SIZE_LIMIT";
        case DiffContentStatus::Expired: return "EXPIRED";
        case DiffContentStatus::Missing: return "MISSING";
        case DiffContentStatus::IntegrityFailed: return "INTEGRITY_FAILED";
        }
        return "MISSING";
    }

    DiffContentLimits DiffContentStore::DefaultLimits()
    {
        DiffContentLimits limits;
        limits.maxFileBytes = kMaxFileBytes;
        limits.maxPublicationBytes = kMaxPublicationBytes;
        limits.maxProjectBytes = kMaxProjectBytes;
        limits.maxGlobalBytes = kMaxGlobalBytes;
        return limits;
    }

    bool DiffContentStore::IsValidProjectId(std::string const& projectId)
    {
        if (projectId.empty() || projectId.size() > 64) return false;
        if (projectId == "." || projectId == "..") return false;
        for (unsigned char c : projectId)
        {
            bool const safe = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                              (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.';
            if (!safe) return false;
        }
        return true;
    }

    bool DiffContentStore::IsValidContentHash(std::string const& contentHash)
    {
        if (contentHash.size() != 64) return false;
        for (char c : contentHash)
        {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        }
        return true;
    }

    fs::path DiffContentStore::BlobRoot(Storage& storage, std::string const& projectId)
    {
        if (!IsValidProjectId(projectId))
            throw std::runtime_error("A project identity must be a safe single path component to locate diff content.");
        return storage.ManagedAttachmentRoot() / L"diff-content" / Utf8ToWide(projectId);
    }

    fs::path DiffContentStore::BlobPath(Storage& storage, std::string const& projectId,
                                       std::string const& contentHash)
    {
        if (!IsValidContentHash(contentHash))
            throw std::runtime_error("A diff-content identity must be a lowercase SHA-256 hex digest.");
        std::wstring const hash = Utf8ToWide(contentHash);
        return BlobRoot(storage, projectId) / hash.substr(0, 2) / (hash + L".dcz");
    }

    void DiffContentStore::SetProjectPolicy(Storage& storage, std::string const& projectId,
                                            DiffRetentionPolicy policy)
    {
        storage.SetDiffContentPolicy(projectId, DiffRetentionPolicyText(policy));
    }

    DiffRetentionPolicy DiffContentStore::ProjectPolicy(Storage& storage, std::string const& projectId)
    {
        std::string const stored = storage.DiffContentPolicy(projectId);
        if (stored.empty()) return DiffRetentionPolicy::BoundedDurable;
        DiffRetentionPolicy policy{};
        if (!ParseDiffRetentionPolicy(stored, policy))
        {
            // An unreadable policy is not a licence to keep content: the least
            // permissive mode is the only safe interpretation.
            return DiffRetentionPolicy::MetadataOnly;
        }
        return policy;
    }

    bool DiffContentStore::IsSensitivePath(std::string const& relativePath)
    {
        std::string path = relativePath;
        for (char& c : path) if (c == '\\') c = '/';
        std::string const lower = ToLowerAscii(path);
        auto const slash = lower.find_last_of('/');
        std::string const name = slash == std::string::npos ? lower : lower.substr(slash + 1);

        if (lower.rfind(".ssh/", 0) == 0 || lower.find("/.ssh/") != std::string::npos) return true;
        if (lower.rfind(".gnupg/", 0) == 0 || lower.find("/.gnupg/") != std::string::npos) return true;

        if (name == ".env" || name.rfind(".env.", 0) == 0) return true;

        static char const* const kNames[] = {
            "id_rsa", "id_dsa", "id_ecdsa", "id_ed25519",
            "credentials", "credentials.json", "secrets", "secrets.json", "secrets.yaml", "secrets.yml",
            ".npmrc", ".netrc", ".pgpass", ".git-credentials", "wp-config.php",
            "keystore", "master.key",
        };
        for (auto const* candidate : kNames)
        {
            if (name == candidate) return true;
        }

        static char const* const kExtensions[] = {
            ".pem", ".key", ".pfx", ".p12", ".jks", ".keystore", ".ppk", ".kdbx",
        };
        for (auto const* extension : kExtensions)
        {
            std::string const ext(extension);
            if (name.size() > ext.size() && name.compare(name.size() - ext.size(), ext.size(), ext) == 0)
                return true;
        }
        return false;
    }

    bool DiffContentStore::LooksBinary(std::string const& bytes)
    {
        std::size_t const limit = (std::min)(bytes.size(), static_cast<std::size_t>(4096));
        for (std::size_t i = 0; i < limit; ++i)
        {
            if (bytes[i] == '\0') return true;
        }
        return false;
    }

    DiffCaptureOutcome DiffContentStore::Capture(Storage& storage, DiffCaptureRequest const& request)
    {
        DiffCaptureOutcome outcome;
        outcome.publicationId = request.publicationId;
        outcome.operationId = request.operationId.empty()
            ? ("diff-capture:" + request.publicationId)
            : request.operationId;

        if (!IsValidProjectId(request.projectId))
        {
            outcome.reasonEn = "The project identity is not a safe single path component, so no diff content was captured.";
            return outcome;
        }
        if (request.publicationId.empty())
        {
            outcome.reasonEn = "A publication identity is required to bind captured diff content.";
            return outcome;
        }

        // The project's stored policy is authoritative once it exists. An
        // unrecognised stored value refuses the capture instead of falling back.
        DiffRetentionPolicy policy = request.policy;
        {
            std::string const stored = storage.DiffContentPolicy(request.projectId);
            if (!stored.empty() && !ParseDiffRetentionPolicy(stored, policy))
            {
                outcome.reasonEn = "The project's stored diff-content policy is not recognised, so nothing was captured.";
                return outcome;
            }
        }
        std::string const capturedAt = request.capturedAtUtc.empty() ? NowUtc() : request.capturedAtUtc;
        std::string retentionClass = "DURABLE";
        std::string expiresAt;
        if (policy == DiffRetentionPolicy::MetadataOnly)
        {
            retentionClass = "METADATA_ONLY";
        }
        else if (policy == DiffRetentionPolicy::TemporaryInspection)
        {
            retentionClass = "TEMPORARY";
            expiresAt = OffsetUtc(capturedAt, kTemporaryRetentionHours);
        }
        else
        {
            expiresAt = OffsetUtc(capturedAt, kDurableRetentionDays * 24);
        }
        bool const protectedContent = request.pendingApproval || request.activePublication ||
                                      request.unresolvedRecovery || request.acceptanceEvidence;

        Storage::DiffContentCaptureRecord operation;
        try
        {
            operation = storage.BeginDiffContentCapture(outcome.operationId, request.publicationId,
                                                        request.projectId);
        }
        catch (std::exception const& ex)
        {
            outcome.reasonEn = ex.what();
            return outcome;
        }
        if (operation.state == "COMMITTED")
        {
            outcome.committed = true;
            outcome.alreadyCommitted = true;
            outcome.reasonEn = "Diff content for this capture identity was already committed; nothing was written again.";
            return outcome;
        }
        if (operation.state == "FAILED")
        {
            outcome.reasonEn = operation.reasonEn.empty()
                ? "This capture identity previously failed and cannot succeed unchanged."
                : operation.reasonEn;
            return outcome;
        }

        DiffContentLimits const limits = request.limits;
        std::uint64_t publicationBytes = 0;
        std::uint64_t projectBytes = storage.DiffContentProjectBytes(request.projectId);
        std::uint64_t globalBytes = storage.DiffContentGlobalBytes();

        std::vector<Storage::DiffContentBlobRecord> blobs;
        std::vector<Storage::DiffContentReferenceRecord> references;
        // Content stored earlier in this same capture has no committed row yet,
        // so it is tracked here as well; otherwise two files with identical bytes
        // would each reserve and account for the same copy.
        std::vector<std::string> storedInThisCapture;

        auto addReference = [&](std::string const& relativePath, DiffReferenceRole role,
                                DiffContentStatus status, std::string const& hash, std::uint64_t size,
                                std::string const& identity, std::string const& revision,
                                std::string const& limitation) {
            Storage::DiffContentReferenceRecord ref;
            ref.refId = NewUuid();
            ref.publicationId = request.publicationId;
            ref.projectId = request.projectId;
            ref.taskId = request.taskId;
            ref.attemptId = request.attemptId;
            ref.cliId = request.cliId;
            ref.relativePath = relativePath;
            ref.fileIdentity = identity;
            ref.revision = revision;
            ref.role = DiffReferenceRoleText(role);
            ref.contentHash = hash;
            ref.contentSize = size;
            ref.retentionClass = retentionClass;
            ref.state = DiffContentStatusText(status);
            ref.limitationEn = limitation;
            ref.expiresAtUtc = (status == DiffContentStatus::Available || status == DiffContentStatus::Temporary)
                ? expiresAt : std::string{};
            ref.protectedContent = protectedContent;
            references.push_back(std::move(ref));
        };

        try
        {
            for (auto const& file : request.files)
            {
                DiffCaptureFileOutcome fileOutcome;
                fileOutcome.relativePath = file.relativePath;

                std::string normalized;
                if (!NormalizeRelativePath(file.relativePath, normalized))
                {
                    fileOutcome.limitationEn = "The path is not a safe project-relative path, so it was not captured.";
                    outcome.files.push_back(std::move(fileOutcome));
                    continue;
                }
                bool const sensitive = IsSensitivePath(normalized);

            for (DiffReferenceRole const role : { DiffReferenceRole::Baseline, DiffReferenceRole::Proposed })
            {
                std::optional<std::string> const& bytes =
                    role == DiffReferenceRole::Baseline ? file.baselineBytes : file.proposedBytes;
                if (!bytes) continue; // no revision on this side (added or deleted file)

                std::string const& expected =
                    role == DiffReferenceRole::Baseline ? file.baselineSha256 : file.proposedSha256;
                std::string const& identity =
                    role == DiffReferenceRole::Baseline ? file.baselineIdentity : file.proposedIdentity;
                std::string const& revision =
                    role == DiffReferenceRole::Baseline ? file.baselineRevision : file.proposedRevision;

                DiffContentStatus status = DiffContentStatus::Missing;
                std::string hash;
                std::string limitation;
                bool deduplicated = false;

                auto const actual = Sha256Hex(*bytes);
                if (sensitive)
                {
                    // No digest and no size are recorded for excluded material:
                    // even a hash of a low-entropy secret is a leak worth not
                    // keeping. The path and the reason are enough.
                    status = DiffContentStatus::SensitiveExcluded;
                    limitation = StateLimitation(status);
                }
                else if (LooksBinary(*bytes))
                {
                    status = DiffContentStatus::BinaryUnsupported;
                    hash = actual.value_or(expected);
                    limitation = StateLimitation(status);
                }
                else if (!actual)
                {
                    status = DiffContentStatus::IntegrityFailed;
                    limitation = "The revision content could not be hashed, so it was not stored.";
                }
                else if (!expected.empty() && *actual != expected)
                {
                    status = DiffContentStatus::IntegrityFailed;
                    limitation = "The supplied digest does not match the exact bytes, so nothing was stored.";
                }
                else if (limits.maxFileBytes != 0 && bytes->size() > limits.maxFileBytes)
                {
                    status = DiffContentStatus::SizeLimit;
                    hash = *actual;
                    limitation = StateLimitation(status);
                }
                else if (policy == DiffRetentionPolicy::MetadataOnly)
                {
                    status = DiffContentStatus::MetadataOnly;
                    hash = *actual;
                    limitation = StateLimitation(status);
                }
                else if (limits.maxPublicationBytes != 0 &&
                         publicationBytes + bytes->size() > limits.maxPublicationBytes)
                {
                    status = DiffContentStatus::SizeLimit;
                    hash = *actual;
                    limitation = StateLimitation(status);
                }
                else
                {
                    hash = *actual;
                    auto const existing = storage.GetDiffContentBlob(request.projectId, hash);
                    std::error_code existsEc;
                    bool const reused = (existing.has_value() &&
                        fs::exists(fs::path(Utf8ToWide(existing->storedPath)), existsEc) && !existsEc) ||
                        std::find(storedInThisCapture.begin(), storedInThisCapture.end(), hash) !=
                            storedInThisCapture.end();
                    if (reused)
                    {
                        deduplicated = true;
                        status = policy == DiffRetentionPolicy::TemporaryInspection
                            ? DiffContentStatus::Temporary : DiffContentStatus::Available;
                        outcome.deduplicatedBytes += bytes->size();
                    }
                    else if (limits.maxProjectBytes != 0 &&
                             projectBytes + bytes->size() > limits.maxProjectBytes)
                    {
                        status = DiffContentStatus::SizeLimit;
                        limitation = StateLimitation(status);
                    }
                    else if (limits.maxGlobalBytes != 0 &&
                             globalBytes + bytes->size() > limits.maxGlobalBytes)
                    {
                        status = DiffContentStatus::SizeLimit;
                        limitation = StateLimitation(status);
                    }
                    else
                    {
                        Storage::DiffContentBlobRecord blob;
                        std::string storeError;
                        if (!StoreBlob(storage, request.projectId, hash, *bytes, outcome.operationId,
                                blob, storeError))
                        {
                            status = DiffContentStatus::IntegrityFailed;
                            limitation = storeError;
                        }
                        else
                        {
                            projectBytes += bytes->size();
                            globalBytes += bytes->size();
                            outcome.storedBytes += blob.storedSize;
                            storedInThisCapture.push_back(hash);
                            blobs.push_back(std::move(blob));
                            status = policy == DiffRetentionPolicy::TemporaryInspection
                                ? DiffContentStatus::Temporary : DiffContentStatus::Available;
                        }
                    }
                }

                publicationBytes += bytes->size();
                if (role == DiffReferenceRole::Baseline)
                {
                    fileOutcome.baselineStatus = status;
                    fileOutcome.baselineDeduplicated = deduplicated;
                }
                else
                {
                    fileOutcome.proposedStatus = status;
                    fileOutcome.proposedDeduplicated = deduplicated;
                }
                if (!limitation.empty())
                {
                    if (!fileOutcome.limitationEn.empty()) fileOutcome.limitationEn += " ";
                    fileOutcome.limitationEn += limitation;
                }
                addReference(normalized, role, status, hash,
                              status == DiffContentStatus::SensitiveExcluded ? 0 : bytes->size(),
                              identity, revision, limitation);
            }
            outcome.files.push_back(std::move(fileOutcome));
            }
        }
        catch (std::exception const& ex)
        {
            // A read or a managed-write admission failed part-way. Nothing is
            // committed and the operation stays PENDING, so a retry with the
            // same identity resumes from the verified content-addressed blobs.
            outcome.reasonEn = ex.what();
            return outcome;
        }

        try
        {
            storage.CommitDiffContentCapture(outcome.operationId, blobs, references);
            outcome.committed = true;
            outcome.reasonEn = "Diff content references committed for this publication.";
        }
        catch (Storage::DiffContentConflict const& ex)
        {
            // Deterministic: no retry with this identity can succeed. It is
            // recorded as FAILED so it is not retried forever, and the exact
            // reason is preserved.
            outcome.reasonEn = ex.what();
            try
            {
                storage.FailDiffContentCapture(outcome.operationId, ex.what());
            }
            catch (...)
            {
                // The store itself may be quarantined; the original refusal is
                // what the caller must see.
            }
        }
        catch (std::exception const& ex)
        {
            // Transient: the operation stays PENDING (or UNKNOWN) so a retry
            // with the same identity can complete it from the verified blobs.
            outcome.reasonEn = ex.what();
        }
        return outcome;
    }

    DiffContentBytes DiffContentStore::Read(Storage& storage, std::string const& refId)
    {
        DiffContentBytes result;
        auto const ref = storage.GetDiffContentReference(refId);
        if (!ref)
        {
            result.status = DiffContentStatus::Missing;
            result.limitationEn = "No diff-content reference with that identity exists.";
            return result;
        }
        result.contentHash = ref->contentHash;

        if (ref->retentionClass == "METADATA_ONLY" || ref->state == "METADATA_ONLY")
        {
            result.status = DiffContentStatus::MetadataOnly;
            result.limitationEn = ref->limitationEn.empty()
                ? StateLimitation(result.status) : ref->limitationEn;
            return result;
        }
        if (ref->state == "SENSITIVE_EXCLUDED") { result.status = DiffContentStatus::SensitiveExcluded; result.limitationEn = ref->limitationEn; return result; }
        if (ref->state == "BINARY_UNSUPPORTED") { result.status = DiffContentStatus::BinaryUnsupported; result.limitationEn = ref->limitationEn; return result; }
        if (ref->state == "SIZE_LIMIT") { result.status = DiffContentStatus::SizeLimit; result.limitationEn = ref->limitationEn; return result; }
        if (ref->state == "INTEGRITY_FAILED") { result.status = DiffContentStatus::IntegrityFailed; result.limitationEn = ref->limitationEn; return result; }
        if (ref->contentHash.empty())
        {
            result.status = DiffContentStatus::Missing;
            result.limitationEn = "This reference recorded no content.";
            return result;
        }
        if (!ref->protectedContent && !ref->expiresAtUtc.empty() && ref->expiresAtUtc <= NowUtc())
        {
            // Protected content stays readable past its retention window: a
            // pending approval, active publication, unresolved recovery or
            // current acceptance evidence still depends on it.
            result.status = DiffContentStatus::Expired;
            result.limitationEn = StateLimitation(result.status);
            return result;
        }

        auto const blob = storage.GetDiffContentBlob(ref->projectId, ref->contentHash);
        if (!blob)
        {
            result.status = DiffContentStatus::Missing;
            result.limitationEn = "The managed diff-content record is no longer present.";
            return result;
        }
        BlobRead read = ReadBlob(fs::path(Utf8ToWide(blob->storedPath)), ref->contentHash,
                                ref->contentSize, ref->projectId);
        if (read.kind == BlobRead::Kind::Missing)
        {
            result.status = DiffContentStatus::Missing;
            result.limitationEn = read.reasonEn;
        }
        else if (read.kind != BlobRead::Kind::Ok)
        {
            result.status = DiffContentStatus::IntegrityFailed;
            result.limitationEn = read.reasonEn;
        }
        else
        {
            result.status = ref->retentionClass == "TEMPORARY"
                ? DiffContentStatus::Temporary : DiffContentStatus::Available;
            result.bytes = std::move(read.plaintext);
        }
        return result;
    }

    DiffContentBytes DiffContentStore::ReadFromFallback(Storage& storage, std::string const& refId,
                                                        fs::path const& fallbackRoot)
    {
        auto const policy = [&] {
            auto const ref = storage.GetDiffContentReference(refId);
            return ref ? ProjectPolicy(storage, ref->projectId) : DiffRetentionPolicy::MetadataOnly;
        }();
        if (policy == DiffRetentionPolicy::MetadataOnly)
        {
            DiffContentBytes result;
            result.status = DiffContentStatus::MetadataOnly;
            result.limitationEn = "The project's diff-content policy is metadata-only, so no content may be read.";
            return result;
        }

        DiffContentBytes managed = Read(storage, refId);
        if (managed.bytes) return managed;

        auto const ref = storage.GetDiffContentReference(refId);
        if (!ref)
        {
            managed.status = DiffContentStatus::Missing;
            managed.limitationEn = "No diff-content reference with that identity exists.";
            return managed;
        }
        std::string normalized;
        if (!NormalizeRelativePath(ref->relativePath, normalized))
        {
            managed.status = DiffContentStatus::Missing;
            managed.limitationEn = "The recorded path is not a safe project-relative path, so no fallback was read.";
            return managed;
        }

        fs::path const candidate = fallbackRoot / Utf8ToWide(normalized);
        std::ifstream file(LongPath(candidate).c_str(), std::ios::binary);
        if (!file.is_open())
        {
            managed.status = DiffContentStatus::Missing;
            managed.limitationEn = "The durable copy is unavailable and no fallback file exists.";
            return managed;
        }
        std::ostringstream stream;
        stream << file.rdbuf();
        std::string const bytes = stream.str();
        auto const digest = Sha256Hex(bytes);
        if (!digest || *digest != ref->contentHash ||
            (ref->contentSize != 0 && bytes.size() != ref->contentSize))
        {
            // Substituting different current content for the recorded revision is
            // exactly what this layer refuses to do.
            managed.status = DiffContentStatus::Missing;
            managed.limitationEn = "The fallback content does not match the recorded hash and size, so it was not used.";
            return managed;
        }
        DiffContentBytes result;
        result.status = DiffContentStatus::Temporary;
        result.limitationEn = "Read from the fallback location because the exact recorded hash matched; it is not a durable copy.";
        result.bytes = bytes;
        result.contentHash = *digest;
        return result;
    }

    DiffInspection DiffContentStore::Inspect(Storage& storage, std::string const& projectId,
                                             std::string const& publicationId)
    {
        DiffInspection inspection;
        inspection.projectId = projectId;
        inspection.publicationId = publicationId;
        inspection.policyText = DiffRetentionPolicyText(ProjectPolicy(storage, projectId));

        auto const references = storage.LoadDiffContentReferences(projectId, publicationId);
        for (auto const& ref : references)
        {
            DiffInspectionEntry entry;
            entry.refId = ref.refId;
            entry.publicationId = ref.publicationId;
            entry.relativePath = ref.relativePath;
            entry.role = ref.role;
            entry.contentHash = ref.contentHash;
            entry.retentionClass = ref.retentionClass;
            entry.state = ref.state;
            entry.limitationEn = ref.limitationEn;
            entry.contentSize = ref.contentSize;
            entry.protectedContent = ref.protectedContent;
            if (auto const blob = storage.GetDiffContentBlob(ref.projectId, ref.contentHash))
                entry.storedPath = blob->storedPath;

            // Reads are verified before anything is presented; the bytes are then
            // discarded because inspection is a projection, not a content view.
            DiffContentBytes const content = Read(storage, ref.refId);
            entry.state = DiffContentStatusText(content.status);
            entry.limitationEn = content.limitationEn;
            entry.contentPresent = content.bytes.has_value();
            inspection.entries.push_back(std::move(entry));
        }
        inspection.messageEn = references.empty()
            ? "No diff-content references are recorded for this publication."
            : "Diff-content references are listed with their verified availability.";
        return inspection;
    }

    DiffReclaimOutcome DiffContentStore::Reclaim(Storage& storage, std::string const& projectId, bool dryRun,
                                                 DiffContentLimits limits)
    {
        DiffReclaimOutcome outcome;
        outcome.dryRun = dryRun;
        auto const storageOutcome = storage.ReclaimDiffContent(projectId, dryRun);
        outcome.removedBlobs = storageOutcome.removedBlobs;
        outcome.removedBytes = storageOutcome.removedBytes;
        outcome.retainedBlobs = storageOutcome.retainedBlobs;
        outcome.reasonEn = storageOutcome.reasonEn;

        DiffContentLimits const effective = limits.maxProjectBytes != 0 ? limits : DefaultLimits();
        outcome.overProjectLimit = storage.DiffContentProjectBytes(projectId) > effective.maxProjectBytes;
        if (outcome.overProjectLimit && !dryRun)
        {
            outcome.reasonEn += " The project is over its declared diff-content limit; content that a pending approval, "
                                "active publication, unresolved recovery or current acceptance evidence needs is still retained.";
        }
        return outcome;
    }

    DiffMigrationOutcome DiffContentStore::MigrateHistoricalPublications(Storage& storage,
                                                                         std::string const& projectId)
    {
        DiffMigrationOutcome outcome;
        auto const journals = projectId.empty()
            ? storage.LoadAllPublicationJournals()
            : storage.LoadPublicationJournals(projectId);

        for (auto const& journal : journals)
        {
            auto const existing = storage.LoadDiffContentReferences(journal.projectId, journal.publicationId);
            if (!existing.empty())
            {
                ++outcome.alreadyMigrated;
                continue;
            }

            std::string const operationId = "diff-migrate:" + journal.publicationId;
            Storage::DiffContentReferenceRecord ref;
            ref.refId = NewUuid();
            ref.publicationId = journal.publicationId;
            ref.projectId = journal.projectId;
            ref.taskId = journal.taskId;
            ref.attemptId = journal.attemptId;
            ref.role = "PROPOSED";
            ref.relativePath = "";
            ref.retentionClass = "METADATA_ONLY";
            ref.state = "METADATA_ONLY";
            ref.revision = Sha256Hex(journal.payloadJson).value_or(std::string{});
            ref.limitationEn =
                "This publication predates durable diff content; only recorded hashes and metadata were retained. "
                "No baseline or proposed text is shown and current workspace content is never substituted. "
                "Capture the content again from a verified source if an exact diff is required.";

            try
            {
                auto const operation = storage.BeginDiffContentCapture(operationId, journal.publicationId,
                                                                       journal.projectId);
                if (operation.state == "COMMITTED")
                {
                    ++outcome.alreadyMigrated;
                    continue;
                }
                storage.CommitDiffContentCapture(operationId, {}, { ref });
                ++outcome.migrated;
            }
            catch (std::exception const& ex)
            {
                ++outcome.failed;
                if (outcome.reasonEn.empty()) outcome.reasonEn = ex.what();
            }
        }
        return outcome;
    }
}
