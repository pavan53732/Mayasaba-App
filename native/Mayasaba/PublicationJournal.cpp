#include "PublicationJournal.h"

#include "CanonicalJson.h"
#include "NativeIds.h"
#include "Sha256Hex.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <system_error>
#include <unordered_map>

namespace mayasaba::publication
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

        struct DiskFileObservation
        {
            bool exists{ false };
            bool isReparseOrUnsafe{ false };
            bool readOk{ false };
            std::string sha256;
            std::uint64_t byteSize{ 0 };
            std::int64_t lastWriteTimeTicks{ 0 };
            std::string fileIdentity;
            std::string errorEn;
        };

        DiskFileObservation ObserveDiskFile(fs::path const& root, std::string_view rawRelPath)
        {
            DiskFileObservation obs;
            std::string normRel;
            std::string err;
            if (!evidence::EvidenceEngine::ValidateRelativePath(rawRelPath, normRel, err))
            {
                obs.isReparseOrUnsafe = true;
                obs.errorEn = err;
                return obs;
            }

            fs::path resolved;
            if (!evidence::EvidenceEngine::CheckSafeWorkspacePath(root, normRel, resolved, err))
            {
                obs.isReparseOrUnsafe = true;
                obs.errorEn = err;
                return obs;
            }

#ifdef _WIN32
            DWORD attrs = GetFileAttributesW(resolved.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES)
            {
                DWORD gle = GetLastError();
                if (gle == ERROR_FILE_NOT_FOUND || gle == ERROR_PATH_NOT_FOUND)
                {
                    obs.exists = false;
                    obs.readOk = true;
                    return obs;
                }
                obs.errorEn = "Could not query file attributes (Win32 " + std::to_string(gle) + ").";
                return obs;
            }
            if (attrs & FILE_ATTRIBUTE_DIRECTORY)
            {
                obs.isReparseOrUnsafe = true;
                obs.errorEn = "Target path is a directory, not a file.";
                return obs;
            }
            if (attrs & FILE_ATTRIBUTE_REPARSE_POINT)
            {
                obs.isReparseOrUnsafe = true;
                obs.errorEn = "Target file is a reparse point.";
                return obs;
            }

            UniqueWinHandle handle(CreateFileW(
                resolved.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr));
            if (handle.value == INVALID_HANDLE_VALUE)
            {
                obs.errorEn = "Failed to open file for inspection (Win32 " + std::to_string(GetLastError()) + ").";
                return obs;
            }

            BY_HANDLE_FILE_INFORMATION basic{};
            if (!GetFileInformationByHandle(handle.value, &basic))
            {
                obs.errorEn = "GetFileInformationByHandle failed.";
                return obs;
            }
            if (basic.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
            {
                obs.isReparseOrUnsafe = true;
                obs.errorEn = "Target changed to directory or reparse point.";
                return obs;
            }

            LARGE_INTEGER sz{};
            if (!GetFileSizeEx(handle.value, &sz) || sz.QuadPart < 0)
            {
                obs.errorEn = "GetFileSizeEx failed.";
                return obs;
            }
            obs.byteSize = static_cast<std::uint64_t>(sz.QuadPart);

            ULARGE_INTEGER ft{};
            ft.LowPart = basic.ftLastWriteTime.dwLowDateTime;
            ft.HighPart = basic.ftLastWriteTime.dwHighDateTime;
            obs.lastWriteTimeTicks = static_cast<std::int64_t>(ft.QuadPart);

            FILE_ID_INFO idInfo{};
            if (GetFileInformationByHandleEx(handle.value, FileIdInfo, &idInfo, sizeof(idInfo)))
            {
                std::ostringstream oss;
                oss << std::hex << idInfo.VolumeSerialNumber << ":";
                for (unsigned char b : idInfo.FileId.Identifier)
                    oss << std::setw(2) << std::setfill('0') << static_cast<unsigned>(b);
                obs.fileIdentity = oss.str();
            }
            else
            {
                std::ostringstream oss;
                oss << std::hex << basic.dwVolumeSerialNumber << ":"
                    << basic.nFileIndexHigh << ":" << basic.nFileIndexLow;
                obs.fileIdentity = oss.str();
            }
#else
            std::error_code ec;
            if (!fs::exists(resolved, ec))
            {
                obs.exists = false;
                obs.readOk = true;
                return obs;
            }
            obs.byteSize = fs::file_size(resolved, ec);
#endif

            auto digest = mayasaba::Sha256HexFile(resolved);
            if (!digest.has_value())
            {
                obs.errorEn = "Failed to compute SHA-256 for " + normRel + ".";
                return obs;
            }

            obs.exists = true;
            obs.readOk = true;
            obs.sha256 = *digest;
            return obs;
        }

        bool WriteAllBytesAtomicReplace(fs::path const& targetPath,
                                        std::string_view bytes,
                                        std::string_view tempSuffix,
                                        std::string& errorEn)
        {
            errorEn.clear();
            std::error_code ec;
            fs::path parent = targetPath.parent_path();
            if (!parent.empty())
            {
                fs::create_directories(parent, ec);
                if (ec)
                {
                    errorEn = "Failed to create parent directories: " + ec.message();
                    return false;
                }
            }

            fs::path tempPath = targetPath;
            tempPath += evidence::Utf8ToPath(tempSuffix);

#ifdef _WIN32
            {
                UniqueWinHandle hTmp(CreateFileW(
                    tempPath.c_str(),
                    GENERIC_WRITE,
                    0,
                    nullptr,
                    CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL,
                    nullptr));
                if (hTmp.value == INVALID_HANDLE_VALUE)
                {
                    errorEn = "Failed to create temp file " + evidence::PathToUtf8(tempPath) +
                              " (Win32 " + std::to_string(GetLastError()) + ").";
                    return false;
                }

                std::size_t offset = 0;
                while (offset < bytes.size())
                {
                    DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1u << 20));
                    DWORD written = 0;
                    if (!WriteFile(hTmp.value, bytes.data() + offset, chunk, &written, nullptr) || written != chunk)
                    {
                        errorEn = "WriteFile failed on temp file (Win32 " + std::to_string(GetLastError()) + ").";
                        return false;
                    }
                    offset += written;
                }
                if (!FlushFileBuffers(hTmp.value))
                {
                    errorEn = "FlushFileBuffers failed (Win32 " + std::to_string(GetLastError()) + ").";
                    return false;
                }
            }

            if (!MoveFileExW(tempPath.c_str(), targetPath.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            {
                DWORD gle = GetLastError();
                std::error_code rmEc;
                fs::remove(tempPath, rmEc);
                errorEn = "Atomic replace failed for " + evidence::PathToUtf8(targetPath) +
                          " (Win32 " + std::to_string(gle) + ").";
                return false;
            }
            return true;
#else
            std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
            {
                errorEn = "Failed to create temp file.";
                return false;
            }
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            out.flush();
            out.close();
            fs::rename(tempPath, targetPath, ec);
            if (ec)
            {
                errorEn = "Rename failed: " + ec.message();
                return false;
            }
            return true;
#endif
        }

        bool CopyFileVerifiedAtomic(fs::path const& sourcePath,
                                    fs::path const& destPath,
                                    std::string_view expectedSha256,
                                    std::string_view tempSuffix,
                                    std::string& errorEn)
        {
            std::ifstream in(sourcePath, std::ios::binary);
            if (!in.is_open())
            {
                errorEn = "Could not open source file " + evidence::PathToUtf8(sourcePath) + ".";
                return false;
            }
            std::ostringstream ss;
            ss << in.rdbuf();
            if (in.bad())
            {
                errorEn = "Failed reading source file " + evidence::PathToUtf8(sourcePath) + ".";
                return false;
            }
            std::string bytes = ss.str();
            auto actualDigest = mayasaba::Sha256Hex(bytes);
            if (!actualDigest.has_value() || *actualDigest != expectedSha256)
            {
                errorEn = "Source bytes did not match expected SHA-256 before copy (" +
                          evidence::PathToUtf8(sourcePath) + ").";
                return false;
            }
            if (!WriteAllBytesAtomicReplace(destPath, bytes, tempSuffix, errorEn))
                return false;
            auto destDigest = mayasaba::Sha256HexFile(destPath);
            if (!destDigest.has_value() || *destDigest != expectedSha256)
            {
                errorEn = "Destination SHA-256 verification failed immediately after write (" +
                          evidence::PathToUtf8(destPath) + ").";
                return false;
            }
            return true;
        }

        JournalState ParseJournalState(std::string_view s) noexcept
        {
            if (s == "INTENDED") return JournalState::Intended;
            if (s == "INTEGRATION_VERIFIED") return JournalState::IntegrationVerified;
            if (s == "COMMITTING") return JournalState::Committing;
            if (s == "VERIFIED") return JournalState::Verified;
            if (s == "PUBLISHED") return JournalState::Published;
            if (s == "ROLLED_BACK") return JournalState::RolledBack;
            if (s == "INTERRUPTED_UNKNOWN") return JournalState::InterruptedUnknown;
            if (s == "CONFLICT_DETECTED") return JournalState::ConflictDetected;
            return JournalState::InterruptedUnknown;
        }

        FileOpState ParseFileOpState(std::string_view s) noexcept
        {
            if (s == "PENDING") return FileOpState::Pending;
            if (s == "BACKED_UP") return FileOpState::BackedUp;
            if (s == "WRITTEN") return FileOpState::Written;
            if (s == "VERIFIED") return FileOpState::Verified;
            if (s == "ROLLED_BACK") return FileOpState::RolledBack;
            return FileOpState::Pending;
        }

        std::string SerializeJournalJson(PublicationJournalRecord const& rec)
        {
            using evidence::JsonEscape;
            std::ostringstream js;
            js << "{";
            js << "\"attempt_id\":" << JsonEscape(rec.attemptId) << ",";
            js << "\"canonical_root\":" << JsonEscape(rec.canonicalRoot) << ",";
            js << "\"created_at_utc\":" << JsonEscape(rec.createdAtUtc) << ",";
            js << "\"diagnostic_en\":" << JsonEscape(rec.diagnosticEn) << ",";
            js << "\"fencing_version\":" << rec.fencingVersion << ",";
            js << "\"files\":[";
            for (std::size_t i = 0; i < rec.files.size(); ++i)
            {
                auto const& f = rec.files[i];
                if (i > 0) js << ",";
                js << "{";
                js << "\"backup_file_path\":" << JsonEscape(f.backupFilePath) << ",";
                js << "\"baseline_byte_size\":" << f.baselineByteSize << ",";
                js << "\"baseline_existed\":" << (f.baselineExisted ? "true" : "false") << ",";
                js << "\"baseline_identity\":" << JsonEscape(f.baselineIdentity) << ",";
                js << "\"baseline_mtime_ticks\":" << f.baselineMtimeTicks << ",";
                js << "\"baseline_sha256\":" << JsonEscape(f.baselineSha256) << ",";
                js << "\"candidate_byte_size\":" << f.candidateByteSize << ",";
                js << "\"candidate_sha256\":" << JsonEscape(f.candidateSha256) << ",";
                js << "\"op_state\":" << JsonEscape(FileOpStateText(f.opState)) << ",";
                js << "\"relative_path\":" << JsonEscape(f.relativePath);
                js << "}";
            }
            js << "],";
            js << "\"journal_directory\":" << JsonEscape(rec.journalDirectory) << ",";
            js << "\"project_id\":" << JsonEscape(rec.projectId) << ",";
            js << "\"publication_id\":" << JsonEscape(rec.publicationId) << ",";
            js << "\"published_at_utc\":" << JsonEscape(rec.publishedAtUtc) << ",";
            js << "\"staged_root\":" << JsonEscape(rec.stagedRoot) << ",";
            js << "\"state\":" << JsonEscape(JournalStateText(rec.state)) << ",";
            js << "\"task_id\":" << JsonEscape(rec.taskId) << ",";
            js << "\"updated_at_utc\":" << JsonEscape(rec.updatedAtUtc);
            js << "}";
            auto canon = mayasaba::canonical::Canonicalize(js.str());
            return canon.ok() ? canon.bytes : js.str();
        }

        bool SaveJournalDurable(PublicationJournalRecord& rec, std::string& errorEn)
        {
            rec.updatedAtUtc = evidence::CurrentUtcTimestampMs();
            fs::path journalDir = evidence::Utf8ToPath(rec.journalDirectory);
            fs::path journalFile = journalDir / "journal.json";
            std::string json = SerializeJournalJson(rec);
            return WriteAllBytesAtomicReplace(journalFile, json, ".tmp", errorEn);
        }

        // Minimal bounded JSON value parser for reloading journal.json from disk.
        struct JsonVal
        {
            enum Kind { Null, Bool, Int, String, Array, Object } kind{ Null };
            bool boolVal{ false };
            std::int64_t intVal{ 0 };
            std::string strVal;
            std::vector<JsonVal> arrVal;
            std::map<std::string, JsonVal> objVal;
        };

        class JsonReader
        {
        public:
            explicit JsonReader(std::string_view src) : src_(src) {}

            bool Parse(JsonVal& out, std::string& err)
            {
                SkipWs();
                if (!ParseValue(out, 0, err)) return false;
                SkipWs();
                if (pos_ != src_.size())
                {
                    err = "Trailing bytes after JSON document.";
                    return false;
                }
                return true;
            }

        private:
            std::string_view src_;
            std::size_t pos_{ 0 };

            void SkipWs()
            {
                while (pos_ < src_.size() &&
                       (src_[pos_] == ' ' || src_[pos_] == '\t' || src_[pos_] == '\r' || src_[pos_] == '\n'))
                {
                    ++pos_;
                }
            }

            bool ParseValue(JsonVal& out, int depth, std::string& err)
            {
                if (depth > 32) { err = "JSON nesting too deep."; return false; }
                SkipWs();
                if (pos_ >= src_.size()) { err = "Unexpected end of JSON."; return false; }
                char c = src_[pos_];
                if (c == '"')
                {
                    out.kind = JsonVal::String;
                    return ParseString(out.strVal, err);
                }
                if (c == '{') return ParseObject(out, depth + 1, err);
                if (c == '[') return ParseArray(out, depth + 1, err);
                if (c == 't' && src_.substr(pos_, 4) == "true")
                {
                    pos_ += 4;
                    out.kind = JsonVal::Bool;
                    out.boolVal = true;
                    return true;
                }
                if (c == 'f' && src_.substr(pos_, 5) == "false")
                {
                    pos_ += 5;
                    out.kind = JsonVal::Bool;
                    out.boolVal = false;
                    return true;
                }
                if (c == 'n' && src_.substr(pos_, 4) == "null")
                {
                    pos_ += 4;
                    out.kind = JsonVal::Null;
                    return true;
                }
                if (c == '-' || (c >= '0' && c <= '9'))
                    return ParseInt(out, err);
                err = "Unexpected token in JSON: '" + std::string(1, c) + "' (code " +
                      std::to_string((int)(unsigned char)c) + ") at pos " + std::to_string(pos_) +
                      " context: " + std::string(src_.substr(pos_ < 10 ? 0 : pos_ - 10, 40));
                return false;
            }

            bool ParseString(std::string& out, std::string& err)
            {
                if (pos_ >= src_.size() || src_[pos_] != '"') { err = "Expected '\"'."; return false; }
                ++pos_;
                out.clear();
                while (pos_ < src_.size())
                {
                    char c = src_[pos_++];
                    if (c == '"') return true;
                    if (c == '\\')
                    {
                        if (pos_ >= src_.size()) { err = "Truncated escape."; return false; }
                        char esc = src_[pos_++];
                        switch (esc)
                        {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u':
                        {
                            if (pos_ + 4 > src_.size()) { err = "Truncated \\u escape."; return false; }
                            unsigned int cp = 0;
                            for (int k = 0; k < 4; ++k)
                            {
                                char h = src_[pos_++];
                                cp <<= 4;
                                if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                                else { err = "Invalid hex in \\u escape."; return false; }
                            }
                            if (cp < 0x80) out.push_back(static_cast<char>(cp));
                            else if (cp < 0x800)
                            {
                                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            }
                            else
                            {
                                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            }
                            break;
                        }
                        default: err = "Unknown escape."; return false;
                        }
                    }
                    else
                    {
                        out.push_back(c);
                    }
                }
                err = "Unterminated JSON string.";
                return false;
            }

            bool ParseInt(JsonVal& out, std::string& err)
            {
                std::size_t start = pos_;
                if (src_[pos_] == '-') ++pos_;
                if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9')
                {
                    err = "Invalid integer in JSON.";
                    return false;
                }
                while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
                std::string num(src_.substr(start, pos_ - start));
                try
                {
                    out.kind = JsonVal::Int;
                    out.intVal = std::stoll(num);
                }
                catch (...)
                {
                    err = "Integer out of range in JSON.";
                    return false;
                }
                return true;
            }

            bool ParseArray(JsonVal& out, int depth, std::string& err)
            {
                out.kind = JsonVal::Array;
                ++pos_;
                SkipWs();
                if (pos_ < src_.size() && src_[pos_] == ']') { ++pos_; return true; }
                for (;;)
                {
                    JsonVal elem;
                    if (!ParseValue(elem, depth, err)) return false;
                    out.arrVal.push_back(std::move(elem));
                    SkipWs();
                    if (pos_ < src_.size() && src_[pos_] == ',') { ++pos_; continue; }
                    if (pos_ < src_.size() && src_[pos_] == ']') { ++pos_; return true; }
                    err = "Expected ',' or ']' in array.";
                    return false;
                }
            }

            bool ParseObject(JsonVal& out, int depth, std::string& err)
            {
                out.kind = JsonVal::Object;
                ++pos_;
                SkipWs();
                if (pos_ < src_.size() && src_[pos_] == '}') { ++pos_; return true; }
                for (;;)
                {
                    SkipWs();
                    std::string key;
                    if (!ParseString(key, err)) return false;
                    SkipWs();
                    if (pos_ >= src_.size() || src_[pos_] != ':') { err = "Expected ':' in object."; return false; }
                    ++pos_;
                    JsonVal val;
                    if (!ParseValue(val, depth, err)) return false;
                    out.objVal.emplace(std::move(key), std::move(val));
                    SkipWs();
                    if (pos_ < src_.size() && src_[pos_] == ',') { ++pos_; continue; }
                    if (pos_ < src_.size() && src_[pos_] == '}') { ++pos_; return true; }
                    err = "Expected ',' or '}' in object.";
                    return false;
                }
            }
        };

        std::string GetStr(JsonVal const& obj, std::string const& key)
        {
            auto it = obj.objVal.find(key);
            if (it != obj.objVal.end() && it->second.kind == JsonVal::String)
                return it->second.strVal;
            return "";
        }

        std::int64_t GetInt(JsonVal const& obj, std::string const& key)
        {
            auto it = obj.objVal.find(key);
            if (it != obj.objVal.end() && it->second.kind == JsonVal::Int)
                return it->second.intVal;
            return 0;
        }

        bool GetBool(JsonVal const& obj, std::string const& key)
        {
            auto it = obj.objVal.find(key);
            if (it != obj.objVal.end() && it->second.kind == JsonVal::Bool)
                return it->second.boolVal;
            return false;
        }

        void CleanupStrayTempFiles(fs::path const& canonicalRoot, std::string_view publicationId)
        {
            std::error_code ec;
            if (!fs::exists(canonicalRoot, ec)) return;
            std::string marker = ".mayasaba-tmp-";
            if (!publicationId.empty()) marker += std::string(publicationId);
            for (fs::recursive_directory_iterator it(canonicalRoot, fs::directory_options::skip_permission_denied, ec), end;
                 it != end && !ec; it.increment(ec))
            {
                if (!it->is_regular_file(ec)) continue;
                std::string name = evidence::PathToUtf8(it->path().filename());
                if (name.find(marker) != std::string::npos)
                {
                    std::error_code rmEc;
                    fs::remove(it->path(), rmEc);
                }
            }
        }

        std::optional<std::string> ReadExactFile(fs::path const& path)
        {
            std::ifstream f(path, std::ios::binary);
            if (!f.is_open()) return std::nullopt;
            std::ostringstream ss;
            ss << f.rdbuf();
            if (f.bad()) return std::nullopt;
            return ss.str();
        }

        DeliverySummary BuildDeliverySummary(PublicationResult const& pub,
                                             validation::AcceptanceEvidenceMatrix const* matrix)
        {
            using evidence::JsonEscape;
            DeliverySummary card;
            card.disposition = pub.disposition;
            card.publicationId = pub.journal.publicationId;
            card.projectId = pub.journal.projectId;
            card.taskId = pub.journal.taskId;
            card.attemptId = pub.journal.attemptId;
            card.publishedAtUtc = pub.journal.publishedAtUtc;
            card.conflicts = pub.conflicts;

            for (auto const& f : pub.journal.files)
            {
                PublishedArtifactCardItem item;
                item.relativePath = f.relativePath;
                item.sha256 = (pub.disposition == PublicationDisposition::Published)
                    ? f.candidateSha256
                    : f.baselineSha256;
                item.byteSize = (pub.disposition == PublicationDisposition::Published)
                    ? f.candidateByteSize
                    : f.baselineByteSize;
                item.verifiedPostPublication = (f.opState == FileOpState::Verified);
                card.artifacts.push_back(std::move(item));
            }

            if (matrix)
            {
                for (auto const& r : matrix->results)
                {
                    CriterionVerdictSummary s;
                    s.criterionId = r.criterionId;
                    s.oracleClassText = validation::OracleClassText(r.oracleClass);
                    s.verdictText = validation::CriterionVerdictText(r.verdict);
                    s.blocking = r.blocking;
                    s.diagnosticEn = r.diagnosticEn;
                    card.validationVerdicts.push_back(std::move(s));
                }
            }

            switch (pub.disposition)
            {
            case PublicationDisposition::Published:
                card.cardTitleEn = "Deliverable published and SHA-256 verified";
                card.summaryEn = "Published " + std::to_string(card.artifacts.size()) +
                                 " file(s) into the canonical project root and verified post-publication SHA-256 bytes.";
                break;
            case PublicationDisposition::ConflictDetected:
                card.cardTitleEn = "Publication halted: concurrent user edit conflict detected";
                card.summaryEn = "Detected " + std::to_string(card.conflicts.size()) +
                                 " concurrent change(s) in the canonical project root. Preserved both user files and staged candidates.";
                break;
            case PublicationDisposition::ValidationBlocked:
                card.cardTitleEn = "Publication blocked by validation matrix";
                card.summaryEn = "Validation criteria did not pass; no canonical files were modified.";
                break;
            case PublicationDisposition::RolledBack:
                card.cardTitleEn = "Interrupted publication rolled back safely";
                card.summaryEn = "Restored pre-publication canonical bytes from verified journal backups.";
                break;
            case PublicationDisposition::InterruptedUnknown:
                card.cardTitleEn = "Publication interrupted before completion";
                card.summaryEn = "Durable journal retained for bounded reconciliation via RecoverInterruptedPublication.";
                break;
            case PublicationDisposition::Failed:
                card.cardTitleEn = "Publication failed";
                card.summaryEn = pub.diagnosticEn;
                break;
            }

            std::ostringstream js;
            js << "{";
            js << "\"artifacts\":[";
            for (std::size_t i = 0; i < card.artifacts.size(); ++i)
            {
                auto const& a = card.artifacts[i];
                if (i > 0) js << ",";
                js << "{\"byte_size\":" << a.byteSize
                   << ",\"relative_path\":" << JsonEscape(a.relativePath)
                   << ",\"sha256\":" << JsonEscape(a.sha256)
                   << ",\"verified_post_publication\":" << (a.verifiedPostPublication ? "true" : "false") << "}";
            }
            js << "],";
            js << "\"card_title_en\":" << JsonEscape(card.cardTitleEn) << ",";
            js << "\"conflict_count\":" << card.conflicts.size() << ",";
            js << "\"disposition\":" << JsonEscape(PublicationDispositionText(card.disposition)) << ",";
            js << "\"publication_id\":" << JsonEscape(card.publicationId) << ",";
            js << "\"published_at_utc\":" << JsonEscape(card.publishedAtUtc) << ",";
            js << "\"summary_en\":" << JsonEscape(card.summaryEn) << ",";
            js << "\"task_id\":" << JsonEscape(card.taskId) << ",";
            js << "\"validation_verdicts\":[";
            for (std::size_t i = 0; i < card.validationVerdicts.size(); ++i)
            {
                auto const& v = card.validationVerdicts[i];
                if (i > 0) js << ",";
                js << "{\"blocking\":" << (v.blocking ? "true" : "false")
                   << ",\"criterion_id\":" << JsonEscape(v.criterionId)
                   << ",\"oracle_class\":" << JsonEscape(v.oracleClassText)
                   << ",\"verdict\":" << JsonEscape(v.verdictText) << "}";
            }
            js << "]}";
            auto canon = mayasaba::canonical::Canonicalize(js.str());
            card.detailsJson = canon.ok() ? canon.bytes : js.str();
            return card;
        }
    }

    char const* JournalStateText(JournalState state) noexcept
    {
        switch (state)
        {
        case JournalState::Intended:            return "INTENDED";
        case JournalState::IntegrationVerified: return "INTEGRATION_VERIFIED";
        case JournalState::Committing:          return "COMMITTING";
        case JournalState::Verified:            return "VERIFIED";
        case JournalState::Published:           return "PUBLISHED";
        case JournalState::RolledBack:          return "ROLLED_BACK";
        case JournalState::InterruptedUnknown:  return "INTERRUPTED_UNKNOWN";
        case JournalState::ConflictDetected:    return "CONFLICT_DETECTED";
        }
        return "INTERRUPTED_UNKNOWN";
    }

    char const* FileOpStateText(FileOpState state) noexcept
    {
        switch (state)
        {
        case FileOpState::Pending:    return "PENDING";
        case FileOpState::BackedUp:   return "BACKED_UP";
        case FileOpState::Written:    return "WRITTEN";
        case FileOpState::Verified:   return "VERIFIED";
        case FileOpState::RolledBack: return "ROLLED_BACK";
        }
        return "PENDING";
    }

    char const* PublicationDispositionText(PublicationDisposition disposition) noexcept
    {
        switch (disposition)
        {
        case PublicationDisposition::Published:          return "PUBLISHED";
        case PublicationDisposition::ConflictDetected:   return "CONFLICT_DETECTED";
        case PublicationDisposition::ValidationBlocked:  return "VALIDATION_BLOCKED";
        case PublicationDisposition::RolledBack:         return "ROLLED_BACK";
        case PublicationDisposition::InterruptedUnknown: return "INTERRUPTED_UNKNOWN";
        case PublicationDisposition::Failed:             return "FAILED";
        }
        return "FAILED";
    }

    char const* ConflictReasonText(ConflictReason reason) noexcept
    {
        switch (reason)
        {
        case ConflictReason::None:                return "NONE";
        case ConflictReason::CreatedConcurrently: return "CREATED_CONCURRENTLY";
        case ConflictReason::DeletedConcurrently: return "DELETED_CONCURRENTLY";
        case ConflictReason::ContentHashMismatch: return "CONTENT_HASH_MISMATCH";
        case ConflictReason::FileIdentityChanged: return "FILE_IDENTITY_CHANGED";
        case ConflictReason::TimestampChanged:    return "TIMESTAMP_CHANGED";
        case ConflictReason::UnsafeTargetPath:    return "UNSAFE_TARGET_PATH";
        case ConflictReason::ReadError:           return "READ_ERROR";
        }
        return "READ_ERROR";
    }

    BaselineSnapshot PublicationJournal::CaptureBaseline(std::string const& projectId,
                                                         std::string const& taskId,
                                                         fs::path const& canonicalRoot,
                                                         std::vector<std::string> const& targetRelativePaths)
    {
        BaselineSnapshot snap;
        snap.baselineId = NewUuid();
        snap.projectId = projectId;
        snap.taskId = taskId;
        snap.capturedAtUtc = evidence::CurrentUtcTimestampMs();
        snap.canonicalRoot = evidence::PathToUtf8(canonicalRoot);

        std::vector<std::string> sortedTargets = targetRelativePaths;
        std::sort(sortedTargets.begin(), sortedTargets.end());
        sortedTargets.erase(std::unique(sortedTargets.begin(), sortedTargets.end()), sortedTargets.end());

        for (auto const& rawRel : sortedTargets)
        {
            std::string normRel;
            std::string err;
            BaselineFileState entry;
            if (!evidence::EvidenceEngine::ValidateRelativePath(rawRel, normRel, err))
            {
                entry.relativePath = rawRel;
                entry.existed = false;
                snap.files.push_back(std::move(entry));
                continue;
            }
            entry.relativePath = normRel;
            DiskFileObservation obs = ObserveDiskFile(canonicalRoot, normRel);
            if (obs.readOk && obs.exists)
            {
                entry.existed = true;
                entry.sha256 = std::move(obs.sha256);
                entry.byteSize = obs.byteSize;
                entry.lastWriteTimeTicks = obs.lastWriteTimeTicks;
                entry.fileIdentity = std::move(obs.fileIdentity);
            }
            else
            {
                entry.existed = false;
            }
            snap.files.push_back(std::move(entry));
        }

        return snap;
    }

    std::vector<FileConflict> PublicationJournal::DetectConcurrentEdits(
        BaselineSnapshot const& baseline,
        fs::path const& canonicalRoot,
        fs::path const& stagedRoot,
        std::vector<std::string> const& targetRelativePaths,
        bool strictMtimeCheck)
    {
        std::vector<FileConflict> conflicts;

        std::unordered_map<std::string, BaselineFileState> baselineMap;
        for (auto const& bf : baseline.files)
        {
            baselineMap.emplace(bf.relativePath, bf);
        }

        for (auto const& rawRel : targetRelativePaths)
        {
            std::string normRel;
            std::string err;
            if (!evidence::EvidenceEngine::ValidateRelativePath(rawRel, normRel, err))
            {
                FileConflict c;
                c.relativePath = rawRel;
                c.reason = ConflictReason::UnsafeTargetPath;
                c.diagnosticEn = err;
                conflicts.push_back(std::move(c));
                continue;
            }

            BaselineFileState base{};
            if (auto it = baselineMap.find(normRel); it != baselineMap.end())
            {
                base = it->second;
            }
            else
            {
                // Target was not in original baseline: treat baseline expectation as absent.
                base.relativePath = normRel;
                base.existed = false;
            }

            DiskFileObservation cur = ObserveDiskFile(canonicalRoot, normRel);
            DiskFileObservation cand = stagedRoot.empty()
                ? DiskFileObservation{}
                : ObserveDiskFile(stagedRoot, normRel);

            auto makeConflict = [&](ConflictReason reason, std::string diag) -> FileConflict
            {
                FileConflict c;
                c.relativePath = normRel;
                c.reason = reason;
                c.baselineSha256 = base.sha256;
                c.currentSha256 = cur.sha256;
                c.candidateSha256 = cand.sha256;
                c.baselineIdentity = base.fileIdentity;
                c.currentIdentity = cur.fileIdentity;
                c.baselineMtimeTicks = base.lastWriteTimeTicks;
                c.currentMtimeTicks = cur.lastWriteTimeTicks;
                c.canonicalTargetPath = evidence::PathToUtf8(canonicalRoot / evidence::Utf8ToPath(normRel));
                if (!stagedRoot.empty())
                    c.stagedCandidatePath = evidence::PathToUtf8(stagedRoot / evidence::Utf8ToPath(normRel));
                c.diagnosticEn = std::move(diag);
                return c;
            };

            if (cur.isReparseOrUnsafe)
            {
                conflicts.push_back(makeConflict(ConflictReason::UnsafeTargetPath, cur.errorEn));
                continue;
            }
            if (!cur.readOk)
            {
                conflicts.push_back(makeConflict(ConflictReason::ReadError, cur.errorEn));
                continue;
            }
            if (!base.existed && cur.exists)
            {
                conflicts.push_back(makeConflict(
                    ConflictReason::CreatedConcurrently,
                    "File " + normRel + " was created in the canonical root after the task baseline was captured."));
                continue;
            }
            if (base.existed && !cur.exists)
            {
                conflicts.push_back(makeConflict(
                    ConflictReason::DeletedConcurrently,
                    "File " + normRel + " was deleted from the canonical root after the task baseline was captured."));
                continue;
            }
            if (base.existed && cur.exists)
            {
                if (cur.sha256 != base.sha256 || cur.byteSize != base.byteSize)
                {
                    conflicts.push_back(makeConflict(
                        ConflictReason::ContentHashMismatch,
                        "User modified " + normRel + " concurrently (baseline SHA-256 " +
                        base.sha256.substr(0, 12) + " != current " + cur.sha256.substr(0, 12) + ")."));
                    continue;
                }
                if (!base.fileIdentity.empty() && !cur.fileIdentity.empty() &&
                    cur.fileIdentity != base.fileIdentity)
                {
                    conflicts.push_back(makeConflict(
                        ConflictReason::FileIdentityChanged,
                        "File identity changed on disk for " + normRel + " since baseline."));
                    continue;
                }
                if (strictMtimeCheck && cur.lastWriteTimeTicks != base.lastWriteTimeTicks)
                {
                    conflicts.push_back(makeConflict(
                        ConflictReason::TimestampChanged,
                        "Modification timestamp changed on disk for " + normRel + " since baseline."));
                    continue;
                }
            }
        }

        return conflicts;
    }

    PublicationResult PublicationJournal::PublishWithJournal(PublicationRequest const& request)
    {
        PublicationResult res;
        PublicationJournalRecord& journal = res.journal;
        journal.publicationId = request.publicationId.empty() ? NewUuid() : request.publicationId;
        journal.projectId = request.projectId;
        journal.taskId = request.taskId;
        journal.attemptId = request.attemptId;
        journal.fencingVersion = request.fencingVersion;
        journal.canonicalRoot = evidence::PathToUtf8(request.canonicalRoot);
        journal.stagedRoot = evidence::PathToUtf8(request.stagedRoot);

        fs::path journalDir = request.journalRoot / evidence::Utf8ToPath(journal.publicationId);
        journal.journalDirectory = evidence::PathToUtf8(journalDir);
        journal.createdAtUtc = evidence::CurrentUtcTimestampMs();
        journal.updatedAtUtc = journal.createdAtUtc;
        journal.state = JournalState::Intended;

        auto finalize = [&](PublicationDisposition disp, std::string diag) -> PublicationResult
        {
            res.disposition = disp;
            res.diagnosticEn = std::move(diag);
            journal.diagnosticEn = res.diagnosticEn;
            std::string saveErr;
            SaveJournalDurable(journal, saveErr);
            res.deliverySummary = BuildDeliverySummary(res, &request.validationMatrix);
            return res;
        };

        // Fail closed if validation matrix has not passed all blocking checks
        if (!request.validationMatrix.allBlockingPassed())
        {
            return finalize(
                PublicationDisposition::ValidationBlocked,
                "Publication refused: Validation matrix has failing, blocked, inconclusive, or stale blocking checks (" +
                request.validationMatrix.englishSummaryEn() + ").");
        }

        if (request.candidateRelativePaths.empty())
        {
            return finalize(PublicationDisposition::Failed,
                            "Publication refused: no candidate relative paths specified.");
        }

        // Normalize and deduplicate candidate targets
        std::vector<std::string> targets;
        targets.reserve(request.candidateRelativePaths.size());
        for (auto const& rawRel : request.candidateRelativePaths)
        {
            std::string normRel;
            std::string err;
            if (!evidence::EvidenceEngine::ValidateRelativePath(rawRel, normRel, err))
            {
                return finalize(PublicationDisposition::Failed, "Invalid candidate path '" + rawRel + "': " + err);
            }
            if (std::find(targets.begin(), targets.end(), normRel) == targets.end())
                targets.push_back(std::move(normRel));
        }
        std::sort(targets.begin(), targets.end());

        std::unordered_map<std::string, BaselineFileState> baselineMap;
        for (auto const& bf : request.baseline.files)
        {
            baselineMap.emplace(bf.relativePath, bf);
        }

        for (std::size_t idx = 0; idx < targets.size(); ++idx)
        {
            auto const& normRel = targets[idx];
            JournalFileEntry entry;
            entry.relativePath = normRel;
            if (auto it = baselineMap.find(normRel); it != baselineMap.end())
            {
                entry.baselineExisted = it->second.existed;
                entry.baselineSha256 = it->second.sha256;
                entry.baselineByteSize = it->second.byteSize;
                entry.baselineMtimeTicks = it->second.lastWriteTimeTicks;
                entry.baselineIdentity = it->second.fileIdentity;
            }
            DiskFileObservation cand = ObserveDiskFile(request.stagedRoot, normRel);
            if (!cand.readOk || !cand.exists)
            {
                return finalize(PublicationDisposition::Failed,
                                "Staged candidate missing or unreadable for " + normRel + ": " + cand.errorEn);
            }
            entry.candidateSha256 = cand.sha256;
            entry.candidateByteSize = cand.byteSize;
            entry.backupFilePath = evidence::PathToUtf8(journalDir / "backups" / ("file_" + std::to_string(idx) + ".bak"));
            entry.opState = FileOpState::Pending;
            journal.files.push_back(std::move(entry));
        }

        // Phase 1: Persist durable INTENDED journal before any mutation
        std::string saveErr;
        if (!SaveJournalDurable(journal, saveErr))
        {
            res.disposition = PublicationDisposition::Failed;
            res.diagnosticEn = "Failed to persist INTENDED publication journal: " + saveErr;
            res.deliverySummary = BuildDeliverySummary(res, &request.validationMatrix);
            return res;
        }
        if (request.faultInjection == FaultInjectionPoint::AfterIntended)
        {
            return finalize(PublicationDisposition::InterruptedUnknown,
                            "Fault injected after INTENDED journal commit.");
        }

        // Phase 2: Check concurrent edits against baseline & mark INTEGRATION_VERIFIED
        res.conflicts = DetectConcurrentEdits(
            request.baseline,
            request.canonicalRoot,
            request.stagedRoot,
            targets,
            request.strictMtimeCheck);
        if (!res.conflicts.empty())
        {
            journal.state = JournalState::ConflictDetected;
            return finalize(PublicationDisposition::ConflictDetected,
                            "Concurrent user edit detected before publication; canonical files and staged candidates preserved untouched.");
        }

        journal.state = JournalState::IntegrationVerified;
        if (!SaveJournalDurable(journal, saveErr))
        {
            return finalize(PublicationDisposition::InterruptedUnknown,
                            "Failed to persist INTEGRATION_VERIFIED journal state: " + saveErr);
        }

        // UXE-03 capture boundary: the publication is authorized (validation
        // passed, no concurrent edit) and nothing in the canonical root has been
        // mutated yet, so this is the last point where the exact baseline and
        // proposed bytes both exist. A hook failure is recorded and never
        // changes the publication decision.
        if (request.diffCapture)
        {
            DiffCaptureBoundary boundary;
            boundary.publicationId = journal.publicationId;
            boundary.projectId = request.projectId;
            boundary.taskId = request.taskId;
            boundary.attemptId = request.attemptId;
            boundary.fencingVersion = request.fencingVersion;
            boundary.canonicalRoot = request.canonicalRoot;
            boundary.stagedRoot = request.stagedRoot;

            for (auto const& entry : journal.files)
            {
                DiffCaptureFile file;
                file.relativePath = entry.relativePath;
                file.baselineSha256 = entry.baselineSha256;
                file.proposedSha256 = entry.candidateSha256;
                file.baselineIdentity = entry.baselineIdentity;
                file.baselineByteSize = entry.baselineByteSize;
                file.proposedByteSize = entry.candidateByteSize;

                if (entry.baselineExisted)
                {
                    // Only bytes that still match the recorded baseline digest are
                    // offered; a mismatch means the baseline moved and the caller
                    // must not be handed different content under the old hash.
                    auto bytes = ReadExactFile(request.canonicalRoot / evidence::Utf8ToPath(entry.relativePath));
                    if (bytes && (entry.baselineSha256.empty() ||
                                  mayasaba::Sha256Hex(*bytes).value_or(std::string{}) == entry.baselineSha256))
                    {
                        file.baselineBytes = std::move(*bytes);
                    }
                }
                {
                    auto bytes = ReadExactFile(request.stagedRoot / evidence::Utf8ToPath(entry.relativePath));
                    if (bytes && (entry.candidateSha256.empty() ||
                                  mayasaba::Sha256Hex(*bytes).value_or(std::string{}) == entry.candidateSha256))
                    {
                        file.proposedBytes = std::move(*bytes);
                    }
                }
                boundary.files.push_back(std::move(file));
            }

            try
            {
                res.diffCaptureDiagnosticEn = request.diffCapture(boundary);
            }
            catch (std::exception const& ex)
            {
                res.diffCaptureDiagnosticEn = std::string("Diff capture did not complete: ") + ex.what();
            }
            catch (...)
            {
                res.diffCaptureDiagnosticEn = "Diff capture did not complete: an unknown failure occurred.";
            }
        }

        if (request.faultInjection == FaultInjectionPoint::AfterIntegrationVerified)
        {
            return finalize(PublicationDisposition::InterruptedUnknown,
                            "Fault injected after INTEGRATION_VERIFIED journal commit.");
        }

        // Phase 3: Stage SHA-256-verified backups of every existing canonical file
        for (auto& entry : journal.files)
        {
            if (entry.baselineExisted)
            {
                fs::path src = request.canonicalRoot / evidence::Utf8ToPath(entry.relativePath);
                fs::path bak = evidence::Utf8ToPath(entry.backupFilePath);
                std::string cpErr;
                if (!CopyFileVerifiedAtomic(src, bak, entry.baselineSha256, ".bak.tmp", cpErr))
                {
                    return finalize(PublicationDisposition::Failed,
                                    "Failed staging verified backup for " + entry.relativePath + ": " + cpErr);
                }
                entry.opState = FileOpState::BackedUp;
            }
        }

        journal.state = JournalState::Committing;
        if (!SaveJournalDurable(journal, saveErr))
        {
            return finalize(PublicationDisposition::InterruptedUnknown,
                            "Failed to persist COMMITTING journal state: " + saveErr);
        }
        if (request.faultInjection == FaultInjectionPoint::AfterBackupsBeforeFirstWrite)
        {
            return finalize(PublicationDisposition::InterruptedUnknown,
                            "Fault injected after backups staged and COMMITTING persisted (before canonical write).");
        }

        // Phase 4: Guarded same-volume temp write + replace for each file
        std::string const tempSuffix = ".mayasaba-tmp-" + journal.publicationId;
        for (std::size_t idx = 0; idx < journal.files.size(); ++idx)
        {
            auto& entry = journal.files[idx];

            // Immediate pre-write TOCTOU check against baseline
            std::vector<FileConflict> liveCheck = DetectConcurrentEdits(
                request.baseline,
                request.canonicalRoot,
                request.stagedRoot,
                { entry.relativePath },
                request.strictMtimeCheck);
            if (!liveCheck.empty())
            {
                res.conflicts = std::move(liveCheck);
                journal.state = JournalState::InterruptedUnknown;
                return finalize(PublicationDisposition::ConflictDetected,
                                "Concurrent edit detected immediately prior to writing " + entry.relativePath +
                                "; halted without overwriting user edit.");
            }

            fs::path stagedSrc = request.stagedRoot / evidence::Utf8ToPath(entry.relativePath);
            fs::path canonicalDst = request.canonicalRoot / evidence::Utf8ToPath(entry.relativePath);
            std::string writeErr;
            if (!CopyFileVerifiedAtomic(stagedSrc, canonicalDst, entry.candidateSha256, tempSuffix, writeErr))
            {
                journal.state = JournalState::InterruptedUnknown;
                return finalize(PublicationDisposition::InterruptedUnknown,
                                "Interrupted while writing " + entry.relativePath + ": " + writeErr);
            }

            entry.opState = FileOpState::Written;
            if (!SaveJournalDurable(journal, saveErr))
            {
                journal.state = JournalState::InterruptedUnknown;
                return finalize(PublicationDisposition::InterruptedUnknown,
                                "Failed persisting WRITTEN entry state: " + saveErr);
            }

            if (idx == 0 && request.faultInjection == FaultInjectionPoint::MidCommitAfterFirstFileWrite)
            {
                // Leave journal.state == COMMITTING (or INTERRUPTED_UNKNOWN) mid-commit on disk
                return finalize(PublicationDisposition::InterruptedUnknown,
                                "Fault injected mid-publication after writing first canonical file (" +
                                entry.relativePath + ").");
            }
        }

        if (request.faultInjection == FaultInjectionPoint::BeforePostVerification)
        {
            return finalize(PublicationDisposition::InterruptedUnknown,
                            "Fault injected after canonical writes before post-publication verification.");
        }

        // Phase 5: Post-publication verification of exact bytes (SHA-256 + length) on disk
        for (auto& entry : journal.files)
        {
            DiskFileObservation post = ObserveDiskFile(request.canonicalRoot, entry.relativePath);
            if (!post.readOk || !post.exists ||
                post.byteSize != entry.candidateByteSize ||
                post.sha256 != entry.candidateSha256)
            {
                journal.state = JournalState::InterruptedUnknown;
                return finalize(PublicationDisposition::InterruptedUnknown,
                                "Post-publication byte/SHA-256 verification failed for " + entry.relativePath + ".");
            }
            entry.opState = FileOpState::Verified;
        }

        journal.state = JournalState::Verified;
        if (!SaveJournalDurable(journal, saveErr))
        {
            return finalize(PublicationDisposition::InterruptedUnknown,
                            "Failed persisting VERIFIED journal state: " + saveErr);
        }
        if (request.faultInjection == FaultInjectionPoint::BeforeMarkingPublished)
        {
            return finalize(PublicationDisposition::InterruptedUnknown,
                            "Fault injected after post-publication verification before PUBLISHED.");
        }

        // Phase 6: Finalize PUBLISHED
        journal.state = JournalState::Published;
        journal.publishedAtUtc = evidence::CurrentUtcTimestampMs();
        return finalize(PublicationDisposition::Published,
                        "All " + std::to_string(journal.files.size()) +
                        " canonical file(s) published and verified post-publication.");
    }

    bool PublicationJournal::LoadJournalRecord(fs::path const& journalDirectory,
                                               PublicationJournalRecord& outRecord,
                                               std::string& errorEn)
    {
        outRecord = PublicationJournalRecord{};
        fs::path journalFile = journalDirectory / "journal.json";
        std::ifstream f(journalFile, std::ios::binary);
        if (!f.is_open())
        {
            errorEn = "Journal file not found at " + evidence::PathToUtf8(journalFile);
            return false;
        }
        std::ostringstream ss;
        ss << f.rdbuf();
        std::string rawJson = ss.str();
        JsonVal root;
        JsonReader reader(rawJson);
        if (!reader.Parse(root, errorEn) || root.kind != JsonVal::Object)
        {
            if (errorEn.empty()) errorEn = "Journal JSON root is not an object.";
            return false;
        }

        outRecord.publicationId = GetStr(root, "publication_id");
        outRecord.projectId = GetStr(root, "project_id");
        outRecord.taskId = GetStr(root, "task_id");
        outRecord.attemptId = GetStr(root, "attempt_id");
        outRecord.fencingVersion = static_cast<std::uint64_t>(GetInt(root, "fencing_version"));
        outRecord.canonicalRoot = GetStr(root, "canonical_root");
        outRecord.stagedRoot = GetStr(root, "staged_root");
        outRecord.journalDirectory = GetStr(root, "journal_directory");
        if (outRecord.journalDirectory.empty())
            outRecord.journalDirectory = evidence::PathToUtf8(journalDirectory);
        outRecord.createdAtUtc = GetStr(root, "created_at_utc");
        outRecord.updatedAtUtc = GetStr(root, "updated_at_utc");
        outRecord.publishedAtUtc = GetStr(root, "published_at_utc");
        outRecord.state = ParseJournalState(GetStr(root, "state"));
        outRecord.diagnosticEn = GetStr(root, "diagnostic_en");

        auto itFiles = root.objVal.find("files");
        if (itFiles != root.objVal.end() && itFiles->second.kind == JsonVal::Array)
        {
            for (auto const& elem : itFiles->second.arrVal)
            {
                if (elem.kind != JsonVal::Object) continue;
                JournalFileEntry fe;
                fe.relativePath = GetStr(elem, "relative_path");
                fe.baselineExisted = GetBool(elem, "baseline_existed");
                fe.baselineSha256 = GetStr(elem, "baseline_sha256");
                fe.baselineByteSize = static_cast<std::uint64_t>(GetInt(elem, "baseline_byte_size"));
                fe.baselineMtimeTicks = GetInt(elem, "baseline_mtime_ticks");
                fe.baselineIdentity = GetStr(elem, "baseline_identity");
                fe.candidateSha256 = GetStr(elem, "candidate_sha256");
                fe.candidateByteSize = static_cast<std::uint64_t>(GetInt(elem, "candidate_byte_size"));
                fe.backupFilePath = GetStr(elem, "backup_file_path");
                fe.opState = ParseFileOpState(GetStr(elem, "op_state"));
                outRecord.files.push_back(std::move(fe));
            }
        }
        return true;
    }

    PublicationResult PublicationJournal::RecoverInterruptedPublication(
        fs::path const& journalDirectory,
        RecoveryMode mode)
    {
        PublicationResult res;
        std::string loadErr;
        if (!LoadJournalRecord(journalDirectory, res.journal, loadErr))
        {
            res.disposition = PublicationDisposition::Failed;
            res.diagnosticEn = "Cannot recover journal: " + loadErr;
            res.deliverySummary = BuildDeliverySummary(res, nullptr);
            return res;
        }

        PublicationJournalRecord& journal = res.journal;
        fs::path canonicalRoot = evidence::Utf8ToPath(journal.canonicalRoot);
        fs::path stagedRoot = evidence::Utf8ToPath(journal.stagedRoot);
        std::string const tempSuffix = ".mayasaba-tmp-" + journal.publicationId;

        auto finish = [&](PublicationDisposition disp, std::string diag) -> PublicationResult
        {
            res.disposition = disp;
            res.diagnosticEn = std::move(diag);
            journal.diagnosticEn = res.diagnosticEn;
            std::string saveErr;
            SaveJournalDurable(journal, saveErr);
            res.deliverySummary = BuildDeliverySummary(res, nullptr);
            return res;
        };

        // Already terminal states
        if (journal.state == JournalState::Published)
            return finish(PublicationDisposition::Published, "Publication was already committed and verified.");
        if (journal.state == JournalState::RolledBack)
            return finish(PublicationDisposition::RolledBack, "Publication was already rolled back.");
        if (journal.state == JournalState::ConflictDetected)
            return finish(PublicationDisposition::ConflictDetected, "Publication was previously halted due to conflicts.");

        CleanupStrayTempFiles(canonicalRoot, journal.publicationId);

        // Pre-commit states: no canonical files were written yet
        if (journal.state == JournalState::Intended || journal.state == JournalState::IntegrationVerified)
        {
            for (auto& fe : journal.files) fe.opState = FileOpState::RolledBack;
            journal.state = JournalState::RolledBack;
            return finish(PublicationDisposition::RolledBack,
                            "Pre-commit journal cleanly aborted; canonical root was untouched.");
        }

        // Check if user modified any target file into an unexpected state (neither baseline nor candidate)
        for (auto const& fe : journal.files)
        {
            DiskFileObservation cur = ObserveDiskFile(canonicalRoot, fe.relativePath);
            if (!cur.readOk || cur.isReparseOrUnsafe)
            {
                FileConflict c;
                c.relativePath = fe.relativePath;
                c.reason = cur.isReparseOrUnsafe ? ConflictReason::UnsafeTargetPath : ConflictReason::ReadError;
                c.diagnosticEn = cur.errorEn;
                res.conflicts.push_back(std::move(c));
                continue;
            }
            bool matchesBaseline = (!fe.baselineExisted && !cur.exists) ||
                                   (fe.baselineExisted && cur.exists && cur.sha256 == fe.baselineSha256);
            bool matchesCandidate = (cur.exists && cur.sha256 == fe.candidateSha256);
            if (!matchesBaseline && !matchesCandidate)
            {
                FileConflict c;
                c.relativePath = fe.relativePath;
                c.reason = ConflictReason::ContentHashMismatch;
                c.baselineSha256 = fe.baselineSha256;
                c.currentSha256 = cur.sha256;
                c.candidateSha256 = fe.candidateSha256;
                c.canonicalTargetPath = evidence::PathToUtf8(canonicalRoot / evidence::Utf8ToPath(fe.relativePath));
                c.stagedCandidatePath = evidence::PathToUtf8(stagedRoot / evidence::Utf8ToPath(fe.relativePath));
                c.diagnosticEn = "File " + fe.relativePath +
                                 " on disk matches neither baseline nor candidate; refusing to overwrite user edit during recovery.";
                res.conflicts.push_back(std::move(c));
            }
        }

        if (!res.conflicts.empty())
        {
            journal.state = JournalState::ConflictDetected;
            return finish(PublicationDisposition::ConflictDetected,
                            "Recovery halted: unexpected user modifications detected on disk; preserved all user files.");
        }

        // Decide whether to resume or roll back
        bool canResume = (mode == RecoveryMode::ResumeOrRollback);
        if (canResume)
        {
            for (auto const& fe : journal.files)
            {
                DiskFileObservation cand = ObserveDiskFile(stagedRoot, fe.relativePath);
                if (!cand.readOk || !cand.exists || cand.sha256 != fe.candidateSha256)
                {
                    canResume = false;
                    break;
                }
            }
        }

        if (canResume)
        {
            for (auto& fe : journal.files)
            {
                DiskFileObservation cur = ObserveDiskFile(canonicalRoot, fe.relativePath);
                if (!(cur.exists && cur.sha256 == fe.candidateSha256 && cur.byteSize == fe.candidateByteSize))
                {
                    fs::path src = stagedRoot / evidence::Utf8ToPath(fe.relativePath);
                    fs::path dst = canonicalRoot / evidence::Utf8ToPath(fe.relativePath);
                    std::string cpErr;
                    if (!CopyFileVerifiedAtomic(src, dst, fe.candidateSha256, tempSuffix, cpErr))
                    {
                        journal.state = JournalState::InterruptedUnknown;
                        return finish(PublicationDisposition::InterruptedUnknown,
                                        "Resume failed while writing " + fe.relativePath + ": " + cpErr);
                    }
                }
                DiskFileObservation post = ObserveDiskFile(canonicalRoot, fe.relativePath);
                if (!post.readOk || !post.exists || post.sha256 != fe.candidateSha256 || post.byteSize != fe.candidateByteSize)
                {
                    journal.state = JournalState::InterruptedUnknown;
                    return finish(PublicationDisposition::InterruptedUnknown,
                                    "Post-resume verification failed for " + fe.relativePath + ".");
                }
                fe.opState = FileOpState::Verified;
            }
            journal.state = JournalState::Published;
            journal.publishedAtUtc = evidence::CurrentUtcTimestampMs();
            return finish(PublicationDisposition::Published,
                            "Resumed interrupted publication cleanly and verified all published SHA-256 bytes.");
        }

        // Rollback to pre-publication baseline from verified backups
        for (auto& fe : journal.files)
        {
            fs::path target = canonicalRoot / evidence::Utf8ToPath(fe.relativePath);
            if (fe.baselineExisted)
            {
                DiskFileObservation cur = ObserveDiskFile(canonicalRoot, fe.relativePath);
                if (!(cur.exists && cur.sha256 == fe.baselineSha256 && cur.byteSize == fe.baselineByteSize))
                {
                    fs::path bak = evidence::Utf8ToPath(fe.backupFilePath);
                    std::string cpErr;
                    if (!CopyFileVerifiedAtomic(bak, target, fe.baselineSha256, tempSuffix, cpErr))
                    {
                        journal.state = JournalState::InterruptedUnknown;
                        return finish(PublicationDisposition::InterruptedUnknown,
                                        "Rollback failed restoring backup for " + fe.relativePath + ": " + cpErr);
                    }
                }
                DiskFileObservation restored = ObserveDiskFile(canonicalRoot, fe.relativePath);
                if (!restored.readOk || !restored.exists ||
                    restored.sha256 != fe.baselineSha256 || restored.byteSize != fe.baselineByteSize)
                {
                    journal.state = JournalState::InterruptedUnknown;
                    return finish(PublicationDisposition::InterruptedUnknown,
                                    "Rollback verification failed for " + fe.relativePath + ".");
                }
            }
            else
            {
                std::error_code rmEc;
                if (fs::exists(target, rmEc))
                {
                    fs::remove(target, rmEc);
                    if (rmEc)
                    {
                        journal.state = JournalState::InterruptedUnknown;
                        return finish(PublicationDisposition::InterruptedUnknown,
                                        "Rollback failed removing newly created file " + fe.relativePath + ": " + rmEc.message());
                    }
                }
            }
            fe.opState = FileOpState::RolledBack;
        }

        journal.state = JournalState::RolledBack;
        return finish(PublicationDisposition::RolledBack,
                        "Interrupted publication cleanly rolled back; exact baseline bytes restored and verified.");
    }
}
