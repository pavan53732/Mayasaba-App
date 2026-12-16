#include "Storage.h"
#include "CanonicalJson.h"
#include "RetentionPolicy.h"
#include "ProjectRoot.h"
#include "NativeIds.h"
#include "ProtectedDraft.h"
#include "Sha256Hex.h"
#include <filesystem>
#include <fstream>
#include <utility>
#include <sstream>
#include <iomanip>
#include <unordered_set>
#include <unordered_map>
#include <array>
#include <optional>
#include <string_view>
#include <thread>
#include <chrono>
#include <algorithm>
#include <cwctype>
#include <memory>
#include <cctype>
#include <cstdint>
#include <ctime>
#ifdef _WIN32
#include <shlobj.h>
#include <bcrypt.h>
#endif

namespace mayasaba
{
    namespace
    {
        // Capacity observation installed for the next construction. It has to be reachable
        // before a Storage exists, which is the point: a setter that only works after
        // opening cannot test whether opening itself is gated correctly.
        std::function<Storage::CapacityObservation()>& OpenCapacityProbe()
        {
            static std::function<Storage::CapacityObservation()> probe;
            return probe;
        }
    }

    namespace
    {
        // One translation for every path that can fail because a statement was denied.
        // SQLite reports an authorizer denial as SQLITE_AUTH with the bare message
        // "not authorized"; admission and the authorizer backstop must be
        // indistinguishable to a caller, so prepare, step and exec all surface the
        // same quarantine explanation.
        inline std::string StatementFailureMessage(sqlite3* db, int rc, char const* sqliteExecMessage = nullptr)
        {
            if (rc == SQLITE_AUTH)
            {
                return "The store is quarantined after an unconfirmed transaction rollback, so this change was "
                       "refused. Reopen the project store and reconcile the unresolved submission before retrying.";
            }
            return sqliteExecMessage ? sqliteExecMessage : sqlite3_errmsg(db);
        }
        struct Statement
        {
            sqlite3_stmt* value{};
            Statement(sqlite3* db, char const* sql)
            {
                auto const rc = sqlite3_prepare_v2(db, sql, -1, &value, nullptr);
                if (rc != SQLITE_OK)
                    throw std::runtime_error(StatementFailureMessage(db, rc));
            }
            ~Statement() { if (value) sqlite3_finalize(value); }
            Statement(Statement const&) = delete;
            Statement& operator=(Statement const&) = delete;
        };

#ifdef _WIN32
        inline std::string WideToUtf8(std::wstring const& w)
        {
            if (w.empty()) return {};
            int size = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
            std::string s(size, '\0');
            WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), size, nullptr, nullptr);
            return s;
        }
        inline std::wstring Utf8ToWide(std::string const& s)
        {
            if (s.empty()) return {};
            int size = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
            std::wstring w(size, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), size);
            return w;
        }

        struct FileHashResult
        {
            bool success{false};
            uint64_t size{0};
            std::string sha256;
            std::string error;
        };

        inline FileHashResult ComputeSha256FromHandle(HANDLE hFile)
        {
            FileHashResult res;
            if (hFile == INVALID_HANDLE_VALUE)
            {
                res.error = "Invalid handle";
                return res;
            }

            LARGE_INTEGER size{};
            if (!GetFileSizeEx(hFile, &size))
            {
                res.error = "Cannot query file size";
                return res;
            }
            res.size = static_cast<uint64_t>(size.QuadPart);

            LARGE_INTEGER zero{};
            SetFilePointerEx(hFile, zero, nullptr, FILE_BEGIN);

            BCRYPT_ALG_HANDLE hAlg = nullptr;
            NTSTATUS status = BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
            if (!BCRYPT_SUCCESS(status))
            {
                res.error = "BCryptOpenAlgorithmProvider failed";
                return res;
            }

            DWORD hashObjSize = 0, dataLen = 0;
            status = BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, (PBYTE)&hashObjSize, sizeof(DWORD), &dataLen, 0);
            if (!BCRYPT_SUCCESS(status) || hashObjSize == 0)
            {
                BCryptCloseAlgorithmProvider(hAlg, 0);
                res.error = "BCryptGetProperty failed";
                return res;
            }

            std::vector<BYTE> hashObj(hashObjSize);
            BCRYPT_HASH_HANDLE hHash = nullptr;
            status = BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0);
            if (!BCRYPT_SUCCESS(status))
            {
                BCryptCloseAlgorithmProvider(hAlg, 0);
                res.error = "BCryptCreateHash failed";
                return res;
            }

            constexpr DWORD BUFFER_SIZE = 64 * 1024;
            std::vector<BYTE> buffer(BUFFER_SIZE);
            DWORD bytesRead = 0;
            uint64_t totalRead = 0;
            bool readError = false;

            while (true)
            {
                BOOL ok = ReadFile(hFile, buffer.data(), BUFFER_SIZE, &bytesRead, nullptr);
                if (!ok)
                {
                    readError = true;
                    res.error = "ReadFile returned error " + std::to_string(GetLastError());
                    break;
                }
                if (bytesRead == 0)
                {
                    break;
                }
                totalRead += bytesRead;
                status = BCryptHashData(hHash, buffer.data(), bytesRead, 0);
                if (!BCRYPT_SUCCESS(status))
                {
                    readError = true;
                    res.error = "BCryptHashData failed";
                    break;
                }
            }

            if (readError || totalRead != res.size)
            {
                if (!readError) res.error = "File size mismatch during read";
                BCryptDestroyHash(hHash);
                BCryptCloseAlgorithmProvider(hAlg, 0);
                return res;
            }

            BYTE hash[32];
            status = BCryptFinishHash(hHash, hash, 32, 0);
            BCryptDestroyHash(hHash);
            BCryptCloseAlgorithmProvider(hAlg, 0);

            if (!BCRYPT_SUCCESS(status))
            {
                res.error = "BCryptFinishHash failed";
                return res;
            }

            std::ostringstream ss;
            for (int i = 0; i < 32; ++i)
            {
                ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
            }
            res.sha256 = ss.str();
            res.success = true;
            return res;
        }

        inline FileHashResult ComputeFileSha256Safe(std::wstring const& path)
        {
            FileHashResult res;
            if (path.empty())
            {
                res.error = "Path is empty";
                return res;
            }

            HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile == INVALID_HANDLE_VALUE)
            {
                hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_READONLY, nullptr);
            }
            if (hFile == INVALID_HANDLE_VALUE)
            {
                res.error = "Cannot open file";
                return res;
            }

            res = ComputeSha256FromHandle(hFile);
            CloseHandle(hFile);
            return res;
        }

        inline std::string ComputeFileSha256(std::wstring const& path, uint64_t* outSize = nullptr)
        {
            auto res = ComputeFileSha256Safe(path);
            if (!res.success) return {};
            if (outSize) *outSize = res.size;
            return res.sha256;
        }

        inline std::wstring GetCanonicalPathFromHandle(HANDLE hFile)
        {
            std::vector<wchar_t> buffer(MAX_PATH);
            DWORD len = GetFinalPathNameByHandleW(hFile, buffer.data(), static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            if (len >= buffer.size())
            {
                buffer.resize(len + 1);
                len = GetFinalPathNameByHandleW(hFile, buffer.data(), static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            }
            if (len == 0) return {};
            std::wstring path(buffer.data(), len);
            if (path.rfind(L"\\\\?\\", 0) == 0) path = path.substr(4);
            return path;
        }

        inline std::wstring GetCanonicalDirectoryPath(std::wstring const& dirPath)
        {
            HANDLE h = CreateFileW(dirPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (h == INVALID_HANDLE_VALUE) return {};
            auto res = GetCanonicalPathFromHandle(h);
            CloseHandle(h);
            return res;
        }

        // Returns the lowercase hex SHA-256 of `input`, or std::nullopt when any BCrypt
        // operation fails. Callers must treat nullopt as "no integrity signature available"
        // and fail closed; a partially-initialised digest must never be emitted.
        // The digest is the full 32 bytes (64 hex characters) per the registry's
        // Sha256 definition (^[0-9a-f]{64}$).
        inline std::optional<std::string> ComputeStringHashHex(std::string_view input)
        {
            if (input.size() > static_cast<size_t>(ULONG_MAX)) return std::nullopt;

            BCRYPT_ALG_HANDLE hAlg = nullptr;
            NTSTATUS status = BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
            if (!BCRYPT_SUCCESS(status)) return std::nullopt;

            struct AlgCloser
            {
                BCRYPT_ALG_HANDLE handle;
                ~AlgCloser() { if (handle) BCryptCloseAlgorithmProvider(handle, 0); }
            } algCloser{ hAlg };

            DWORD hashObjSize = 0, dataLen = 0;
            status = BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH,
                reinterpret_cast<PBYTE>(&hashObjSize), sizeof(DWORD), &dataLen, 0);
            if (!BCRYPT_SUCCESS(status) || hashObjSize == 0) return std::nullopt;

            std::vector<BYTE> hashObj(hashObjSize);

            BCRYPT_HASH_HANDLE hHash = nullptr;
            status = BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0);
            if (!BCRYPT_SUCCESS(status)) return std::nullopt;

            struct HashCloser
            {
                BCRYPT_HASH_HANDLE handle;
                ~HashCloser() { if (handle) BCryptDestroyHash(handle); }
            } hashCloser{ hHash };

            status = BCryptHashData(hHash,
                reinterpret_cast<PBYTE>(const_cast<char*>(input.data())),
                static_cast<ULONG>(input.size()), 0);
            if (!BCRYPT_SUCCESS(status)) return std::nullopt;

            std::array<BYTE, 32> digest{};
            status = BCryptFinishHash(hHash, digest.data(), static_cast<ULONG>(digest.size()), 0);
            if (!BCRYPT_SUCCESS(status)) return std::nullopt;

            static char const* kHex = "0123456789abcdef";
            std::string hex;
            hex.reserve(digest.size() * 2);
            for (BYTE byte : digest)
            {
                hex.push_back(kHex[byte >> 4]);
                hex.push_back(kHex[byte & 0x0F]);
            }
            return hex;
        }
#endif

        inline bool IsEnglishSafeImpl(std::string_view text, bool allowAgentTokens,
                                      std::vector<std::string> const& extraTokens)
        {
            if (text.empty()) return false;

            // 1. Byte and character check: all characters must be standard whitespace,
            // printable ASCII (0x20..0x7E), or approved multi-byte English typography
            size_t i = 0;
            while (i < text.size())
            {
                unsigned char c = static_cast<unsigned char>(text[i]);
                if (c == '\t' || c == '\n' || c == '\r')
                {
                    i++;
                    continue;
                }
                if (c >= 0x20 && c <= 0x7E)
                {
                    i++;
                    continue;
                }
                // Check allowed multi-byte UTF-8 English typography: smart quotes, dashes, ellipsis, nbsp
                if (c == 0xC2 && (i + 1 < text.size()) && static_cast<unsigned char>(text[i + 1]) == 0xA0)
                {
                    i += 2;
                    continue;
                }
                if (c == 0xE2 && (i + 2 < text.size()))
                {
                    unsigned char c2 = static_cast<unsigned char>(text[i + 1]);
                    unsigned char c3 = static_cast<unsigned char>(text[i + 2]);
                    if (c2 == 0x80)
                    {
                        if (c3 >= 0x90 && c3 <= 0xBF)
                        {
                            i += 3;
                            continue;
                        }
                    }
                }
                return false;
            }

            // 2. Tokenize text into whitespace-delimited tokens
            std::vector<std::string> tokens;
            std::string curTok;
            for (char ch : text)
            {
                if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
                {
                    if (!curTok.empty())
                    {
                        tokens.push_back(std::move(curTok));
                        curTok.clear();
                    }
                }
                else
                {
                    curTok.push_back(ch);
                }
            }
            if (!curTok.empty())
            {
                tokens.push_back(std::move(curTok));
            }

            if (tokens.empty()) return false;

            // 3. Conservative positive validation of source prose against an English lexicon.
            //
            // This check does not prove that arbitrary prose is English, and no caller may
            // present a pass as such a proof. It is the positive half of a fail-closed
            // filter: when language eligibility cannot be positively established, the
            // content preview is withheld and only metadata is shown. Presence of
            // punctuation, digits or underscores grants no permission, and one
            // unrecognized token is enough to withhold the preview.
            //
            // The vocabulary is deliberately broad with everyday English, because a filter
            // that rejects ordinary prose withholds content the user can lawfully read. It
            // stays strict about non-Latin scripts, mixed-script tokens and words it does
            // not know. The previous list omitted high-frequency function words such as
            // "of", "not", "one", "no" and "like", so ordinary English was refused.
            static constexpr std::string_view englishVocabulary =
                // Articles, determiners, pronouns, quantifiers
                "a an the this that these those i you he she it we they me him her us them my your his its "
                "our their mine yours hers ours theirs myself yourself himself herself itself ourselves "
                "themselves who whom whose which what when where why how whoever whatever whichever "
                "whether either neither each every all any some none both few many much more most less "
                "least several other another such same own only one two three four five six seven eight "
                "nine ten eleven twelve thirteen fourteen fifteen sixteen seventeen eighteen nineteen "
                "twenty thirty forty fifty sixty seventy eighty ninety hundred thousand million billion "
                "trillion dozen quarter half zero first second third fourth fifth sixth seventh eighth "
                "ninth tenth last next "
                // Prepositions and conjunctions
                "of in on at to for with from by about into through during before after above below "
                "between under over up down out off across against along among around behind beyond near "
                "since until within without upon onto toward towards per via than as and or but nor so if "
                "because although though while unless whereas whilst then thus hence therefore however "
                "moreover furthermore nevertheless nonetheless instead otherwise meanwhile "
                // Auxiliaries and modals
                "be is am are was were been being have has had having do does did done doing will would "
                "shall should can could may might must ought need dare used "
                // Common verbs, including irregular past forms
                "accept achieve acknowledge acquire act adapt add address adjust admit adopt advance advise "
                "affect agree aim align allocate allow alter analyze announce answer anticipate appear apply "
                "appreciate approach approve argue arrange arrive assess assign assist assume assure attach "
                "attack attempt attend attract avoid await back balance base bear beat become begin begun "
                "behave belong benefit block borrow bother break broke broken bring brought broaden build "
                "built burn buy bought calculate call came capture care carry catch caught cause challenge "
                "change charge check choose chose chosen cite claim clarify clean clear close collect "
                "combine come comment commit communicate compare compete compile complete compose compute "
                "conclude conduct confirm connect consider consist constitute construct consult consume "
                "contain continue contribute control convert convince correct cost count cover create "
                "critique cross cut deal decide declare decline decrease define delay deliver demand "
                "demonstrate deny depend describe design desire destroy detect determine develop differ "
                "direct disagree discover discuss dismiss display distribute divide document double doubt "
                "draft draw drew drawn drive drove driven drop earn edit effect eliminate employ enable "
                "encourage end enforce ensure enter establish estimate evaluate examine exceed exchange "
                "exclude execute exhibit exist expand expect explain explore express extend face fail fall "
                "fell fallen favor fear feature feel felt fetch fight figure file fill filter find finish "
                "fit fix fly flew flown focus follow force forecast forget forgot forgotten form forward "
                "frame fulfill fund gain gather generate get give gave given go went gone govern grant grow "
                "grew grown guarantee handle hang happen harm hate head hear heard help hide highlight "
                "hire hold held honor hope host identify ignore illustrate imagine implement imply import "
                "impose improve include incorporate increase indicate influence inform inherit initiate "
                "injure insert insist inspect install intend interact interpret introduce invest "
                "investigate invite involve isolate issue join judge justify keep kept kick know knew known "
                "label land last launch lead led learn leave left lend let level lie lift light like limit "
                "link list listen live load locate lock look lose lost love lower maintain make made manage "
                "map mark match matter mean meant measure meet met mention merge migrate mind minimize miss "
                "mitigate mix modify monitor mount move multiply name navigate need negotiate note notice "
                "number observe obtain occur offer open operate oppose optimize order organize output "
                "overcome override overwrite own pack pair parse pass pause pay paid perform permit "
                "persist pick place plan play please point poll prepare present preserve prevent print "
                "prioritize proceed process produce prohibit promise promote prompt propose protect prove "
                "provide publish pull purchase push put qualify query question quote raise ran range rate "
                "reach react read realize reason rebuild receive recognize recommend reconcile record "
                "recover reduce refer reflect refuse regard register reject relate release rely remain "
                "remember remind remove render repeat replace reply report represent request require "
                "rescue reserve reset resolve respond restore restrict result retain retrieve return "
                "reveal reverse review revise reward rewrite ride rise risk roll round rule run satisfy "
                "save say said scan schedule score search secure see saw seen seek seem select sell send "
                "sent separate serve set settle share shift ship shorten show showed shown shrink shut "
                "sign signal simplify sit sat skip sleep slept slow solve sort sound specify spend spent "
                "split spread stand stood start state stay step stick stop store stream strengthen strike "
                "strip study submit succeed suffer suggest summarize supply support suppose suppress "
                "surface survive suspend switch take took taken talk target teach taught tell tend "
                "terminate test thank think thought throw threw thrown tie track train transfer transform "
                "treat trigger trust try turn type understand understood undertake unify update upgrade "
                "upload use used utilize validate value vary verify view visit vote wait wake walk want "
                "warn watch wear wore worn weigh welcome win won withdraw wish work worry write wrote "
                "written "
                // Common nouns
                "ability access account accuracy action activity address age agency agent agreement aim "
                "air algorithm alternative amount analysis answer application approach area argument art "
                "article aspect assessment asset assumption attention attitude authority availability "
                "average awareness background backup balance barrier base basis batch behavior benefit "
                "body book boundary branch budget bug build business byte card case category cause cell "
                "center century chain chance change channel chapter character charge chart check child "
                "choice circumstance city claim class client code collection column combination comment "
                "commission committee community company comparison compatibility complexity component "
                "composition concept concern conclusion condition configuration conflict consequence "
                "consideration consistency constraint construction contact content context control "
                "conversation copy core corner cost council count country couple course court coverage "
                "criteria criterion culture currency current customer cut damage data database date day "
                "deal death debt decision declaration decline default defect definition degree delay "
                "delivery demand department dependency description design desire detail detail detection "
                "development device difference difficulty dimension direction directory discipline "
                "discovery discussion disk display distinction distribution document domain door draft "
                "drive duty edge effect effort element emergency employee end energy engine entry "
                "environment epoch error essay estimate evaluation event evidence example exception "
                "exchange execution exercise existence expansion expectation experience experiment "
                "expert explanation exposure expression extension extent facility fact factor failure "
                "family feature fee field figure file filename filter finding firm flag floor flow focus "
                "folder force form format foundation frame framework freedom function funding game gap "
                "general goal good government grade grant group growth guarantee guard guidance guideline "
                "habit hand handle harm hash head health height help history hold home hope hour house "
                "human hypothesis idea identity image impact implementation importance impression "
                "improvement incident inclusion increase independence index individual industry "
                "information infrastructure initial input inquiry inside insight instance institution "
                "instruction instrument integration integrity intent intention interest interface "
                "interpretation interval intervention inventory investigation investment issue item job "
                "journal judgment jurisdiction key kind knowledge label lack language law layer leader "
                "learning lease length level library license life limit line link list literature load "
                "loan local location log logic loss lot maintenance management manager manner map margin "
                "market master match material matrix matter meaning measure mechanism media medium "
                "member memory mention message method metric middle minimum minute mission mistake mode "
                "model modification module moment money month move movement name nation nature need "
                "network news node noise norm note notice notion number object objective obligation "
                "observation obstacle occasion offer office operation opinion opportunity option order "
                "organization origin outcome output overview owner page paper paragraph parameter "
                "parent part participant partner party passage path pattern pause payment peak peer "
                "percentage performance period permission person perspective phase phone phrase place "
                "plan platform point policy position possibility potential power practice precedent "
                "precision preference premise preparation presence pressure price principle priority "
                "procedure process product production profile program progress project promise property "
                "proposal proposition protection protocol provision publication purpose quality quantity "
                "question quota race range rate ratio reach reaction reader reason receipt record "
                "recovery reference region register relation relationship release relevance reliability "
                "remainder remark removal repair repeat replacement report representation request "
                "requirement rescue research reserve resolution resource respect response "
                "responsibility rest result retention review revision reward risk role room root route "
                "rule run safety sample satisfaction scale schedule scope score screen search section "
                "security segment selection sense sequence series service session set setting severity "
                "shape share shift side sign signal signature size situation skill slice source space "
                "specification speed stability staff stage stake standard start state statement status "
                "step stock storage story strategy stream strength stress structure study style subject "
                "submission subset substance success suggestion summary supply support surface survey "
                "switch symbol system table tag target task team technique technology term test text "
                "theme theory thing thread threat threshold time timestamp title token tool topic total "
                "trace track trade traffic training transaction transfer transformation transition "
                "treatment trend trial trigger trust truth turn type unit usage user utility validation "
                "validity value variable variant vector version view violation vision visit voice "
                "volume wait wall want warning way weakness wealth web week weight window wish word "
                "work worker workflow workspace world worry worth writing year zone "
                // Adjectives
                "able absent absolute abstract acceptable accessible accurate active actual additional "
                "adequate adjacent administrative advanced adverse affected aggressive alert alive "
                "alone alternate alternative amazing ambiguous ancient angry annual anonymous apparent "
                "applicable appropriate approximate arbitrary architectural artificial assistant "
                "associated atomic attractive audio automatic available average aware awful bad "
                "balanced bare basic beautiful beneficial best better big binary blank blind blocked "
                "blue bold brief bright broad broken brown busy calm capable capital careful casual "
                "central certain cheap chief chronic circular civic civil classic clean clear clever "
                "clinical closed coarse cognitive cold collaborative collective commercial common "
                "compact comparable compatible competitive complete complex compliant comprehensive "
                "compulsory concrete conditional confident confidential consecutive conscious "
                "considerable consistent constant constitutional contemporary content contiguous "
                "continuous conventional convenient cool cooperative core corporate correct costly "
                "critical crucial cultural cumulative current custom daily dark dead deaf dear decent "
                "deep default defensive definite deliberate delicate dense dependent deployed detailed "
                "different difficult digital direct dirty disabled distant distinct distinguished "
                "diverse domestic dominant double doubtful dry dual due dull dynamic eager early "
                "eastern easy economic educational effective efficient eight either elderly electric "
                "electronic elegant eligible embedded emotional empty enabled enormous entire equal "
                "equivalent essential eternal ethical even eventual evident exact excellent "
                "exceptional excessive exclusive exotic expected expensive experimental explicit "
                "external extra extreme fair faithful familiar famous fast fatal favorable federal "
                "fellow few fierce final financial fine finite firm fiscal fit five fixed flat "
                "flexible fluent following foreign formal former forth forward four fragile free "
                "frequent fresh friendly full functional fundamental funny future general generic "
                "gentle genuine given glad global golden good gradual grand grateful great green grey "
                "gross guilty half handy happy hard harmful harsh healthy heavy helpful hidden high "
                "historical hollow holy honest horizontal hostile hot huge human humble hundred ideal "
                "identical idle ill illegal immediate immense immune imperative imperial implicit "
                "important impossible impressive inadequate inclined independent indirect individual "
                "industrial inevitable infinite informal inherent initial inner innocent innovative "
                "intact integral intelligent intense interactive interested interesting internal "
                "international intimate invalid invisible involved inward iron irregular isolated "
                "joint just keen key kind known large last late later latter lazy leading least left "
                "legal legislative lengthy less level liable liberal light likely limited linear "
                "liquid literary little live lively local logical lonely long loose lost loud low "
                "loyal lucky major male manual marginal marine massive material mathematical mature "
                "maximum mean medical medium mental mere middle mild military minimal minimum minor "
                "minute mixed mobile moderate modern modest moral multiple mutual narrow national "
                "native natural naval near necessary negative nervous neutral new next nice noble "
                "noisy nominal normal northern notable novel numerous objective obvious occasional "
                "odd official old only open opposite optimal ordinary organic original other outer "
                "outgoing outside overall overseas own painful parallel partial particular passive "
                "past patient peaceful peculiar perfect permanent persistent personal physical "
                "plain pleasant pleased plus polite poor popular portable positive possible "
                "potential powerful practical precious precise predictable pregnant preliminary "
                "premium prepared present presidential pretty previous primary prime principal "
                "prior private probable productive professional profound progressive prominent "
                "prompt proper proportional protective proud provincial public pure qualified quick "
                "quiet random rapid rare raw ready real realistic reasonable recent recursive red "
                "reduced redundant regional regular relative relevant reliable religious reluctant "
                "remaining remarkable remote repeated representative residential resilient "
                "resistant responsible retail rich right rigid ripe rival robust romantic rough "
                "round routine royal rural sacred sad safe same satisfied scarce scientific "
                "secondary secret secure select senior sensible sensitive separate serious seven "
                "severe shallow sharp sheer short shy sick significant silent silly similar simple "
                "single skilled slight slim slow small smart smooth social soft solar sole solid "
                "sophisticated sound sour southern spare spatial special specific spectacular "
                "spiritual splendid stable standard static statistical steady steep stiff still "
                "straight strange strategic strict strong structural stupid subsequent substantial "
                "subtle successful successive sudden sufficient suitable summary super superb "
                "superior sure surplus surprising suspicious sweet swift symbolic tactical tall "
                "technical temporary tender tense terminal terrible tertiary thick thin third "
                "thorough three tight tiny tired tolerant top total tough toxic traditional tragic "
                "transparent tremendous tropical true typical ugly ultimate unable uncertain under "
                "unique united universal unknown unusual upper upset urban urgent useful usual "
                "vague valid valuable variable various vast verbal vertical viable vibrant vicious "
                "visible visual vital vivid vocal voluntary vulnerable warm weak wealthy weekly "
                "weird welcome western wet white whole wide wild willing wise wonderful wooden "
                "worried worse worst worthy wrong yellow young "
                // Adverbs and connectives
                "abroad absolutely accordingly accurately actually additionally admittedly "
                "afterwards again ago ahead almost alone along already also alternatively always "
                "annually apparently approximately around aside automatically away backward badly "
                "barely basically before behind below beneath beside besides better between beyond "
                "briefly broadly carefully certainly cheaply clearly closely commonly completely "
                "consequently considerably consistently constantly correctly currently daily "
                "deeply definitely deliberately directly downward dramatically earlier easily "
                "effectively efficiently elsewhere entirely equally especially essentially "
                "eventually ever exactly exceedingly excessively exclusively explicitly extremely "
                "fairly far fast finally firmly first forever fortunately forward frequently fully "
                "furthermore generally gently gradually greatly hardly heavily hence highly "
                "honestly hopefully immediately increasingly indeed independently inevitably "
                "initially instead inward largely last lately later least less likely likewise "
                "literally little locally long mainly merely mildly mostly much namely naturally "
                "nearly necessarily neither never nevertheless newly next no nobody none "
                "nonetheless nor normally not notably nothing now nowhere obviously occasionally "
                "often once only openly otherwise out outside over overall particularly partly "
                "perhaps permanently personally plainly please poorly possibly potentially "
                "practically precisely preferably presumably previously primarily probably "
                "properly quickly quite rarely rather readily really recently regularly "
                "relatively remarkably repeatedly respectively rightly roughly routinely sadly "
                "scarcely second seldom seriously severely sharply shortly significantly "
                "similarly simply since slightly slowly so sometime sometimes soon specifically "
                "steadily still straight strongly subsequently substantially successfully "
                "suddenly sufficiently surely then thereafter therefore thoroughly though thus "
                "today together tomorrow tonight too totally traditionally truly twice typically "
                "ultimately under unfortunately uniformly uniquely unlikely until unusually up "
                "upon usually utterly very virtually voluntarily well whatever when whenever "
                "where whereas wherever whether while wholly widely willingly within without "
                "worse yes yesterday yet "
                // Domain, software, engineering and testing vocabulary
                "api array assertion attribute authentication authorization bitmap breakpoint "
                "buffer cache callback certificate channel checkpoint checksum cli codec cluster "
                "commit compiler compression concatenation connection console constant container "
                "contract controller cookie corruption counter cpu credential cursor daemon "
                "dataset debug decimal decoder deploy deployment descriptor desktop destination "
                "diagnostic dictionary diff digest disable dispatch download driver dump "
                "duplicate edition element email encode encryption endpoint enum escape "
                "evidence executable experiment export factory fallback fetch firmware fragment "
                "gateway generation generator graph grid hardware header heap hierarchy host html "
                "http icon identifier image import inference install instruction integer "
                "interrupt iteration json kernel latency launch layer lease ledger lifecycle "
                "load lock log login loop machine macro manifest markup memory menu message "
                "metadata migration mode module monitor mutex namespace native network "
                "notification null offset operation operator option output package packet "
                "panel parameter parse parser partition password patch path pattern payload peer "
                "permission persistence pipeline pixel platform plugin pointer policy port "
                "portal preference prefix preview process processor profile prompt property "
                "provider proxy publish queue quota race record recovery redirect renderer "
                "reply repository request requirement resource response result retry revision "
                "rollback route runtime schema script search secret sector server service "
                "session setting sha shadow shell signature slice snapshot socket source "
                "spec sql sqlite stack staging statement status storage stream string "
                "submission subset suffix suite summary switch symbol syntax table tag target "
                "task template tenant test testing thread threshold timestamp token tool trace traffic "
                "transaction transfer transform transport tree trigger tuple type unit update "
                "upload utility validation value variable variant vector version view virtual "
                "volume warning web widget window worker workflow workspace wrapper write "
                "mayasaba english prose markdown spec hello drag drop details detail rule "
                "rules task tasks action actions directory results found unresolved "
                "restriction recheck remove reopen eligible sha guid uuid composite "
                "attribute handle containment canonical managed manage management isolate "
                "isolated isolation verify verified modify modified modification limits "
                "limit requests authorize authorized authorization within second seconds "
                "race races criteria matrix invariant invariants "
                // Everyday words carried over from the original narrower list, plus the
                // inflections and domain nouns that ordinary technical prose uses. These
                // are listed explicitly rather than left to the suffix rules so a change
                // to the stemmer cannot silently narrow what the user is allowed to read.
                "acceptance added agreed allowed appeared ask asked attachment attachments began "
                "believe believed building bytes called car carried caused changed chat committed "
                "considered continued covered created decided developed die died drafts education "
                "explained eye false files followed foot friend got gotten ground happened heart "
                "here hit hoped included info inspection learned listened lived looked morning "
                "moved night offered opened others passed pending people percent played pointed "
                "problem produced provided pulled raised reached received remained remembered "
                "reported required returned road seemed served site speak spoke spoken staged "
                "stayed stopped street suggested supported there told town tried verification "
                "verifies verified verifying waited walked wanted war watched water worked "
                "orchestrator controller agent agents lease leases barrier epoch council "
                "requirement requirements decision decisions review reviews peer peers "
                "reply replies response responses "
                // Peer review, synthesis, and arithmetic English prose vocabulary
                "unanimous consensus disagreement disagreements omission omissions omit omitted omits "
                "unsupported unverified unresolved unfounded unrelated unambiguous unchanged unclear "
                "unexpected incomplete inconsistent incorrect inaccurate insufficient discrepancy contradiction "
                "clarity completeness conciseness concise faithfulness fidelity synthesis synthesize "
                "consolidate consolidated consolidation divergence alignment phrasing wording tone "
                "grammar grammatical spelling typo formatting verbatim arithmetic sum addition "
                "calculation equation factual nuance caveats caveat substantive minimal trivial nit nits";

            static std::unordered_set<std::string_view> const englishLexicon = []()
            {
                std::unordered_set<std::string_view> set;
                std::size_t index = 0;
                while (index < englishVocabulary.size())
                {
                    while (index < englishVocabulary.size() && englishVocabulary[index] == ' ') ++index;
                    std::size_t const start = index;
                    while (index < englishVocabulary.size() && englishVocabulary[index] != ' ') ++index;
                    if (index > start) set.insert(englishVocabulary.substr(start, index - start));
                }
                return set;
            }();

            // Productive English bound prefixes. They carry no lexical meaning alone, so a
            // hyphenated compound may use one as a part ("re-verified", "non-English",
            // "self-hosted") without the prefix itself being a dictionary word. This is
            // only a licence for the prefix part; the remaining parts must still be
            // recognized words, so an unrecognized stem still fails the whole token.
            static constexpr std::string_view boundPrefixes =
                "re non pre post sub super anti auto co counter de dis ex in inter intra "
                "meta micro mini multi over semi under un up out cross well self half "
                "full low high long short mid near off on one two three all any ever never "
                "by side end front back top bottom left right hard soft fast slow";
            auto isBoundPrefix = [](std::string_view part) -> bool
            {
                std::size_t index = 0;
                while (index < boundPrefixes.size())
                {
                    while (index < boundPrefixes.size() && boundPrefixes[index] == ' ') ++index;
                    std::size_t const start = index;
                    while (index < boundPrefixes.size() && boundPrefixes[index] != ' ') ++index;
                    if (index > start && part == boundPrefixes.substr(start, index - start)) return true;
                }
                return false;
            };

            auto isRecognizedEnglishWord = [&](std::string_view w) -> bool {

                if (englishLexicon.find(w) != englishLexicon.end()) return true;

                // Standard morphological stems:
                // -s (plural / 3rd person)
                if (w.size() > 3 && w.ends_with("s"))
                {
                    if (englishLexicon.find(w.substr(0, w.size() - 1)) != englishLexicon.end()) return true;
                }
                // -es
                if (w.size() > 4 && w.ends_with("es"))
                {
                    if (englishLexicon.find(w.substr(0, w.size() - 2)) != englishLexicon.end()) return true;
                }
                // -ied -> -y (e.g. verified -> verify, modified -> modify)
                if (w.size() > 4 && w.ends_with("ied"))
                {
                    std::string withY = std::string(w.substr(0, w.size() - 3)) + "y";
                    if (englishLexicon.find(withY) != englishLexicon.end()) return true;
                }
                // -ies -> -y (plural / 3rd person of a consonant+y stem: copies -> copy,
                // carries -> carry, verifies -> verify). Only -ied was handled before, so
                // ordinary plurals were refused.
                if (w.size() > 4 && w.ends_with("ies"))
                {
                    std::string withY = std::string(w.substr(0, w.size() - 3)) + "y";
                    if (englishLexicon.find(withY) != englishLexicon.end()) return true;
                }
                // Doubled final consonant before -ed / -ing (stopped -> stop, running -> run).
                if (w.size() > 4 && (w.ends_with("ed") || w.ends_with("ing")))
                {
                    std::size_t const cut = w.ends_with("ed") ? 2 : 3;
                    std::string_view const stem = w.substr(0, w.size() - cut);
                    if (stem.size() > 2 && stem[stem.size() - 1] == stem[stem.size() - 2])
                    {
                        if (englishLexicon.find(stem.substr(0, stem.size() - 1)) != englishLexicon.end()) return true;
                    }
                }
                // -ed
                if (w.size() > 4 && w.ends_with("ed"))
                {
                    if (englishLexicon.find(w.substr(0, w.size() - 2)) != englishLexicon.end()) return true;
                    if (englishLexicon.find(w.substr(0, w.size() - 1)) != englishLexicon.end()) return true;
                }
                // -ing
                if (w.size() > 5 && w.ends_with("ing"))
                {
                    if (englishLexicon.find(w.substr(0, w.size() - 3)) != englishLexicon.end()) return true;
                    std::string withE = std::string(w.substr(0, w.size() - 3)) + "e";
                    if (englishLexicon.find(withE) != englishLexicon.end()) return true;
                }
                // -ly
                if (w.size() > 4 && w.ends_with("ly"))
                {
                    if (englishLexicon.find(w.substr(0, w.size() - 2)) != englishLexicon.end()) return true;
                }
                return false;
            };

            size_t verifiedEnglishCount = 0;

            for (auto const& token : tokens)
            {
                // Strip surrounding punctuation (e.g. quotes, brackets, semicolons, commas, periods)
                size_t start = 0;
                while (start < token.size() && (ispunct(static_cast<unsigned char>(token[start])) || isspace(static_cast<unsigned char>(token[start]))))
                {
                    start++;
                }
                size_t end = token.size();
                while (end > start && (ispunct(static_cast<unsigned char>(token[end - 1])) || isspace(static_cast<unsigned char>(token[end - 1]))))
                {
                    end--;
                }
                if (start >= end)
                {
                    // Pure punctuation token (e.g. "---", "###", "::"), permitted syntax
                    continue;
                }

                std::string core = token.substr(start, end - start);

                // Check if purely numeric literal (e.g. "123", "3.14")
                bool allDigitsOrDecimal = true;
                bool hasDigits = false;
                for (char ch : core)
                {
                    if (isdigit(static_cast<unsigned char>(ch)))
                    {
                        hasDigits = true;
                    }
                    else if (ch == '.')
                    {
                        // decimal separator
                    }
                    else
                    {
                        allDigitsOrDecimal = false;
                        break;
                    }
                }
                if (allDigitsOrDecimal && hasDigits)
                {
                    // Pure numeric literal, permitted
                    continue;
                }

                if (allowAgentTokens)
                {
                    bool allowedExact = false;
                    for (auto const& allowed : extraTokens)
                    {
                        if (!allowed.empty() && core == allowed)
                        {
                            allowedExact = true;
                            break;
                        }
                    }
                    if (!allowedExact && core.size() == 64)
                    {
                        allowedExact = std::all_of(core.begin(), core.end(), [](unsigned char c) {
                            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
                        });
                    }
                    if (!allowedExact && IsUuid(core))
                    {
                        allowedExact = true;
                    }
                    if (allowedExact)
                    {
                        continue;
                    }
                }

                // If token contains letters mixed with digits, underscores, or punctuation
                // (e.g. "hola1", "hola_mundo", "test_1"), it cannot bypass language verification
                // based solely on token shape.
                std::string word;
                word.reserve(core.size());
                for (char ch : core)
                {
                    word.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
                }

                // A hyphenated compound ("re-verified", "fail-closed", "read-only") is
                // ordinary English prose, and the whole token is not itself a dictionary
                // entry. Each part must pass the same check on its own, so a compound of
                // recognized words is accepted while a compound carrying an unrecognized
                // part still fails closed. Without this, hyphenated prose was rejected.
                // A bound prefix ("re-", "non-", "pre-", "self-", ...) is not a word, so
                // those are permitted as parts; every other part must still be recognized,
                // which is why "hola-mundo" remains refused.
                if (word.find('-') != std::string::npos)
                {
                    std::size_t partStart = 0;
                    while (partStart <= word.size())
                    {
                        std::size_t const dash = word.find('-', partStart);
                        std::size_t const partEnd = (dash == std::string::npos) ? word.size() : dash;
                        std::string_view const part(word.data() + partStart, partEnd - partStart);
                        if (!part.empty() && !isRecognizedEnglishWord(part) && !isBoundPrefix(part))
                        {
                            return false;
                        }
                        if (dash == std::string::npos) break;
                        partStart = dash + 1;
                    }
                    verifiedEnglishCount++;
                    continue;
                }

                // Strip common English apostrophe suffixes (e.g. "user's", "it's", "don't").
                // Contractions are checked before the base word so "can't" reduces to "can"
                // rather than to the non-word "ca", and "won't"/"shan't" are handled by the
                // irregular map below because their stems are not the literal prefix.
                if (word.size() > 2 && word.ends_with("'s")) word.resize(word.size() - 2);
                else if (word == "can't") word = "can";
                else if (word == "won't") word = "will";
                else if (word == "shan't") word = "shall";
                else if (word.size() > 2 && word.ends_with("n't")) word.resize(word.size() - 3);
                else if (word.size() > 3 && word.ends_with("'ve")) word.resize(word.size() - 3);
                else if (word.size() > 3 && word.ends_with("'ll")) word.resize(word.size() - 3);
                else if (word.size() > 3 && word.ends_with("'re")) word.resize(word.size() - 3);
                else if (word.size() > 3 && word.ends_with("'d")) word.resize(word.size() - 2);

                // Word must consist entirely of alphabetic ASCII letters ('a' through 'z')
                bool allLetters = true;
                for (char ch : word)
                {
                    if (ch < 'a' || ch > 'z')
                    {
                        allLetters = false;
                        break;
                    }
                }
                if (!allLetters) return false;

                // EVERY prose word must be recognized by the English lexicon or standard morphological stem.
                // If any prose word cannot be positively verified, fail closed (withhold content preview).
                bool recognized = isRecognizedEnglishWord(word);
                if (!recognized && allowAgentTokens)
                {
                    static constexpr std::string_view agentExtras =
                        "hermes kilo claude mayasaba cli clis bind bound hi hey hello thanks ok okay sure certainly "
                        "greeting greetings perspectives perspective consolidated consolidation reviewer "
                        "reviewers concise brief confirm confirmed confirmation waiting pending blocked "
                        "stopped ready missing unavailable diagnostic diagnostics turn ordinal engineering "
                        "unified faithfully clarification consensus disagreement leakage feedback revision "
                        "revisions approval approvals verification verified independently covers";
                    std::size_t idx = 0;
                    while (idx < agentExtras.size())
                    {
                        while (idx < agentExtras.size() && agentExtras[idx] == ' ') ++idx;
                        std::size_t const s = idx;
                        while (idx < agentExtras.size() && agentExtras[idx] != ' ') ++idx;
                        if (idx > s && word == agentExtras.substr(s, idx - s)) { recognized = true; break; }
                    }
                }
                if (!recognized)
                {
                    return false;
                }

                verifiedEnglishCount++;
            }

            // Must contain at least one recognized English word
            return verifiedEnglishCount > 0;
        }

        inline bool IsEnglishSafeText(std::string_view text)
        {
            return IsEnglishSafeImpl(text, false, {});
        }
    }

    bool IsEnglishAgentProse(std::string_view text, std::vector<std::string> const& allowedTechnicalTokens)
    {
        return IsEnglishSafeImpl(text, true, allowedTechnicalTokens);
    }

    void Storage::Check(int rc, sqlite3* db)
    {
        if (rc != SQLITE_OK && rc != SQLITE_DONE && rc != SQLITE_ROW)
        {
            throw std::runtime_error(StatementFailureMessage(db, rc));
        }
    }
    void Storage::Exec(char const* sql)
    {
        if (std::string_view(sql).starts_with("BEGIN IMMEDIATE"))
        {
            AdmitWrite_locked(WriteAdmissionScope::Ordinary);
        }
        if (forceCommitFailureForTesting_ && std::string_view(sql).starts_with("COMMIT"))
        {
            // One-shot injected COMMIT failure for deterministic fault-injection tests:
            // the statement is deliberately not executed, so the transaction provably
            // remains open and every owner's catch path must re-establish the physical
            // state. Real COMMIT failures (I/O, lock, disk) present the same way.
            forceCommitFailureForTesting_ = false;
            throw std::runtime_error("Injected COMMIT failure for testing");
        }
        char* error = nullptr;
        auto const rc = sqlite3_exec(db_, sql, nullptr, nullptr, &error);
        if (rc != SQLITE_OK)
        {
            std::string message = StatementFailureMessage(db_, rc, error);
            if (error) sqlite3_free(error);
            throw std::runtime_error(message);
        }
    }
    // Single admission point for every mutation.
    //
    // Quarantine used to be checked only where a statement happened to begin with
    // "BEGIN IMMEDIATE", so a direct prepared write - SaveDraftAttachment is one - reached
    // SQLite on a connection whose transaction outcome was unknown. Admission is now a
    // separate step that every mutation calls, and it fails closed before any statement is
    // prepared. The authorizer installed at open is the backstop for any future entry point
    // that forgets to call this: it denies writes on a quarantined connection at the SQLite
    // layer, where no call path can bypass it.
    void Storage::AdmitWrite_locked(WriteAdmissionScope scope)
    {
        if (poisoned_)
        {
            throw std::runtime_error(
                "The store is quarantined after an unconfirmed transaction rollback, so no change can be "
                "recorded. Reopen the project store and reconcile the unresolved submission before retrying.");
        }
        // Capacity is suppressed only during the constructor's scoped schema/recovery
        // phase (R05) and during explicit ceiling settings changes; quarantine is never suppressed.
        if (!openSchemaPhase_ && !inSettingsAdmission_) CheckWriteCapacity(scope);
    }

    void Storage::BeginRecoveryTransaction_locked()
    {
        AdmitWrite_locked(WriteAdmissionScope::MaintenanceRecovery);
        char* error = nullptr;
        auto const rc = sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &error);
        if (rc != SQLITE_OK)
        {
            std::string message = StatementFailureMessage(db_, rc, error);
            if (error) sqlite3_free(error);
            throw std::runtime_error(message);
        }
    }

    int Storage::WriteAdmissionAuthorizer(void* userData, int action, char const*, char const*,
                                          char const*, char const*)
    {
        auto* self = static_cast<Storage*>(userData);
        if (!self || !self->poisoned_) return SQLITE_OK;

        switch (action)
        {
        case SQLITE_INSERT:
        case SQLITE_UPDATE:
        case SQLITE_DELETE:
        case SQLITE_CREATE_TABLE:
        case SQLITE_CREATE_TEMP_TABLE:
        case SQLITE_CREATE_INDEX:
        case SQLITE_CREATE_TRIGGER:
        case SQLITE_CREATE_VIEW:
        case SQLITE_DROP_TABLE:
        case SQLITE_DROP_TEMP_TABLE:
        case SQLITE_DROP_INDEX:
        case SQLITE_DROP_TRIGGER:
        case SQLITE_DROP_VIEW:
        case SQLITE_ALTER_TABLE:
        case SQLITE_REINDEX:
        case SQLITE_ANALYZE:
        case SQLITE_ATTACH:
        case SQLITE_DETACH:
            // Reads stay available: the Action Center and inspection must still be able to
            // describe the unresolved state that the quarantine exists to protect.
            return SQLITE_DENY;
        default:
            return SQLITE_OK;
        }
    }

    // Establishes the physical transaction state after a failed mutation instead of
    // assuming the rollback worked. A connection still inside a transaction cannot be
    // trusted, so it is quarantined rather than presented as usable. This is the single
    // shared cleanup for every catch path that owned a transaction: an unchecked
    // "assume the rollback happened" here is exactly how R01/R02/A01 leaked an open
    // transaction that a later write silently joined. The one-shot test hook produces
    // the same observable failure mode SaveContribution injects, so every owner of a
    // transaction can exercise the refused-rollback branch.
    void Storage::RollbackAfterFailure_locked() noexcept
    {
        if (forceRollbackFailureForTesting_)
        {
            // Inject only the failure: the ROLLBACK is deliberately not executed, so the
            // connection provably remains inside the transaction.
            forceRollbackFailureForTesting_ = false;
        }
        else
        {
            sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
        if (sqlite3_get_autocommit(db_) == 0)
        {
            poisoned_ = true;
        }
    }

    // An attachment identity is owned by the project that first recorded it. Without this
    // check an upsert naming another project would silently rewrite the owner's row: the
    // ON CONFLICT clause matched on attachment_id alone, and the pending-manifest guards
    // used the SUPPLIED project, so they never looked at the row actually being updated.
    void Storage::RefuseForeignAttachmentIdentity_locked(std::string const& projectId, std::string const& attachmentId)
    {
        {
            Statement q(db_, "SELECT project_id FROM draft_attachments WHERE attachment_id=?1;");
            Bind(q.value, 1, attachmentId);
            if (sqlite3_step(q.value) == SQLITE_ROW)
            {
                std::string const owner = Text(q.value, 0);
                if (owner != projectId)
                {
                    throw std::runtime_error(
                        "That attachment identity belongs to a different project, so it cannot be written "
                        "through this project. Nothing was changed.");
                }
                return;
            }
        }
        {
            // A committed attachment owns its identity for its own project too (R14):
            // after a commit the identity is retired in that project, so a new draft row
            // with the same identity would make an inspection by that identity ambiguous
            // between the draft and the committed record. Hash equality is irrelevant
            // here: the identity itself, not the bytes, is what must stay unambiguous.
            Statement q(db_, "SELECT project_id FROM attachments WHERE attachment_id=?1;");
            Bind(q.value, 1, attachmentId);
            if (sqlite3_step(q.value) == SQLITE_ROW)
            {
                std::string const owner = Text(q.value, 0);
                if (owner == projectId)
                {
                    throw std::runtime_error(
                        "That attachment identity already belongs to a committed attachment of this project, so a "
                        "draft record may not reuse it; choose a new attachment. Nothing was changed.");
                }
                throw std::runtime_error(
                    "That attachment identity belongs to a committed attachment of a different project, so "
                    "it cannot be written through this project. Nothing was changed.");
            }
        }
    }

    static bool EqualLowercaseW(std::wstring const& a, std::wstring const& b);

    int Storage::CountProtectedReferences(std::string const& path)
    {
        std::lock_guard lock(mutex_);
        // Unknown or uncanonicalizable paths fail closed: report a sentinel that can
        // never be zero so the caller refuses deletion rather than trusting a guess.
        int refs = 0;
        bool certain = true;
        try
        {
            std::error_code ec;
            auto cp = std::filesystem::weakly_canonical(std::filesystem::path(Utf8ToWide(path)), ec);
            if (ec) { certain = false; }
            auto self = [target = cp.wstring(), &path, &certain](std::string const& candidate) -> bool {
                if (candidate.empty()) return false;
                if (!certain) return false;
                std::error_code ec2;
                auto cc = std::filesystem::weakly_canonical(std::filesystem::path(Utf8ToWide(candidate)), ec2);
                if (ec2) return false;
                return EqualLowercaseW(cc.wstring(), target);
            };
            {
                Statement q(db_, "SELECT staged_path FROM draft_attachments WHERE staged_path IS NOT NULL;");
                int rc = SQLITE_OK;
                while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
                    if (self(Text(q.value, 0)) || (!certain && path == Text(q.value,0))) ++refs;
                Check(rc, db_);
            }
            {
                Statement q(db_, "SELECT storage_path FROM attachments WHERE storage_path IS NOT NULL;");
                int rc = SQLITE_OK;
                while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
                    if (self(Text(q.value, 0)) || (!certain && path == Text(q.value,0))) ++refs;
                Check(rc, db_);
            }
        }
        catch (...)
        {
            return INT_MAX;
        }
        return certain ? refs : INT_MAX;
    }

    static bool EqualLowercaseW(std::wstring const& a, std::wstring const& b)
    {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (towlower((wint_t)a[i]) != towlower((wint_t)b[i])) return false;
        return true;
    }

    int Storage::CountProtectedReferencesExcluding(std::string const& path, std::string const& projectId, std::string const& attachmentId)
    {
        std::lock_guard lock(mutex_);
        return CountOtherProtectedReferences_locked(path, projectId, attachmentId);
    }

    int Storage::PathReferenceMatch(std::string const& a, std::string const& b, bool forceFailure) const
    {
        if (forceFailure) return -1;
        {
            std::string const forced = this->forcedPathCanonicalFailurePath_;
            if (!forced.empty())
            {
                if (a == forced || b == forced) return -1;
            }
        }
        try
        {
            std::wstring wa, wb;
            try { wa = Utf8ToWide(a); }
            catch (...) { return -1; }
            try { wb = Utf8ToWide(b); }
            catch (...) { return -1; }
            std::error_code ec;
            auto ca = std::filesystem::weakly_canonical(wa, ec);
            if (ec) return -1;
            auto cb = std::filesystem::weakly_canonical(wb, ec);
            if (ec) return -1;
            return EqualLowercaseW(ca.wstring(), cb.wstring()) ? 1 : 0;
        }
        catch (...)
        {
            return -1;
        }
    }

    int Storage::CountOtherProtectedReferences_locked(std::string const& stagedPath, std::string const& projectId, std::string const& attachmentId)
    {
        // Retirement of one record is not authorization to delete the bytes at its path
        // (R03): any other protected record that still names an equivalent path protects
        // the bytes. Path equivalence is filesystem-level, not text-level: case-variant
        // and dot-segment spellings of the same object must count.
        int refs = 0;
        bool uncertain = false;
        // If the staged path itself cannot be canonicalized, every comparison is
        // unknown: fail closed by reporting the sentinel.
        try
        {
            if (forcePathCanonicalizationFailureForTesting_)
            {
                uncertain = true;
            }
            else if (!forcedPathCanonicalFailurePath_.empty())
            {
                if (stagedPath == forcedPathCanonicalFailurePath_) uncertain = true;
                else
                {
                    std::error_code ec;
                    auto cp = std::filesystem::weakly_canonical(std::filesystem::path(Utf8ToWide(stagedPath)), ec);
                    if (ec) uncertain = true;
                    (void)cp;
                }
            }
            else
            {
                std::error_code ec;
                auto cp = std::filesystem::weakly_canonical(std::filesystem::path(Utf8ToWide(stagedPath)), ec);
                if (ec) uncertain = true;
                (void)cp;
            }
        }
        catch (...)
        {
            uncertain = true;
        }
        {
            Statement q(db_, "SELECT staged_path FROM draft_attachments "
                             "WHERE NOT (project_id=?2 AND attachment_id=?3);");
            Bind(q.value, 2, projectId);
            Bind(q.value, 3, attachmentId);
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                std::string cand = Text(q.value, 0);
                int m = PathReferenceMatch(cand, stagedPath, forcePathCanonicalizationFailureForTesting_);
                if (!forcedPathCanonicalFailurePath_.empty() && cand == forcedPathCanonicalFailurePath_) m = -1;
                if (m == 1) ++refs;
                else if (m == -1) uncertain = true;
            }
            Check(rc, db_);
        }
        {
            Statement q(db_, "SELECT storage_path FROM attachments;");
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                std::string cand = Text(q.value, 0);
                int m = PathReferenceMatch(cand, stagedPath, forcePathCanonicalizationFailureForTesting_);
                if (!forcedPathCanonicalFailurePath_.empty() && cand == forcedPathCanonicalFailurePath_) m = -1;
                if (m == 1) ++refs;
                else if (m == -1) uncertain = true;
            }
            Check(rc, db_);
        }
        if (uncertain) return INT_MAX;
        return refs;
    }

    std::string Storage::CleanupPathKey(std::string const& path) const
    {
        // The journal key must collapse the same spellings that reference counting
        // collapses, otherwise a tombstone written for one spelling would not match an
        // admission spelled another way. An uncanonicalizable path still gets a key: a
        // path that cannot be resolved is not proof that nothing was cleaned.
        if (path.empty()) return std::string{};
        std::wstring key;
        try
        {
            std::error_code ec;
            auto const canonical = std::filesystem::weakly_canonical(std::filesystem::path(Utf8ToWide(path)), ec);
            key = ec ? Utf8ToWide(path) : canonical.wstring();
        }
        catch (...)
        {
            key = Utf8ToWide(path);
        }
        for (auto& ch : key) ch = static_cast<wchar_t>(::towlower(ch));
        try
        {
            return WideToUtf8(key);
        }
        catch (...)
        {
            std::string raw = path;
            for (auto& ch : raw) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            return raw;
        }
    }

    Storage::StagedObjectIdentity Storage::CaptureStagedObjectIdentity(std::string const& path) const
    {
        StagedObjectIdentity identity;
#ifdef _WIN32
        if (path.empty()) return identity;
        try
        {
            std::wstring const target = Utf8ToWide(path);
            // Attribute-only access is enough to learn which object the name currently
            // resolves to, and sharing every disposition keeps this observation from
            // blocking a concurrent reader or writer.
            HANDLE h = CreateFileW(target.c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return identity;
            BY_HANDLE_FILE_INFORMATION info{};
            if (GetFileInformationByHandle(h, &info) &&
                (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            {
                identity.valid = true;
                identity.volumeSerial = info.dwVolumeSerialNumber;
                identity.fileIndex = (static_cast<unsigned long long>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
            }
            CloseHandle(h);
        }
        catch (...)
        {
            identity.valid = false;
        }
#else
        (void)path;
#endif
        return identity;
    }

    std::uint64_t Storage::CaptureStagedFileSize(std::string const& path) const
    {
        if (path.empty()) return 0;
        std::error_code ec;
        auto const bytes = std::filesystem::file_size(std::filesystem::path(Utf8ToWide(path)), ec);
        return ec ? 0 : static_cast<std::uint64_t>(bytes);
    }

    void Storage::RecordCleanupIntent_locked(std::string const& projectId, std::string const& stagedPath, std::string const& state, std::string const& reason)
    {
        auto const key = CleanupPathKey(stagedPath);
        if (key.empty()) return;
        // Capture the identity of the object this intent is about while the bytes are
        // still there. After the removal there is nothing left to identify.
        auto const identity = CaptureStagedObjectIdentity(stagedPath);
        Statement q(db_, "INSERT INTO staged_cleanup_journal(project_id,path_key,staged_path,state,reason,volume_serial,file_index) "
                         "VALUES(?1,?2,?3,?4,?5,?6,?7) "
                         "ON CONFLICT(project_id,path_key) DO UPDATE SET staged_path=excluded.staged_path,"
                         "state=excluded.state,reason=excluded.reason,volume_serial=excluded.volume_serial,"
                         "file_index=excluded.file_index,updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
        Bind(q.value, 1, projectId);
        Bind(q.value, 2, key);
        Bind(q.value, 3, stagedPath);
        Bind(q.value, 4, state);
        Bind(q.value, 5, reason);
        sqlite3_bind_int64(q.value, 6, static_cast<sqlite3_int64>(identity.volumeSerial));
        sqlite3_bind_int64(q.value, 7, static_cast<sqlite3_int64>(identity.fileIndex));
        Check(sqlite3_step(q.value), db_);
    }

    void Storage::ResolveCleanupIntent_locked(std::string const& projectId, std::string const& stagedPath, std::string const& state, std::string const& reason)
    {
        auto const key = CleanupPathKey(stagedPath);
        if (key.empty()) return;
        Statement q(db_, "UPDATE staged_cleanup_journal SET state=?3,reason=?4,"
                         "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE project_id=?1 AND path_key=?2;");
        Bind(q.value, 1, projectId);
        Bind(q.value, 2, key);
        Bind(q.value, 3, state);
        Bind(q.value, 4, reason);
        Check(sqlite3_step(q.value), db_);
    }

    void Storage::RefuseCleanedPathAdmission_locked(std::string const& status, std::string const& stagedPath)
    {
        // ONE rule, derived from physical observation and cleanup provenance rather than
        // from a list of states. If this store has any cleanup record for the path, a READY
        // reference is admitted only when the bytes are CONFIRMED present.
        //
        // The previous version enumerated PENDING, DELETED and ABSENT, which made every
        // unlisted state implicitly safe: UNCERTAIN after a deleter removed the bytes and
        // then threw, and FAILED after a retry tried to delete an already-absent file, both
        // admitted READY rows against missing bytes. An allowlist over a state machine
        // invites exactly that, because the safe default must be refusal, not permission.
        if (status != "READY" || stagedPath.empty()) return;
        auto const key = CleanupPathKey(stagedPath);
        if (key.empty()) return;

        bool cleaned = false;
        {
            Statement q(db_, "SELECT count(*) FROM staged_cleanup_journal WHERE path_key=?1;");
            Bind(q.value, 1, key);
            int const rc = sqlite3_step(q.value);
            if (rc == SQLITE_ROW) cleaned = sqlite3_column_int(q.value, 0) > 0;
            else Check(rc, db_);
        }
        // A store that never recorded a cleanup for this path is unaffected, so re-staging
        // and every pre-existing record keep working.
        if (!cleaned) return;

        std::string observeReason;
        StagedPresence const presence = ObserveStagedPresence(stagedPath, &observeReason);
        if (presence == StagedPresence::Present) return;

        if (presence == StagedPresence::Unknown)
        {
            // Fail closed. "I could not check" is not "the bytes are there".
            throw std::runtime_error(
                "This store recorded a cleanup for this staged copy and its presence could not be verified (" +
                observeReason + "), so a READY reference to it cannot be admitted. Stage the bytes again and "
                "verify they exist before admitting the attachment.");
        }

        throw std::runtime_error(
            "This staged copy was removed by attachment cleanup and its bytes are still absent, so a READY "
            "reference to it cannot be admitted. Stage the bytes again before admitting the attachment.");
    }

    Storage::StagedPresence Storage::ObserveStagedPresence(std::string const& path, std::string* reasonEn) const
    {
        auto unknown = [reasonEn](std::string why)
        {
            if (reasonEn) *reasonEn = std::move(why);
            return StagedPresence::Unknown;
        };
        if (path.empty()) return unknown("the recorded staged path is empty");
        if (!forcedStagedPresenceFailurePath_.empty() && path == forcedStagedPresenceFailurePath_)
            return unknown("the staged path could not be observed (observation failure injected for testing)");
        try
        {
            std::wstring wide;
            try { wide = Utf8ToWide(path); }
            catch (...) { return unknown("the recorded staged path is not valid UTF-8"); }

            std::error_code ec;
            bool const present = std::filesystem::exists(std::filesystem::path(wide), ec);
            if (ec)
            {
                // An inaccessible parent, a reparse loop or an I/O error all land here.
                // None of them is evidence that the bytes are gone.
                return unknown("the staged path could not be observed (" + ec.message() + ")");
            }
            if (reasonEn) reasonEn->clear();
            return present ? StagedPresence::Present : StagedPresence::Absent;
        }
        catch (std::exception const& ex)
        {
            return unknown(std::string("the staged path could not be observed (") + ex.what() + ")");
        }
        catch (...)
        {
            return unknown("the staged path could not be observed (unknown failure)");
        }
    }

    bool Storage::JournalState_locked(std::string const& projectId, std::string const& stagedPath, std::string* state) const
    {
        auto const key = CleanupPathKey(stagedPath);
        if (key.empty()) return false;
        Statement q(db_, "SELECT state FROM staged_cleanup_journal WHERE project_id=?1 AND path_key=?2;");
        Bind(q.value, 1, projectId);
        Bind(q.value, 2, key);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_ROW)
        {
            if (state) *state = Text(q.value, 0);
            return true;
        }
        Check(rc, db_);
        return false;
    }

    void Storage::ResolveCleanup(std::string const& projectId, std::string const& stagedPath, std::string const& state, std::string const& reason)
    {
        try
        {
            BeginRecoveryTransaction_locked();
            ResolveCleanupIntent_locked(projectId, stagedPath, state, reason);
            Exec("COMMIT;");
        }
        catch (...)
        {
            // The physical effect already happened, so a bookkeeping failure here must
            // not be reported as a failed cleanup. Leaving the intent PENDING is the
            // honest state: the next open reconciles it against what is actually there.
            try { RollbackAfterFailure_locked(); } catch (...) {}
        }
    }

    Storage::PreparationRetirement Storage::RetireInterruptedPreparationGuarded(
        std::string const& projectId,
        std::string const& attachmentId,
        StagedBytesDeleter const& deleteBytes)
    {
        std::lock_guard lock(mutex_);
        PreparationRetirement outcome;

        std::optional<std::string> staged;
        StagedObjectIdentity expectedIdentity;
        bool mustRemove = false;
        bool alreadyGone = false;

        // PHASE 1 - eligibility and durable intent, with NO physical effect inside it.
        //
        // The previous version recorded the intent, deleted the bytes, retired the record
        // and resolved the journal in ONE uncommitted transaction. The mutex serialized
        // threads but proved nothing about durability: when that COMMIT was refused, the
        // rollback restored the PREPARING row while the bytes were already gone and the
        // only record of the removal was discarded with the transaction. The intent has to
        // be committed BEFORE the irreversible step, in a transaction that cannot fail
        // after the bytes have been touched - that is what makes it a record of intent
        // rather than a note carried alongside the effect.
        BeginRecoveryTransaction_locked();
        try
        {
            {
                Statement q(db_, "SELECT staged_path FROM draft_attachments "
                                 "WHERE project_id=?1 AND attachment_id=?2 AND status='PREPARING';");
                Bind(q.value, 1, projectId);
                Bind(q.value, 2, attachmentId);
                int const rc = sqlite3_step(q.value);
                if (rc == SQLITE_ROW) staged = Text(q.value, 0);
                else Check(rc, db_);
            }
            if (!staged)
            {
                Exec("COMMIT;");
                return outcome;
            }
            outcome.recordFound = true;

            if (!staged->empty())
            {
                // Same reference query, same transaction, same mutex as admission. The
                // caller-side sequence this replaces asked this question in one call and
                // deleted the bytes in another, with the mutex released in between.
                int const otherRefs = CountOtherProtectedReferences_locked(*staged, projectId, attachmentId);
                if (otherRefs > 0)
                {
                    outcome.bytesRetained = true;
                    outcome.reasonEn = (otherRefs == INT_MAX)
                        ? "Reference safety for the interrupted staged copy could not be established "
                          "(path canonicalization failed), so its bytes and record were retained."
                        : "The interrupted staged copy is still referenced by " + std::to_string(otherRefs) +
                          " other protected attachment record(s), so its bytes and record were retained.";
                    Exec("COMMIT;");
                    return outcome;
                }

                // A previous attempt may already have removed these bytes and lost only its
                // outcome record. Retiring the record then needs no second physical effect,
                // and repeating the removal would report a failure for bytes that are
                // already gone - which would keep the record forever.
                std::string previousState;
                bool const known = JournalState_locked(projectId, *staged, &previousState);
                std::string observeReason;
                // ANY recorded cleanup for this path plus a confirmed-absent path means
                // there is nothing left to remove. Enumerating particular states here is
                // what broke the retry: recovery rewrites PENDING to ABSENT, so a retry
                // that only knew DELETED and PENDING tried to delete an absent file,
                // recorded FAILED and stranded the record forever. The question is
                // physical - are the bytes there - not which label the last pass wrote.
                if (known && ObserveStagedPresence(*staged, &observeReason) == StagedPresence::Absent)
                {
                    alreadyGone = true;
                }
                else
                {
                    mustRemove = true;
                    expectedIdentity = CaptureStagedObjectIdentity(*staged);
                    RecordCleanupIntent_locked(projectId, *staged, "PENDING",
                        "Interrupted preparation cleanup established that no other protected record references these bytes.");
                }
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }

        // PHASE 2 - the irreversible step, outside any transaction. The intent is already
        // committed, so an interruption here leaves a durable record of what was about to
        // happen instead of an unexplained absence.
        bool removed = false;
        bool uncertain = false;
        std::string deletionReason;
        if (mustRemove && deleteBytes)
        {
            std::uint64_t const removedBytes = CaptureStagedFileSize(*staged);
            try
            {
                removed = deleteBytes(*staged, expectedIdentity, &deletionReason);
            }
            catch (std::exception const& ex)
            {
                uncertain = true;
                deletionReason = ex.what();
            }
            catch (...)
            {
                uncertain = true;
                deletionReason = "an unknown failure occurred while removing the staged copy";
            }
            if (removed) AccountManagedRemoval_locked(removedBytes, CleanupStorageClass::StagedAttachment);
        }

        // PHASE 3 - record what actually happened. The record is retired only when the
        // bytes are provably gone; an unknown physical outcome keeps both the record and
        // the intent so recovery can settle it later.
        BeginRecoveryTransaction_locked();
        try
        {
            bool const recordOnly = !mustRemove || !deleteBytes;
            bool const retire = recordOnly || removed || alreadyGone;
            if (retire)
            {
                {
                    Statement q(db_, "DELETE FROM draft_attachments WHERE project_id=?1 AND attachment_id=?2;");
                    Bind(q.value, 1, projectId);
                    Bind(q.value, 2, attachmentId);
                    Check(sqlite3_step(q.value), db_);
                }
                if (staged && !staged->empty())
                {
                    // "ABSENT" rather than "DELETED" when this pass performed no removal:
                    // the path is gone, but this operation did not remove it, and the
                    // journal should not claim an effect it did not have.
                    ResolveCleanupIntent_locked(projectId, *staged, alreadyGone ? "ABSENT" : "DELETED",
                        alreadyGone
                            ? "The recorded path was already absent when this pass ran, so the record was retired without a further physical effect. Which operation removed the bytes is not established from the path alone."
                            : "The recorded object was removed by interrupted-preparation cleanup.");
                }
                outcome.recordRetired = true;
                // A pass that found the bytes already gone did not remove them.
                outcome.bytesRemoved = removed;
            }
            else
            {
                outcome.reasonEn = uncertain
                    ? "The physical outcome of removing the interrupted staged copy is unknown (" + deletionReason +
                      "), so its record and the cleanup intent were retained for recovery."
                    : "The interrupted staged copy could not be removed (" + deletionReason +
                      "), so its record was retained for a later pass.";
                ResolveCleanupIntent_locked(projectId, *staged, uncertain ? "UNCERTAIN" : "FAILED", outcome.reasonEn);
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }

        if (uncertain) throw std::runtime_error(outcome.reasonEn);
        return outcome;
    }

    Storage::UntrackedStagedDeletion Storage::RemoveUntrackedStagedFileGuarded(
        std::string const& projectId,
        std::string const& stagedPath,
        StagedBytesDeleter const& deleteBytes)
    {
        std::lock_guard lock(mutex_);
        UntrackedStagedDeletion outcome;
        if (stagedPath.empty()) return outcome;

        // PHASE 1 - reference fence and durable tombstone, no physical effect inside it.
        // The tombstone must survive a refused COMMIT, otherwise a rollback erases the
        // only thing that stops a later READY admission from claiming these bytes.
        BeginRecoveryTransaction_locked();
        StagedObjectIdentity expectedIdentity;
        try
        {
            // Empty project and attachment identities exclude nothing, so this counts
            // every draft row of every project and every committed row. It reads the
            // tables directly rather than a capped project listing, so no reference can
            // be outside the observation because a listing window ended.
            int const refs = CountOtherProtectedReferences_locked(stagedPath, std::string{}, std::string{});
            if (refs > 0)
            {
                outcome.referenced = true;
                outcome.reasonEn = (refs == INT_MAX)
                    ? "Reference safety for this staged copy could not be established, so its bytes were retained."
                    : "This staged copy is referenced by " + std::to_string(refs) +
                      " protected attachment record(s), so its bytes were retained.";
                Exec("COMMIT;");
                return outcome;
            }

            if (!deleteBytes)
            {
                Exec("COMMIT;");
                return outcome;
            }

            expectedIdentity = CaptureStagedObjectIdentity(stagedPath);
            RecordCleanupIntent_locked(projectId, stagedPath, "PENDING",
                "Reconciliation established that no protected record references these bytes.");
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }

        // PHASE 2 - irreversible removal, outside any transaction.
        bool removed = false;
        bool uncertain = false;
        std::string deletionReason;
        std::uint64_t const removedBytes = CaptureStagedFileSize(stagedPath);
        try
        {
            removed = deleteBytes(stagedPath, expectedIdentity, &deletionReason);
        }
        catch (std::exception const& ex)
        {
            uncertain = true;
            deletionReason = ex.what();
        }
        catch (...)
        {
            uncertain = true;
            deletionReason = "an unknown failure occurred while removing the staged copy";
        }
        if (removed) AccountManagedRemoval_locked(removedBytes, CleanupStorageClass::StagedAttachment);

        // PHASE 3 - record the observed outcome.
        outcome.removed = removed;
        if (removed)
        {
            ResolveCleanup(projectId, stagedPath, "DELETED", "The recorded object was removed by reconciliation.");
        }
        else
        {
            outcome.reasonEn = uncertain
                ? "The physical outcome of removing the untracked staged copy is unknown (" + deletionReason + ")."
                : "The untracked staged copy could not be removed (" + deletionReason + ").";
            ResolveCleanup(projectId, stagedPath, uncertain ? "UNCERTAIN" : "FAILED", outcome.reasonEn);
        }
        return outcome;
    }

    std::vector<Storage::CleanupRecoveryOutcome> Storage::RecoverInterruptedCleanups()
    {
        std::lock_guard lock(mutex_);
        std::vector<CleanupRecoveryOutcome> outcomes;

        struct Row
        {
            std::string projectId;
            std::string stagedPath;
            unsigned long volumeSerial{0};
            unsigned long long fileIndex{0};
        };
        std::vector<Row> unresolved;
        {
            // The recorded identity is selected with the path: a current pathname proves
            // nothing about which object an intent was recorded for.
            Statement q(db_, "SELECT project_id,staged_path,volume_serial,file_index FROM staged_cleanup_journal "
                             "WHERE state IN ('PENDING','UNCERTAIN','FAILED');");
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                Row row;
                row.projectId = Text(q.value, 0);
                row.stagedPath = Text(q.value, 1);
                row.volumeSerial = static_cast<unsigned long>(sqlite3_column_int64(q.value, 2));
                row.fileIndex = static_cast<unsigned long long>(sqlite3_column_int64(q.value, 3));
                unresolved.push_back(std::move(row));
            }
            Check(rc, db_);
        }
        if (unresolved.empty()) return outcomes;

        BeginRecoveryTransaction_locked();
        try
        {
            for (auto const& row : unresolved)
            {
                CleanupRecoveryOutcome outcome;
                outcome.projectId = row.projectId;
                outcome.stagedPath = row.stagedPath;

                std::string observeReason;
                StagedPresence const presence = ObserveStagedPresence(row.stagedPath, &observeReason);
                outcome.bytesPresent = presence == StagedPresence::Present;

                if (presence == StagedPresence::Unknown)
                {
                    // A failed observation is not absence. Nothing is resolved and no
                    // physical outcome is claimed; the intent stays unresolved so a later
                    // pass can settle it once the path can actually be inspected.
                    outcome.state = "UNCERTAIN";
                    outcome.resolved = false;
                    outcome.reasonEn = "The staged copy could not be observed (" + observeReason +
                        "), so the cleanup outcome remains unresolved and will be retried.";
                    ResolveCleanupIntent_locked(row.projectId, row.stagedPath, "UNCERTAIN", outcome.reasonEn);
                    outcomes.push_back(std::move(outcome));
                    continue;
                }

                if (presence == StagedPresence::Absent)
                {
                    // Absence is a fact about the path, not proof of who removed the
                    // object. Say exactly that instead of claiming the cleanup did it.
                    outcome.state = "ABSENT";
                    outcome.resolved = true;
                    outcome.reasonEn = "The recorded path is absent, so no bytes remain to reclaim there. "
                        "Which operation removed them is not established from the path alone.";
                    ResolveCleanupIntent_locked(row.projectId, row.stagedPath, outcome.state, outcome.reasonEn);
                    outcomes.push_back(std::move(outcome));
                    continue;
                }

                // Present. Whether this is the object the intent was recorded for is a
                // separate question from whether bytes exist at the path.
                StagedObjectIdentity const now = CaptureStagedObjectIdentity(row.stagedPath);
                bool const identityRecorded = row.volumeSerial != 0 || row.fileIndex != 0;

                if (identityRecorded && !now.valid)
                {
                    // A present object that cannot be identified is not evidence that it
                    // differs from the recorded one. Certifying REPLACED here would claim a
                    // substitution nobody observed.
                    outcome.state = "UNCERTAIN";
                    outcome.resolved = false;
                    outcome.reasonEn = "The object at the recorded path is present but its identity could not be "
                        "established, so it cannot be compared with the recorded identity and the outcome remains "
                        "unresolved.";
                    ResolveCleanupIntent_locked(row.projectId, row.stagedPath, outcome.state, outcome.reasonEn);
                    outcomes.push_back(std::move(outcome));
                    continue;
                }

                bool const sameObject = identityRecorded && now.valid &&
                    now.volumeSerial == row.volumeSerial && now.fileIndex == row.fileIndex;

                if (identityRecorded && !sameObject)
                {
                    outcome.state = "REPLACED";
                    outcome.resolved = true;
                    outcome.reasonEn = "A different object now occupies the recorded path, so the object this cleanup "
                        "intended to remove was not confirmed present; the current bytes were retained.";
                    ResolveCleanupIntent_locked(row.projectId, row.stagedPath, outcome.state, outcome.reasonEn);
                    outcomes.push_back(std::move(outcome));
                    continue;
                }

                int const refs = CountOtherProtectedReferences_locked(row.stagedPath, std::string{}, std::string{});
                if (refs == INT_MAX)
                {
                    outcome.state = "UNCERTAIN";
                    outcome.resolved = false;
                    outcome.reasonEn = "The bytes are present and reference safety could not be established, "
                        "so they were retained and the outcome remains unresolved.";
                }
                else
                {
                    outcome.state = "RETAINED";
                    outcome.resolved = true;
                    outcome.reasonEn = refs > 0
                        ? "The recorded object is still present and referenced by " + std::to_string(refs) +
                          " protected record(s), so it was retained."
                        : "The recorded object is still present and unreferenced; the removal did not take effect, "
                          "so it remains reclaimable by reconciliation.";
                }
                ResolveCleanupIntent_locked(row.projectId, row.stagedPath, outcome.state, outcome.reasonEn);
                outcomes.push_back(std::move(outcome));
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
        return outcomes;
    }

    std::vector<Storage::CleanupJournalEntry> Storage::CleanupJournal()
    {
        std::lock_guard lock(mutex_);
        std::vector<CleanupJournalEntry> entries;
        Statement q(db_, "SELECT project_id,staged_path,state,reason FROM staged_cleanup_journal "
                         "ORDER BY created_at,project_id,path_key;");
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            CleanupJournalEntry entry;
            entry.projectId = Text(q.value, 0);
            entry.stagedPath = Text(q.value, 1);
            entry.state = Text(q.value, 2);
            entry.reasonEn = Text(q.value, 3);
            entries.push_back(std::move(entry));
        }
        Check(rc, db_);
        return entries;
    }

    Storage::ManagedScopeObservation Storage::ScanManagedScope() const
    {
        ManagedScopeObservation obs;
        // Local metrics: two concurrent scans must not interleave increments into one
        // shared counter. The count is published once at the end.
        std::uint64_t entriesVisited = 0;

        // Managed files beside the database: the WAL/SHM companions and the migration
        // backups the constructor creates. A database-plus-attachments total omits the
        // backups entirely, which is why they are inventoried here.
        auto const storeDir = file_.parent_path();
        auto const dbName = file_.filename().wstring();
        {
            std::error_code dirEc;
            std::filesystem::directory_iterator it(storeDir, dirEc);
            std::filesystem::directory_iterator const dirEnd;
            if (dirEc)
            {
                obs.attachmentsComplete = false;
                obs.attachmentsReasonEn = "the store directory could not be enumerated (" + dirEc.message() + ")";
                return obs;
            }
            for (; it != dirEnd; it.increment(dirEc))
            {
                if (dirEc)
                {
                    obs.attachmentsComplete = false;
                    obs.attachmentsReasonEn = "the store directory could not be fully enumerated (" + dirEc.message() + ")";
                    return obs;
                }
                ++entriesVisited;
                auto const name = it->path().filename().wstring();
                if (name.rfind(dbName, 0) != 0) continue;
                // The three database companions are measured fresh on every write, so they
                // are not counted twice here.
                if (name == dbName || name == dbName + L"-wal" || name == dbName + L"-shm") continue;
                std::error_code stEc;
                auto const st = it->symlink_status(stEc);
                if (stEc)
                {
                    obs.attachmentsComplete = false;
                    obs.attachmentsReasonEn = "a managed backup file's type could not be read (" + stEc.message() + ")";
                    return obs;
                }
                if (!std::filesystem::is_regular_file(st)) continue;
                std::error_code szEc;
                auto const bytes = it->file_size(szEc);
                if (szEc)
                {
                    obs.attachmentsComplete = false;
                    obs.attachmentsReasonEn = "a managed backup file's size could not be read (" + szEc.message() + ")";
                    return obs;
                }
                obs.otherManagedBytes += bytes;
            }
            // An increment that fails and lands on end leaves the loop without entering it.
            if (dirEc)
            {
                obs.attachmentsComplete = false;
                obs.attachmentsReasonEn = "the store directory could not be fully enumerated (" + dirEc.message() + ")";
                return obs;
            }
        }

        auto const root = ManagedAttachmentRoot();
        std::error_code rootEc;
        auto const rootStatus = std::filesystem::symlink_status(root, rootEc);
        if (rootEc && rootEc != std::errc::no_such_file_or_directory)
        {
            // Present-but-unreadable and absent are different facts. Only absence may be
            // counted as zero managed bytes.
            obs.attachmentsComplete = false;
            obs.attachmentsReasonEn = "the managed attachment directory could not be inspected (" + rootEc.message() + ")";
            return obs;
        }
        if (!std::filesystem::exists(rootStatus))
        {
            // A store that has never staged anything has no attachment tree. That is a
            // complete observation of zero bytes, not a failed one.
            obs.attachmentsComplete = true;
            obs.attachmentsRootAbsent = true;
            return obs;
        }
        if (!std::filesystem::is_directory(rootStatus))
        {
            obs.attachmentsComplete = false;
            obs.attachmentsReasonEn = "the managed attachment path exists but is not a directory";
            return obs;
        }

        // NO skip_permission_denied. That option suppresses exactly the errors this scan
        // must report: with it, an access-denied subtree is skipped and the walk completes
        // successfully with a smaller total, which is the failure this observation exists to
        // prevent. Without it, an inaccessible directory surfaces as an error on construction
        // or on increment, and the scan is reported incomplete.
        std::error_code walkEc;
        std::filesystem::recursive_directory_iterator it(root, walkEc);
        std::filesystem::recursive_directory_iterator const end;
        if (walkEc)
        {
            obs.attachmentsComplete = false;
            obs.attachmentsReasonEn = "the managed attachment directory could not be enumerated (" + walkEc.message() + ")";
            return obs;
        }
        for (; it != end; it.increment(walkEc))
        {
            if (walkEc)
            {
                obs.attachmentsComplete = false;
                obs.attachmentsReasonEn = "the managed attachment directory could not be fully enumerated (" + walkEc.message() + ")";
                return obs;
            }
            ++entriesVisited;

            std::error_code typeEc;
            auto const status = it->symlink_status(typeEc);
            if (typeEc)
            {
                obs.attachmentsComplete = false;
                obs.attachmentsReasonEn = "a managed entry's type could not be read (" + typeEc.message() + ")";
                return obs;
            }

            // Reparse points are not followed: following one would count the same object
            // twice when its target is also inside the tree, and could walk outside the
            // managed scope. The skip is counted and reported rather than treated as zero
            // bytes of ordinary data.
            bool const isLink = std::filesystem::is_symlink(status);
            bool isReparseDir = false;
#ifdef _WIN32
            if (!isLink && std::filesystem::is_directory(status))
            {
                DWORD const attributes = GetFileAttributesW(it->path().c_str());
                if (attributes == INVALID_FILE_ATTRIBUTES)
                {
                    obs.attachmentsComplete = false;
                    obs.attachmentsReasonEn = "a managed directory's attributes could not be read";
                    return obs;
                }
                isReparseDir = (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            }
#endif
            if (isLink || isReparseDir)
            {
                ++obs.reparsePointsSkipped;
                it.disable_recursion_pending();
                continue;
            }
            if (!std::filesystem::is_regular_file(status)) continue;

            std::error_code sizeEc;
            auto const bytes = it->file_size(sizeEc);
            if (sizeEc)
            {
                // An unmeasurable file must not be counted as zero.
                obs.attachmentsComplete = false;
                obs.attachmentsReasonEn = "a managed file's size could not be read (" + sizeEc.message() + ")";
                return obs;
            }
            obs.attachmentBytes += bytes;
        }
        // An increment that fails AND lands on end exits the loop without entering it, so
        // the error has to be checked once more here or the final failure is lost.
        if (walkEc)
        {
            obs.attachmentsComplete = false;
            obs.attachmentsReasonEn = "the managed attachment directory could not be fully enumerated (" + walkEc.message() + ")";
            return obs;
        }

        obs.attachmentsComplete = true;
        managedScopeWalkEntries_.store(entriesVisited);
        return obs;
    }

    void Storage::RefreshManagedScopeObservation()
    {
        std::uint64_t generation = 0;
        {
            std::lock_guard lock(mutex_);
            if (reservedBytes_ != 0)
            {
                // A staging copy is in flight, so the filesystem may or may not already
                // contain its bytes. A total published now could include them while the
                // reservation is still outstanding, and the later commit would add the same
                // bytes a second time. Generation equality cannot catch this, because the
                // reservation and the copy both predate the scan. Publication is therefore
                // refused while any growth is outstanding; the ledger stays authoritative.
                ++managedScopeStaleRejections_;
                return;
            }
            generation = managedScopeGeneration_;
        }

        // The scan runs outside the mutex so it never blocks writes for the length of a
        // tree walk.
        ManagedScopeObservation const scan = ScanManagedScope();

        std::lock_guard lock(mutex_);
        if (managedScopeGeneration_ != generation || reservedBytes_ != 0)
        {
            // The ledger changed while this scan was running, so its total describes a state
            // that no longer exists. Publishing it would overwrite newer, more accurate
            // accounting with older data; the incremental ledger is the authority and the
            // stale scan is discarded.
            ++managedScopeStaleRejections_;
            return;
        }
        attachmentBytes_ = scan.attachmentBytes;
        otherManagedBytes_ = scan.otherManagedBytes;
        managedScopeObserved_ = true;
        managedScopeComplete_ = scan.attachmentsComplete;
        managedScopeReasonEn_ = scan.attachmentsComplete ? std::string{} : scan.attachmentsReasonEn;
    }

    void Storage::ReserveManagedBytes(std::uint64_t bytes)
    {
        if (bytes == 0) return;
        std::lock_guard lock(mutex_);
        // Projected growth is admitted against the same ceiling as bytes already on disk, so
        // an operation cannot start copying when its own output would breach the limit.
        CapacityObservation observed{};
        if (capacityProbeForTesting_)
        {
            observed = capacityProbeForTesting_();
        }
        else
        {
            if (!managedScopeObserved_)
            {
                throw std::runtime_error(
                    "Mayasaba-managed storage has not been observed for this store, so a storage operation "
                    "cannot be admitted while its size is unknown. Reopen the project store; nothing was changed.");
            }
            if (!managedScopeComplete_)
            {
                throw std::runtime_error(
                    "Mayasaba-managed storage could not be fully observed (" + managedScopeReasonEn_ +
                    "), so a storage operation cannot be admitted while the size of the managed attachment area "
                    "is unknown. Nothing was changed and no protected data was deleted.");
            }
            std::uint64_t managed = attachmentBytes_ + otherManagedBytes_ + reservedBytes_;
            for (auto const& suffix : { L"", L"-wal", L"-shm" })
            {
                std::error_code ec;
                auto const onDisk = std::filesystem::file_size(file_.wstring() + suffix, ec);
                if (ec)
                {
                    if (ec == std::errc::no_such_file_or_directory) continue;
                    throw std::runtime_error(
                        "A database file could not be measured (" + ec.message() +
                        "), so a storage operation cannot be admitted. Nothing was changed.");
                }
                managed += onDisk;
            }
            observed.managedBytes = managed;
            std::error_code spaceEc;
            auto const space = std::filesystem::space(file_.parent_path(), spaceEc);
            if (spaceEc)
            {
                throw std::runtime_error(
                    "Free space on the store's volume could not be observed (" + spaceEc.message() +
                    "), so a storage operation cannot be admitted. Nothing was changed.");
            }
            observed.freeBytes = space.available;
        }

        std::uintmax_t const ceiling = static_cast<std::uintmax_t>(EffectiveCeilingBytes_locked());
        constexpr uintmax_t reserve = 5ull * 1024 * 1024 * 1024;
        if (observed.managedBytes + bytes >= ceiling)
        {
            // The diagnostic names the ceiling that is actually in force. A hardcoded "10 GiB"
            // would misreport the reason once the user has moved the ceiling.
            std::uint64_t const gib = EffectiveCeilingBytes_locked() / (1024ull * 1024ull * 1024ull);
            throw std::runtime_error(
                "This operation would take the local project store past its " + std::to_string(gib) +
                " GiB ceiling of Mayasaba-managed bytes (database, attachments and backups); it was refused before "
                "any byte was copied. Protected data was retained and nothing was deleted.");
        }
        // The required reserve is not just a floor to compare against: the operation's own
        // output, plus growth already admitted but not yet written, must fit ABOVE it.
        // Checking only `freeBytes < reserve` let a copy consume the reserve itself.
        std::uint64_t const required = reserve + reservedBytes_;
        if (observed.freeBytes < required || observed.freeBytes - required < bytes)
            throw std::runtime_error(
                "This operation would consume the 5 GiB local storage free-space reserve, leaving less than the "
                "required headroom; it was refused before any byte was copied. Protected data was retained and "
                "nothing was deleted.");
        reservedBytes_ += bytes;
        ++managedScopeGeneration_;
    }

    void Storage::CommitManagedReservation(std::uint64_t bytes)
    {
        if (bytes == 0) return;
        std::lock_guard lock(mutex_);
        if (reservedBytes_ >= bytes) reservedBytes_ -= bytes;
        else reservedBytes_ = 0;
        attachmentBytes_ += bytes;
        ++managedScopeGeneration_;
    }

    void Storage::ReleaseManagedReservation(std::uint64_t bytes)
    {
        if (bytes == 0) return;
        std::lock_guard lock(mutex_);
        if (reservedBytes_ >= bytes) reservedBytes_ -= bytes;
        else reservedBytes_ = 0;
        ++managedScopeGeneration_;
    }

    void Storage::AccountManagedRemoval_locked(std::uint64_t bytes, CleanupStorageClass storageClass)
    {
        if (bytes == 0) return;
        // Each class has its own component. Subtracting a backup from the attachment total
        // left the backup count unchanged and the attachment count understated, which caused
        // unnecessary capacity refusals and made later accounting decisions wrong.
        std::uint64_t& component = storageClass == CleanupStorageClass::MigrationBackup
            ? otherManagedBytes_
            : attachmentBytes_;
        if (component >= bytes) component -= bytes;
        else component = 0;
        ++managedScopeGeneration_;
    }

    bool Storage::RemoveVerifiedManagedFile_locked(std::string const& path,
        StagedObjectIdentity const& expected, std::string* reasonEn)
    {
        auto refuse = [reasonEn](std::string why)
        {
            if (reasonEn) *reasonEn = std::move(why);
            return false;
        };
        if (path.empty()) return refuse("the recorded path is empty");
        if (!expected.valid)
            return refuse("the object whose eligibility was established could not be identified, so it was not removed");
#ifdef _WIN32
        std::wstring target;
        try { target = Utf8ToWide(path); }
        catch (...) { return refuse("the recorded path is not valid UTF-8"); }

        // DELETE access without sharing deletion: whatever object this handle names is the
        // only object this operation can remove.
        HANDLE h = CreateFileW(target.c_str(), DELETE | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return refuse("the recorded object could not be opened for removal");

        // Same API and encoding as CaptureStagedObjectIdentity, so this compares two readings
        // of one identity rather than two different representations of it.
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(h, &info))
        {
            CloseHandle(h);
            return refuse("the object's identity could not be read, so its removal was refused");
        }
        unsigned long long const index =
            (static_cast<unsigned long long>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        if (static_cast<unsigned long long>(info.dwVolumeSerialNumber) != expected.volumeSerial ||
            index != expected.fileIndex)
        {
            CloseHandle(h);
            return refuse("the object now at that path is not the object whose eligibility was established, so it was not removed");
        }
        FILE_DISPOSITION_INFO disposition{};
        disposition.DeleteFile = TRUE;
        if (!SetFileInformationByHandle(h, FileDispositionInfo, &disposition, sizeof(disposition)))
        {
            CloseHandle(h);
            return refuse("the recorded object could not be deleted");
        }
        CloseHandle(h);
        return true;
#else
        (void)expected;
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(path), ec);
        return !ec;
#endif
    }

    std::uint64_t Storage::AccountedAttachmentBytesForTesting()
    {
        std::lock_guard lock(mutex_);
        return attachmentBytes_;
    }

    void Storage::SetCapacityObservationForOpenForTesting(CapacityProbe probe)
    {
        OpenCapacityProbe() = std::move(probe);
    }


    bool Storage::LastCleanupEvaluationDay_locked(std::string* day)
    {
        Statement q(db_, "SELECT day_key FROM cleanup_evaluations ORDER BY evaluation_id DESC LIMIT 1;");
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_ROW)
        {
            if (day) *day = Text(q.value, 0);
            return true;
        }
        Check(rc, db_);
        return false;
    }

    void Storage::RecordCleanupEvaluation_locked(CleanupEvaluation const& evaluation)
    {
        Statement q(db_, "INSERT INTO cleanup_evaluations(trigger_name,evaluated_at,day_key,candidates,candidate_bytes,disposition) "
                         "VALUES(?1,strftime('%Y-%m-%dT%H:%M:%fZ','now'),strftime('%Y-%m-%d','now'),?2,?3,?4);");
        Bind(q.value, 1, evaluation.trigger);
        sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(evaluation.candidates));
        sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(evaluation.candidateBytes));
        Bind(q.value, 4, evaluation.dispositionEn);
        Check(sqlite3_step(q.value), db_);
    }

    Storage::CleanupCollection Storage::CollectCleanupCandidates_locked(std::unique_lock<std::mutex>& lock, std::chrono::steady_clock::time_point deadline)
    {
        CleanupCollection out;
        constexpr std::uint64_t kGraceDays = 7;
        constexpr std::uint64_t kBatchLimit = 500;
        constexpr std::size_t kRetainedVerifiedBackups = 3;

        auto noteError = [&out](std::string why)
        {
            if (out.firstErrorEn.empty()) out.firstErrorEn = std::move(why);
        };

        // ---- staged copies -------------------------------------------------
        auto const stagingRoot = ManagedAttachmentRoot() / "staging";
        std::error_code rootEc;
        auto const rootStatus = std::filesystem::symlink_status(stagingRoot, rootEc);
        if (rootEc && rootEc != std::errc::no_such_file_or_directory)
        {
            noteError("the managed staging root could not be inspected (" + rootEc.message() + ")");
        }
        else if (std::filesystem::exists(rootStatus) && !std::filesystem::is_directory(rootStatus))
        {
            noteError("the managed staging path exists but is not a directory");
        }
        else if (std::filesystem::exists(rootStatus))
        {
            bool seekingCursor = !lastStagedDiscoveryCursor_.empty();
            std::filesystem::path const cursorPath = seekingCursor
                ? std::filesystem::path(Utf8ToWide(lastStagedDiscoveryCursor_))
                : std::filesystem::path();

            std::size_t examinedInPass = 0;
            std::size_t visitedEntriesInPass = 0;

            auto processFile = [&](std::filesystem::path const& fsPath)
            {
                auto const pathUtf8 = WideToUtf8(fsPath.wstring());
                auto const key = CleanupPathKey(pathUtf8);
                int const refs = CountOtherProtectedReferences_locked(pathUtf8, std::string{}, std::string{});
                if (refs != 0)
                {
                    if (!key.empty())
                    {
                        out.referencedPathsToInvalidateGrace.push_back(key);
                    }
                    return;   // referenced, or unknown: retained
                }

                // The grace clock starts at the first durable observation that this copy is
                // unreferenced, not at its modification time. An old file is not evidence
                // that its originating operation reached publication or recovery, and a
                // missing reference may itself be the result of an interrupted workflow.
                if (key.empty())
                {
                    noteError("a staged copy's path could not be keyed for the grace clock");
                    return;
                }

                bool graceElapsed = false;
                bool hasGrace = false;
                {
                    // The grace length is a compile-time constant, so it is inlined
                    // rather than bound: this build's SQLite surface does not expose
                    // sqlite3_bind_double.
                    auto const graceSql = "SELECT (julianday('now') - julianday(first_unreferenced_at)) >= " +
                        std::to_string(kGraceDays) + " FROM staging_grace WHERE path_key=?1;";
                    Statement q(db_, graceSql.c_str());
                    Bind(q.value, 1, key);
                    int const rc = sqlite3_step(q.value);
                    if (rc == SQLITE_ROW)
                    {
                        hasGrace = true;
                        graceElapsed = sqlite3_column_int(q.value, 0) != 0;
                    }
                    else if (rc == SQLITE_DONE)
                    {
                        hasGrace = false;
                    }
                    else Check(rc, db_);
                }
                if (!hasGrace)
                {
                    out.unregisteredGracePaths.push_back(key);
                    return;
                }
                if (!graceElapsed) return;

                std::error_code sizeEc;
                auto const bytes = std::filesystem::file_size(fsPath, sizeEc);
                if (sizeEc)
                {
                    noteError("a staged file's size could not be read (" + sizeEc.message() + ")");
                    return;
                }

                CleanupCandidate candidate;
                candidate.path = pathUtf8;
                candidate.bytes = static_cast<std::uint64_t>(bytes);
                candidate.storageClass = CleanupStorageClass::StagedAttachment;
                candidate.identity = CaptureStagedObjectIdentity(pathUtf8);
                out.candidates.push_back(std::move(candidate));
            };

            std::function<bool(std::filesystem::path const&)> traverseDir =
                [&](std::filesystem::path const& dir) -> bool
            {
                std::error_code dirEc;
                std::filesystem::directory_iterator it(dir, dirEc);
                std::filesystem::directory_iterator const end;
                if (dirEc)
                {
                    noteError("the staging directory could not be enumerated: " + WideToUtf8(dir.wstring()) + " (" + dirEc.message() + ")");
                    return true;
                }

                std::vector<std::filesystem::path> files;
                std::vector<std::filesystem::path> subdirs;

                for (; it != end; it.increment(dirEc))
                {
                    if (dirEc)
                    {
                        noteError("a staging directory entry could not be enumerated (" + dirEc.message() + ")");
                        break;
                    }

                    std::error_code stEc;
                    auto const st = it->symlink_status(stEc);
                    if (stEc)
                    {
                        noteError("a staged entry's type could not be read (" + stEc.message() + ")");
                        continue;
                    }

                    if (std::filesystem::is_symlink(st))
                    {
                        continue;
                    }

                    if (std::filesystem::is_directory(st))
                    {
                        subdirs.push_back(it->path());
                    }
                    else if (std::filesystem::is_regular_file(st))
                    {
                        files.push_back(it->path());
                    }
                    else
                    {
                        if (!seekingCursor)
                        {
                            ++visitedEntriesInPass;
                            if (visitedEntriesInPass >= kBatchLimit * 4)
                            {
                                out.bounded = true;
                                lastStagedDiscoveryCursor_ = WideToUtf8(it->path().wstring());
                                return false;
                            }
                        }
                    }
                }

                std::sort(files.begin(), files.end());
                std::sort(subdirs.begin(), subdirs.end());

                // Process regular files in dir
                bool filesAlreadyProcessed = false;
                if (seekingCursor)
                {
                    auto const dirW = dir.native();
                    auto const cursorW = cursorPath.native();
                    bool const startsWithDir = (cursorW.rfind(dirW, 0) == 0);
                    bool isInside = false;
                    std::size_t prefixLen = dirW.size();

                    if (startsWithDir)
                    {
                        if (dirW.back() == L'\\' || dirW.back() == L'/')
                        {
                            isInside = true;
                        }
                        else if (cursorW.size() > prefixLen && (cursorW[prefixLen] == L'\\' || cursorW[prefixLen] == L'/'))
                        {
                            isInside = true;
                            ++prefixLen;
                        }
                    }

                    if (isInside)
                    {
                        std::wstring_view remaining(cursorW.data() + prefixLen, cursorW.size() - prefixLen);
                        auto const sepPos = remaining.find_first_of(L"\\/");
                        if (sepPos == std::wstring_view::npos && !std::filesystem::is_directory(cursorPath))
                        {
                            // Cursor is directly a file in this directory
                            auto fileIt = std::lower_bound(files.begin(), files.end(), cursorPath);
                            seekingCursor = false;
                            filesAlreadyProcessed = true;

                            for (; fileIt != files.end(); ++fileIt)
                            {
                                if (std::chrono::steady_clock::now() >= deadline)
                                {
                                    out.bounded = true;
                                    lastStagedDiscoveryCursor_ = WideToUtf8(fileIt->wstring());
                                    return false;
                                }
                                if (visitedEntriesInPass >= kBatchLimit * 4 || examinedInPass >= kBatchLimit)
                                {
                                    out.bounded = true;
                                    lastStagedDiscoveryCursor_ = WideToUtf8(fileIt->wstring());
                                    return false;
                                }

                                ++visitedEntriesInPass;
                                ++examinedInPass;
                                ++out.examined;
                                processFile(*fileIt);
                            }
                        }
                        else
                        {
                            // Cursor is in a subdirectory (or is a subdirectory) of dir.
                            // Files in dir have already been visited in earlier passes.
                            filesAlreadyProcessed = true;
                        }
                    }
                    else
                    {
                        if (dir < cursorPath)
                        {
                            // Entire dir sorts before cursor; skip it in O(1)
                            return true;
                        }
                        else
                        {
                            seekingCursor = false;
                        }
                    }
                }

                if (!seekingCursor && !filesAlreadyProcessed)
                {
                    for (auto const& filePath : files)
                    {
                        if (std::chrono::steady_clock::now() >= deadline)
                        {
                            out.bounded = true;
                            lastStagedDiscoveryCursor_ = WideToUtf8(filePath.wstring());
                            return false;
                        }
                        if (visitedEntriesInPass >= kBatchLimit * 4 || examinedInPass >= kBatchLimit)
                        {
                            out.bounded = true;
                            lastStagedDiscoveryCursor_ = WideToUtf8(filePath.wstring());
                            return false;
                        }

                        ++visitedEntriesInPass;
                        ++examinedInPass;
                        ++out.examined;
                        processFile(filePath);
                    }
                }

                // Process subdirectories
                for (auto const& subdir : subdirs)
                {
                    if (seekingCursor)
                    {
                        auto const dirW = dir.native();
                        auto const cursorW = cursorPath.native();
                        bool const startsWithDir = (cursorW.rfind(dirW, 0) == 0);
                        bool isInside = false;
                        std::size_t prefixLen = dirW.size();

                        if (startsWithDir)
                        {
                            if (dirW.back() == L'\\' || dirW.back() == L'/')
                            {
                                isInside = true;
                            }
                            else if (cursorW.size() > prefixLen && (cursorW[prefixLen] == L'\\' || cursorW[prefixLen] == L'/'))
                            {
                                isInside = true;
                                ++prefixLen;
                            }
                        }

                        if (isInside)
                        {
                            std::wstring_view remaining(cursorW.data() + prefixLen, cursorW.size() - prefixLen);
                            auto const sepPos = remaining.find_first_of(L"\\/");
                            auto const targetComp = (sepPos == std::wstring_view::npos)
                                ? remaining
                                : remaining.substr(0, sepPos);
                            auto const targetSubdir = dir / targetComp;

                            if (subdir < targetSubdir)
                            {
                                // O(1) prune of subdirectory branch before cursor
                                continue;
                            }
                            else if (subdir == targetSubdir)
                            {
                                if (!traverseDir(subdir)) return false;
                            }
                            else
                            {
                                seekingCursor = false;
                                if (!traverseDir(subdir)) return false;
                            }
                        }
                        else
                        {
                            if (subdir < cursorPath)
                            {
                                continue;
                            }
                            else
                            {
                                seekingCursor = false;
                                if (!traverseDir(subdir)) return false;
                            }
                        }
                    }
                    else
                    {
                        // Check directory count budget for visited entries
                        ++visitedEntriesInPass;
                        if (visitedEntriesInPass >= kBatchLimit * 4)
                        {
                            out.bounded = true;
                            lastStagedDiscoveryCursor_ = WideToUtf8(subdir.wstring());
                            return false;
                        }

                        if (!traverseDir(subdir)) return false;
                    }
                }

                return true;
            };

            bool const completed = traverseDir(stagingRoot);
            if (completed && !out.bounded)
            {
                lastStagedDiscoveryCursor_.clear();
            }
        }

        // ---- unreferenced managed blobs ------------------------------------
        // The seven-day grace starts only when a scan durably records a blob as
        // verified unreferenced. A blob's creation time is not evidence of that: the
        // owning reference may be missing because a workflow was interrupted, so age
        // alone never makes a managed blob reclaimable.
        {
            Statement q(db_, "SELECT project_id, content_hash, stored_path FROM diff_content_blobs "
                              "WHERE (?1='' OR project_id > ?1 OR (project_id = ?1 AND content_hash > ?2)) "
                              "ORDER BY project_id, content_hash;");
            Bind(q.value, 1, lastBlobScanCursorProject_);
            Bind(q.value, 2, lastBlobScanCursorHash_);
            int rc = SQLITE_OK;
            bool blobBounded = false;
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                if (std::chrono::steady_clock::now() >= deadline || out.examined >= kBatchLimit)
                {
                    out.bounded = true;
                    blobBounded = true;
                    out.blobScanComplete = false;
                    out.blobScanReasonEn = "the blob scan stopped at the batch bound";
                    rc = SQLITE_DONE;   // a deliberate stop is not a step failure
                    break;
                }
                ++out.examined;
                ++out.blobScanExamined;

                auto const projectId = Text(q.value, 0);
                auto const contentHash = Text(q.value, 1);
                // The cursor names the row just examined; the next pass starts after it.
                lastBlobScanCursorProject_ = projectId;
                lastBlobScanCursorHash_ = contentHash;
                auto const storedPath = Text(q.value, 2);
                if (storedPath.empty())
                {
                    noteError("a managed blob record has no stored path");
                    out.blobScanComplete = false;
                    out.blobScanReasonEn = "a managed blob record has no stored path";
                    continue;
                }

                auto const key = CleanupPathKey(storedPath);
                if (key.empty())
                {
                    noteError("a managed blob's path could not be keyed for the grace clock");
                    out.blobScanComplete = false;
                    out.blobScanReasonEn = "a managed blob's path could not be keyed";
                    continue;
                }

                // Two independent reference domains protect a blob: attachment/draft paths
                // and the diff-content reference rows. Unknown counts fail closed.
                int const pathRefs = CountOtherProtectedReferences_locked(storedPath, std::string{}, std::string{});
                int diffRefs = 0;
                {
                    Statement rq(db_, "SELECT count(*) FROM diff_content_refs WHERE project_id=?1 AND content_hash=?2;");
                    Bind(rq.value, 1, projectId);
                    Bind(rq.value, 2, contentHash);
                    Check(sqlite3_step(rq.value), db_);
                    diffRefs = sqlite3_column_int(rq.value, 0);
                }
                if (pathRefs != 0 || diffRefs != 0)
                {
                    out.blobPathsToInvalidateGrace.push_back(key);
                    continue;
                }

                ++out.blobScanUnreferenced;

                StagedObjectIdentity recorded;
                bool hasGrace = false;
                {
                    Statement g(db_, "SELECT volume_serial, file_index "
                                      "FROM unreferenced_blob_grace WHERE path_key=?1;");
                    Bind(g.value, 1, key);
                    int const grc = sqlite3_step(g.value);
                    if (grc == SQLITE_ROW)
                    {
                        hasGrace = true;
                        recorded.volumeSerial = static_cast<unsigned long>(sqlite3_column_int64(g.value, 0));
                        recorded.fileIndex = static_cast<unsigned long long>(sqlite3_column_int64(g.value, 1));
                        recorded.valid = recorded.volumeSerial != 0 || recorded.fileIndex != 0;
                    }
                    else Check(grc, db_);
                }

                StagedObjectIdentity const identity = CaptureStagedObjectIdentity(storedPath);
                if (!identity.valid)
                {
                    std::string presenceReason;
                    if (ObserveStagedPresence(storedPath, &presenceReason) == StagedPresence::Absent)
                    {
                        // The bytes are already gone, so there is nothing to remove;
                        // the metadata row is retired by its owner after the same
                        // durable grace, never immediately on this observation.
                        if (!hasGrace)
                        {
                            out.blobGraceStarts.push_back(BlobGraceStart{key, projectId, contentHash, StagedObjectIdentity{}});
                        }
                        continue;
                    }
                    noteError("a managed blob's physical identity could not be captured (" + storedPath + ")");
                    out.blobScanComplete = false;
                    out.blobScanReasonEn = "a managed blob's physical identity could not be captured";
                    continue;
                }

                if (!hasGrace || !recorded.valid || recorded != identity)
                {
                    // No durable observation yet, or the path now names a different
                    // object than the one whose clock was running: (re)start the clock.
                    // An unknown recorded identity is not proof that it is the same
                    // object - the clock may have started while the path was absent -
                    // so it restarts rather than being inherited by the new bytes.
                    out.blobGraceStarts.push_back(BlobGraceStart{key, projectId, contentHash, identity});
                    continue;
                }

                // Once the durable grace has elapsed the blob is eligible, but the
                // deletion is executed by its owner (ReclaimDiffContent), which retires
                // the metadata row and the bytes in one recorded sequence. This scan's
                // authority is the durable unreferenced observation, not removal of
                // another owner's records.
            }
            Check(rc, db_);
            if (!blobBounded)
            {
                lastBlobScanCursorProject_.clear();
                lastBlobScanCursorHash_.clear();
            }
        }

        // ---- migration backups --------------------------------------------
        // Only a backup the owner has verified as restorable may count toward the required
        // three. While fewer than three verified backups exist, the retained set itself cannot
        // be guaranteed, so nothing is retired.
        // Hashing runs OUTSIDE the Storage mutex (F109) with physical object identity and
        // authority revalidation under the reacquired lock.
        std::vector<std::string> retainedVerified;
        {
            struct BackupProbeCandidate
            {
                std::string key;
                std::string expectedSha;
                std::uint64_t expectedSize{0};
                StagedObjectIdentity identityBefore;
                std::filesystem::file_time_type mtimeBefore;
                bool valid{false};
                std::string actualHex;
            };

            std::vector<BackupProbeCandidate> probeCandidates;

            // Step 1: Capture bounded candidate projection under lock
            Statement q(db_, "SELECT path_key, sha256_hex, file_size FROM backup_manifest WHERE verified=1 ORDER BY verified_at DESC;");
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                if (probeCandidates.size() < kRetainedVerifiedBackups + 2)
                {
                    auto const key = Text(q.value, 0);
                    auto const expectedSha = Text(q.value, 1);
                    auto const expectedSize = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 2));

                    if (expectedSha.empty() || expectedSize == 0)
                    {
                        noteError("a retained backup record lacks verification hash or size (" + key + ")");
                        continue;
                    }

                    std::error_code chkEc;
                    auto const fsPath = std::filesystem::path(Utf8ToWide(key));
                    auto const actualSize = std::filesystem::file_size(fsPath, chkEc);
                    if (chkEc)
                    {
                        std::error_code existEc;
                        bool const present = std::filesystem::exists(fsPath, existEc);
                        if (!present && !existEc)
                        {
                            // Confirmed gone: the record no longer describes a
                            // retained backup, so it is retired instead of being
                            // reported as an integrity error forever.
                            out.staleBackupManifestPaths.push_back(key);
                            continue;
                        }
                        noteError("a retained verified backup could not be read (" + key + ")");
                        continue;
                    }
                    if (actualSize != expectedSize)
                    {
                        noteError("a retained verified backup size mismatch (" + key + ")");
                        continue;
                    }

                    auto const identityBefore = CaptureStagedObjectIdentity(key);
                    if (!identityBefore.valid)
                    {
                        noteError("a retained verified backup physical identity could not be captured (" + key + ")");
                        continue;
                    }

                    auto const mtimeBefore = std::filesystem::last_write_time(fsPath, chkEc);
                    if (chkEc)
                    {
                        noteError("a retained verified backup timestamp could not be read (" + key + ")");
                        continue;
                    }

                    BackupProbeCandidate candidate;
                    candidate.key = key;
                    candidate.expectedSha = expectedSha;
                    candidate.expectedSize = expectedSize;
                    candidate.identityBefore = identityBefore;
                    candidate.mtimeBefore = mtimeBefore;
                    candidate.valid = true;
                    probeCandidates.push_back(std::move(candidate));
                }
            }
            Check(rc, db_);

            // Step 2: Stream SHA-256 OUTSIDE Storage lock (F109)
            lock.unlock();
            struct Relocker
            {
                std::unique_lock<std::mutex>& lk;
                ~Relocker() { if (!lk.owns_lock()) lk.lock(); }
            } relocker{ lock };

            if (backupCandidateHashingHook_)
            {
                backupCandidateHashingHook_();
            }

            for (auto& candidate : probeCandidates)
            {
                if (!candidate.valid) continue;
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    candidate.valid = false;
                    break;
                }
                auto hex = Sha256HexFile(std::filesystem::path(Utf8ToWide(candidate.key)), deadline);
                if (hex && *hex == candidate.expectedSha)
                {
                    candidate.actualHex = *hex;
                }
                else
                {
                    candidate.valid = false;
                }
            }
            relocker.lk.lock();

            // Step 3: Revalidate under reacquired lock
            for (auto const& candidate : probeCandidates)
            {
                if (!candidate.valid)
                {
                    noteError("a retained verified backup hash mismatch (" + candidate.key + ")");
                    continue;
                }

                auto const identityAfter = CaptureStagedObjectIdentity(candidate.key);
                if (!identityAfter.valid || identityAfter != candidate.identityBefore)
                {
                    noteError("a retained verified backup physical identity changed during hashing (" + candidate.key + ")");
                    continue;
                }

                std::error_code chkEc;
                auto const fsPath = std::filesystem::path(Utf8ToWide(candidate.key));
                auto const mtimeAfter = std::filesystem::last_write_time(fsPath, chkEc);
                if (chkEc || mtimeAfter != candidate.mtimeBefore)
                {
                    noteError("a retained verified backup timestamp changed during hashing (" + candidate.key + ")");
                    continue;
                }

                auto const actualSize = std::filesystem::file_size(fsPath, chkEc);
                if (chkEc || actualSize != candidate.expectedSize)
                {
                    noteError("a retained verified backup size changed during hashing (" + candidate.key + ")");
                    continue;
                }

                // Verify SQLite authority row still exists with verified=1, matching hash and size
                Statement vq(db_, "SELECT sha256_hex, file_size FROM backup_manifest WHERE path_key=?1 AND verified=1;");
                Bind(vq.value, 1, candidate.key);
                int vrc = sqlite3_step(vq.value);
                if (vrc == SQLITE_ROW)
                {
                    auto const currentExpectedSha = Text(vq.value, 0);
                    auto const currentExpectedSize = static_cast<std::uint64_t>(sqlite3_column_int64(vq.value, 1));
                    if (currentExpectedSha == candidate.expectedSha && currentExpectedSize == candidate.expectedSize)
                    {
                        retainedVerified.push_back(candidate.key);
                        if (retainedVerified.size() >= kRetainedVerifiedBackups)
                        {
                            break;
                        }
                    }
                    else
                    {
                        noteError("a retained verified backup manifest record changed (" + candidate.key + ")");
                    }
                }
                else
                {
                    noteError("a retained verified backup manifest record removed (" + candidate.key + ")");
                }
            }
        }
        if (retainedVerified.size() >= kRetainedVerifiedBackups)
        {
            auto const storeDir = file_.parent_path();
            auto const dbName = file_.filename().wstring();
            std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> backups;
            std::error_code dirEc;
            std::filesystem::directory_iterator it(storeDir, dirEc);
            std::filesystem::directory_iterator const dirEnd;
            if (dirEc)
            {
                noteError("the store directory could not be enumerated (" + dirEc.message() + ")");
            }
            else
            {
                for (; it != dirEnd; it.increment(dirEc))
                {
                    if (dirEc)
                    {
                        noteError("the store directory could not be fully enumerated (" + dirEc.message() + ")");
                        break;
                    }
                    if (std::chrono::steady_clock::now() >= deadline || out.examined >= kBatchLimit)
                    {
                        out.bounded = true;
                        break;
                    }
                    ++out.examined;
                    auto const name = it->path().filename().wstring();
                    if (name.rfind(dbName + L".pre_migration.bak", 0) != 0) continue;
                    std::error_code stEc;
                    auto const st = it->symlink_status(stEc);
                    if (stEc)
                    {
                        noteError("a managed backup's type could not be read (" + stEc.message() + ")");
                        continue;
                    }
                    if (!std::filesystem::is_regular_file(st)) continue;
                    std::error_code timeEc;
                    auto const written = it->last_write_time(timeEc);
                    if (timeEc)
                    {
                        noteError("a managed backup's timestamp could not be read (" + timeEc.message() + ")");
                        continue;
                    }
                    backups.emplace_back(written, it->path());
                }
                if (dirEc)
                {
                    noteError("the store directory could not be fully enumerated (" + dirEc.message() + ")");
                }
                std::sort(backups.begin(), backups.end(),
                    [](auto const& a, auto const& b) { return a.first > b.first; });
                for (auto const& backup : backups)
                {
                    if (out.candidates.size() >= kBatchLimit)
                    {
                        out.bounded = true;
                        break;
                    }
                    auto const pathUtf8 = WideToUtf8(backup.second.wstring());
                    auto const key = CleanupPathKey(pathUtf8);
                    if (std::find(retainedVerified.begin(), retainedVerified.end(), key) != retainedVerified.end())
                        continue;   // part of the required retained set
                    std::error_code sizeEc;
                    auto const bytes = std::filesystem::file_size(backup.second, sizeEc);
                    if (sizeEc)
                    {
                        noteError("a managed backup's size could not be read (" + sizeEc.message() + ")");
                        continue;
                    }
                    CleanupCandidate candidate;
                    candidate.path = pathUtf8;
                    candidate.bytes = static_cast<std::uint64_t>(bytes);
                    candidate.storageClass = CleanupStorageClass::MigrationBackup;
                    candidate.identity = CaptureStagedObjectIdentity(candidate.path);
                    out.candidates.push_back(std::move(candidate));
                }
            }
        }

        out.complete = out.firstErrorEn.empty() && !out.bounded;
        return out;
    }

    void Storage::RecordVerifiedBackup(std::string const& path)
    {
        std::error_code ec;
        auto const fsPath = std::filesystem::path(Utf8ToWide(path));
        auto const sizeBefore = std::filesystem::file_size(fsPath, ec);
        if (ec || sizeBefore == 0) return;

        // Capture physical object identity before hashing to detect concurrent file replacement
        auto const identityBefore = CaptureStagedObjectIdentity(path);
        // FAIL CLOSED (F108): If physical identity cannot be captured, refuse verification
        if (!identityBefore.valid) return;

        // Capture timestamp before hashing to detect in-place modification
        auto const mtimeBefore = std::filesystem::last_write_time(fsPath, ec);
        if (ec) return;

        // Stream SHA-256 OUTSIDE the Storage mutex so multi-gigabyte files do not monopolize store operations
        auto hex = Sha256HexFile(fsPath,
            std::chrono::steady_clock::now() + std::chrono::seconds(30));
        if (!hex || hex->empty()) return;

        if (backupHashingHook_)
        {
            backupHashingHook_(path);
        }

        // Reacquire lock to record verified manifest entry
        std::lock_guard lock(mutex_);

        // Re-verify that the file was not deleted, substituted, or modified during hashing
        auto const identityAfter = CaptureStagedObjectIdentity(path);
        if (!identityAfter.valid || identityAfter != identityBefore) return;

        auto const mtimeAfter = std::filesystem::last_write_time(fsPath, ec);
        if (ec || mtimeAfter != mtimeBefore) return;

        auto const sizeAfter = std::filesystem::file_size(fsPath, ec);
        if (ec || sizeAfter != sizeBefore) return;

        auto const key = CleanupPathKey(path);
        if (key.empty()) return;

        BeginRecoveryTransaction_locked();
        try
        {
            Statement q(db_, "INSERT INTO backup_manifest(path_key,verified,verified_at,sha256_hex,file_size) "
                             "VALUES(?1,1,strftime('%Y-%m-%dT%H:%M:%fZ','now'),?2,?3) "
                             "ON CONFLICT(path_key) DO UPDATE SET verified=1, verified_at=excluded.verified_at, "
                             "sha256_hex=excluded.sha256_hex, file_size=excluded.file_size;");
            Bind(q.value, 1, key);
            Bind(q.value, 2, *hex);
            sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(sizeAfter));
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::ResetStagedDiscoveryCursorForTesting()
    {
        std::lock_guard lock(mutex_);
        lastStagedDiscoveryCursor_.clear();
    }

    void Storage::BackdateStagingGraceForTesting(std::string const& path, std::uint64_t days)
    {
        std::lock_guard lock(mutex_);
        auto const key = CleanupPathKey(path);
        if (key.empty()) return;
        AdmitWrite_locked(WriteAdmissionScope::MaintenanceRecovery);
        Statement q(db_, "UPDATE staging_grace SET first_unreferenced_at = "
                         "strftime('%Y-%m-%dT%H:%M:%fZ','now',?1) WHERE path_key=?2;");
        Bind(q.value, 1, std::string("-") + std::to_string(days) + " days");
        Bind(q.value, 2, key);
        Check(sqlite3_step(q.value), db_);
    }

    void Storage::BackdateUnreferencedBlobGraceForTesting(std::string const& projectId,
        std::string const& contentHash, std::uint64_t days)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked(WriteAdmissionScope::MaintenanceRecovery);
        Statement q(db_, "UPDATE unreferenced_blob_grace SET first_unreferenced_at = "
                         "strftime('%Y-%m-%dT%H:%M:%fZ','now',?1) WHERE project_id=?2 AND content_hash=?3;");
        Bind(q.value, 1, std::string("-") + std::to_string(days) + " days");
        Bind(q.value, 2, projectId);
        Bind(q.value, 3, contentHash);
        Check(sqlite3_step(q.value), db_);
    }

    std::optional<std::string> Storage::UnreferencedBlobGraceStartForTesting(std::string const& projectId,
        std::string const& contentHash)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT first_unreferenced_at FROM unreferenced_blob_grace "
                         "WHERE project_id=?1 AND content_hash=?2 ORDER BY first_unreferenced_at LIMIT 1;");
        Bind(q.value, 1, projectId);
        Bind(q.value, 2, contentHash);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_ROW) return Text(q.value, 0);
        Check(rc, db_);
        return std::nullopt;
    }

    std::uint64_t Storage::CleanupScanCount()
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT count(*) FROM cleanup_scan_runs;");
        Check(sqlite3_step(q.value), db_);
        return static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
    }

    void Storage::BackdateHistoryClockForTesting(std::uint64_t days)
    {
        std::lock_guard lock(mutex_);
        historyClockBackdateForTesting_ = days;
    }

    void Storage::ApplyCleanupObservations_locked(CleanupCollection const& collection)
    {
        // Invalidation first: an object that became referenced must lose its clock
        // before any start for the same key is considered.
        for (auto const& refKey : collection.referencedPathsToInvalidateGrace)
        {
            Statement del(db_, "DELETE FROM staging_grace WHERE path_key=?1;");
            Bind(del.value, 1, refKey);
            Check(sqlite3_step(del.value), db_);
        }
        for (auto const& graceKey : collection.unregisteredGracePaths)
        {
            Statement ins(db_, "INSERT OR IGNORE INTO staging_grace(path_key,project_id,first_unreferenced_at) "
                               "VALUES(?1,?2,strftime('%Y-%m-%dT%H:%M:%fZ','now'));");
            Bind(ins.value, 1, graceKey);
            Bind(ins.value, 2, std::string{});
            Check(sqlite3_step(ins.value), db_);
        }

        for (auto const& blobKey : collection.blobPathsToInvalidateGrace)
        {
            Statement del(db_, "DELETE FROM unreferenced_blob_grace WHERE path_key=?1;");
            Bind(del.value, 1, blobKey);
            Check(sqlite3_step(del.value), db_);
        }
        for (auto const& start : collection.blobGraceStarts)
        {
            // A grace row belongs to the object at one path, never to an owner in the
            // abstract. CommitDiffContent updates stored_path for an unchanged
            // (project, content_hash), so an earlier row can name a path this blob no
            // longer occupies; leaving it would let the old object's clock authorize
            // removal of a different object. Retire the other-path rows with the start.
            Statement stale(db_, "DELETE FROM unreferenced_blob_grace "
                                 "WHERE project_id=?1 AND content_hash=?2 AND path_key<>?3;");
            Bind(stale.value, 1, start.projectId);
            Bind(stale.value, 2, start.contentHash);
            Bind(stale.value, 3, start.pathKey);
            Check(sqlite3_step(stale.value), db_);

            Statement ins(db_, "INSERT INTO unreferenced_blob_grace(path_key,project_id,content_hash,"
                               "first_unreferenced_at,volume_serial,file_index) "
                               "VALUES(?1,?2,?3,strftime('%Y-%m-%dT%H:%M:%fZ','now'),?4,?5) "
                               "ON CONFLICT(path_key) DO UPDATE SET project_id=excluded.project_id,"
                               "content_hash=excluded.content_hash,first_unreferenced_at=excluded.first_unreferenced_at,"
                               "volume_serial=excluded.volume_serial,file_index=excluded.file_index;");
            Bind(ins.value, 1, start.pathKey);
            Bind(ins.value, 2, start.projectId);
            Bind(ins.value, 3, start.contentHash);
            sqlite3_bind_int64(ins.value, 4, static_cast<sqlite3_int64>(start.identity.volumeSerial));
            sqlite3_bind_int64(ins.value, 5, static_cast<sqlite3_int64>(start.identity.fileIndex));
            Check(sqlite3_step(ins.value), db_);
        }

        for (auto const& staleKey : collection.staleBackupManifestPaths)
        {
            // The object was confirmed gone, so this record describes no retained
            // backup. Keeping it would make every later pass treat the manifest as
            // an integrity error and refuse all reclamation on a record about nothing.
            Statement del(db_, "DELETE FROM backup_manifest WHERE path_key=?1;");
            Bind(del.value, 1, staleKey);
            Check(sqlite3_step(del.value), db_);
        }

        // The scan record is written in the same transaction as the grace starts it
        // describes, so a crash cannot leave a grace start with no scan or a scan that
        // claims more than it recorded.
        {
            Statement q(db_, "INSERT INTO cleanup_scan_runs(scope,examined,unreferenced,complete,reason) "
                             "VALUES('MANAGED_BLOBS',?1,?2,?3,?4);");
            sqlite3_bind_int64(q.value, 1, static_cast<sqlite3_int64>(collection.blobScanExamined));
            sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(collection.blobScanUnreferenced));
            sqlite3_bind_int(q.value, 3, collection.blobScanComplete ? 1 : 0);
            Bind(q.value, 4, collection.blobScanReasonEn);
            Check(sqlite3_step(q.value), db_);
        }
        // Keep the scan log bounded like the evaluation log: it is bookkeeping, not history.
        Exec("DELETE FROM cleanup_scan_runs WHERE scan_id NOT IN "
             "(SELECT scan_id FROM cleanup_scan_runs ORDER BY scan_id DESC LIMIT 200);");
    }

    Storage::CleanupEvaluation Storage::EvaluateCleanup(std::string const& trigger)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        CleanupEvaluation evaluation;
        evaluation.trigger = trigger;

        // Trigger gating: STARTUP always evaluates; CHANGED_DAY only when the recorded day
        // differs from today; EIGHTY_PERCENT only when the ledger is at or past 80%.
        if (trigger == "CHANGED_DAY")
        {
            std::string lastDay;
            if (LastCleanupEvaluationDay_locked(&lastDay))
            {
                Statement q(db_, "SELECT strftime('%Y-%m-%d','now');");
                Check(sqlite3_step(q.value), db_);
                if (Text(q.value, 0) == lastDay)
                {
                    evaluation.dispositionEn = "Cleanup was not evaluated: the current 24-hour period has already been evaluated.";
                    return evaluation;
                }
            }
        }
        else if (trigger == "EIGHTY_PERCENT")
        {
            std::uint64_t managed = 0;
            if (capacityProbeForTesting_)
            {
                managed = capacityProbeForTesting_().managedBytes;
            }
            else
            {
                managed = managedLedgerOverrideForTesting_
                    ? managedLedgerAttachmentForTesting_ + managedLedgerOtherForTesting_
                    : attachmentBytes_ + otherManagedBytes_;
            }
            for (auto const& suffix : { L"", L"-wal", L"-shm" })
            {
                std::error_code ec;
                auto const bytes = std::filesystem::file_size(file_.wstring() + suffix, ec);
                if (!ec)
                {
                    managed += bytes;
                }
                else if (ec != std::errc::no_such_file_or_directory)
                {
                    evaluation.dispositionEn = "Cleanup could not be fully evaluated: a database companion file size could not be read (" + ec.message() + ").";
                    evaluation.complete = false;
                    evaluation.evaluated = true;
                    return evaluation;
                }
            }
            std::uint64_t const ceiling = EffectiveCeilingBytes_locked();
            if (managed * 10 < ceiling * 8)
            {
                evaluation.dispositionEn = "Cleanup was not evaluated: Mayasaba-managed storage is below 80% of its ceiling.";
                return evaluation;
            }
        }

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        auto const collection = CollectCleanupCandidates_locked(lock, deadline);
        // The operational log/diagnostic class is evaluated in the same bounded pass.
        // Evaluation never deletes; it only reports what a later reclamation may remove.
        auto const logEvaluation = EvaluateOperationalLogs_locked(deadline);
        evaluation.evaluated = true;
        evaluation.complete = collection.complete && logEvaluation.complete;
        evaluation.bounded = collection.bounded || logEvaluation.bounded;
        evaluation.examined = collection.examined + logEvaluation.examined;
        evaluation.candidates = collection.candidates.size() + logEvaluation.candidates;
        for (auto const& candidate : collection.candidates) evaluation.candidateBytes += candidate.bytes;
        evaluation.candidateBytes += logEvaluation.candidateBytes;
        std::string const firstErrorEn = !collection.firstErrorEn.empty()
            ? collection.firstErrorEn
            : logEvaluation.firstErrorEn;

        if (!firstErrorEn.empty())
        {
            evaluation.dispositionEn = "Cleanup could not be fully evaluated: " + firstErrorEn +
                ". Nothing was deleted, and this is not a report that no disposable data exists. Make the managed "
                "area readable and evaluate again.";
        }
        else if (evaluation.bounded)
        {
            evaluation.dispositionEn = "Cleanup examined the first " + std::to_string(evaluation.examined) +
                " managed objects and stopped at the batch bound; nothing was deleted, and this is not a report that "
                "the whole scope was checked. Evaluate again to continue.";
        }
        else if (evaluation.candidates == 0)
        {
            // Nothing safely reclaimable. Say exactly what that means and what to do next,
            // rather than reporting success.
            evaluation.dispositionEn =
                "No disposable data is currently eligible: every managed byte is protected history, a pending or "
                "uncertain submission, a draft, required evidence, or a staged copy still inside its grace period. "
                "Nothing was deleted. Protected data is retained; free space on the store's volume, or move the "
                "store to a volume with more room, before writing again.";
        }
        else
        {
            evaluation.dispositionEn = "Cleanup identified disposable data. Nothing was deleted by evaluation; "
                "reclamation is a separate, explicit operation.";
        }
        if (evaluation.dispositionEn.find("Not covered by this evaluation") == std::string::npos)
        {
            evaluation.dispositionEn += " Not covered by this evaluation: opt-in closed-project history "
                "retirement, which runs only as a separate explicit operation after a per-project opt-in.";
        }

        // The record is a normal admitted write, in its own transaction: an evaluation must
        // not be silently lost, and must not be reported as recorded if it was not.
        BeginRecoveryTransaction_locked();
        try
        {
            ApplyCleanupObservations_locked(collection);
            RecordCleanupEvaluation_locked(evaluation);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
        return evaluation;
    }

    Storage::CleanupReclaimResult Storage::ReclaimEligibleCleanup()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        CleanupReclaimResult result;
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);

        auto const collection = CollectCleanupCandidates_locked(lock, deadline);
        result.bounded = collection.bounded;
        result.complete = collection.complete;
        if (!collection.firstErrorEn.empty())
        {
            result.reasonEn = "Reclamation did not run: " + collection.firstErrorEn +
                ". Nothing was deleted, and this is not a report that nothing is eligible.";
            return result;
        }

        BeginRecoveryTransaction_locked();
        try
        {
            ApplyCleanupObservations_locked(collection);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }

        for (auto const& candidate : collection.candidates)
        {
            if (maintenanceCancellation_ && maintenanceCancellation_())
            {
                result.bounded = true;
                result.reasonEn = "Reclamation stopped: cancellation was requested.";
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                result.bounded = true;
                break;
            }

            // PHASE 1 - eligibility re-check and durable intent, committed before any effect.
            // Eligibility computed during collection is not authorization: a record may have
            // started referencing these bytes since, and an interruption must leave a durable
            // record of what was about to be removed.
            bool proceed = false;
            StagedObjectIdentity expected;
            BeginRecoveryTransaction_locked();
            try
            {
                int const refs = CountOtherProtectedReferences_locked(candidate.path, std::string{}, std::string{});
                if (refs == 0)
                {
                    expected = CaptureStagedObjectIdentity(candidate.path);
                    if (expected.valid)
                    {
                        RecordCleanupIntent_locked(candidate.projectId, candidate.path, "PENDING",
                            "Cleanup evaluation established that no protected record references this object.");
                        proceed = true;
                    }
                }
                Exec("COMMIT;");
            }
            catch (...)
            {
                RollbackAfterFailure_locked();
                throw;
            }
            if (!proceed)
            {
                ++result.retained;
                continue;
            }

            // PHASE 2 - the irreversible step, outside any transaction, on the identity that
            // was established above rather than on whatever the path resolves to now.
            if (reclaimRemovalPhaseHook_) reclaimRemovalPhaseHook_();
            std::string removalReason;
            bool const removed = RemoveVerifiedManagedFile_locked(candidate.path, expected, &removalReason);

            // PHASE 3 - record what happened. The ledger component follows the candidate's
            // storage class, so a backup does not decrement the attachment total.
            if (removed)
            {
                ++result.removed;
                AccountManagedRemoval_locked(candidate.bytes, candidate.storageClass);
                ResolveCleanup(candidate.projectId, candidate.path, "DELETED",
                    "The recorded object was removed by cleanup reclamation.");
            }
            else
            {
                ++result.retained;
                ResolveCleanup(candidate.projectId, candidate.path, "FAILED",
                    "The object was not removed (" + removalReason + ").");
            }
        }

        // The operational log/diagnostic class is reclaimed in the same explicit,
        // bounded pass, with the remaining time budget. It re-verifies each log's
        // references and commits its intent before removing anything.
        ReclaimOperationalLogs_locked(deadline, result);

        if (result.removed == 0 && result.retained == 0)
        {
            result.reasonEn = "No disposable data was eligible, so nothing was deleted. Protected data was retained.";
        }
        else if (result.bounded)
        {
            result.reasonEn = "Reclamation stopped at the contract bound (500 objects or 30 seconds). "
                "Run it again to continue; protected data was retained.";
        }
        return result;
    }

    // ------------------------------------------------------------------
    // Operational log/diagnostic retention (R05, 30-day completed window).
    //
    // These are controller-managed files registered by their owning service.
    // The registry row is the authority for what a file is and whether it is
    // finished; the reference rows are the authority for whether anything still
    // needs it. A file with no registry row is never eligible, however old it is.
    // ------------------------------------------------------------------

    bool Storage::IsInsideOperationalLogRoot_locked(std::string const& path, std::string* reasonEn) const
    {
        auto refuse = [reasonEn](std::string why)
        {
            if (reasonEn) *reasonEn = std::move(why);
            return false;
        };
        if (path.empty()) return refuse("the log path is empty");
        try
        {
            std::error_code ec;
            auto const root = std::filesystem::weakly_canonical(OperationalLogRoot(), ec);
            if (ec) return refuse("the managed log root could not be resolved (" + ec.message() + ")");
            auto const candidate = std::filesystem::weakly_canonical(std::filesystem::path(Utf8ToWide(path)), ec);
            if (ec) return refuse("the log path could not be resolved (" + ec.message() + ")");

            std::wstring const rootW = root.wstring();
            std::wstring const pathW = candidate.wstring();
            if (rootW.empty() || pathW.size() <= rootW.size())
            {
                return refuse("the log path is not inside the managed log root");
            }
            if (!EqualLowercaseW(pathW.substr(0, rootW.size()), rootW))
            {
                return refuse("the log path is not inside the managed log root");
            }
            wchar_t const separator = pathW[rootW.size()];
            if (separator != L'\\' && separator != L'/')
            {
                return refuse("the log path is not inside the managed log root");
            }
            return true;
        }
        catch (std::exception const& ex)
        {
            return refuse(std::string("the log path could not be validated (") + ex.what() + ")");
        }
        catch (...)
        {
            return refuse("the log path could not be validated (unknown failure)");
        }
    }

    int Storage::CountOperationalLogReferences_locked(std::string const& logId, std::string const& storagePath)
    {
        // Two independent reference domains protect a log: explicit owner references
        // (an acceptance claim or an unresolved recovery operation) and any protected
        // attachment/draft record naming the same path. An unknown count is protected.
        int ownerRefs = 0;
        {
            Statement q(db_, "SELECT count(*) FROM operational_log_references WHERE log_id=?1;");
            Bind(q.value, 1, logId);
            Check(sqlite3_step(q.value), db_);
            ownerRefs = sqlite3_column_int(q.value, 0);
        }
        int const pathRefs = CountOtherProtectedReferences_locked(storagePath, std::string{}, std::string{});
        if (pathRefs == INT_MAX) return INT_MAX;
        if (ownerRefs > INT_MAX - pathRefs) return INT_MAX;
        return ownerRefs + pathRefs;
    }

    std::string Storage::LatestOperationalLogRetirementState_locked(std::string const& logId)
    {
        Statement q(db_, "SELECT state FROM operational_log_retirement WHERE log_id=?1;");
        Bind(q.value, 1, logId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_ROW) return Text(q.value, 0);
        Check(rc, db_);
        return std::string{};
    }

    void Storage::RecordOperationalLogRetirement_locked(std::string const& logId, std::string const& projectId,
        std::string const& storagePath, std::string const& state, StagedObjectIdentity const& identity,
        std::uint64_t bytes, std::string const& reason)
    {
        // The row is both the intent (PENDING, committed before the effect) and the
        // manifest entry that survives it. A nonterminal state keeps resolved_at
        // empty so a reader can never mistake it for a settled outcome.
        Statement q(db_, "INSERT INTO operational_log_retirement(log_id,project_id,path_key,storage_path,state,"
                         "volume_serial,file_index,recorded_bytes,recorded_at,resolved_at,reason) "
                         "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,strftime('%Y-%m-%dT%H:%M:%fZ','now'),"
                         "CASE WHEN ?5 IN ('PENDING','UNCERTAIN') THEN '' ELSE strftime('%Y-%m-%dT%H:%M:%fZ','now') END,?9) "
                         "ON CONFLICT(log_id) DO UPDATE SET project_id=excluded.project_id,"
                         "path_key=excluded.path_key,storage_path=excluded.storage_path,state=excluded.state,"
                         // Only a new intent replaces the recorded object identity. An outcome
                         // describes what happened to the object the intent identified, so it
                         // must not overwrite that identity with a later reading or with zeros.
                         "volume_serial=CASE WHEN excluded.state='PENDING' THEN excluded.volume_serial "
                         "ELSE operational_log_retirement.volume_serial END,"
                         "file_index=CASE WHEN excluded.state='PENDING' THEN excluded.file_index "
                         "ELSE operational_log_retirement.file_index END,"
                         "recorded_bytes=CASE WHEN excluded.state='PENDING' THEN excluded.recorded_bytes "
                         "ELSE operational_log_retirement.recorded_bytes END,"
                         "resolved_at=excluded.resolved_at,reason=excluded.reason;");
        Bind(q.value, 1, logId);
        Bind(q.value, 2, projectId);
        Bind(q.value, 3, CleanupPathKey(storagePath));
        Bind(q.value, 4, storagePath);
        Bind(q.value, 5, state);
        sqlite3_bind_int64(q.value, 6, static_cast<sqlite3_int64>(identity.volumeSerial));
        sqlite3_bind_int64(q.value, 7, static_cast<sqlite3_int64>(identity.fileIndex));
        sqlite3_bind_int64(q.value, 8, static_cast<sqlite3_int64>(bytes));
        Bind(q.value, 9, reason);
        Check(sqlite3_step(q.value), db_);
    }

    void Storage::RegisterOperationalLog(std::string const& logId, std::string const& projectId,
        std::string const& storagePath, OperationalLogClass logClass)
    {
        if (logId.empty())
        {
            throw std::runtime_error("An operational log needs an identity; nothing was changed.");
        }
        std::lock_guard lock(mutex_);

        std::string pathReason;
        if (!IsInsideOperationalLogRoot_locked(storagePath, &pathReason))
        {
            throw std::runtime_error("The log cannot be registered: " + pathReason +
                ". Only controller-managed files under the managed log root are registered. Nothing was changed.");
        }
        auto const pathKey = CleanupPathKey(storagePath);
        if (pathKey.empty())
        {
            throw std::runtime_error(
                "The log path could not be keyed, so it cannot be tracked safely. Nothing was changed.");
        }
        std::string const logClassText =
            logClass == OperationalLogClass::Diagnostic ? "DIAGNOSTIC" : "OPERATIONAL_LOG";

        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            {
                Statement q(db_, "SELECT log_id,project_id,storage_path,log_class FROM operational_logs "
                                 "WHERE log_id=?1 OR path_key=?2;");
                Bind(q.value, 1, logId);
                Bind(q.value, 2, pathKey);
                int const rc = sqlite3_step(q.value);
                if (rc == SQLITE_ROW)
                {
                    bool const identical = Text(q.value, 0) == logId && Text(q.value, 1) == projectId &&
                        Text(q.value, 2) == storagePath && Text(q.value, 3) == logClassText;
                    if (!identical)
                    {
                        throw std::runtime_error(
                            "That log identity or path is already registered with different details, so it "
                            "cannot be registered again. Nothing was changed.");
                    }
                    Exec("COMMIT;");
                    return;
                }
                Check(rc, db_);
            }

            // The retirement manifest is also the admission tombstone: a path this store
            // already recorded a cleanup for may be registered again only when its bytes
            // are confirmed present. Deriving the rule from the physical observation,
            // rather than from an allowlist of manifest states, is what keeps a state
            // added later from being implicitly treated as safe.
            {
                Statement q(db_, "SELECT count(*) FROM operational_log_retirement WHERE path_key=?1;");
                Bind(q.value, 1, pathKey);
                Check(sqlite3_step(q.value), db_);
                if (sqlite3_column_int(q.value, 0) > 0)
                {
                    std::string observeReason;
                    auto const presence = ObserveStagedPresence(storagePath, &observeReason);
                    if (presence != StagedPresence::Present)
                    {
                        throw std::runtime_error(
                            "A retirement was already recorded for this log path and its bytes are not "
                            "confirmed present" +
                            (observeReason.empty() ? std::string{} : " (" + observeReason + ")") +
                            ", so it cannot be registered again. Nothing was changed.");
                    }
                }
            }

            // The same manifest is the permanent record for the log IDENTITY, and a
            // settled retirement deletes the registry row. Any retirement row for this
            // identity at this point therefore belongs to an earlier incarnation: the
            // path check above would admit it, but evaluation would then treat the new
            // row as "already settled" forever and never reclaim it. Refuse instead of
            // leaking the new object, and keep the manifest as the identity's history.
            {
                Statement q(db_, "SELECT count(*) FROM operational_log_retirement WHERE log_id=?1;");
                Bind(q.value, 1, logId);
                Check(sqlite3_step(q.value), db_);
                if (sqlite3_column_int(q.value, 0) > 0)
                {
                    throw std::runtime_error(
                        "That log identity already has a recorded retirement, so it cannot be registered "
                        "again; register the new file under a new identity. Nothing was changed.");
                }
            }

            Statement ins(db_, "INSERT INTO operational_logs(log_id,project_id,path_key,storage_path,log_class,state) "
                               "VALUES(?1,?2,?3,?4,?5,'OPEN');");
            Bind(ins.value, 1, logId);
            Bind(ins.value, 2, projectId);
            Bind(ins.value, 3, pathKey);
            Bind(ins.value, 4, storagePath);
            Bind(ins.value, 5, logClassText);
            Check(sqlite3_step(ins.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::CompleteOperationalLog(std::string const& logId, std::uint64_t recordedBytes)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::string storagePath;
            std::string state;
            std::uint64_t completedBytes = 0;
            {
                Statement q(db_, "SELECT storage_path,state,recorded_bytes FROM operational_logs WHERE log_id=?1;");
                Bind(q.value, 1, logId);
                int const rc = sqlite3_step(q.value);
                if (rc != SQLITE_ROW)
                {
                    Check(rc, db_);
                    throw std::runtime_error(
                        "No operational log is registered under that identity, so it cannot be completed. "
                        "Nothing was changed.");
                }
                storagePath = Text(q.value, 0);
                state = Text(q.value, 1);
                completedBytes = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 2));
            }

            if (state == "COMPLETED")
            {
                // The completion record is what starts the 30-day window, so a second call
                // must never rewrite it: doing so would silently extend retention for as
                // long as an owner keeps retrying. An identical repeat is a no-op (even if
                // the bytes are now gone), and a conflicting one is refused.
                if (completedBytes != recordedBytes)
                {
                    throw std::runtime_error(
                        "That operational log is already completed with a different recorded size, so it "
                        "cannot be completed again with this one. Nothing was changed.");
                }
                Exec("COMMIT;");
                return;
            }

            // Completing a log whose bytes cannot be observed would create a record
            // that a later retention pass has to reconcile instead of an object it can
            // reclaim. Refuse now, while the owner can still act.
            std::string observeReason;
            if (ObserveStagedPresence(storagePath, &observeReason) != StagedPresence::Present)
            {
                throw std::runtime_error(
                    "The log's bytes are not confirmed present" +
                    (observeReason.empty() ? std::string{} : " (" + observeReason + ")") +
                    ", so it cannot be marked completed. Nothing was changed.");
            }
            {
                // A symlink or directory at the path is not a completed log file, and
                // marking it completed would leave a record retention must refuse forever.
                std::error_code typeEc;
                auto const status = std::filesystem::symlink_status(
                    std::filesystem::path(Utf8ToWide(storagePath)), typeEc);
                if (typeEc || !std::filesystem::is_regular_file(status))
                {
                    throw std::runtime_error(
                        std::string("The log path is not a regular file") +
                        (typeEc ? " (" + typeEc.message() + ")" : std::string{}) +
                        ", so it cannot be marked completed. Nothing was changed.");
                }
            }

            Statement q(db_, "UPDATE operational_logs SET state='COMPLETED',"
                             "completed_at=strftime('%Y-%m-%dT%H:%M:%fZ','now'),recorded_bytes=?2 "
                             "WHERE log_id=?1 AND state='OPEN';");
            Bind(q.value, 1, logId);
            sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(recordedBytes));
            Check(sqlite3_step(q.value), db_);
            if (sqlite3_changes(db_) != 1)
            {
                throw std::runtime_error(
                    "The operational log could not be completed; nothing was changed.");
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::ProtectOperationalLog(std::string const& logId, std::string const& ownerKind, std::string const& ownerId)
    {
        if (ownerKind.empty() || ownerId.empty())
        {
            throw std::runtime_error(
                "A protecting owner needs both a kind and an identity; nothing was changed.");
        }
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            {
                Statement q(db_, "SELECT count(*) FROM operational_logs WHERE log_id=?1;");
                Bind(q.value, 1, logId);
                Check(sqlite3_step(q.value), db_);
                if (sqlite3_column_int(q.value, 0) == 0)
                {
                    throw std::runtime_error(
                        "No operational log is registered under that identity, so a reference cannot be "
                        "recorded for it. Nothing was changed.");
                }
            }
            Statement q(db_, "INSERT OR IGNORE INTO operational_log_references(log_id,owner_kind,owner_id) "
                             "VALUES(?1,?2,?3);");
            Bind(q.value, 1, logId);
            Bind(q.value, 2, ownerKind);
            Bind(q.value, 3, ownerId);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::ReleaseOperationalLogProtection(std::string const& logId, std::string const& ownerKind, std::string const& ownerId)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "DELETE FROM operational_log_references WHERE log_id=?1 AND owner_kind=?2 AND owner_id=?3;");
            Bind(q.value, 1, logId);
            Bind(q.value, 2, ownerKind);
            Bind(q.value, 3, ownerId);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::vector<Storage::OperationalLogRecord> Storage::OperationalLogs()
    {
        std::lock_guard lock(mutex_);
        std::vector<OperationalLogRecord> records;
        {
            // Read the rows completely first: the reference count below runs further
            // statements, and a projection should not depend on one statement staying
            // valid while another executes.
            Statement q(db_, "SELECT log_id,project_id,storage_path,log_class,state,created_at,completed_at,recorded_bytes "
                             "FROM operational_logs ORDER BY log_id;");
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                OperationalLogRecord record;
                record.logId = Text(q.value, 0);
                record.projectId = Text(q.value, 1);
                record.storagePath = Text(q.value, 2);
                record.logClass = Text(q.value, 3);
                record.state = Text(q.value, 4);
                record.createdAt = Text(q.value, 5);
                record.completedAt = Text(q.value, 6);
                record.recordedBytes = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 7));
                records.push_back(std::move(record));
            }
            Check(rc, db_);
        }
        for (auto& record : records)
        {
            int const refs = CountOperationalLogReferences_locked(record.logId, record.storagePath);
            record.referenceCount = refs == INT_MAX ? 0 : static_cast<std::uint64_t>(refs);
            if (refs == INT_MAX)
            {
                record.protectedReasonEn = "Whether anything still references this log could not be established, "
                    "so it is treated as protected.";
            }
            else if (refs > 0)
            {
                record.protectedReasonEn = "Referenced by " + std::to_string(refs) +
                    " authoritative record(s), so it is retained regardless of age.";
            }
        }
        return records;
    }

    std::vector<Storage::OperationalLogRetirement> Storage::OperationalLogRetirementManifest()
    {
        std::lock_guard lock(mutex_);
        std::vector<OperationalLogRetirement> entries;
        Statement q(db_, "SELECT log_id,storage_path,state,resolved_at,reason FROM operational_log_retirement ORDER BY log_id;");
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            OperationalLogRetirement entry;
            entry.logId = Text(q.value, 0);
            entry.storagePath = Text(q.value, 1);
            entry.state = Text(q.value, 2);
            entry.resolved = !Text(q.value, 3).empty();
            entry.reasonEn = Text(q.value, 4);
            entries.push_back(std::move(entry));
        }
        Check(rc, db_);
        return entries;
    }

    std::vector<Storage::OperationalLogRetirement> Storage::RecoverOperationalLogRetirements()
    {
        std::lock_guard lock(mutex_);
        std::vector<OperationalLogRetirement> outcomes;

        struct Intent
        {
            std::string logId;
            std::string projectId;
            std::string storagePath;
            std::string state;
            unsigned long volumeSerial{0};
            unsigned long long fileIndex{0};
        };
        std::vector<Intent> unresolved;
        {
            Statement q(db_, "SELECT log_id,project_id,storage_path,state,volume_serial,file_index "
                             "FROM operational_log_retirement WHERE state IN ('PENDING','UNCERTAIN');");
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                Intent intent;
                intent.logId = Text(q.value, 0);
                intent.projectId = Text(q.value, 1);
                intent.storagePath = Text(q.value, 2);
                intent.state = Text(q.value, 3);
                intent.volumeSerial = static_cast<unsigned long>(sqlite3_column_int64(q.value, 4));
                intent.fileIndex = static_cast<unsigned long long>(sqlite3_column_int64(q.value, 5));
                unresolved.push_back(std::move(intent));
            }
            Check(rc, db_);
        }
        if (unresolved.empty()) return outcomes;

        BeginRecoveryTransaction_locked();
        try
        {
            for (auto const& intent : unresolved)
            {
                OperationalLogRetirement outcome;
                outcome.logId = intent.logId;
                outcome.storagePath = intent.storagePath;

                std::string observeReason;
                StagedPresence const presence = ObserveStagedPresence(intent.storagePath, &observeReason);
                outcome.bytesPresent = presence == StagedPresence::Present;

                if (presence == StagedPresence::Unknown)
                {
                    // A failed observation is not absence. Keep the intent unresolved.
                    outcome.state = "UNCERTAIN";
                    outcome.resolved = false;
                    outcome.reasonEn = "The log path could not be observed (" + observeReason +
                        "), so the retirement outcome remains unresolved and will be retried.";
                    RecordOperationalLogRetirement_locked(intent.logId, intent.projectId, intent.storagePath,
                        outcome.state, StagedObjectIdentity{}, 0, outcome.reasonEn);
                    outcomes.push_back(std::move(outcome));
                    continue;
                }

                if (presence == StagedPresence::Absent)
                {
                    // Absence is a fact about the path, not proof of who removed the object.
                    outcome.state = "ABSENT";
                    outcome.resolved = true;
                    outcome.reasonEn = "The recorded path is absent, so no bytes remain to reclaim there. "
                        "Which operation removed them is not established from the path alone.";
                    RecordOperationalLogRetirement_locked(intent.logId, intent.projectId, intent.storagePath,
                        outcome.state, StagedObjectIdentity{}, 0, outcome.reasonEn);
                    Statement del(db_, "DELETE FROM operational_logs WHERE log_id=?1;");
                    Bind(del.value, 1, intent.logId);
                    Check(sqlite3_step(del.value), db_);
                    outcomes.push_back(std::move(outcome));
                    continue;
                }

                // Present. Whether this is the object the intent was recorded for is a
                // separate question from whether bytes exist at the path.
                StagedObjectIdentity const now = CaptureStagedObjectIdentity(intent.storagePath);
                bool const identityRecorded = intent.volumeSerial != 0 || intent.fileIndex != 0;

                if (identityRecorded && !now.valid)
                {
                    outcome.state = "UNCERTAIN";
                    outcome.resolved = false;
                    outcome.reasonEn = "The object at the recorded path is present but its identity could not be "
                        "established, so it cannot be compared with the recorded identity and the outcome remains "
                        "unresolved.";
                    RecordOperationalLogRetirement_locked(intent.logId, intent.projectId, intent.storagePath,
                        outcome.state, StagedObjectIdentity{}, 0, outcome.reasonEn);
                    outcomes.push_back(std::move(outcome));
                    continue;
                }

                bool const sameObject = identityRecorded && now.valid &&
                    now.volumeSerial == intent.volumeSerial && now.fileIndex == intent.fileIndex;
                if (identityRecorded && !sameObject)
                {
                    outcome.state = "REPLACED";
                    outcome.resolved = true;
                    outcome.reasonEn = "A different object now occupies the recorded path, so the object this "
                        "retirement intended to remove was not confirmed present; the current bytes were retained.";
                    RecordOperationalLogRetirement_locked(intent.logId, intent.projectId, intent.storagePath,
                        outcome.state, now, 0, outcome.reasonEn);
                    Statement del(db_, "DELETE FROM operational_logs WHERE log_id=?1;");
                    Bind(del.value, 1, intent.logId);
                    Check(sqlite3_step(del.value), db_);
                    outcomes.push_back(std::move(outcome));
                    continue;
                }

                outcome.state = "RETAINED";
                outcome.resolved = true;
                outcome.reasonEn = "The recorded object is still present, so the removal did not take effect; "
                    "it remains reclaimable by a later pass.";
                RecordOperationalLogRetirement_locked(intent.logId, intent.projectId, intent.storagePath,
                    outcome.state, now, 0, outcome.reasonEn);
                outcomes.push_back(std::move(outcome));
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
        return outcomes;
    }

    Storage::OperationalLogEvaluation Storage::EvaluateOperationalLogs_locked(std::chrono::steady_clock::time_point deadline)
    {
        OperationalLogEvaluation out;
        constexpr std::size_t kBatchLimit = 500;

        std::vector<std::string> ids;
        {
            // The 30-day window is a declared constant, inlined because this build's
            // SQLite surface does not expose sqlite3_bind_double.
            Statement q(db_, "SELECT log_id FROM operational_logs WHERE state='COMPLETED' "
                             "AND (julianday('now') - julianday(completed_at)) >= 30 ORDER BY log_id LIMIT 501;");
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW) ids.push_back(Text(q.value, 0));
            Check(rc, db_);
        }
        if (ids.size() > kBatchLimit)
        {
            out.bounded = true;
            ids.resize(kBatchLimit);
        }

        for (auto const& logId : ids)
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                out.bounded = true;
                break;
            }
            ++out.examined;

            std::string storagePath;
            {
                Statement q(db_, "SELECT storage_path FROM operational_logs WHERE log_id=?1;");
                Bind(q.value, 1, logId);
                int const rc = sqlite3_step(q.value);
                if (rc != SQLITE_ROW)
                {
                    Check(rc, db_);
                    if (out.firstErrorEn.empty()) out.firstErrorEn = "a registered log row disappeared during evaluation";
                    out.complete = false;
                    continue;
                }
                storagePath = Text(q.value, 0);
            }

            int const refs = CountOperationalLogReferences_locked(logId, storagePath);
            if (refs != 0) continue;   // referenced, or unknown: retained

            auto const latest = LatestOperationalLogRetirementState_locked(logId);
            if (latest == "PENDING" || latest == "UNCERTAIN" || latest == "REPLACED" ||
                latest == "DELETED" || latest == "ABSENT")
            {
                // An unresolved or already-settled retirement is not a new candidate.
                // A PENDING or UNCERTAIN intent must be reconciled, never blindly retried.
                continue;
            }

            std::string observeReason;
            auto const presence = ObserveStagedPresence(storagePath, &observeReason);
            if (presence == StagedPresence::Unknown)
            {
                out.complete = false;
                if (out.firstErrorEn.empty()) out.firstErrorEn = observeReason;
                continue;
            }
            if (presence == StagedPresence::Absent)
            {
                // Nothing to delete, but the registry row still needs settling; that is a
                // decision for reclamation, not a deletion by evaluation.
                ++out.candidates;
                continue;
            }

            std::error_code typeEc;
            auto const status = std::filesystem::symlink_status(std::filesystem::path(Utf8ToWide(storagePath)), typeEc);
            if (typeEc || !std::filesystem::is_regular_file(status))
            {
                out.complete = false;
                if (out.firstErrorEn.empty())
                {
                    out.firstErrorEn = typeEc
                        ? "a registered log's type could not be read (" + typeEc.message() + ")"
                        : "a registered log path is no longer a regular file";
                }
                continue;
            }
            std::error_code sizeEc;
            auto const bytes = std::filesystem::file_size(std::filesystem::path(Utf8ToWide(storagePath)), sizeEc);
            if (sizeEc)
            {
                out.complete = false;
                if (out.firstErrorEn.empty())
                    out.firstErrorEn = "a registered log's size could not be read (" + sizeEc.message() + ")";
                continue;
            }
            ++out.candidates;
            out.candidateBytes += static_cast<std::uint64_t>(bytes);
        }
        // A pass that stopped at a bound did not inspect the whole scope, so it must not
        // report itself as complete even when it found no error.
        out.complete = out.complete && !out.bounded;
        return out;
    }

    void Storage::ReclaimOperationalLogs_locked(std::chrono::steady_clock::time_point deadline,
        CleanupReclaimResult& result)
    {
        constexpr std::size_t kBatchLimit = 500;

        std::vector<std::string> ids;
        {
            Statement q(db_, "SELECT log_id FROM operational_logs WHERE state='COMPLETED' "
                             "AND (julianday('now') - julianday(completed_at)) >= 30 ORDER BY log_id LIMIT 501;");
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW) ids.push_back(Text(q.value, 0));
            Check(rc, db_);
        }
        if (ids.size() > kBatchLimit)
        {
            result.bounded = true;
            ids.resize(kBatchLimit);
        }

        for (auto const& logId : ids)
        {
            if (maintenanceCancellation_ && maintenanceCancellation_())
            {
                result.bounded = true;
                result.reasonEn = "Reclamation stopped: cancellation was requested.";
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                result.bounded = true;
                break;
            }

            std::string projectId;
            std::string storagePath;
            std::uint64_t bytes = 0;
            StagedObjectIdentity expected;
            bool proceed = false;

            // PHASE 1 - re-verify age and references and commit the durable intent,
            // before any irreversible step. Eligibility computed earlier is not
            // authorization.
            BeginRecoveryTransaction_locked();
            try
            {
                {
                    Statement q(db_, "SELECT project_id,storage_path FROM operational_logs "
                                     "WHERE log_id=?1 AND state='COMPLETED' "
                                     "AND (julianday('now') - julianday(completed_at)) >= 30;");
                    Bind(q.value, 1, logId);
                    int const rc = sqlite3_step(q.value);
                    if (rc == SQLITE_ROW)
                    {
                        projectId = Text(q.value, 0);
                        storagePath = Text(q.value, 1);
                    }
                    else
                    {
                        Check(rc, db_);
                    }
                }

                if (!storagePath.empty())
                {
                    int const refs = CountOperationalLogReferences_locked(logId, storagePath);
                    auto const latest = LatestOperationalLogRetirementState_locked(logId);
                    bool const retryable = latest != "PENDING" && latest != "UNCERTAIN" &&
                        latest != "REPLACED" && latest != "DELETED" && latest != "ABSENT";
                    if (refs == 0 && retryable)
                    {
                        std::string observeReason;
                        auto const presence = ObserveStagedPresence(storagePath, &observeReason);
                        // A symlink or other reparse point is not a log this store owns: the
                        // path could resolve outside the managed tree, and the removal below
                        // follows the link. Refuse it before any identity is captured.
                        std::error_code typeEc;
                        auto const status = std::filesystem::symlink_status(
                            std::filesystem::path(Utf8ToWide(storagePath)), typeEc);
                        bool const regularFile = !typeEc && std::filesystem::is_regular_file(status);
                        if (presence == StagedPresence::Present && regularFile)
                        {
                            expected = CaptureStagedObjectIdentity(storagePath);
                            if (expected.valid)
                            {
                                std::error_code sizeEc;
                                auto const size = std::filesystem::file_size(std::filesystem::path(Utf8ToWide(storagePath)), sizeEc);
                                if (!sizeEc)
                                {
                                    bytes = static_cast<std::uint64_t>(size);
                                    RecordOperationalLogRetirement_locked(logId, projectId, storagePath, "PENDING",
                                        expected, bytes,
                                        "Retention established that the completed log is past its 30-day window and no authoritative record references it.");
                                    proceed = true;
                                }
                            }
                        }
                        else if (presence == StagedPresence::Absent)
                        {
                            // No physical effect is needed; settle the record truthfully.
                            RecordOperationalLogRetirement_locked(logId, projectId, storagePath, "ABSENT",
                                StagedObjectIdentity{}, 0,
                                "The recorded path is absent, so no bytes remain to reclaim there. Which operation removed them is not established from the path alone.");
                            Statement del(db_, "DELETE FROM operational_logs WHERE log_id=?1;");
                            Bind(del.value, 1, logId);
                            Check(sqlite3_step(del.value), db_);
                        }
                    }
                }
                Exec("COMMIT;");
            }
            catch (...)
            {
                RollbackAfterFailure_locked();
                throw;
            }

            if (!proceed)
            {
                ++result.retained;
                continue;
            }

            // PHASE 2 - the irreversible step, outside any transaction, on the identity
            // established above rather than on whatever the path resolves to now.
            if (operationalLogRemovalPhaseHook_) operationalLogRemovalPhaseHook_();
            std::string removalReason;
            bool const removed = RemoveVerifiedManagedFile_locked(storagePath, expected, &removalReason);

            // PHASE 3 - record the observed outcome.
            BeginRecoveryTransaction_locked();
            try
            {
                if (removed)
                {
                    ++result.removed;
                    AccountManagedRemoval_locked(bytes, CleanupStorageClass::StagedAttachment);
                    RecordOperationalLogRetirement_locked(logId, projectId, storagePath, "DELETED", expected, bytes,
                        "The recorded object was removed by operational-log retention.");
                    Statement del(db_, "DELETE FROM operational_logs WHERE log_id=?1;");
                    Bind(del.value, 1, logId);
                    Check(sqlite3_step(del.value), db_);
                }
                else
                {
                    ++result.retained;
                    std::string observeReason;
                    auto const presence = ObserveStagedPresence(storagePath, &observeReason);
                    if (presence == StagedPresence::Absent)
                    {
                        RecordOperationalLogRetirement_locked(logId, projectId, storagePath, "ABSENT",
                            expected, bytes,
                            "The recorded path is absent after a refused removal, so no bytes remain there. Which operation removed them is not established from the path alone.");
                        Statement del(db_, "DELETE FROM operational_logs WHERE log_id=?1;");
                        Bind(del.value, 1, logId);
                        Check(sqlite3_step(del.value), db_);
                    }
                    else if (presence == StagedPresence::Unknown)
                    {
                        RecordOperationalLogRetirement_locked(logId, projectId, storagePath, "UNCERTAIN",
                            expected, bytes,
                            "The removal did not succeed and the path could not be observed afterwards (" +
                                observeReason + "), so the outcome remains unresolved.");
                    }
                    else
                    {
                        auto const now = CaptureStagedObjectIdentity(storagePath);
                        if (!now.valid)
                        {
                            RecordOperationalLogRetirement_locked(logId, projectId, storagePath, "UNCERTAIN",
                                expected, bytes,
                                "The object at the path is present but its identity could not be established, "
                                "so it cannot be proven to be the object this retirement identified.");
                        }
                        else if (now != expected)
                        {
                            RecordOperationalLogRetirement_locked(logId, projectId, storagePath, "REPLACED",
                                expected, bytes,
                                "A different object now occupies the recorded path, so the identified object was "
                                "not removed; the current bytes were retained.");
                            Statement del(db_, "DELETE FROM operational_logs WHERE log_id=?1;");
                            Bind(del.value, 1, logId);
                            Check(sqlite3_step(del.value), db_);
                        }
                        else
                        {
                            RecordOperationalLogRetirement_locked(logId, projectId, storagePath, "FAILED",
                                expected, bytes, "The object was not removed (" + removalReason + ").");
                        }
                    }
                }
                Exec("COMMIT;");
            }
            catch (...)
            {
                RollbackAfterFailure_locked();
                throw;
            }
        }
        // A pass that stopped at a bound did not cover the whole scope, so the merged
        // result must not report itself as complete.
        if (result.bounded) result.complete = false;
    }

    void Storage::BackdateOperationalLogCompletionForTesting(std::string const& logId, std::uint64_t days)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked(WriteAdmissionScope::MaintenanceRecovery);
        Statement q(db_, "UPDATE operational_logs SET completed_at = "
                         "strftime('%Y-%m-%dT%H:%M:%fZ','now',?1) WHERE log_id=?2;");
        Bind(q.value, 1, std::string("-") + std::to_string(days) + " days");
        Bind(q.value, 2, logId);
        Check(sqlite3_step(q.value), db_);
    }

    // ----------------------------------------------------------------------
    // Optional closed-project history retention (365 days).
    //
    // Preservation is the default: no policy row means nothing expires. The
    // clock is never trusted from a cached column; it is recomputed from the
    // authoritative closure record and the explicit opt-in record, so a reopen
    // or a later closure moves it correctly instead of retroactively.
    // ----------------------------------------------------------------------
    namespace
    {
        // Storage-owned operational history classes. Each is project-scoped,
        // limited to terminal/operational rows, and guarded by the dependency
        // that would make the row current authority rather than history.
        //
        // Deliberately NOT in this list: publication journals, delivery
        // summaries, diff-content references/blobs and every domain record
        // (contributions, requirements, decisions, council rounds, evidence).
        // Those are authority or provenance for possible current claims, and
        // retiring them requires the owning service's own authorization - a
        // storage-owned policy clock cannot certify that an evidence artifact is
        // no longer needed. Excluding them preserves more than the policy
        // requires, which is the correct failure direction.
        struct HistoryClassSpec
        {
            char const* table;
            char const* eligibleWhere;
            char const* guardWhere;
        };
        HistoryClassSpec const kHistoryClasses[] = {
            // The grace ledgers are deliberately excluded: deleting a grace row for a
            // copy that still exists restarts its seven-day clock, so retiring them as
            // "history" would delay reclamation rather than bound storage.
            {"mcf_inbox_rejections", "1", "1"},
            {"agent_sessions", "state IN ('STOPPED','FAILED','ABSENT','RETIRED')", "1"},
        };

        std::string MaxTimestamp(std::string a, std::string b)
        {
            if (a.empty()) return b;
            if (b.empty()) return a;
            return a > b ? a : b;
        }
    }

    Storage::ProjectHistoryRetentionStatus Storage::ProjectHistoryRetention_locked(std::string const& projectId)
    {
        ProjectHistoryRetentionStatus status;

        {
            Statement q(db_, "SELECT closed, coalesce(closure_status, CASE WHEN closed!=0 THEN 'CLOSED' ELSE 'OPEN' END) "
                             "FROM projects WHERE id=?1;");
            Bind(q.value, 1, projectId);
            int const rc = sqlite3_step(q.value);
            Check(rc, db_);
            if (rc != SQLITE_ROW)
            {
                status.dispositionEn = "Project " + projectId + " was not found, so no retention status exists.";
                return status;
            }
            status.projectFound = true;
            status.projectClosed = sqlite3_column_int(q.value, 0) != 0 || Text(q.value, 1) == "CLOSED";
        }

        std::string state;
        std::string warning30;
        std::string warning7;
        {
            Statement q(db_, "SELECT policy_version, state, opted_in_at, warning_30_at, warning_7_at "
                             "FROM project_history_retention WHERE project_id=?1;");
            Bind(q.value, 1, projectId);
            int const rc = sqlite3_step(q.value);
            Check(rc, db_);
            if (rc == SQLITE_ROW)
            {
                status.policyVersion = Text(q.value, 0);
                state = Text(q.value, 1);
                status.optInAtUtc = Text(q.value, 2);
                warning30 = Text(q.value, 3);
                warning7 = Text(q.value, 4);
            }
        }
        status.optedIn = state == "OPTED_IN";
        status.retired = state == "RETIRED";

        std::string closureAt;
        {
            Statement q(db_, "SELECT recorded_at_utc FROM project_closures "
                             "WHERE project_id=?1 AND action='COMMIT_CLOSE' "
                             "ORDER BY recorded_at_utc DESC, closure_id DESC LIMIT 1;");
            Bind(q.value, 1, projectId);
            int const rc = sqlite3_step(q.value);
            Check(rc, db_);
            if (rc == SQLITE_ROW) closureAt = Text(q.value, 0);
        }

        if (status.projectClosed && !closureAt.empty() && !status.optInAtUtc.empty())
        {
            status.clockStartUtc = MaxTimestamp(closureAt, status.optInAtUtc);
        }
        else if (!status.projectClosed)
        {
            // The clock does not run while the project is open; report the cached
            // start only as context, never as eligibility.
            status.clockStartUtc = MaxTimestamp(closureAt, status.optInAtUtc);
        }

        if (status.optedIn && status.projectClosed && !status.clockStartUtc.empty())
        {
            {
                Statement q(db_, "SELECT CAST(julianday('now') - julianday(?1) AS INTEGER), "
                                 "strftime('%Y-%m-%dT%H:%M:%fZ', ?1, '+365 days');");
                Bind(q.value, 1, status.clockStartUtc);
                Check(sqlite3_step(q.value), db_);
                auto const observed = static_cast<std::uint32_t>(std::max(0, sqlite3_column_int(q.value, 0)));
                auto const shifted = static_cast<std::uint64_t>(observed) + historyClockBackdateForTesting_;
                status.daysOnClock = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(shifted, 0xFFFFFFFFull));
                status.eligibleAtUtc = Text(q.value, 1);
            }
            status.daysRemaining = status.daysOnClock >= mayasaba::retention::kHistoryRetentionDays
                ? 0
                : mayasaba::retention::kHistoryRetentionDays - status.daysOnClock;
        }

        {
            auto const check = CanCloseProject_locked(projectId);
            status.protectedDependencies = !check.blockers.empty() || !check.pendingItems.empty();
        }

        // The pure policy decides warnings and retirement; this projection only
        // supplies its observations. One decision table means the status a user
        // reads and the rule that authorizes retirement cannot diverge.
        mayasaba::retention::HistoryRequest historyRequest;
        historyRequest.optedIn = status.optedIn;
        historyRequest.projectClosed = status.projectClosed;
        if (status.projectClosed && !status.clockStartUtc.empty())
        {
            historyRequest.daysOnClock = status.daysOnClock;
        }
        historyRequest.lastWarning = !warning7.empty()
            ? HistoryWarningStage::SevenDay
            : (!warning30.empty() ? HistoryWarningStage::ThirtyDay : HistoryWarningStage::None);
        historyRequest.protectedDependencies = status.protectedDependencies;
        historyRequest.alreadyRetired = status.retired;
        auto const historyDecision = mayasaba::retention::DecideHistory(historyRequest);
        status.warning = historyDecision.warning;
        status.eligible = historyDecision.retire;

        if (historyDecision.action == mayasaba::retention::Action::Evaluate && !historyDecision.retire)
        {
            if (historyDecision.warning == HistoryWarningStage::SevenDay)
            {
                if (warning30.empty())
                {
                    status.warningsDueEn.push_back("Thirty-day warning: project history becomes eligible for retirement at " +
                        status.eligibleAtUtc + " under the recorded opt-in.");
                }
                if (warning7.empty())
                {
                    status.warningsDueEn.push_back("Seven-day warning: project history becomes eligible for retirement at " +
                        status.eligibleAtUtc + " under the recorded opt-in.");
                }
            }
            else if (historyDecision.warning == HistoryWarningStage::ThirtyDay && warning30.empty())
            {
                status.warningsDueEn.push_back("Thirty-day warning: project history becomes eligible for retirement at " +
                    status.eligibleAtUtc + " under the recorded opt-in.");
            }
        }

        if (!status.optedIn)
        {
            status.dispositionEn = status.retired
                ? "Project history was already retired under this policy; no further expiry is pending."
                : "Project history is preserved. Automatic expiration requires an explicit per-project opt-in.";
        }
        else if (!status.projectClosed)
        {
            status.dispositionEn = "Project history is preserved: the project is open, so the retention clock does not run.";
        }
        else if (status.daysRemaining > 0)
        {
            status.dispositionEn = "Project history is preserved inside its 365-day period; " +
                std::to_string(status.daysRemaining) + " day(s) remain before eligibility.";
        }
        else if (status.protectedDependencies)
        {
            status.dispositionEn = "Project history is past its retention period but protected dependencies remain, "
                "so nothing is retired.";
        }
        else
        {
            status.dispositionEn = "Project history is eligible for explicit retirement under the recorded opt-in.";
        }
        return status;
    }

    Storage::ProjectHistoryRetentionStatus Storage::ProjectHistoryRetention(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        return ProjectHistoryRetention_locked(projectId);
    }

    Storage::ProjectHistoryRetentionStatus Storage::SetProjectHistoryRetentionOptIn(
        std::string const& projectId, std::string const& policyVersion, bool optIn)
    {
        if (projectId.empty())
        {
            throw std::runtime_error("A project identity is required for a history-retention opt-in.");
        }
        {
            std::lock_guard lock(mutex_);
            {
                Statement q(db_, "SELECT 1 FROM projects WHERE id=?1;");
                Bind(q.value, 1, projectId);
                if (sqlite3_step(q.value) != SQLITE_ROW)
                {
                    throw std::runtime_error("A retention opt-in needs an existing project; " + projectId + " was not found.");
                }
            }
            if (optIn && policyVersion.empty())
            {
                throw std::runtime_error("A retention opt-in must identify the policy version it is granted under.");
            }
            BeginRecoveryTransaction_locked();
            try
            {
                if (optIn)
                {
                    // Withdrawal is reversible into a new opt-in, but a completed
                    // retirement keeps its manifest and is never restarted here.
                    Statement q(db_, "INSERT INTO project_history_retention(project_id,policy_version,state,opted_in_at) "
                                     "VALUES(?1,?2,'OPTED_IN',strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                                     "ON CONFLICT(project_id) DO UPDATE SET policy_version=excluded.policy_version,"
                                     "state='OPTED_IN',"
                                     "opted_in_at=CASE WHEN project_history_retention.state='OPTED_IN' "
                                     "THEN project_history_retention.opted_in_at ELSE excluded.opted_in_at END,"
                                     "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                                     "WHERE project_history_retention.state<>'RETIRED';");
                    Bind(q.value, 1, projectId);
                    Bind(q.value, 2, policyVersion);
                    Check(sqlite3_step(q.value), db_);
                }
                else
                {
                    // Withdrawal before a retirement commit prevents future
                    // retirement. It cannot restore already retired records.
                    Statement q(db_, "UPDATE project_history_retention SET state='WITHDRAWN',"
                                     "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                                     "WHERE project_id=?1 AND state='OPTED_IN';");
                    Bind(q.value, 1, projectId);
                    Check(sqlite3_step(q.value), db_);
                }
                Exec("COMMIT;");
            }
            catch (...)
            {
                RollbackAfterFailure_locked();
                throw;
            }
        }
        return ProjectHistoryRetention(projectId);
    }

    Storage::HistoryRetirementManifest Storage::PlanProjectHistoryRetirement(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        HistoryRetirementManifest manifest;
        manifest.projectId = projectId;

        auto const status = ProjectHistoryRetention_locked(projectId);
        manifest.policyVersion = status.policyVersion;
        manifest.clockStartUtc = status.clockStartUtc;
        manifest.cutoffAtUtc = status.eligibleAtUtc;

        if (!status.projectFound)
        {
            manifest.state = "BLOCKED";
            manifest.reasonEn = "Project " + projectId + " was not found; nothing can be planned.";
            return manifest;
        }
        if (!status.optedIn)
        {
            manifest.state = "BLOCKED";
            manifest.reasonEn = "Project history is preserved: no explicit per-project retention opt-in is recorded.";
            return manifest;
        }
        if (status.retired)
        {
            manifest.state = "BLOCKED";
            manifest.reasonEn = "Project history was already retired under this policy; nothing further is planned.";
            return manifest;
        }
        if (!status.projectClosed)
        {
            manifest.state = "BLOCKED";
            manifest.reasonEn = "Project history cannot expire while the project is open; the retention clock does not run.";
            return manifest;
        }
        if (status.clockStartUtc.empty())
        {
            manifest.state = "BLOCKED";
            manifest.reasonEn = "The retention clock start could not be established from the durable closure and opt-in records.";
            return manifest;
        }

        // Record any warning that is now due. A warning is durable evidence that
        // the user was told before eligibility, never a substitute for the opt-in.
        // A project observed for the first time at eligibility still gets both
        // rows recorded, so the log never implies a warning was shown when none
        // could have been.
        //
        // The gate is the day count plus what is already recorded, not the policy
        // decision's warning field: once the period is complete the decision reports
        // eligibility and names no warning stage, so keying on it skipped exactly the
        // first-observation-at-eligibility case this comment promises to cover.
        bool const warn30 = status.daysOnClock >=
            (mayasaba::retention::kHistoryRetentionDays - mayasaba::retention::kHistoryWarningThirtyDays);
        bool const warn7 = status.daysOnClock >=
            (mayasaba::retention::kHistoryRetentionDays - mayasaba::retention::kHistoryWarningSevenDays);
        if (warn30)
        {
            bool need30 = false;
            bool need7 = false;
            {
                Statement w(db_, "SELECT warning_30_at, warning_7_at FROM project_history_retention WHERE project_id=?1;");
                Bind(w.value, 1, projectId);
                int const wrc = sqlite3_step(w.value);
                Check(wrc, db_);
                if (wrc == SQLITE_ROW)
                {
                    need30 = Text(w.value, 0).empty();
                    need7 = warn7 && Text(w.value, 1).empty();
                }
            }
            if (need30 || need7)
            {
                BeginRecoveryTransaction_locked();
                try
                {
                    Statement q(db_, "UPDATE project_history_retention SET "
                                     "warning_30_at=coalesce(nullif(warning_30_at,''),strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                                     "warning_7_at=CASE WHEN ?2=1 THEN coalesce(nullif(warning_7_at,''),"
                                     "strftime('%Y-%m-%dT%H:%M:%fZ','now')) ELSE warning_7_at END,"
                                     "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE project_id=?1;");
                    Bind(q.value, 1, projectId);
                    sqlite3_bind_int(q.value, 2, need7 ? 1 : 0);
                    Check(sqlite3_step(q.value), db_);
                    Exec("COMMIT;");
                }
                catch (...)
                {
                    RollbackAfterFailure_locked();
                    throw;
                }
            }
        }

        if (status.protectedDependencies)
        {
            manifest.state = "BLOCKED";
            manifest.reasonEn = "Protected dependencies remain (pending questions or approvals, active or recovery "
                "state, or publication/council work): nothing is retired.";
            return manifest;
        }
        if (status.daysOnClock < mayasaba::retention::kHistoryRetentionDays)
        {
            manifest.state = "PENDING";
            manifest.reasonEn = "Project history is not yet eligible: " + std::to_string(status.daysRemaining) +
                " day(s) remain before the 365-day boundary.";
            return manifest;
        }

        // Build the manifest entries from the same predicates execution rechecks.
        std::string entries = "{\"classes\":[";
        bool first = true;
        for (auto const& spec : kHistoryClasses)
        {
            std::string const countSql = std::string("SELECT count(*), coalesce(max(rowid),0) FROM ") + spec.table +
                " WHERE project_id=?1 AND (" + spec.eligibleWhere + ") AND (" + spec.guardWhere + ");";
            Statement q(db_, countSql.c_str());
            Bind(q.value, 1, projectId);
            Check(sqlite3_step(q.value), db_);
            auto const rows = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
            auto const anchor = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 1));
            if (rows == 0) continue;
            if (!first) entries += ",";
            first = false;
            entries += "{\"boundaryAnchor\":\"" + std::to_string(anchor) + "\",\"rows\":\"" +
                std::to_string(rows) + "\",\"table\":\"" + spec.table + "\"}";
            manifest.plannedRows += rows;
            manifest.classes.push_back(spec.table);
        }
        entries += "],\"clockStartedAt\":\"" + status.clockStartUtc + "\",\"cutoffAt\":\"" +
            status.eligibleAtUtc + "\",\"policyVersion\":\"" + status.policyVersion +
            "\",\"projectId\":\"" + projectId + "\"}";

        auto const canonical = mayasaba::canonical::Canonicalize(entries);
        if (!canonical.ok())
        {
            manifest.state = "BLOCKED";
            manifest.reasonEn = "The retirement manifest could not be canonicalized (" +
                std::string(mayasaba::canonical::ErrorCodeText(canonical.error)) + "); nothing is retired.";
            return manifest;
        }
        auto const digest = mayasaba::Sha256Hex(canonical.bytes);
        if (!digest)
        {
            manifest.state = "BLOCKED";
            manifest.reasonEn = "The retirement manifest digest could not be computed; nothing is retired.";
            return manifest;
        }

        manifest.manifestId = "history-retirement:" + projectId + ":" + *digest;
        manifest.entriesJson = canonical.bytes;
        manifest.entriesDigest = *digest;
        manifest.state = manifest.plannedRows == 0 ? "COMPLETE" : "PLANNED";
        manifest.reasonEn = manifest.plannedRows == 0
            ? "No storage-owned history row matched the retirement classes; nothing is retired."
            : "A bounded retirement manifest was recorded; no row is deleted until retirement runs.";

        BeginRecoveryTransaction_locked();
        try
        {
            {
                Statement s(db_, "UPDATE history_retirement_manifests SET state='SUPERSEDED' "
                                 "WHERE project_id=?1 AND state IN ('PLANNED','RETIRING');");
                Bind(s.value, 1, projectId);
                Check(sqlite3_step(s.value), db_);
            }
            Statement q(db_, "INSERT INTO history_retirement_manifests(manifest_id,project_id,policy_version,"
                             "clock_started_at,cutoff_at,state,entries_json,entries_digest,planned_rows,retired_rows,"
                             "reason_en) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,0,?10) "
                             // Re-planning with identical counts produces the same id, and
                             // the supersede above may just have retired it: revive it rather
                             // than leaving the project with no usable manifest. A COMPLETE
                             // manifest is never revived.
                             "ON CONFLICT(manifest_id) DO UPDATE SET state=CASE WHEN "
                             "history_retirement_manifests.state='COMPLETE' THEN 'COMPLETE' ELSE 'PLANNED' END,"
                             "reason_en=excluded.reason_en, updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(q.value, 1, manifest.manifestId);
            Bind(q.value, 2, manifest.projectId);
            Bind(q.value, 3, manifest.policyVersion);
            Bind(q.value, 4, manifest.clockStartUtc);
            Bind(q.value, 5, manifest.cutoffAtUtc);
            Bind(q.value, 6, manifest.state);
            Bind(q.value, 7, manifest.entriesJson);
            Bind(q.value, 8, manifest.entriesDigest);
            sqlite3_bind_int64(q.value, 9, static_cast<sqlite3_int64>(manifest.plannedRows));
            Bind(q.value, 10, manifest.reasonEn);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
        return manifest;
    }

    Storage::HistoryRetirementManifest Storage::RetireProjectHistory(std::string const& projectId, bool dryRun)
    {
        std::lock_guard lock(mutex_);
        HistoryRetirementManifest manifest;

        // The latest non-superseded manifest for this project is the authority for
        // what may be retired. Nothing is deleted without one.
        {
            Statement q(db_, "SELECT manifest_id,policy_version,clock_started_at,cutoff_at,state,entries_json,"
                             "entries_digest,planned_rows,retired_rows,checkpoint_json,reason_en "
                             "FROM history_retirement_manifests WHERE project_id=?1 "
                             "AND state NOT IN ('SUPERSEDED') ORDER BY created_at DESC, manifest_id DESC LIMIT 1;");
            Bind(q.value, 1, projectId);
            int const rc = sqlite3_step(q.value);
            Check(rc, db_);
            if (rc != SQLITE_ROW)
            {
                manifest.projectId = projectId;
                manifest.state = "BLOCKED";
                manifest.reasonEn = "No retirement manifest is recorded, so nothing is retired. Plan first.";
                return manifest;
            }
            manifest.manifestId = Text(q.value, 0);
            manifest.projectId = projectId;
            manifest.policyVersion = Text(q.value, 1);
            manifest.clockStartUtc = Text(q.value, 2);
            manifest.cutoffAtUtc = Text(q.value, 3);
            manifest.state = Text(q.value, 4);
            manifest.entriesJson = Text(q.value, 5);
            manifest.entriesDigest = Text(q.value, 6);
            manifest.plannedRows = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 7));
            manifest.retiredRows = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 8));
            manifest.checkpointJson = Text(q.value, 9);
            manifest.reasonEn = Text(q.value, 10);
        }

        if (manifest.state == "COMPLETE")
        {
            manifest.reasonEn = "This project's history retirement is already complete; the checkpoint records what was removed.";
            return manifest;
        }
        if (manifest.state != "PLANNED" && manifest.state != "RETIRING")
        {
            manifest.reasonEn = "The recorded manifest is " + manifest.state + ", so it authorizes no deletion.";
            return manifest;
        }

        // Revalidate the policy and protection now, not at planning time.
        auto const status = ProjectHistoryRetention_locked(projectId);
        if (!status.optedIn || !status.projectClosed || status.protectedDependencies ||
            status.daysOnClock < mayasaba::retention::kHistoryRetentionDays)
        {
            manifest.state = "BLOCKED";
            manifest.reasonEn = "Retirement was refused at execution: " + status.dispositionEn;
            return manifest;
        }

        // One bounded batch. Each class is deleted in its own transaction after a
        // per-class count recheck under the same guard, so a dependency that
        // appeared after planning stops that class rather than being deleted.
        constexpr std::uint64_t kBatchRows = 500;
        std::uint64_t removedThisBatch = 0;
        std::uint64_t plannedInManifest = 0;
        std::string checkpoint = "{\"classes\":[";
        bool firstCheckpoint = true;

        // Parse the planned class set from the manifest digest input rather than
        // trusting a caller: the classes are exactly those with rows in entries_json.
        // A simple substring scan is sufficient and is verified against the digest.
        auto const canonicalNow = mayasaba::canonical::Canonicalize(manifest.entriesJson);
        std::optional<std::string> const digestNow = canonicalNow.ok()
            ? mayasaba::Sha256Hex(canonicalNow.bytes)
            : std::optional<std::string>{};
        if (!digestNow || *digestNow != manifest.entriesDigest)
        {
            manifest.state = "BLOCKED";
            manifest.reasonEn = "The recorded manifest no longer matches its digest, so it authorizes no deletion.";
            return manifest;
        }

        // A dry run reports what the manifest authorizes, so it comes after the
        // digest check: a tampered manifest authorizes nothing, and saying otherwise
        // would be an authorization claim about bytes no one verified.
        if (dryRun)
        {
            manifest.reasonEn = "Dry run: the recorded manifest authorizes at most " +
                std::to_string(manifest.plannedRows - manifest.retiredRows) +
                " more row(s); no row was deleted and nothing was recorded.";
            return manifest;
        }

        struct PlannedClass
        {
            HistoryClassSpec const* spec;
            std::uint64_t planned{0};
            // Highest rowid the manifest covered for this class. Execution never
            // deletes past it: a row created after planning was not authorized.
            std::uint64_t anchor{0};
        };
        std::vector<PlannedClass> plannedClasses;
        for (auto const& spec : kHistoryClasses)
        {
            std::string const marker = std::string("\"table\":\"") + spec.table + "\"";
            auto const markerPos = manifest.entriesJson.find(marker);
            if (markerPos == std::string::npos) continue;

            // The planned count and boundary anchor for this class, read from the
            // digest-verified manifest bytes. Each is bounded to the object that
            // names this table, so another class's value cannot be mistaken for it.
            std::uint64_t planned = 0;
            std::uint64_t anchor = 0;
            auto const objectStart = manifest.entriesJson.rfind('{', markerPos);
            auto readUnsigned = [&](char const* field, std::uint64_t& out)
            {
                std::string const key = std::string("\"") + field + "\":\"";
                auto const pos = manifest.entriesJson.find(key, objectStart);
                if (pos == std::string::npos || pos >= markerPos) return;
                auto const begin = pos + key.size();
                auto const end = manifest.entriesJson.find('"', begin);
                if (end == std::string::npos || end > markerPos) return;
                try { out = static_cast<std::uint64_t>(std::stoull(manifest.entriesJson.substr(begin, end - begin))); }
                catch (...) { out = 0; }
            };
            if (objectStart != std::string::npos)
            {
                readUnsigned("rows", planned);
                readUnsigned("boundaryAnchor", anchor);
            }
            if (planned == 0) continue;
            plannedInManifest += planned;
            plannedClasses.push_back(PlannedClass{&spec, planned, anchor});
        }

        for (auto const& plannedClass : plannedClasses)
        {
            auto const& spec = *plannedClass.spec;
            if (removedThisBatch >= kBatchRows) break;

            std::uint64_t removedHere = 0;
            BeginRecoveryTransaction_locked();
            try
            {
                {
                    std::string const countSql = std::string("SELECT count(*) FROM ") + spec.table +
                        " WHERE project_id=?1 AND (" + spec.eligibleWhere + ") AND (" + spec.guardWhere +
                        ") AND rowid <= ?3;";
                    Statement q(db_, countSql.c_str());
                    Bind(q.value, 1, projectId);
                    sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(plannedClass.anchor));
                    Check(sqlite3_step(q.value), db_);
                    auto const current = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
                    if (current == 0)
                    {
                        Exec("COMMIT;");
                        continue;
                    }
                }
                std::string const deleteSql = std::string("DELETE FROM ") + spec.table +
                    " WHERE rowid IN (SELECT rowid FROM " + spec.table +
                    " WHERE project_id=?1 AND (" + spec.eligibleWhere + ") AND (" + spec.guardWhere +
                    ") AND rowid <= ?3 ORDER BY rowid LIMIT ?2);";
                Statement d(db_, deleteSql.c_str());
                Bind(d.value, 1, projectId);
                sqlite3_bind_int64(d.value, 2, static_cast<sqlite3_int64>(kBatchRows - removedThisBatch));
                sqlite3_bind_int64(d.value, 3, static_cast<sqlite3_int64>(plannedClass.anchor));
                Check(sqlite3_step(d.value), db_);
                removedHere = static_cast<std::uint64_t>(sqlite3_changes(db_));
                Exec("COMMIT;");
            }
            catch (...)
            {
                RollbackAfterFailure_locked();
                throw;
            }
            removedThisBatch += removedHere;
            if (removedHere > 0)
            {
                if (!firstCheckpoint) checkpoint += ",";
                firstCheckpoint = false;
                checkpoint += "{\"rows\":\"" + std::to_string(removedHere) + "\",\"table\":\"" + spec.table + "\"}";
            }
        }
        checkpoint += "],\"manifestDigest\":\"" + manifest.entriesDigest + "\"}";
        auto const checkpointCanonical = mayasaba::canonical::Canonicalize(checkpoint);

        manifest.retiredRows += removedThisBatch;
        // A row that became protected after planning is retained, never deleted.
        // Completion is therefore "nothing eligible remains", not "the planned
        // number was reached": a manifest must not stay RETIRING forever because
        // a dependency appeared and correctly protected its rows.
        std::uint64_t remainingEligible = 0;
        for (auto const& plannedClass : plannedClasses)
        {
            auto const& spec = *plannedClass.spec;
            std::string const countSql = std::string("SELECT count(*) FROM ") + spec.table +
                " WHERE project_id=?1 AND (" + spec.eligibleWhere + ") AND (" + spec.guardWhere +
                ") AND rowid <= ?3;";
            Statement q(db_, countSql.c_str());
            Bind(q.value, 1, projectId);
            sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(plannedClass.anchor));
            Check(sqlite3_step(q.value), db_);
            remainingEligible += static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
        }
        // Completion requires every planned row to be retired. A row that became
        // protected is retained and keeps the manifest RETIRING (honest: its history
        // was not retired), and a later plan can supersede it once protection clears.
        bool const complete = plannedInManifest > 0 && manifest.retiredRows >= plannedInManifest;
        manifest.state = complete ? "COMPLETE" : "RETIRING";
        manifest.checkpointJson = checkpointCanonical.ok() ? checkpointCanonical.bytes : std::string{};
        manifest.reasonEn = complete
            ? "Bounded history retirement completed; the checkpoint records the classes and row counts removed."
            : remainingEligible == 0
                ? "Bounded history retirement removed " + std::to_string(removedThisBatch) +
                  " row(s); the remaining planned rows are now protected and were retained. Plan again when they settle."
                : "Bounded history retirement removed " + std::to_string(removedThisBatch) +
                  " row(s) in this batch; run it again to continue. Protection was rechecked for every class.";

        BeginRecoveryTransaction_locked();
        try
        {
            Statement q(db_, "UPDATE history_retirement_manifests SET state=?2, retired_rows=?3, checkpoint_json=?4,"
                             "reason_en=?5, updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE manifest_id=?1;");
            Bind(q.value, 1, manifest.manifestId);
            Bind(q.value, 2, manifest.state);
            sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(manifest.retiredRows));
            Bind(q.value, 4, manifest.checkpointJson);
            Bind(q.value, 5, manifest.reasonEn);
            Check(sqlite3_step(q.value), db_);
            if (complete)
            {
                Statement p(db_, "UPDATE project_history_retention SET state='RETIRED',"
                                 "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE project_id=?1;");
                Bind(p.value, 1, projectId);
                Check(sqlite3_step(p.value), db_);
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
        return manifest;
    }

    std::optional<Storage::HistoryRetirementManifest> Storage::LoadHistoryRetirementManifest(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT manifest_id,policy_version,clock_started_at,cutoff_at,state,entries_json,"
                         "entries_digest,planned_rows,retired_rows,checkpoint_json,reason_en "
                         "FROM history_retirement_manifests WHERE project_id=?1 "
                         "ORDER BY created_at DESC, manifest_id DESC LIMIT 1;");
        Bind(q.value, 1, projectId);
        int const rc = sqlite3_step(q.value);
        Check(rc, db_);
        if (rc != SQLITE_ROW) return std::nullopt;
        HistoryRetirementManifest manifest;
        manifest.manifestId = Text(q.value, 0);
        manifest.projectId = projectId;
        manifest.policyVersion = Text(q.value, 1);
        manifest.clockStartUtc = Text(q.value, 2);
        manifest.cutoffAtUtc = Text(q.value, 3);
        manifest.state = Text(q.value, 4);
        manifest.entriesJson = Text(q.value, 5);
        manifest.entriesDigest = Text(q.value, 6);
        manifest.plannedRows = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 7));
        manifest.retiredRows = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 8));
        manifest.checkpointJson = Text(q.value, 9);
        manifest.reasonEn = Text(q.value, 10);
        return manifest;
    }

    std::uint64_t Storage::EffectiveCeilingBytes_locked()
    {
        // The creation gate runs before SQLite is open, so there is no settings table to read
        // yet. The default is the correct answer in that state, not an error.
        if (db_ == nullptr) return kDefaultCeilingGiB * 1024ull * 1024ull * 1024ull;
        std::uint64_t gib = kDefaultCeilingGiB;
        Statement q(db_, "SELECT value FROM storage_settings WHERE setting_key='ceiling_gib';");
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_ROW)
        {
            auto const text = Text(q.value, 0);
            std::uint64_t parsed = 0;
            bool numeric = !text.empty();
            for (char ch : text)
            {
                if (ch < '0' || ch > '9') { numeric = false; break; }
                parsed = parsed * 10 + static_cast<std::uint64_t>(ch - '0');
                if (parsed > kMaxCeilingGiB) { numeric = false; break; }
            }
            if (numeric && parsed >= kMinCeilingGiB && parsed <= kMaxCeilingGiB) gib = parsed;
        }
        else
        {
            Check(rc, db_);
        }
        // Clamp rather than trust: a persisted value outside the supported range falls back
        // to the default instead of silently disabling the ceiling.
        if (gib < kMinCeilingGiB || gib > kMaxCeilingGiB) gib = kDefaultCeilingGiB;
        return gib * 1024ull * 1024ull * 1024ull;
    }

    void Storage::SetStorageCeilingGiB(std::uint64_t gib)
    {
        if (gib < kMinCeilingGiB || gib > kMaxCeilingGiB)
        {
            throw std::runtime_error(
                "The storage ceiling must be between 2 and 100 GiB; the requested value was refused and the "
                "existing ceiling is unchanged. No protected data was touched.");
        }
        std::lock_guard lock(mutex_);
        if (poisoned_)
        {
            throw std::runtime_error(
                "The store is quarantined after an unconfirmed transaction rollback, so no change can be "
                "recorded. Reopen the project store and reconcile the unresolved submission before retrying.");
        }

        auto const observed = ObserveCapacity_locked();
        constexpr uintmax_t reserve = 5ull * 1024 * 1024 * 1024;
        if (observed.freeBytes < reserve)
        {
            throw std::runtime_error(
                "Local storage free-space reserve is below 5 GiB; protected data was retained and nothing was "
                "deleted. Free space on the store's volume before writing again.");
        }

        std::uint64_t const newCeilingBytes = gib * 1024ull * 1024ull * 1024ull;
        if (newCeilingBytes < observed.managedBytes)
        {
            std::uint64_t const inUseGiB = (observed.managedBytes + 1024ull * 1024ull * 1024ull - 1) / (1024ull * 1024ull * 1024ull);
            throw std::runtime_error(
                "The storage ceiling cannot be lowered below currently protected and reserved bytes (" +
                std::to_string(inUseGiB) +
                " GiB in use); the requested value was refused and the existing ceiling is unchanged. "
                "No protected data was touched.");
        }

        inSettingsAdmission_ = true;
        struct SettingsAdmissionGuard
        {
            bool& flag;
            ~SettingsAdmissionGuard() { flag = false; }
        } guard{ inSettingsAdmission_ };

        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "INSERT INTO storage_settings(setting_key,value) VALUES('ceiling_gib',?1) "
                             "ON CONFLICT(setting_key) DO UPDATE SET value=excluded.value;");
            Bind(q.value, 1, std::to_string(gib));
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
        ++managedScopeGeneration_;
    }

    std::uint64_t Storage::StorageCeilingGiB()
    {
        std::lock_guard lock(mutex_);
        return EffectiveCeilingBytes_locked() / (1024ull * 1024ull * 1024ull);
    }

    std::uint64_t Storage::PruneCleanupEvaluations_locked()
    {
        // The evaluation log is bookkeeping, not history: it grows one row per evaluation
        // (including every open) and nothing else reclaims it. Keep a bounded recent window.
        constexpr std::uint64_t kKeepEvaluations = 200;
        std::uint64_t before = 0;
        {
            Statement q(db_, "SELECT count(*) FROM cleanup_evaluations;");
            Check(sqlite3_step(q.value), db_);
            before = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
        }
        if (before <= kKeepEvaluations) return 0;
        Statement q(db_, "DELETE FROM cleanup_evaluations WHERE evaluation_id NOT IN "
                         "(SELECT evaluation_id FROM cleanup_evaluations ORDER BY evaluation_id DESC LIMIT 200);");
        Check(sqlite3_step(q.value), db_);
        return before - kKeepEvaluations;
    }

    void Storage::SetManagedLedgerForTesting(std::uint64_t attachmentBytes, std::uint64_t otherManagedBytes)
    {
        std::lock_guard lock(mutex_);
        managedLedgerAttachmentForTesting_ = attachmentBytes;
        managedLedgerOtherForTesting_ = otherManagedBytes;
        managedLedgerOverrideForTesting_ = true;
    }

    std::uint64_t Storage::CleanupEvaluationCount()
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT count(*) FROM cleanup_evaluations;");
        Check(sqlite3_step(q.value), db_);
        return static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
    }

    Storage::MaintenanceResult Storage::RunScheduledMaintenance()
    {
        MaintenanceResult result;
        // Each trigger self-gates, so calling this repeatedly is safe and idempotent within
        // the same 24-hour period and below the capacity threshold. A declined trigger is a
        // correct outcome, not a failure, which is why the result records both.
        auto const changed = EvaluateCleanup("CHANGED_DAY");
        result.changedDayInvoked = true;
        result.changedDayEvaluated = changed.evaluated;
        result.changedDayDispositionEn = changed.dispositionEn;
        auto const eighty = EvaluateCleanup("EIGHTY_PERCENT");
        result.eightyPercentInvoked = true;
        result.eightyPercentEvaluated = eighty.evaluated;
        result.eightyPercentDispositionEn = eighty.dispositionEn;

        // D06: When either trigger evaluates (day change or >=80% capacity), perform
        // authorized bounded reclamation of eligible unreferenced cleanup candidates.
        if (changed.evaluated || eighty.evaluated)
        {
            result.reclaim = ReclaimEligibleCleanup();
        }

        std::lock_guard lock(mutex_);
        BeginRecoveryTransaction_locked();
        try
        {
            result.evaluationsPruned = PruneCleanupEvaluations_locked();
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
        return result;
    }

    Storage::CapacityObservation Storage::ObserveCapacity_locked()
    {
        CapacityObservation observed{};
        if (capacityProbeForTesting_)
        {
            observed = capacityProbeForTesting_();
        }
        else
        {
            if (!managedScopeObserved_)
            {
                throw std::runtime_error(
                    "Mayasaba-managed storage has not been observed for this store, so a write cannot be "
                    "admitted while its size is unknown. Reopen the project store to establish the "
                    "observation; nothing was changed and no protected data was deleted.");
            }
            if (!managedScopeComplete_)
            {
                throw std::runtime_error(
                    "Mayasaba-managed storage could not be fully observed (" + managedScopeReasonEn_ +
                    "), so a write cannot be admitted while the size of the managed attachment area is unknown. "
                    "Nothing was changed and no protected data was deleted. Make the managed attachment area "
                    "readable, then reopen the project store.");
            }

            // Accounted attachment bytes, managed backups, and growth that has been admitted
            // but is not on disk yet. Reservations are what stop a staging operation from
            // being admitted when its own output would breach the ceiling.
            std::uint64_t managed = attachmentBytes_ + otherManagedBytes_ + reservedBytes_;
            for (auto const& suffix : { L"", L"-wal", L"-shm" })
            {
                std::error_code ec;
                auto const bytes = std::filesystem::file_size(file_.wstring() + suffix, ec);
                if (ec)
                {
                    // A missing WAL or SHM file is normal and is not a measurement failure.
                    if (ec == std::errc::no_such_file_or_directory) continue;
                    throw std::runtime_error(
                        "A database file could not be measured (" + ec.message() +
                        "), so a write cannot be admitted while the size of Mayasaba-managed storage is "
                        "unknown. Nothing was changed and no protected data was deleted.");
                }
                managed += bytes;
            }

            std::error_code spaceEc;
            auto const space = std::filesystem::space(file_.parent_path(), spaceEc);
            if (spaceEc)
            {
                throw std::runtime_error(
                    "Free space on the store's volume could not be observed (" + spaceEc.message() +
                    "), so a write cannot be admitted. Nothing was changed and no protected data was deleted.");
            }
            observed.managedBytes = managed;
            observed.freeBytes = space.available;
        }
        return observed;
    }

    void Storage::CheckWriteCapacity(WriteAdmissionScope scope)
    {
        // Ordinary write admission (R05). Two properties are load-bearing here.
        //
        // BOUNDED. This runs under the store mutex on every mutation, so it must not walk
        // the managed attachment tree: that walk is unbounded in the number of entries and
        // would put a full directory traversal inside the critical section of every write.
        // The attachment component is the maintained ledger, not a snapshot: the staging
        // path adds bytes when it copies and removal paths subtract them, so no explicit
        // refresh is required for growth to be visible. The database companions are
        // re-measured here - three stats, constant cost - so SQLite growth is never stale.
        //
        // PROJECTED GROWTH. Outstanding reservations are added to the total, so admission
        // accounts for bytes an in-flight copy has been authorized to write but has not
        // written yet. Without that, two concurrent operations could each pass the ceiling
        // check on the same headroom.
        //
        // FAIL CLOSED. What is never done is substituting a guess for an observation: if any
        // component could not be observed, admission refuses instead of counting the
        // unreadable part as zero.
        //
        // Opening an existing store is never gated here. Inspection and recovery must remain
        // possible at the ceiling or on a low volume; only creating a brand-new store is
        // gated as ordinary write admission.
        auto const observed = ObserveCapacity_locked();

        std::uintmax_t const ceiling = static_cast<std::uintmax_t>(EffectiveCeilingBytes_locked());
        constexpr uintmax_t reserve = 5ull * 1024 * 1024 * 1024;
        if (scope == WriteAdmissionScope::Ordinary && observed.managedBytes >= ceiling)
        {
            // Same rule as the reservation path: name the ceiling in force. Before SQLite is
            // open there is no persisted setting, so this is the default by definition.
            std::uint64_t const gib = EffectiveCeilingBytes_locked() / (1024ull * 1024ull * 1024ull);
            throw std::runtime_error(
                "Local project store reached its " + std::to_string(gib) +
                " GiB ceiling of Mayasaba-managed bytes (database and attachments); "
                "protected data was retained and nothing was deleted. Reclaim eligible data or relocate the store "
                "before writing again.");
        }
        if (observed.freeBytes < reserve)
            throw std::runtime_error(
                "Local storage free-space reserve is below 5 GiB; protected data was retained and nothing was "
                "deleted. Free space on the store's volume before writing again.");
    }
    void Storage::Bind(sqlite3_stmt* statement, int index, std::string const& value)
    {
        Check(sqlite3_bind_text(statement, index, value.c_str(),
            static_cast<int>(value.size()), SQLITE_TRANSIENT), sqlite3_db_handle(statement));
    }
    std::string Storage::Text(sqlite3_stmt* statement, int column)
    {
        auto const* ptr = sqlite3_column_text(statement, column);
        auto length = sqlite3_column_bytes(statement, column);
        if (!ptr || length <= 0) return {};
        return {reinterpret_cast<char const*>(ptr), static_cast<size_t>(length)};
    }

    std::filesystem::path Storage::DefaultFile()
    {
#ifdef _WIN32
        PWSTR raw = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw)))
            throw std::runtime_error("Could not locate local app data");
        auto production = std::filesystem::path(raw) / L"Mayasaba" / L"mayasaba.db";
        CoTaskMemFree(raw);
        SetLastError(ERROR_SUCCESS);
        wchar_t buffer[MAX_PATH]{};
        DWORD count = GetEnvironmentVariableW(L"MAYASABA_STORE_PATH", buffer, MAX_PATH);
        if (!count && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return production;
        if (!count || count >= MAX_PATH)
            throw std::runtime_error("Invalid test-store override; production fallback is forbidden");
        std::filesystem::path candidate(buffer);
        if (!candidate.is_absolute()) throw std::runtime_error("Test-store path must be absolute");
        auto canonical = std::filesystem::weakly_canonical(candidate).wstring();
        auto protectedPath = std::filesystem::weakly_canonical(production).wstring();
        std::error_code ec;
        bool sameFile = std::filesystem::equivalent(candidate, production, ec);
        if (_wcsicmp(canonical.c_str(), protectedPath.c_str()) == 0 || sameFile)
            throw std::runtime_error("Test-store override cannot target the production database");
        return candidate;
#else
        return std::filesystem::temp_directory_path() / "mayasaba" / "mayasaba.db";
#endif
    }
    Storage::Storage(std::filesystem::path const& file) : file_(file)
    {
        try
        {
            std::filesystem::create_directories(file.parent_path());
            // Capacity admission at open applies only to creating a brand-new store
            // (R05): that is ordinary write admission. An existing store always opens,
            // so inspection and recovery stay possible at the ceiling or on a low
            // volume; its mutations remain gated by AdmitWrite_locked as before.
            std::error_code existingEc;
            bool const fileExists = std::filesystem::exists(file);
            bool const existingStore = fileExists;
            // A capacity observation installed before construction is consumed here, so the
            // creation gate can be exercised against a controlled observation rather than a
            // setter that only works once the store is already open.
            if (auto& openProbe = OpenCapacityProbe(); openProbe)
            {
                capacityProbeForTesting_ = openProbe;
                openProbe = nullptr;
            }
            // Observe the Mayasaba-managed scope exactly once, at open. Ordinary write
            // admission then reads this instead of walking the tree under the store mutex.
            if (!capacityProbeForTesting_) RefreshManagedScopeObservation();
            if (!existingStore) CheckWriteCapacity();
#ifdef _WIN32
            // Lock the actual file identity, independent of environment, case,
            // hard links or path aliases. Hold it against rename for this lifetime.
            identityHandle_ = CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            if (identityHandle_ == INVALID_HANDLE_VALUE)
                throw std::runtime_error("Cannot hold database identity");
            FILE_ID_INFO identity{};
            if (!GetFileInformationByHandleEx(identityHandle_, FileIdInfo, &identity, sizeof(identity)))
                throw std::runtime_error("Cannot verify database file identity");
            std::wostringstream name;
            name << L"Local\\Mayasaba.AppStore.FileId." << std::hex << identity.VolumeSerialNumber << L".";
            for (auto byte : identity.FileId.Identifier)
                name << std::setw(2) << std::setfill(L'0') << static_cast<unsigned>(byte);
            instanceMutex_ = CreateMutexW(nullptr, FALSE, name.str().c_str());
            if (!instanceMutex_ || GetLastError() == ERROR_ALREADY_EXISTS)
                throw std::runtime_error("Another Mayasaba instance is already using its store");
            // Cooperate with older application versions for the production store.
            PWSTR raw = nullptr;
            if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw)))
                throw std::runtime_error("Cannot identify protected application store");
            auto production = std::filesystem::path(raw) / L"Mayasaba" / L"mayasaba.db";
            CoTaskMemFree(raw);
            std::error_code ec;
            if (std::filesystem::equivalent(file, production, ec))
            {
                legacyMutex_ = CreateMutexW(nullptr, FALSE, L"Local\\Mayasaba.AppStore.SingleWriter.v1");
                if (!legacyMutex_ || GetLastError() == ERROR_ALREADY_EXISTS)
                    throw std::runtime_error("Another Mayasaba instance is already using its store");
            }
            int status = sqlite3_open16(file.c_str(), &db_);
#else
            int status = sqlite3_open(file.string().c_str(), &db_);
#endif
            if (status != SQLITE_OK) throw std::runtime_error(db_ ? sqlite3_errmsg(db_) : "SQLite open failed");
            // Backstop for quarantine: once the connection is quarantined this denies every
            // write at the SQLite layer, so a mutation entry point that forgets to call
            // AdmitWrite_locked still fails closed instead of recording a change.
            sqlite3_set_authorizer(db_, &Storage::WriteAdmissionAuthorizer, this);
            sqlite3_busy_timeout(db_, 5000);
            int schemaVersion{};
            {
                Statement version(db_, "PRAGMA user_version;");
                Check(sqlite3_step(version.value), db_);
                schemaVersion = sqlite3_column_int(version.value, 0);
                if (schemaVersion > 8) throw std::runtime_error("Store schema is newer than this application; no migration was attempted");
            }
            Exec("PRAGMA foreign_keys=ON;");
            Exec("PRAGMA journal_mode=WAL;");
            Exec("PRAGMA synchronous=FULL;");
            // Refuse unverified fallback; a future B3 implementation must also record observed settings.
            {
                Statement mode(db_, "PRAGMA journal_mode;");
                if (sqlite3_step(mode.value) != SQLITE_ROW || Text(mode.value, 0) != "wal")
                    throw std::runtime_error("WAL not available: store writes refused");
            }
            {
                Statement sync(db_, "PRAGMA synchronous;");
                if (sqlite3_step(sync.value) != SQLITE_ROW || sqlite3_column_int(sync.value, 0) != 2)
                    throw std::runtime_error("FULL synchronous mode not observed");
            }
            // Migration: ensure last_opened_at and filesystem_identity exist on projects, and prebinding_draft exists on ui_state
            bool hasLastOpened = false;
            bool hasFilesystemIdentity = false;
            bool hasDomain = false;
            bool hasProjectsTable = false;
            {
                Statement info(db_, "PRAGMA table_info(projects);");
                while (sqlite3_step(info.value) == SQLITE_ROW)
                {
                    std::string colName = Text(info.value, 1);
                    hasProjectsTable = true;
                    if (colName == "last_opened_at") hasLastOpened = true;
                    if (colName == "filesystem_identity") hasFilesystemIdentity = true;
                    if (colName == "domain_id") hasDomain = true;
                }
            }
            bool hasPrebind = false;
            {
                Statement info(db_, "PRAGMA table_info(ui_state);");
                while (sqlite3_step(info.value) == SQLITE_ROW)
                {
                    if (Text(info.value, 1) == "prebinding_draft") { hasPrebind = true; break; }
                }
            }

            // If migration is needed, perform consistent verified pre-migration online backup first
            std::wstring backupPathForManifest;
            if (hasProjectsTable && schemaVersion < 8)
            {
                auto backupPath = file.wstring() + L".pre_migration.bak";
                if (std::filesystem::exists(backupPath)) backupPath += L".v2." + Utf8ToWide(NewUuid());
                sqlite3* pDest = nullptr;
#ifdef _WIN32
                int openRc = sqlite3_open16(backupPath.c_str(), &pDest);
#else
                int openRc = sqlite3_open(std::string(backupPath.begin(), backupPath.end()).c_str(), &pDest);
#endif
                if (openRc != SQLITE_OK || !pDest)
                {
                    if (pDest) sqlite3_close(pDest);
                    throw std::runtime_error("Pre-migration backup admission failed: could not open backup destination");
                }
                sqlite3_backup* pBackup = sqlite3_backup_init(pDest, "main", db_, "main");
                if (!pBackup)
                {
                    sqlite3_close(pDest);
                    throw std::runtime_error("Pre-migration backup admission failed: sqlite3_backup_init returned null");
                }
                int stepRc = sqlite3_backup_step(pBackup, -1);
                int finishRc = sqlite3_backup_finish(pBackup);
                if (stepRc != SQLITE_DONE || finishRc != SQLITE_OK)
                {
                    sqlite3_close(pDest);
                    throw std::runtime_error("Pre-migration backup admission failed: backup step/finish did not complete successfully");
                }
                // Verify backup database integrity before admitting migration
                {
                    Statement check(pDest, "PRAGMA integrity_check;");
                    int checkRc = sqlite3_step(check.value);
                    if (checkRc != SQLITE_ROW || Text(check.value, 0) != "ok")
                    {
                        sqlite3_close(pDest);
                        throw std::runtime_error("Pre-migration backup admission failed: backup integrity check returned error");
                    }
                }
                sqlite3_close(pDest);
                backupPathForManifest = backupPath;
            }
            openSchemaPhase_ = true;
            Exec("BEGIN IMMEDIATE;");
            Exec("CREATE TABLE IF NOT EXISTS projects(id TEXT PRIMARY KEY, display_name TEXT NOT NULL, canonical_path TEXT NOT NULL,"
                 "draft TEXT NOT NULL DEFAULT '', closed INTEGER NOT NULL DEFAULT 0, version INTEGER NOT NULL DEFAULT 0);");
            Exec("CREATE TABLE IF NOT EXISTS contributions(row_id INTEGER PRIMARY KEY AUTOINCREMENT, project_id TEXT NOT NULL REFERENCES projects(id),"
                 "submission_id TEXT NOT NULL UNIQUE, body TEXT NOT NULL, created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS contribution_project ON contributions(project_id,row_id);");
            Exec("CREATE TABLE IF NOT EXISTS pending_submissions(project_id TEXT PRIMARY KEY REFERENCES projects(id),submission_id TEXT UNIQUE NOT NULL,body TEXT NOT NULL,attachment_manifest TEXT NOT NULL DEFAULT '');");
            Exec("CREATE TABLE IF NOT EXISTS ui_state(singleton INTEGER PRIMARY KEY CHECK(singleton=1), last_project TEXT NOT NULL);");
            if (!hasLastOpened)
            {
                Exec("ALTER TABLE projects ADD COLUMN last_opened_at TEXT;");
            }
            if (!hasFilesystemIdentity)
            {
                Exec("ALTER TABLE projects ADD COLUMN filesystem_identity TEXT;");
                Exec("UPDATE projects SET filesystem_identity = id WHERE filesystem_identity IS NULL OR filesystem_identity = '';");
            }
            if (!hasPrebind)
            {
                Exec("ALTER TABLE ui_state ADD COLUMN prebinding_draft TEXT NOT NULL DEFAULT '';");
            }
            {
                bool hasPendingAttachmentManifest = false;
                Statement info(db_, "PRAGMA table_info(pending_submissions);");
                while (sqlite3_step(info.value) == SQLITE_ROW)
                {
                    if (Text(info.value, 1) == "attachment_manifest") { hasPendingAttachmentManifest = true; break; }
                }
                if (!hasPendingAttachmentManifest)
                {
                    Exec("ALTER TABLE pending_submissions ADD COLUMN attachment_manifest TEXT NOT NULL DEFAULT '';");
                }
            }
            if (!hasDomain)
            {
                Exec("ALTER TABLE projects ADD COLUMN domain_id TEXT;");
                Statement rows(db_, "SELECT id FROM projects;");
                std::vector<std::string> keys;
                int rc{};
                while ((rc = sqlite3_step(rows.value)) == SQLITE_ROW) keys.push_back(Text(rows.value, 0));
                Check(rc, db_);
                for (auto const& key : keys)
                {
                    Statement mapping(db_, "UPDATE projects SET domain_id=?2 WHERE id=?1;");
                    Bind(mapping.value, 1, key); Bind(mapping.value, 2, IsUuid(key) ? key : NewUuid());
                    Check(sqlite3_step(mapping.value), db_);
                }
            }
            Exec("CREATE UNIQUE INDEX IF NOT EXISTS project_domain ON projects(domain_id);");
            Exec("CREATE UNIQUE INDEX IF NOT EXISTS project_filesystem ON projects(filesystem_identity);");
            Exec("CREATE TABLE IF NOT EXISTS selection_receipts(operation_id TEXT PRIMARY KEY, request_bytes TEXT NOT NULL, project_id TEXT NOT NULL REFERENCES projects(id), transferred INTEGER NOT NULL, committed_at TEXT NOT NULL DEFAULT(strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE TABLE IF NOT EXISTS selection_events(operation_id TEXT PRIMARY KEY REFERENCES selection_receipts(operation_id), owner TEXT NOT NULL CHECK(owner='PROJECT_SERVICE'), event_type TEXT NOT NULL CHECK(event_type='ProjectSelected'), project_id TEXT NOT NULL REFERENCES projects(id));");

            Exec("CREATE TABLE IF NOT EXISTS directory_operations("
                 "operation_id TEXT PRIMARY KEY, parent_path TEXT NOT NULL, folder_name TEXT NOT NULL,"
                 "target_path TEXT NOT NULL, state TEXT NOT NULL, observed_identity TEXT,"
                 "error_message TEXT, created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");

            Exec("CREATE TABLE IF NOT EXISTS draft_attachments("
                 "attachment_id TEXT PRIMARY KEY, project_id TEXT NOT NULL REFERENCES projects(id),"
                 "file_name TEXT NOT NULL, file_size INTEGER NOT NULL, sha256 TEXT NOT NULL,"
                 "detected_type TEXT NOT NULL, staged_path TEXT NOT NULL, source_path TEXT NOT NULL,"
                 "status TEXT NOT NULL, error_message TEXT NOT NULL DEFAULT '',"
                 "version INTEGER NOT NULL DEFAULT 1,"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS draft_attachment_project ON draft_attachments(project_id);");

            Exec("CREATE TABLE IF NOT EXISTS attachments("
                 "attachment_id TEXT PRIMARY KEY, project_id TEXT NOT NULL REFERENCES projects(id),"
                 "submission_id TEXT NOT NULL REFERENCES contributions(submission_id),"
                 "file_name TEXT NOT NULL, file_size INTEGER NOT NULL, sha256 TEXT NOT NULL,"
                 "detected_type TEXT NOT NULL, storage_path TEXT NOT NULL, source_path TEXT NOT NULL,"
                 "status TEXT NOT NULL, error_message TEXT NOT NULL DEFAULT '',"
                 "version INTEGER NOT NULL DEFAULT 1,"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS attachment_submission ON attachments(submission_id);");
            Exec("CREATE INDEX IF NOT EXISTS attachment_project ON attachments(project_id);");

            // Durable cleanup journal. Two facts live here that no transaction can supply
            // on its own: the intent to remove a specific physical object, written before
            // the bytes are touched, and the observed outcome, written after. SQLite can
            // roll back rows; it cannot restore a deleted file, so the only honest way to
            // survive an interruption at either boundary is to record the intent first.
            //
            // The same rows are the cleanup tombstone: a READY admission naming a path
            // this store has already cleaned, whose bytes are still absent, is refused
            // instead of claiming a valid reference to nothing.
            Exec("CREATE TABLE IF NOT EXISTS staged_cleanup_journal("
                 "project_id TEXT NOT NULL, path_key TEXT NOT NULL, staged_path TEXT NOT NULL,"
                 "state TEXT NOT NULL, reason TEXT NOT NULL DEFAULT '',"
                 "volume_serial INTEGER NOT NULL DEFAULT 0, file_index INTEGER NOT NULL DEFAULT 0,"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "PRIMARY KEY(project_id, path_key));");
            Exec("CREATE INDEX IF NOT EXISTS staged_cleanup_path ON staged_cleanup_journal(path_key);");

            // Durable record of each cleanup evaluation. The changed-day trigger is decided
            // from the last recorded day, so it survives a restart; the row also makes an
            // evaluation auditable after the fact instead of a transient log line.
            Exec("CREATE TABLE IF NOT EXISTS cleanup_evaluations("
                 "evaluation_id INTEGER PRIMARY KEY AUTOINCREMENT,"
                 "trigger_name TEXT NOT NULL, evaluated_at TEXT NOT NULL,"
                 "day_key TEXT NOT NULL, candidates INTEGER NOT NULL, candidate_bytes INTEGER NOT NULL,"
                 "disposition TEXT NOT NULL DEFAULT '');");
            Exec("CREATE INDEX IF NOT EXISTS cleanup_evaluations_day ON cleanup_evaluations(day_key);");

            // The grace clock for staged copies. The contract starts the seven-day wait at
            // verified publication or recovery, not at a file's modification time; this row
            // records the first durable observation that the copy carries no protected
            // reference, which is the earliest point the system can honestly start counting.
            Exec("CREATE TABLE IF NOT EXISTS staging_grace("
                 "path_key TEXT PRIMARY KEY, project_id TEXT NOT NULL DEFAULT '',"
                 "first_unreferenced_at TEXT NOT NULL);");

            // Which migration backups the owner has verified as restorable. Only these may
            // count toward the three retained backups the policy requires.
            Exec("CREATE TABLE IF NOT EXISTS backup_manifest("
                 "path_key TEXT PRIMARY KEY, verified INTEGER NOT NULL DEFAULT 0,"
                 "verified_at TEXT NOT NULL DEFAULT '',"
                 "sha256_hex TEXT NOT NULL DEFAULT '',"
                 "file_size INTEGER NOT NULL DEFAULT 0);");

            {
                bool hasSha = false;
                Statement info(db_, "PRAGMA table_info(backup_manifest);");
                while (sqlite3_step(info.value) == SQLITE_ROW)
                {
                    if (Text(info.value, 1) == "sha256_hex") { hasSha = true; break; }
                }
                if (!hasSha)
                {
                    Exec("ALTER TABLE backup_manifest ADD COLUMN sha256_hex TEXT NOT NULL DEFAULT '';");
                    Exec("ALTER TABLE backup_manifest ADD COLUMN file_size INTEGER NOT NULL DEFAULT 0;");
                }
            }

            // Operational logs/diagnostics. The registry row is the authority for what
            // a managed file is and whether it is finished; without one a file is never
            // eligible, however old it is. The 30-day clock starts at completion.
            //
            // These tables are purely additive and are created idempotently on every
            // open, so they need no schema-version bump: no existing row is transformed
            // and an older binary that ignores them still reads the same store. The
            // trade-off is recorded rather than hidden: an older binary would not know
            // the class, so anything it wrote would simply not be registered.
            Exec("CREATE TABLE IF NOT EXISTS operational_logs("
                 "log_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL DEFAULT '',"
                 "path_key TEXT NOT NULL UNIQUE,"
                 "storage_path TEXT NOT NULL,"
                 "log_class TEXT NOT NULL CHECK(log_class IN ('OPERATIONAL_LOG','DIAGNOSTIC')),"
                 "state TEXT NOT NULL CHECK(state IN ('OPEN','COMPLETED')),"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "completed_at TEXT NOT NULL DEFAULT '',"
                 "recorded_bytes INTEGER NOT NULL DEFAULT 0);");
            Exec("CREATE INDEX IF NOT EXISTS operational_logs_window ON operational_logs(state, completed_at);");

            // Authoritative dependencies on a log: a current acceptance claim or an
            // unresolved recovery operation. While any row exists the log is retained.
            Exec("CREATE TABLE IF NOT EXISTS operational_log_references("
                 "log_id TEXT NOT NULL,"
                 "owner_kind TEXT NOT NULL,"
                 "owner_id TEXT NOT NULL,"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "PRIMARY KEY(log_id, owner_kind, owner_id));");

            // The durable retirement intent and the manifest that survives it: the
            // PENDING row is committed before the irreversible removal, and the observed
            // outcome is recorded after. One row per log; a settled row is the permanent
            // record and also the admission tombstone for the path.
            Exec("CREATE TABLE IF NOT EXISTS operational_log_retirement("
                 "log_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL DEFAULT '',"
                 "path_key TEXT NOT NULL,"
                 "storage_path TEXT NOT NULL,"
                 "state TEXT NOT NULL,"
                 "volume_serial INTEGER NOT NULL DEFAULT 0,"
                 "file_index INTEGER NOT NULL DEFAULT 0,"
                 "recorded_bytes INTEGER NOT NULL DEFAULT 0,"
                 "recorded_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "resolved_at TEXT NOT NULL DEFAULT '',"
                 "reason TEXT NOT NULL DEFAULT '');");
            Exec("CREATE INDEX IF NOT EXISTS operational_log_retirement_path ON operational_log_retirement(path_key);");

            // The unreferenced-blob grace. A managed blob is never reclaimable because it
            // is old: this row records the first durable scan that actually verified the
            // blob unreferenced, and only seven days after THAT is it eligible. The
            // recorded object identity lets a path that now names a different object
            // restart the clock instead of inheriting a removal decision.
            Exec("CREATE TABLE IF NOT EXISTS unreferenced_blob_grace("
                 "path_key TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL DEFAULT '',"
                 "content_hash TEXT NOT NULL DEFAULT '',"
                 "first_unreferenced_at TEXT NOT NULL,"
                 "volume_serial INTEGER NOT NULL DEFAULT 0,"
                 "file_index INTEGER NOT NULL DEFAULT 0);");
            Exec("CREATE INDEX IF NOT EXISTS unreferenced_blob_grace_owner ON unreferenced_blob_grace(project_id, content_hash);");

            // One row per bounded scan pass, so the durable grace starts above are
            // auditable and an incomplete scan is recorded as incomplete rather than
            // looking like a scan that found nothing.
            Exec("CREATE TABLE IF NOT EXISTS cleanup_scan_runs("
                 "scan_id INTEGER PRIMARY KEY AUTOINCREMENT,"
                 "scope TEXT NOT NULL,"
                 "recorded_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "examined INTEGER NOT NULL DEFAULT 0,"
                 "unreferenced INTEGER NOT NULL DEFAULT 0,"
                 "complete INTEGER NOT NULL DEFAULT 0,"
                 "reason TEXT NOT NULL DEFAULT '');");

            // Optional closed-project history retention. Absence of a row means
            // preservation, which is the default; a row exists only after an explicit
            // per-project opt-in. The clock is recomputed from the durable closure and
            // opt-in records on every read rather than trusted from this cache.
            Exec("CREATE TABLE IF NOT EXISTS project_history_retention("
                 "project_id TEXT PRIMARY KEY,"
                 "policy_version TEXT NOT NULL,"
                 "state TEXT NOT NULL DEFAULT 'OPTED_IN',"
                 "opted_in_at TEXT NOT NULL,"
                 "clock_started_at TEXT NOT NULL DEFAULT '',"
                 "warning_30_at TEXT NOT NULL DEFAULT '',"
                 "warning_7_at TEXT NOT NULL DEFAULT '',"
                 "updated_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");

            // The durable retirement manifest, written and committed BEFORE any row is
            // deleted. Entries carry one boundary anchor per class: the highest rowid
            // covered, so an abbreviated history is never presented as complete.
            Exec("CREATE TABLE IF NOT EXISTS history_retirement_manifests("
                 "manifest_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "policy_version TEXT NOT NULL,"
                 "clock_started_at TEXT NOT NULL,"
                 "cutoff_at TEXT NOT NULL,"
                 "state TEXT NOT NULL,"
                 "entries_json TEXT NOT NULL,"
                 "entries_digest TEXT NOT NULL,"
                 "planned_rows INTEGER NOT NULL DEFAULT 0,"
                 "retired_rows INTEGER NOT NULL DEFAULT 0,"
                 "checkpoint_json TEXT NOT NULL DEFAULT '',"
                 "reason_en TEXT NOT NULL DEFAULT '',"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS history_retirement_project ON history_retirement_manifests(project_id, created_at);");

            // Persisted user settings. The effective storage ceiling lives here so a change
            // survives restart and every admission path reads one value.
            Exec("CREATE TABLE IF NOT EXISTS storage_settings("
                 "setting_key TEXT PRIMARY KEY, value TEXT NOT NULL);");

            {
                bool hasDraftVersion = false;
                Statement info(db_, "PRAGMA table_info(draft_attachments);");
                while (sqlite3_step(info.value) == SQLITE_ROW)
                {
                    if (Text(info.value, 1) == "version") { hasDraftVersion = true; break; }
                }
                if (!hasDraftVersion)
                {
                    Exec("ALTER TABLE draft_attachments ADD COLUMN version INTEGER NOT NULL DEFAULT 1;");
                }
            }
            {
                bool hasAttVersion = false;
                Statement info(db_, "PRAGMA table_info(attachments);");
                while (sqlite3_step(info.value) == SQLITE_ROW)
                {
                    if (Text(info.value, 1) == "version") { hasAttVersion = true; break; }
                }
                if (!hasAttVersion)
                {
                    Exec("ALTER TABLE attachments ADD COLUMN version INTEGER NOT NULL DEFAULT 1;");
                }
            }
            if(schemaVersion<3)
            {
                auto protectColumn=[&](char const* select,char const* update)
                {
                    std::vector<std::pair<std::string,std::string>> rows;
                    {Statement q(db_,select);int rc{};while((rc=sqlite3_step(q.value))==SQLITE_ROW)
                        rows.emplace_back(Text(q.value,0),Text(q.value,1));Check(rc,db_);}
                    for(auto const& row:rows){Statement q(db_,update);Bind(q.value,1,row.first);
                        Bind(q.value,2,ProtectDraft(ReadDraft(row.second)));Check(sqlite3_step(q.value),db_);}
                };
                protectColumn("SELECT id,draft FROM projects;","UPDATE projects SET draft=?2 WHERE id=?1;");
                protectColumn("SELECT singleton,prebinding_draft FROM ui_state;","UPDATE ui_state SET prebinding_draft=?2 WHERE singleton=?1;");
                protectColumn("SELECT project_id,body FROM pending_submissions;","UPDATE pending_submissions SET body=?2 WHERE project_id=?1;");
                protectColumn("SELECT operation_id,request_bytes FROM selection_receipts;","UPDATE selection_receipts SET request_bytes=?2 WHERE operation_id=?1;");
            }

            // ------------------------------------------------------------------
            // Gate I1: durable delivery.
            //
            // The outbox, inbox and receipt tables are created here, inside the
            // same migration transaction as everything else, so a store either
            // has all of them or none. They are created rather than migrated from
            // an earlier shape because nothing wrote them before this version: an
            // earlier build had no outbox at all.
            //
            // `request_bytes` on command_receipts stores canonical bytes, for the
            // same reason selection_receipts does: idempotency compares bytes, so
            // a re-spelling of the same command must compare equal and a different
            // command must not.
            // ------------------------------------------------------------------
            Exec("CREATE TABLE IF NOT EXISTS outbox_envelopes("
                 "envelope_id TEXT PRIMARY KEY,"
                 "original_envelope_id TEXT,"
                 "message_class TEXT NOT NULL,"
                 "sender TEXT NOT NULL,"
                 "recipients TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "approved_epoch TEXT NOT NULL,"
                 "operation_id TEXT NOT NULL,"
                 "effect_id TEXT NOT NULL,"
                 "ordering_scope TEXT NOT NULL,"
                 "sequence INTEGER NOT NULL,"
                 "correlation_id TEXT NOT NULL,"
                 "payload_type TEXT NOT NULL,"
                 "payload_digest TEXT NOT NULL,"
                 "payload TEXT NOT NULL DEFAULT '',"
                 "managed_artifact_id TEXT NOT NULL DEFAULT '',"
                 "created_at_utc TEXT NOT NULL,"
                 "ack_required INTEGER NOT NULL DEFAULT 1,"
                 // Delivery bookkeeping belongs to MCF-v2, but a row cannot be
                 // said to be durably queued without recording that it has not
                 // yet been sent. 0 means queued; only a receiver acknowledgement
                 // moves it.
                 "dispatched INTEGER NOT NULL DEFAULT 0,"
                 "UNIQUE(ordering_scope, sequence));");
            Exec("CREATE INDEX IF NOT EXISTS outbox_project ON outbox_envelopes(project_id, sequence);");

            Exec("CREATE TABLE IF NOT EXISTS inbox_envelopes("
                 "envelope_id TEXT PRIMARY KEY,"
                 "message_class TEXT NOT NULL,"
                 "sender TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "approved_epoch TEXT NOT NULL,"
                 "ordering_scope TEXT NOT NULL,"
                 "sequence INTEGER NOT NULL,"
                 "payload_digest TEXT NOT NULL,"
                 "payload TEXT NOT NULL DEFAULT '',"
                 "received_at_utc TEXT NOT NULL,"
                 // Admitted, then applied. An envelope is admitted exactly once;
                 // the two flags are what let a crash between them be reconciled
                 // instead of re-delivered.
                 "admitted INTEGER NOT NULL DEFAULT 1,"
                 "applied INTEGER NOT NULL DEFAULT 0,"
                 "UNIQUE(ordering_scope, sequence));");

            Exec("CREATE TABLE IF NOT EXISTS command_receipts("
                 "receipt_id TEXT PRIMARY KEY,"
                 "command_id TEXT NOT NULL,"
                 "operation_id TEXT NOT NULL,"
                 // The idempotency identity is the operation id plus the exact
                 // canonical bytes, so the same operation with different input is
                 // detectable rather than silently deduplicated.
                 "request_bytes TEXT NOT NULL,"
                 "request_digest TEXT NOT NULL,"
                 "result_kind TEXT NOT NULL,"
                 "owner TEXT NOT NULL,"
                 "result_record_id TEXT NOT NULL DEFAULT '',"
                 "result_record_version TEXT NOT NULL DEFAULT '',"
                 "event_ids TEXT NOT NULL DEFAULT '',"
                 "error_code TEXT NOT NULL DEFAULT '',"
                 "error_message TEXT NOT NULL DEFAULT '',"
                 "retry_kind TEXT NOT NULL DEFAULT 'NEVER',"
                 "source_owner TEXT NOT NULL DEFAULT '',"
                 "original_receipt_id TEXT NOT NULL DEFAULT '',"
                 "original_receipt_digest TEXT NOT NULL DEFAULT '',"
                 "physical_outcome TEXT NOT NULL,"
                 "recorded_at_utc TEXT NOT NULL,"
                 // No UNIQUE(operation_id) here, deliberately. This table is an
                 // append-only attempt log, not a one-row-per-operation table:
                 // a duplicate or a conflicting re-presentation is itself a
                 // recorded fact and must not overwrite the original. The
                 // *earliest* row for an operation is the authoritative one,
                 // because CommitCommand only writes an outcome-establishing row
                 // when no prior row exists; every later row is a DUPLICATE or a
                 // conflict refusal and says so in its result_kind.
                 "UNIQUE(receipt_id));");
            Exec("CREATE INDEX IF NOT EXISTS receipt_operation ON command_receipts(operation_id);");

            Exec("CREATE TABLE IF NOT EXISTS cli_pins("
                 "cli_key TEXT PRIMARY KEY,"
                 "canonical_path TEXT NOT NULL,"
                 "stable_identity TEXT NOT NULL,"
                 "sha256 TEXT NOT NULL,"
                 "updated_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");

            Exec("CREATE TABLE IF NOT EXISTS agent_sessions("
                 "session_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "cli_key TEXT NOT NULL,"
                 "state TEXT NOT NULL,"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "pinned_path TEXT NOT NULL,"
                 "pinned_sha256 TEXT NOT NULL,"
                 "cli_session_ref TEXT NOT NULL DEFAULT '',"
                 "workspace_root TEXT NOT NULL,"
                 "stop_hold INTEGER NOT NULL DEFAULT 0,"
                 "last_error TEXT NOT NULL DEFAULT '',"
                 "started_at TEXT NOT NULL,"
                 "updated_at TEXT NOT NULL,"
                 "UNIQUE(project_id, cli_key));");
            Exec("CREATE INDEX IF NOT EXISTS agent_sessions_project ON agent_sessions(project_id);");

            Exec("CREATE TABLE IF NOT EXISTS chat_turns("
                 "turn_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "contribution_id TEXT NOT NULL UNIQUE,"
                 "submission_id TEXT NOT NULL UNIQUE,"
                 "turn_ordinal INTEGER NOT NULL,"
                 "writer_cli TEXT NOT NULL,"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "context_digest TEXT NOT NULL,"
                 "state TEXT NOT NULL,"
                 "failure_reason TEXT NOT NULL DEFAULT '',"
                 "revision_count INTEGER NOT NULL DEFAULT 0,"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "UNIQUE(project_id, turn_ordinal));");

            Exec("CREATE TABLE IF NOT EXISTS agent_chat_responses("
                 "response_id TEXT PRIMARY KEY,"
                 "turn_id TEXT NOT NULL REFERENCES chat_turns(turn_id),"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "cli_key TEXT NOT NULL,"
                 "session_id TEXT NOT NULL,"
                 "context_digest TEXT NOT NULL,"
                 "body TEXT NOT NULL,"
                 "body_digest TEXT NOT NULL,"
                 "status TEXT NOT NULL,"
                 "error_message TEXT NOT NULL DEFAULT '',"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "UNIQUE(turn_id, cli_key));");

            Exec("CREATE TABLE IF NOT EXISTS chat_reply_drafts("
                 "draft_id TEXT PRIMARY KEY,"
                 "turn_id TEXT NOT NULL REFERENCES chat_turns(turn_id),"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "revision_num INTEGER NOT NULL,"
                 "writer_cli TEXT NOT NULL,"
                 "body TEXT NOT NULL,"
                 "body_digest TEXT NOT NULL,"
                 "response_ids_json TEXT NOT NULL,"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "UNIQUE(turn_id, revision_num));");

            Exec("CREATE TABLE IF NOT EXISTS chat_reply_reviews("
                 "review_id TEXT PRIMARY KEY,"
                 "turn_id TEXT NOT NULL REFERENCES chat_turns(turn_id),"
                 "draft_id TEXT NOT NULL REFERENCES chat_reply_drafts(draft_id),"
                 "draft_digest TEXT NOT NULL,"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "reviewer_cli TEXT NOT NULL,"
                 "disposition TEXT NOT NULL,"
                 "concerns TEXT NOT NULL DEFAULT '',"
                 "blocking_reason TEXT NOT NULL DEFAULT '',"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "UNIQUE(draft_id, reviewer_cli));");

            Exec("CREATE TABLE IF NOT EXISTS consolidated_chat_replies("
                 "reply_id TEXT PRIMARY KEY,"
                 "turn_id TEXT NOT NULL UNIQUE REFERENCES chat_turns(turn_id),"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "contribution_id TEXT NOT NULL UNIQUE,"
                 "turn_ordinal INTEGER NOT NULL,"
                 "writer_cli TEXT NOT NULL,"
                 "final_draft_id TEXT NOT NULL REFERENCES chat_reply_drafts(draft_id),"
                 "final_draft_digest TEXT NOT NULL,"
                 "review_ids_json TEXT NOT NULL,"
                 "response_ids_json TEXT NOT NULL,"
                 "body TEXT NOT NULL,"
                 "attribution TEXT NOT NULL,"
                 "details_text TEXT NOT NULL,"
                 "context_digest TEXT NOT NULL,"
                 "created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS consolidated_replies_project ON consolidated_chat_replies(project_id, turn_ordinal);");

            // ------------------------------------------------------------------
            // Schema v6: MCF-v2 durable envelope tracking, Context Synchronizer
            // snapshots/applications, tasks/leases, quiescent closure & control-only turns
            // ------------------------------------------------------------------
            auto hasColumn = [&](char const* table, char const* column) -> bool
            {
                std::string sql = std::string("PRAGMA table_info(") + table + ");";
                Statement info(db_, sql.c_str());
                while (sqlite3_step(info.value) == SQLITE_ROW)
                {
                    if (Text(info.value, 1) == column) return true;
                }
                return false;
            };

            if (!hasColumn("projects", "approved_epoch"))
                Exec("ALTER TABLE projects ADD COLUMN approved_epoch INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("projects", "closure_status"))
            {
                Exec("ALTER TABLE projects ADD COLUMN closure_status TEXT NOT NULL DEFAULT 'OPEN';");
                Exec("UPDATE projects SET closure_status='CLOSED' WHERE closed != 0;");
            }
            if (!hasColumn("projects", "admission_fence_generation"))
                Exec("ALTER TABLE projects ADD COLUMN admission_fence_generation INTEGER NOT NULL DEFAULT 0;");

            if (!hasColumn("contributions", "is_control_only"))
                Exec("ALTER TABLE contributions ADD COLUMN is_control_only INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("chat_turns", "is_control_only"))
                Exec("ALTER TABLE chat_turns ADD COLUMN is_control_only INTEGER NOT NULL DEFAULT 0;");

            if (!hasColumn("outbox_envelopes", "retry_count"))
                Exec("ALTER TABLE outbox_envelopes ADD COLUMN retry_count INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("outbox_envelopes", "ack_state"))
            {
                Exec("ALTER TABLE outbox_envelopes ADD COLUMN ack_state TEXT NOT NULL DEFAULT 'QUEUED';");
                Exec("UPDATE outbox_envelopes SET ack_state='ACKNOWLEDGED' WHERE dispatched != 0;");
            }
            if (!hasColumn("outbox_envelopes", "session_id"))
                Exec("ALTER TABLE outbox_envelopes ADD COLUMN session_id TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("outbox_envelopes", "contribution_id"))
                Exec("ALTER TABLE outbox_envelopes ADD COLUMN contribution_id TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("outbox_envelopes", "context_digest"))
                Exec("ALTER TABLE outbox_envelopes ADD COLUMN context_digest TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("outbox_envelopes", "superseded"))
                Exec("ALTER TABLE outbox_envelopes ADD COLUMN superseded INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("outbox_envelopes", "next_retry_at_utc"))
                Exec("ALTER TABLE outbox_envelopes ADD COLUMN next_retry_at_utc TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("outbox_envelopes", "last_error"))
                Exec("ALTER TABLE outbox_envelopes ADD COLUMN last_error TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("outbox_envelopes", "updated_at_utc"))
                Exec("ALTER TABLE outbox_envelopes ADD COLUMN updated_at_utc TEXT NOT NULL DEFAULT '';");

            if (!hasColumn("inbox_envelopes", "session_id"))
                Exec("ALTER TABLE inbox_envelopes ADD COLUMN session_id TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("inbox_envelopes", "contribution_id"))
                Exec("ALTER TABLE inbox_envelopes ADD COLUMN contribution_id TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("inbox_envelopes", "context_digest"))
                Exec("ALTER TABLE inbox_envelopes ADD COLUMN context_digest TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("inbox_envelopes", "superseded"))
                Exec("ALTER TABLE inbox_envelopes ADD COLUMN superseded INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("inbox_envelopes", "ack_state"))
                Exec("ALTER TABLE inbox_envelopes ADD COLUMN ack_state TEXT NOT NULL DEFAULT 'RECEIVED';");
            if (!hasColumn("inbox_envelopes", "rejected_reason"))
                Exec("ALTER TABLE inbox_envelopes ADD COLUMN rejected_reason TEXT NOT NULL DEFAULT '';");
            // An envelope may carry its bytes as a managed artifact instead of an
            // inline payload. Without this column the durable inbox row would
            // keep the digest but lose the identity of the bytes it describes.
            if (!hasColumn("inbox_envelopes", "managed_artifact_id"))
                Exec("ALTER TABLE inbox_envelopes ADD COLUMN managed_artifact_id TEXT NOT NULL DEFAULT '';");

            Exec("CREATE TABLE IF NOT EXISTS inbox_receipts("
                 "receipt_id TEXT PRIMARY KEY,"
                 "envelope_id TEXT NOT NULL UNIQUE,"
                 "project_id TEXT NOT NULL,"
                 "approved_epoch TEXT NOT NULL,"
                 "session_id TEXT NOT NULL DEFAULT '',"
                 "contribution_id TEXT NOT NULL DEFAULT '',"
                 "context_digest TEXT NOT NULL DEFAULT '',"
                 "ordering_scope TEXT NOT NULL,"
                 "sequence INTEGER NOT NULL,"
                 "payload_digest TEXT NOT NULL,"
                 "ack_state TEXT NOT NULL DEFAULT 'RECEIVED',"
                 "received_at_utc TEXT NOT NULL,"
                 "acknowledged_at_utc TEXT NOT NULL DEFAULT '');");
            Exec("CREATE INDEX IF NOT EXISTS inbox_receipts_project ON inbox_receipts(project_id, ordering_scope, sequence);");

            Exec("CREATE TABLE IF NOT EXISTS outbox_attempts("
                 "attempt_id TEXT PRIMARY KEY,"
                 "envelope_id TEXT NOT NULL REFERENCES outbox_envelopes(envelope_id),"
                 "attempt_number INTEGER NOT NULL,"
                 "outcome TEXT NOT NULL,"
                 "error_message TEXT NOT NULL DEFAULT '',"
                 "attempted_at_utc TEXT NOT NULL,"
                 "UNIQUE(envelope_id, attempt_number));");
            Exec("CREATE INDEX IF NOT EXISTS outbox_attempts_envelope ON outbox_attempts(envelope_id, attempt_number);");

            Exec("CREATE TABLE IF NOT EXISTS dead_letters("
                 "dead_letter_id TEXT PRIMARY KEY,"
                 "envelope_id TEXT NOT NULL UNIQUE REFERENCES outbox_envelopes(envelope_id),"
                 "project_id TEXT NOT NULL,"
                 "approved_epoch TEXT NOT NULL,"
                 "message_class TEXT NOT NULL,"
                 "operation_id TEXT NOT NULL,"
                 "effect_id TEXT NOT NULL,"
                 "session_id TEXT NOT NULL DEFAULT '',"
                 "contribution_id TEXT NOT NULL DEFAULT '',"
                 "context_digest TEXT NOT NULL DEFAULT '',"
                 "retry_count INTEGER NOT NULL,"
                 "reason TEXT NOT NULL,"
                 "replayed_envelope_id TEXT NOT NULL DEFAULT '',"
                 "superseded INTEGER NOT NULL DEFAULT 0,"
                 "dead_lettered_at_utc TEXT NOT NULL,"
                 "replay_authorization_ref TEXT NOT NULL DEFAULT '');");
            Exec("CREATE INDEX IF NOT EXISTS dead_letters_project ON dead_letters(project_id, dead_lettered_at_utc);");
            // Additive bookkeeping column, placed after the CREATE above so it
            // applies to an existing store too. No schema version bump: an
            // older build ignores it and reads the row as before, and the
            // default preserves the records written before it existed.
            if (!hasColumn("dead_letters", "replay_authorization_ref"))
                Exec("ALTER TABLE dead_letters ADD COLUMN replay_authorization_ref TEXT NOT NULL DEFAULT '';");

            // Monotonic per-ordering-scope sequence allocation. `outbox_envelopes`
            // already carries UNIQUE(ordering_scope, sequence), but a maximum read
            // followed by a later insert is not monotonic under concurrency: two
            // callers can read the same maximum before either inserts. Persisting
            // the allocation makes it a durable fact. Additive and empty on first
            // open, so the always-run schema block creates it for an existing store
            // without a data migration.
            Exec("CREATE TABLE IF NOT EXISTS mcf_ordering_sequences("
                 "ordering_scope TEXT PRIMARY KEY,"
                 "last_allocated INTEGER NOT NULL DEFAULT 0);");

            // Refused inbound traffic is recorded here rather than in
            // inbox_envelopes: that table's UNIQUE(ordering_scope, sequence) is the
            // ordering key, and a rejected envelope must never occupy a sequence
            // slot that a valid one needs.
            Exec("CREATE TABLE IF NOT EXISTS mcf_inbox_rejections("
                 "rejection_id TEXT PRIMARY KEY,"
                 "envelope_id TEXT NOT NULL DEFAULT '',"
                 "project_id TEXT NOT NULL DEFAULT '',"
                 "approved_epoch TEXT NOT NULL DEFAULT '',"
                 "code TEXT NOT NULL,"
                 "reason_en TEXT NOT NULL,"
                 "rejected_at_utc TEXT NOT NULL);");
            Exec("CREATE INDEX IF NOT EXISTS mcf_inbox_rejections_envelope ON mcf_inbox_rejections(envelope_id);");

            // The coverage default is UNKNOWN, never COMPLETE: an insert that
            // omits the column has supplied no evidence, and COMPLETE is a claim
            // only validated manifest evidence can earn. A store created before
            // this change keeps the old column default in its stored schema
            // (CREATE TABLE IF NOT EXISTS never alters an existing table); every
            // insert path here binds the column explicitly, and the validated
            // barrier lives above Storage. Fully replacing the default on an
            // existing store needs a schema version bump and a table rebuild.
            Exec("CREATE TABLE IF NOT EXISTS context_snapshots("
                 "snapshot_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "context_version INTEGER NOT NULL,"
                 "graph_revision INTEGER NOT NULL DEFAULT 0,"
                 "purpose TEXT NOT NULL DEFAULT 'TURN',"
                 "coverage_result TEXT NOT NULL DEFAULT 'UNKNOWN',"
                 "state TEXT NOT NULL DEFAULT 'BUILDING',"
                 "canonical_payload TEXT NOT NULL,"
                 "context_digest TEXT NOT NULL,"
                 "source_manifest_json TEXT NOT NULL DEFAULT '[]',"
                 "omitted_dependencies_json TEXT NOT NULL DEFAULT '[]',"
                 "error_message TEXT NOT NULL DEFAULT '',"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "UNIQUE(project_id, approved_epoch, context_version));");
            Exec("CREATE INDEX IF NOT EXISTS context_snapshots_lookup ON context_snapshots(project_id, approved_epoch, context_digest);");
            // Dropped and recreated rather than created IF NOT EXISTS: an existing
            // store already carries the earlier trigger, and a widened body under
            // IF NOT EXISTS would be silently ignored, leaving the evidence the
            // barrier re-derives rewritable. `state` and `error_message` stay
            // mutable because the lifecycle transitions and invalidation write
            // them; everything that defines the snapshot's identity or the
            // evidence coverage is derived from is immutable.
            Exec("DROP TRIGGER IF EXISTS trg_context_snapshots_immutable;");
            Exec("CREATE TRIGGER trg_context_snapshots_immutable "
                 "BEFORE UPDATE ON context_snapshots "
                 "WHEN NEW.project_id != OLD.project_id "
                 "  OR NEW.approved_epoch != OLD.approved_epoch "
                 "  OR NEW.context_version != OLD.context_version "
                 "  OR NEW.coverage_result != OLD.coverage_result "
                 "  OR NEW.canonical_payload != OLD.canonical_payload "
                 "  OR NEW.context_digest != OLD.context_digest "
                 "  OR NEW.source_manifest_json != OLD.source_manifest_json "
                 "  OR NEW.omitted_dependencies_json != OLD.omitted_dependencies_json "
                 "BEGIN "
                 "  SELECT RAISE(ABORT, 'context_snapshots canonical content, coverage evidence and identity are immutable'); "
                 "END;");

            Exec("CREATE TABLE IF NOT EXISTS context_applications("
                 "application_id TEXT PRIMARY KEY,"
                 "snapshot_id TEXT NOT NULL REFERENCES context_snapshots(snapshot_id),"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "context_digest TEXT NOT NULL,"
                 "cli_key TEXT NOT NULL,"
                 "session_id TEXT NOT NULL,"
                 "state TEXT NOT NULL,"
                 "envelope_id TEXT NOT NULL DEFAULT '',"
                 "observation_method TEXT NOT NULL DEFAULT '',"
                 "error_message TEXT NOT NULL DEFAULT '',"
                 "applied_at_utc TEXT NOT NULL DEFAULT '',"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "UNIQUE(snapshot_id, cli_key, session_id));");
            Exec("CREATE INDEX IF NOT EXISTS context_applications_barrier ON context_applications(project_id, approved_epoch, context_digest, cli_key, state);");

            // Nonce-bound plan application evidence. These are additive tables:
            // they are created idempotently on open and do not change the
            // compatibility version, so an older build simply ignores them.
            Exec("CREATE TABLE IF NOT EXISTS plan_application_nonces("
                 "nonce TEXT PRIMARY KEY,"
                 "barrier_id TEXT NOT NULL,"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "request_id TEXT NOT NULL DEFAULT '',"
                 "cli_key TEXT NOT NULL,"
                 "session_id TEXT NOT NULL,"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "graph_revision INTEGER NOT NULL DEFAULT 0,"
                 "plan_digest TEXT NOT NULL DEFAULT '',"
                 "context_digest TEXT NOT NULL DEFAULT '',"
                 "snapshot_digest TEXT NOT NULL DEFAULT '',"
                 "state TEXT NOT NULL CHECK(state IN ('ISSUED','CONSUMED','EXPIRED')),"
                 "consumed_receipt_id TEXT NOT NULL DEFAULT '',"
                 "issued_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "consumed_at_utc TEXT NOT NULL DEFAULT '');");
            Exec("CREATE INDEX IF NOT EXISTS plan_application_nonces_lookup ON plan_application_nonces(barrier_id, cli_key, session_id, state);");
            Exec("CREATE TABLE IF NOT EXISTS plan_application_receipts("
                 "receipt_id TEXT PRIMARY KEY,"
                 "barrier_id TEXT NOT NULL,"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "request_id TEXT NOT NULL DEFAULT '',"
                 "cli_key TEXT NOT NULL,"
                 "session_id TEXT NOT NULL,"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "graph_revision INTEGER NOT NULL DEFAULT 0,"
                 "plan_digest TEXT NOT NULL DEFAULT '',"
                 "context_digest TEXT NOT NULL DEFAULT '',"
                 "snapshot_digest TEXT NOT NULL DEFAULT '',"
                 "nonce TEXT NOT NULL DEFAULT '',"
                 "receipt_state TEXT NOT NULL CHECK(receipt_state IN ('APPLIED','ACK_ONLY','BLOCKED')),"
                 "observation_method TEXT NOT NULL DEFAULT '',"
                 "evidence_digest TEXT NOT NULL,"
                 "failure_reason_en TEXT NOT NULL DEFAULT '',"
                 "applied_at_utc TEXT NOT NULL DEFAULT '',"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS plan_application_receipts_barrier ON plan_application_receipts(barrier_id, cli_key, receipt_state);");

            Exec("CREATE TABLE IF NOT EXISTS project_closures("
                 "closure_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "action TEXT NOT NULL,"
                 "operation_id TEXT NOT NULL DEFAULT '',"
                 "expected_version INTEGER NOT NULL,"
                 "resulting_version INTEGER NOT NULL,"
                 "predecessor_closure_id TEXT NOT NULL DEFAULT '',"
                 "fence_generation INTEGER NOT NULL DEFAULT 0,"
                 "blockers_json TEXT NOT NULL DEFAULT '[]',"
                 "reason_en TEXT NOT NULL DEFAULT '',"
                 "recorded_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS project_closures_project ON project_closures(project_id, recorded_at_utc);");

            Exec("CREATE TABLE IF NOT EXISTS tasks("
                 "task_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "graph_revision INTEGER NOT NULL DEFAULT 0,"
                 "task_contract_digest TEXT NOT NULL DEFAULT '',"
                 "state TEXT NOT NULL DEFAULT 'PROPOSED',"
                 "assigned_cli TEXT NOT NULL DEFAULT '',"
                 "record_version INTEGER NOT NULL DEFAULT 1,"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "work_request_id TEXT NOT NULL DEFAULT '',"
                 "snapshot_digest TEXT NOT NULL DEFAULT '',"
                 "dependencies_json TEXT NOT NULL DEFAULT '[]',"
                 "read_scope_json TEXT NOT NULL DEFAULT '[]',"
                 "write_scope_json TEXT NOT NULL DEFAULT '[]',"
                 "forbidden_paths_json TEXT NOT NULL DEFAULT '[]',"
                 "allowed_capabilities_json TEXT NOT NULL DEFAULT '[]',"
                 "blocking_criteria_json TEXT NOT NULL DEFAULT '[]',"
                 "write_capable INTEGER NOT NULL DEFAULT 1,"
                 "max_active_duration_ms INTEGER NOT NULL DEFAULT 3600000,"
                 "attempt_sequence INTEGER NOT NULL DEFAULT 0,"
                 "active_attempt_id TEXT NOT NULL DEFAULT '',"
                 "active_lease_id TEXT NOT NULL DEFAULT '',"
                 "minimum_valid_fencing_version INTEGER NOT NULL DEFAULT 1,"
                 "last_error_en TEXT NOT NULL DEFAULT '');");
            Exec("CREATE INDEX IF NOT EXISTS tasks_project ON tasks(project_id, state);");

            if (!hasColumn("tasks", "work_request_id"))
                Exec("ALTER TABLE tasks ADD COLUMN work_request_id TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("tasks", "snapshot_digest"))
                Exec("ALTER TABLE tasks ADD COLUMN snapshot_digest TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("tasks", "dependencies_json"))
                Exec("ALTER TABLE tasks ADD COLUMN dependencies_json TEXT NOT NULL DEFAULT '[]';");
            if (!hasColumn("tasks", "read_scope_json"))
                Exec("ALTER TABLE tasks ADD COLUMN read_scope_json TEXT NOT NULL DEFAULT '[]';");
            if (!hasColumn("tasks", "write_scope_json"))
                Exec("ALTER TABLE tasks ADD COLUMN write_scope_json TEXT NOT NULL DEFAULT '[]';");
            if (!hasColumn("tasks", "forbidden_paths_json"))
                Exec("ALTER TABLE tasks ADD COLUMN forbidden_paths_json TEXT NOT NULL DEFAULT '[]';");
            if (!hasColumn("tasks", "allowed_capabilities_json"))
                Exec("ALTER TABLE tasks ADD COLUMN allowed_capabilities_json TEXT NOT NULL DEFAULT '[]';");
            if (!hasColumn("tasks", "blocking_criteria_json"))
                Exec("ALTER TABLE tasks ADD COLUMN blocking_criteria_json TEXT NOT NULL DEFAULT '[]';");
            if (!hasColumn("tasks", "write_capable"))
                Exec("ALTER TABLE tasks ADD COLUMN write_capable INTEGER NOT NULL DEFAULT 1;");
            if (!hasColumn("tasks", "max_active_duration_ms"))
                Exec("ALTER TABLE tasks ADD COLUMN max_active_duration_ms INTEGER NOT NULL DEFAULT 3600000;");
            if (!hasColumn("tasks", "attempt_sequence"))
                Exec("ALTER TABLE tasks ADD COLUMN attempt_sequence INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("tasks", "active_attempt_id"))
                Exec("ALTER TABLE tasks ADD COLUMN active_attempt_id TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("tasks", "active_lease_id"))
                Exec("ALTER TABLE tasks ADD COLUMN active_lease_id TEXT NOT NULL DEFAULT '';");
            if (!hasColumn("tasks", "minimum_valid_fencing_version"))
                Exec("ALTER TABLE tasks ADD COLUMN minimum_valid_fencing_version INTEGER NOT NULL DEFAULT 1;");
            if (!hasColumn("tasks", "last_error_en"))
                Exec("ALTER TABLE tasks ADD COLUMN last_error_en TEXT NOT NULL DEFAULT '';");

            Exec("CREATE TABLE IF NOT EXISTS leases("
                 "lease_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "task_id TEXT NOT NULL REFERENCES tasks(task_id),"
                 "attempt_id TEXT NOT NULL,"
                 "cli_key TEXT NOT NULL,"
                 "session_id TEXT NOT NULL DEFAULT '',"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "fencing_version INTEGER NOT NULL DEFAULT 1,"
                 "state TEXT NOT NULL DEFAULT 'REQUESTED',"
                 "consumed_active_ms INTEGER NOT NULL DEFAULT 0,"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "record_version INTEGER NOT NULL DEFAULT 1,"
                 "renew_count INTEGER NOT NULL DEFAULT 0,"
                 "fenced INTEGER NOT NULL DEFAULT 0,"
                 "issued_at_active_ms INTEGER NOT NULL DEFAULT 0,"
                 "expires_at_active_ms INTEGER NOT NULL DEFAULT 0,"
                 "max_expires_at_active_ms INTEGER NOT NULL DEFAULT 0,"
                 "last_error_en TEXT NOT NULL DEFAULT '');");
            Exec("CREATE INDEX IF NOT EXISTS leases_project ON leases(project_id, state);");

            if (!hasColumn("leases", "record_version"))
                Exec("ALTER TABLE leases ADD COLUMN record_version INTEGER NOT NULL DEFAULT 1;");
            if (!hasColumn("leases", "renew_count"))
                Exec("ALTER TABLE leases ADD COLUMN renew_count INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("leases", "fenced"))
                Exec("ALTER TABLE leases ADD COLUMN fenced INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("leases", "issued_at_active_ms"))
                Exec("ALTER TABLE leases ADD COLUMN issued_at_active_ms INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("leases", "expires_at_active_ms"))
                Exec("ALTER TABLE leases ADD COLUMN expires_at_active_ms INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("leases", "max_expires_at_active_ms"))
                Exec("ALTER TABLE leases ADD COLUMN max_expires_at_active_ms INTEGER NOT NULL DEFAULT 0;");
            if (!hasColumn("leases", "last_error_en"))
                Exec("ALTER TABLE leases ADD COLUMN last_error_en TEXT NOT NULL DEFAULT '';");

            // ------------------------------------------------------------------
            // Schema v7: Unified Durable State Ownership
            // ------------------------------------------------------------------
            Exec("CREATE TABLE IF NOT EXISTS council_point_counters("
                 "project_id TEXT PRIMARY KEY,"
                 "next_ordinal INTEGER NOT NULL DEFAULT 0);");

            Exec("CREATE TABLE IF NOT EXISTS council_decision_points("
                 "decision_point_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "project_point_ordinal INTEGER NOT NULL,"
                 "trigger_key TEXT NOT NULL,"
                 "trigger_class INTEGER NOT NULL,"
                 "normalized_subject TEXT NOT NULL,"
                 "question_en TEXT NOT NULL,"
                 "approved_epoch INTEGER NOT NULL,"
                 "context_digest TEXT NOT NULL,"
                 "affected_authority_ids_json TEXT NOT NULL,"
                 "baseline_contract_digest TEXT NOT NULL,"
                 "predecessor_decision_id TEXT NOT NULL,"
                 "terminal INTEGER NOT NULL,"
                 "terminal_outcome INTEGER NOT NULL,"
                 "current_round_number INTEGER NOT NULL,"
                 "round_ids_json TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL,"
                 "UNIQUE(project_id, project_point_ordinal));");
            Exec("CREATE INDEX IF NOT EXISTS council_decision_points_trigger ON council_decision_points(trigger_key, terminal);");

            Exec("CREATE TABLE IF NOT EXISTS council_trigger_dedups("
                 "trigger_key TEXT PRIMARY KEY,"
                 "decision_point_id TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "terminal INTEGER NOT NULL DEFAULT 0,"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");

            Exec("CREATE TABLE IF NOT EXISTS council_rounds("
                 "round_id TEXT PRIMARY KEY,"
                 "decision_point_id TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "round_number INTEGER NOT NULL,"
                 "phase INTEGER NOT NULL,"
                 "external_outcome INTEGER NOT NULL,"
                 "payload_json TEXT NOT NULL,"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS council_rounds_point ON council_rounds(decision_point_id, round_number);");

            Exec("CREATE TABLE IF NOT EXISTS requirements("
                 "requirement_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "version INTEGER NOT NULL,"
                 "approved_epoch INTEGER NOT NULL,"
                 "context_digest TEXT NOT NULL,"
                 "source_contribution_id TEXT NOT NULL,"
                 "source_work_request_id TEXT NOT NULL,"
                 "title TEXT NOT NULL,"
                 "statement TEXT NOT NULL,"
                 "acceptance_criteria_json TEXT NOT NULL,"
                 "linked_decision_ids_json TEXT NOT NULL,"
                 "status TEXT NOT NULL,"
                 "predecessor_requirement_id TEXT NOT NULL,"
                 "approval_id TEXT NOT NULL,"
                 "record_digest TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL,"
                 "updated_at_utc TEXT NOT NULL);");
            Exec("CREATE INDEX IF NOT EXISTS requirements_project ON requirements(project_id, requirement_id);");

            Exec("CREATE TABLE IF NOT EXISTS decisions("
                 "decision_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "decision_point_id TEXT NOT NULL,"
                 "source_round_id TEXT NOT NULL,"
                 "source_outcome TEXT NOT NULL,"
                 "version INTEGER NOT NULL,"
                 "approved_epoch INTEGER NOT NULL,"
                 "context_digest TEXT NOT NULL,"
                 "question TEXT NOT NULL,"
                 "resolution TEXT NOT NULL,"
                 "rationale TEXT NOT NULL,"
                 "alternatives_json TEXT NOT NULL,"
                 "rejected_alternatives_json TEXT NOT NULL,"
                 "residual_risks_json TEXT NOT NULL,"
                 "claim_ids_json TEXT NOT NULL,"
                 "position_ids_json TEXT NOT NULL,"
                 "evidence_ids_json TEXT NOT NULL,"
                 "synthesis_id TEXT NOT NULL,"
                 "synthesis_digest TEXT NOT NULL,"
                 "evaluation_matrix_digest TEXT NOT NULL,"
                 "authority_command_id TEXT NOT NULL,"
                 "user_approval_id TEXT NOT NULL,"
                 "disposition TEXT NOT NULL,"
                 "affected_requirement_ids_json TEXT NOT NULL,"
                 "affected_contract_ids_json TEXT NOT NULL,"
                 "affected_task_ids_json TEXT NOT NULL,"
                 "predecessor_decision_id TEXT NOT NULL,"
                 "quarantined INTEGER NOT NULL,"
                 "quarantine_reason_en TEXT NOT NULL,"
                 "schema_version TEXT NOT NULL,"
                 "record_digest TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL);");
            Exec("CREATE INDEX IF NOT EXISTS decisions_project ON decisions(project_id, created_at_utc, decision_id);");

            Exec("CREATE TABLE IF NOT EXISTS decision_validity_assessments("
                 "assessment_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "decision_id TEXT NOT NULL,"
                 "evaluated_epoch INTEGER NOT NULL,"
                 "valid INTEGER NOT NULL,"
                 "stale_evidence INTEGER NOT NULL,"
                 "requirement_conflict INTEGER NOT NULL,"
                 "quarantined INTEGER NOT NULL,"
                 "invalidated_evidence_ids_json TEXT NOT NULL,"
                 "affected_task_ids_json TEXT NOT NULL,"
                 "summary_en TEXT NOT NULL,"
                 "assessed_at_utc TEXT NOT NULL);");
            Exec("CREATE INDEX IF NOT EXISTS decision_validity_lookup ON decision_validity_assessments(decision_id, assessed_at_utc);");

            Exec("CREATE TABLE IF NOT EXISTS work_requests("
                 "work_request_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "contribution_id TEXT NOT NULL,"
                 "operation_id TEXT NOT NULL,"
                 "idempotency_key TEXT NOT NULL,"
                 "approved_epoch INTEGER NOT NULL,"
                 "context_digest TEXT NOT NULL,"
                 "normalized_scope TEXT NOT NULL,"
                 "requirement_ids_json TEXT NOT NULL,"
                 "decision_ids_json TEXT NOT NULL,"
                 "status TEXT NOT NULL,"
                 "authorization_command_id TEXT NOT NULL,"
                 "policy_rule_id TEXT NOT NULL,"
                 "block_reason_en TEXT NOT NULL,"
                 "record_digest TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL,"
                 "updated_at_utc TEXT NOT NULL);");
            Exec("CREATE INDEX IF NOT EXISTS work_requests_project ON work_requests(project_id, created_at_utc);");

            Exec("CREATE TABLE IF NOT EXISTS rd_idempotency("
                 "idem_key TEXT PRIMARY KEY,"
                 "payload_digest TEXT NOT NULL,"
                 "result_record_id TEXT NOT NULL);");

            Exec("CREATE TABLE IF NOT EXISTS engineering_requests("
                 "request_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "idempotency_key TEXT NOT NULL,"
                 "current_step INTEGER NOT NULL,"
                 "payload_json TEXT NOT NULL,"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS engineering_requests_idem ON engineering_requests(idempotency_key);");

            Exec("CREATE TABLE IF NOT EXISTS request_context_snapshots("
                 "snapshot_id TEXT PRIMARY KEY,"
                 "request_id TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "approved_epoch INTEGER NOT NULL,"
                 "request_text TEXT NOT NULL,"
                 "attachment_digests_json TEXT NOT NULL,"
                 "context_digest TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL);");

            Exec("CREATE TABLE IF NOT EXISTS cli_intakes("
                 "intake_id TEXT PRIMARY KEY,"
                 "request_id TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "cli_key TEXT NOT NULL,"
                 "session_id TEXT NOT NULL,"
                 "snapshot_id TEXT NOT NULL,"
                 "context_digest TEXT NOT NULL,"
                 "intake_digest TEXT NOT NULL,"
                 "payload_json TEXT NOT NULL,"
                 "submitted_at_utc TEXT NOT NULL,"
                 "UNIQUE(request_id, cli_key));");

            Exec("CREATE TABLE IF NOT EXISTS material_questions("
                 "question_id TEXT PRIMARY KEY,"
                 "request_id TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "question_text_en TEXT NOT NULL,"
                 "raised_by_clis_json TEXT NOT NULL,"
                 "resolved INTEGER NOT NULL DEFAULT 0,"
                 "timed_out INTEGER NOT NULL DEFAULT 0,"
                 "answer_contribution_id TEXT NOT NULL DEFAULT '',"
                 "answer_text TEXT NOT NULL DEFAULT '',"
                 "resolved_at_utc TEXT NOT NULL DEFAULT '');");

            Exec("CREATE TABLE IF NOT EXISTS plan_graph_revisions("
                 "graph_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "request_id TEXT NOT NULL,"
                 "approved_epoch INTEGER NOT NULL,"
                 "graph_revision INTEGER NOT NULL,"
                 "planning_snapshot_digest TEXT NOT NULL,"
                 "graph_digest TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL);");

            Exec("CREATE TABLE IF NOT EXISTS task_contract_drafts("
                 "task_id TEXT PRIMARY KEY,"
                 "graph_id TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "request_id TEXT NOT NULL,"
                 "approved_epoch INTEGER NOT NULL,"
                 "graph_revision INTEGER NOT NULL,"
                 "planning_snapshot_digest TEXT NOT NULL,"
                 "title_en TEXT NOT NULL,"
                 "scope_en TEXT NOT NULL,"
                 "assigned_cli TEXT NOT NULL,"
                 "contract_digest TEXT NOT NULL,"
                 "payload_json TEXT NOT NULL DEFAULT '');");

            Exec("CREATE TABLE IF NOT EXISTS synchronization_barriers("
                 "barrier_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "request_id TEXT NOT NULL,"
                 "state INTEGER NOT NULL,"
                 "payload_json TEXT NOT NULL,"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");

            Exec("CREATE TABLE IF NOT EXISTS cli_plan_applications("
                 "barrier_id TEXT NOT NULL,"
                 "cli_key TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "request_id TEXT NOT NULL,"
                 "session_id TEXT NOT NULL DEFAULT '',"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "graph_revision INTEGER NOT NULL DEFAULT 0,"
                 "context_digest TEXT NOT NULL DEFAULT '',"
                 "receipt_id TEXT NOT NULL DEFAULT '',"
                 "verified INTEGER NOT NULL DEFAULT 0,"
                 "failure_reason_en TEXT NOT NULL DEFAULT '',"
                 "applied_at_utc TEXT NOT NULL DEFAULT '',"
                 "PRIMARY KEY(barrier_id, cli_key));");

            Exec("CREATE TABLE IF NOT EXISTS fencing_watermarks("
                 "scope_key TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "task_id TEXT NOT NULL DEFAULT '',"
                 "min_valid_fencing_version INTEGER NOT NULL DEFAULT 1,"
                 "next_fencing_version INTEGER NOT NULL DEFAULT 1,"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS fencing_watermarks_project ON fencing_watermarks(project_id, task_id);");

            Exec("CREATE TABLE IF NOT EXISTS scheduling_holds("
                 "hold_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "hold_kind TEXT NOT NULL,"
                 "owner_id TEXT NOT NULL,"
                 "active INTEGER NOT NULL DEFAULT 1,"
                 "reason_en TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "released_at_utc TEXT NOT NULL DEFAULT '');");
            Exec("CREATE INDEX IF NOT EXISTS scheduling_holds_project ON scheduling_holds(project_id, active);");

            Exec("CREATE TABLE IF NOT EXISTS handoffs("
                 "handoff_id TEXT PRIMARY KEY,"
                 "idempotency_key TEXT NOT NULL,"
                 "request_digest TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "cli_key TEXT NOT NULL,"
                 "source_session_id TEXT NOT NULL,"
                 "successor_session_id TEXT NOT NULL DEFAULT '',"
                 "rejected_successors_json TEXT NOT NULL DEFAULT '[]',"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "graph_revision INTEGER NOT NULL DEFAULT 0,"
                 "snapshot_digest TEXT NOT NULL DEFAULT '',"
                 "affected_operations_json TEXT NOT NULL DEFAULT '[]',"
                 "state TEXT NOT NULL,"
                 "resume_target_phase TEXT NOT NULL,"
                 "hold_active INTEGER NOT NULL DEFAULT 0,"
                 "record_version INTEGER NOT NULL DEFAULT 0,"
                 "started_at_active_ms INTEGER NOT NULL DEFAULT 0,"
                 "deadline_active_ms INTEGER NOT NULL DEFAULT 0,"
                 "source_leases_fenced INTEGER NOT NULL DEFAULT 0,"
                 "source_fence_floor INTEGER NOT NULL DEFAULT 0,"
                 "source_retired_by_gateway INTEGER NOT NULL DEFAULT 0,"
                 "source_effects_ceased INTEGER NOT NULL DEFAULT 0,"
                 "successor_probed INTEGER NOT NULL DEFAULT 0,"
                 "context_and_barrier_applied INTEGER NOT NULL DEFAULT 0,"
                 "blocked_error_code TEXT NOT NULL DEFAULT '',"
                 "blocked_message_en TEXT NOT NULL DEFAULT '',"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS handoffs_project ON handoffs(project_id, cli_key, state);");
            Exec("CREATE INDEX IF NOT EXISTS handoffs_idem ON handoffs(idempotency_key);");

            Exec("CREATE TABLE IF NOT EXISTS workflow_runs("
                 "workflow_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "contribution_id TEXT NOT NULL,"
                 "submission_id TEXT NOT NULL,"
                 "request_id TEXT NOT NULL DEFAULT '',"
                 "work_kind TEXT NOT NULL,"
                 "phase TEXT NOT NULL,"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "graph_revision INTEGER NOT NULL DEFAULT 0,"
                 "context_digest TEXT NOT NULL DEFAULT '',"
                 "active INTEGER NOT NULL DEFAULT 1,"
                 "blocked_reason_en TEXT NOT NULL DEFAULT '',"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS workflow_runs_project ON workflow_runs(project_id, active);");

            Exec("CREATE TABLE IF NOT EXISTS task_workspaces("
                 "workspace_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "task_id TEXT NOT NULL,"
                 "attempt_id TEXT NOT NULL,"
                 "canonical_project_root TEXT NOT NULL,"
                 "staging_root TEXT NOT NULL,"
                 "allowed_write_scope_json TEXT NOT NULL DEFAULT '[]',"
                 "forbidden_paths_json TEXT NOT NULL DEFAULT '[]',"
                 "baseline_json TEXT NOT NULL DEFAULT '{}',"
                 "active INTEGER NOT NULL DEFAULT 1,"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS task_workspaces_project ON task_workspaces(project_id, task_id, active);");

            Exec("CREATE TABLE IF NOT EXISTS evidence_manifests("
                 "manifest_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "task_id TEXT NOT NULL,"
                 "attempt_id TEXT NOT NULL DEFAULT '',"
                 "fencing_version INTEGER NOT NULL DEFAULT 0,"
                 "manifest_digest TEXT NOT NULL DEFAULT '',"
                 "payload_json TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS evidence_manifests_lookup ON evidence_manifests(project_id, task_id, created_at_utc);");

            Exec("CREATE TABLE IF NOT EXISTS validation_verdicts("
                 "matrix_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "task_id TEXT NOT NULL,"
                 "attempt_id TEXT NOT NULL DEFAULT '',"
                 "work_kind TEXT NOT NULL DEFAULT 'SOFTWARE_CODE',"
                 "state TEXT NOT NULL DEFAULT 'PENDING',"
                 "all_blocking_passed INTEGER NOT NULL DEFAULT 0,"
                 "manifest_digest TEXT NOT NULL DEFAULT '',"
                 "payload_json TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS validation_verdicts_lookup ON validation_verdicts(project_id, task_id, state, created_at_utc);");

            Exec("CREATE TABLE IF NOT EXISTS repair_attempts("
                 "repair_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "task_id TEXT NOT NULL,"
                 "attempt_id TEXT NOT NULL DEFAULT '',"
                 "attempt_number INTEGER NOT NULL DEFAULT 0,"
                 "state TEXT NOT NULL DEFAULT 'DIAGNOSED',"
                 "failure_signature TEXT NOT NULL DEFAULT '',"
                 "payload_json TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS repair_attempts_lookup ON repair_attempts(project_id, task_id, attempt_number);");

            Exec("CREATE TABLE IF NOT EXISTS publication_journals("
                 "publication_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "task_id TEXT NOT NULL,"
                 "attempt_id TEXT NOT NULL DEFAULT '',"
                 "fencing_version INTEGER NOT NULL DEFAULT 0,"
                 "state TEXT NOT NULL DEFAULT 'INTENDED',"
                 "journal_directory TEXT NOT NULL DEFAULT '',"
                 "payload_json TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS publication_journals_lookup ON publication_journals(project_id, task_id, state, created_at_utc);");

            Exec("CREATE TABLE IF NOT EXISTS delivery_summaries("
                 "summary_id TEXT PRIMARY KEY,"
                 "publication_id TEXT NOT NULL DEFAULT '',"
                 "project_id TEXT NOT NULL,"
                 "task_id TEXT NOT NULL,"
                 "attempt_id TEXT NOT NULL DEFAULT '',"
                 "disposition TEXT NOT NULL DEFAULT 'FAILED',"
                 "card_title_en TEXT NOT NULL DEFAULT '',"
                 "summary_en TEXT NOT NULL DEFAULT '',"
                 "payload_json TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS delivery_summaries_lookup ON delivery_summaries(project_id, task_id, publication_id, disposition, created_at_utc);");

            // ------------------------------------------------------------------
            // UXE-03 durable diff-content metadata. Additive tables within the
            // current compatibility version: an older build ignores them, and the
            // version is not raised for them. The content bytes themselves are
            // managed blobs under the attachment tree, so the existing capacity
            // ledger, scope scan and cleanup fencing already account for them.
            // ------------------------------------------------------------------
            Exec("CREATE TABLE IF NOT EXISTS diff_content_policies("
                 "project_id TEXT PRIMARY KEY, policy TEXT NOT NULL,"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");

            Exec("CREATE TABLE IF NOT EXISTS diff_content_blobs("
                 "project_id TEXT NOT NULL, content_hash TEXT NOT NULL, stored_path TEXT NOT NULL,"
                 "plaintext_size INTEGER NOT NULL, stored_size INTEGER NOT NULL,"
                 "compression TEXT NOT NULL DEFAULT 'NONE', encryption TEXT NOT NULL DEFAULT 'DPAPI_USER',"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "last_verified_at_utc TEXT NOT NULL DEFAULT '',"
                 "PRIMARY KEY(project_id, content_hash));");
            Exec("CREATE INDEX IF NOT EXISTS diff_content_blobs_path ON diff_content_blobs(stored_path);");

            Exec("CREATE TABLE IF NOT EXISTS diff_content_refs("
                 "ref_id TEXT PRIMARY KEY, publication_id TEXT NOT NULL, project_id TEXT NOT NULL,"
                 "task_id TEXT NOT NULL DEFAULT '', attempt_id TEXT NOT NULL DEFAULT '',"
                 "cli_id TEXT NOT NULL DEFAULT '', relative_path TEXT NOT NULL DEFAULT '',"
                 "file_identity TEXT NOT NULL DEFAULT '', revision TEXT NOT NULL DEFAULT '',"
                 "role TEXT NOT NULL, content_hash TEXT NOT NULL DEFAULT '', content_size INTEGER NOT NULL DEFAULT 0,"
                 "retention_class TEXT NOT NULL, state TEXT NOT NULL, limitation_en TEXT NOT NULL DEFAULT '',"
                 "expires_at_utc TEXT NOT NULL DEFAULT '', protected INTEGER NOT NULL DEFAULT 0,"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "UNIQUE(publication_id, relative_path, role));");
            Exec("CREATE INDEX IF NOT EXISTS diff_content_refs_project ON diff_content_refs(project_id, publication_id);");
            Exec("CREATE INDEX IF NOT EXISTS diff_content_refs_hash ON diff_content_refs(project_id, content_hash);");

            Exec("CREATE TABLE IF NOT EXISTS diff_content_capture_ops("
                 "operation_id TEXT PRIMARY KEY, publication_id TEXT NOT NULL, project_id TEXT NOT NULL,"
                 "state TEXT NOT NULL, reason_en TEXT NOT NULL DEFAULT '',"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS diff_content_capture_ops_publication ON diff_content_capture_ops(publication_id);");

            // ------------------------------------------------------------------
            // UXE-08 research records. Additive tables within the current
            // compatibility version: an older build ignores them, and the version
            // is not raised for them. They are durable records only; the research
            // engine that would produce them does not exist yet.
            // ------------------------------------------------------------------
            Exec("CREATE TABLE IF NOT EXISTS research_sessions("
                 "session_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL,"
                 "question_id TEXT NOT NULL,"
                 "question_en TEXT NOT NULL DEFAULT '',"
                 "authorized_scope_digest TEXT NOT NULL DEFAULT '',"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "context_digest TEXT NOT NULL DEFAULT '',"
                 "participating_clis TEXT NOT NULL DEFAULT '',"
                 "state TEXT NOT NULL,"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS research_sessions_project ON research_sessions(project_id, created_at_utc);");
            Exec("CREATE INDEX IF NOT EXISTS research_sessions_question ON research_sessions(project_id, question_id);");

            Exec("CREATE TABLE IF NOT EXISTS research_findings("
                 "finding_id TEXT PRIMARY KEY,"
                 "session_id TEXT NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "producing_cli TEXT NOT NULL,"
                 "claim_en TEXT NOT NULL,"
                 "freshness_utc TEXT NOT NULL DEFAULT '',"
                 "verification_state TEXT NOT NULL,"
                 "contradiction_finding_id TEXT NOT NULL DEFAULT '',"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')));");
            Exec("CREATE INDEX IF NOT EXISTS research_findings_project ON research_findings(project_id, session_id, finding_id);");

            Exec("CREATE TABLE IF NOT EXISTS research_finding_sources("
                 "finding_id TEXT NOT NULL,"
                 "ordinal INTEGER NOT NULL,"
                 "project_id TEXT NOT NULL,"
                 "title TEXT NOT NULL DEFAULT '',"
                 "origin TEXT NOT NULL DEFAULT '',"
                 "path_or_url TEXT NOT NULL DEFAULT '',"
                 "start_line INTEGER NOT NULL DEFAULT 0,"
                 "end_line INTEGER NOT NULL DEFAULT 0,"
                 "sha256 TEXT NOT NULL DEFAULT '',"
                 "verified INTEGER NOT NULL DEFAULT 0,"
                 "accessed_at_utc TEXT NOT NULL DEFAULT '',"
                 "PRIMARY KEY(finding_id, ordinal));");
            Exec("CREATE INDEX IF NOT EXISTS research_finding_sources_project ON research_finding_sources(project_id, finding_id);");

            // ------------------------------------------------------------------
            // Schema v8: durable research assignment owner record.
            //
            // Additive to the v7 shape: a v7 store migrates by creating this
            // table, and the unique identity prevents two assignments for the
            // same question at the same approved epoch within one project.
            // ------------------------------------------------------------------
            Exec("CREATE TABLE IF NOT EXISTS research_assignments("
                 "assignment_id TEXT PRIMARY KEY,"
                 "project_id TEXT NOT NULL REFERENCES projects(id),"
                 "question_id TEXT NOT NULL,"
                 "question_en TEXT NOT NULL DEFAULT '',"
                 "approved_epoch INTEGER NOT NULL DEFAULT 0,"
                 "context_digest TEXT NOT NULL DEFAULT '',"
                 "authorized_scope_digest TEXT NOT NULL DEFAULT '',"
                 "research_scope TEXT NOT NULL DEFAULT '',"
                 "evidence_requirements TEXT NOT NULL DEFAULT '',"
                 "budget_requirements TEXT NOT NULL DEFAULT '',"
                 "state TEXT NOT NULL,"
                 "authorization_command_id TEXT NOT NULL DEFAULT '',"
                 "policy_rule_id TEXT NOT NULL DEFAULT '',"
                 "created_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "updated_at_utc TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),"
                 "UNIQUE(project_id, question_id, approved_epoch));");
            Exec("CREATE INDEX IF NOT EXISTS research_assignments_project_state ON research_assignments(project_id, state);");

            Exec("PRAGMA user_version=8;");
            Exec("COMMIT;");
            if (!backupPathForManifest.empty())
            {
                RecordVerifiedBackup(WideToUtf8(backupPathForManifest));
            }
            ReconcileCrashOperations();
            RecoverInterruptedCleanups();
            RecoverOperationalLogRetirements();
            RecoverDiffContentCaptures();
            EvaluateCleanup("STARTUP");
            RunScheduledMaintenance();
            openSchemaPhase_ = false;
        }
        catch (...)
        {
            if (db_) sqlite3_close(db_);
            db_ = nullptr;
#ifdef _WIN32
            if (instanceMutex_) { CloseHandle(instanceMutex_); instanceMutex_ = nullptr; }
            if (legacyMutex_) CloseHandle(legacyMutex_);
            if (identityHandle_ != INVALID_HANDLE_VALUE) CloseHandle(identityHandle_);
#endif
            throw;
        }
    }
    Storage::~Storage()
    {
        if (db_) sqlite3_close(db_);
#ifdef _WIN32
        if (instanceMutex_) CloseHandle(instanceMutex_);
        if (legacyMutex_) CloseHandle(legacyMutex_);
        if (identityHandle_ != INVALID_HANDLE_VALUE) CloseHandle(identityHandle_);
#endif
    }
    std::string Storage::BindProject(std::string const& id, std::string const& name, std::string const& path, std::string const& filesystemIdentity)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::string actualId = id;
            std::string fsId = filesystemIdentity.empty() ? id : filesystemIdentity;

            // If a project already exists with this filesystem_identity, preserve its domain id!
            {
                Statement find(db_, "SELECT id FROM projects WHERE filesystem_identity = ?1;");
                Bind(find.value, 1, fsId);
                if (sqlite3_step(find.value) == SQLITE_ROW)
                {
                    actualId = Text(find.value, 0);
                }
            }

            Statement p(db_, "INSERT INTO projects(id, display_name, canonical_path, last_opened_at, filesystem_identity, domain_id) "
                             "VALUES(?1, ?2, ?3, strftime('%Y-%m-%dT%H:%M:%fZ','now'), ?4, ?5) "
                             "ON CONFLICT(id) DO UPDATE SET display_name=excluded.display_name,"
                             "canonical_path=excluded.canonical_path,"
                             "last_opened_at=strftime('%Y-%m-%dT%H:%M:%fZ','now'),"
                             "filesystem_identity=excluded.filesystem_identity;");
            Bind(p.value, 1, actualId);
            Bind(p.value, 2, name);
            Bind(p.value, 3, path);
            Bind(p.value, 4, fsId);
            Bind(p.value, 5, IsUuid(actualId) ? actualId : NewUuid());
            Check(sqlite3_step(p.value), db_);

            Statement u(db_, "INSERT INTO ui_state(singleton, last_project) VALUES(1, ?1)"
                             "ON CONFLICT(singleton) DO UPDATE SET last_project=excluded.last_project;");
            Bind(u.value, 1, actualId);
            Check(sqlite3_step(u.value), db_);

            Exec("COMMIT;");
            return actualId;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }
    std::optional<ProjectRecord> Storage::Project(std::string const& id)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT id, display_name, canonical_path, draft, closed, version, coalesce(last_opened_at,''), coalesce(filesystem_identity,''), domain_id, "
                         "approved_epoch, coalesce(closure_status, CASE WHEN closed!=0 THEN 'CLOSED' ELSE 'OPEN' END), admission_fence_generation FROM projects WHERE id=?1;");
        Bind(q.value, 1, id);
        int rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ProjectRecord{Text(q.value, 0), Text(q.value, 1), Text(q.value, 2), ReadDraft(Text(q.value, 3)),
            sqlite3_column_int(q.value, 4) != 0, sqlite3_column_int(q.value, 5), Text(q.value, 6), Text(q.value, 7), Text(q.value, 8),
            static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 9)), Text(q.value, 10),
            static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 11))};
    }
    std::optional<ProjectRecord> Storage::ProjectByFilesystemIdentity(std::string const& fsId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT id, display_name, canonical_path, draft, closed, version, coalesce(last_opened_at,''), coalesce(filesystem_identity,''), domain_id, "
                         "approved_epoch, coalesce(closure_status, CASE WHEN closed!=0 THEN 'CLOSED' ELSE 'OPEN' END), admission_fence_generation FROM projects WHERE filesystem_identity=?1 OR id=?1;");
        Bind(q.value, 1, fsId);
        int rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ProjectRecord{Text(q.value, 0), Text(q.value, 1), Text(q.value, 2), ReadDraft(Text(q.value, 3)),
            sqlite3_column_int(q.value, 4) != 0, sqlite3_column_int(q.value, 5), Text(q.value, 6), Text(q.value, 7), Text(q.value, 8),
            static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 9)), Text(q.value, 10),
            static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 11))};
    }
    bool Storage::HasAnyProjects()
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT count(*) FROM projects;");
        int rc = sqlite3_step(q.value);
        Check(rc, db_);
        return sqlite3_column_int(q.value, 0) > 0;
    }
    std::vector<ProjectRecord> Storage::RecentProjects(size_t limit)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT id, display_name, canonical_path, draft, closed, version, coalesce(last_opened_at, ''), coalesce(filesystem_identity, ''), domain_id, "
                         "approved_epoch, coalesce(closure_status, CASE WHEN closed!=0 THEN 'CLOSED' ELSE 'OPEN' END), admission_fence_generation "
                         "FROM projects "
                         "ORDER BY (CASE WHEN last_opened_at IS NOT NULL AND last_opened_at != '' THEN 0 ELSE 1 END), "
                         "last_opened_at DESC, id ASC LIMIT ?1;");
        sqlite3_bind_int(q.value, 1, static_cast<int>(limit));
        std::vector<ProjectRecord> result;
        while (sqlite3_step(q.value) == SQLITE_ROW)
        {
            result.push_back({
                Text(q.value, 0),
                Text(q.value, 1),
                Text(q.value, 2),
                ReadDraft(Text(q.value, 3)),
                sqlite3_column_int(q.value, 4) != 0,
                sqlite3_column_int(q.value, 5),
                Text(q.value, 6),
                Text(q.value, 7), Text(q.value, 8),
                static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 9)),
                Text(q.value, 10),
                static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 11))
            });
        }
        return result;
    }
    namespace
    {
        std::string EscapeLike(std::string const& s)
        {
            std::string escaped;
            escaped.reserve(s.size() * 2);
            for (char c : s)
            {
                if (c == '\\' || c == '%' || c == '_')
                {
                    escaped.push_back('\\');
                }
                escaped.push_back(c);
            }
            return escaped;
        }
    }

    CrossProjectRecentProjectsResult Storage::QueryRecentProjects(CrossProjectRecentProjectsQuery const& query)
    {
        std::lock_guard lock(mutex_);
        CrossProjectRecentProjectsResult result;
        try
        {
            if (query.pageSize < 1 || query.pageSize > 100 || query.offset > 1000000 || query.filterText.size() > 500)
                throw std::runtime_error("Recent-project query exceeds its bounds");

            std::string const pattern = "%" + EscapeLike(query.filterText) + "%";
            int const status = static_cast<int>(query.statusFilter);

            // 1. Total matching count across all pages
            Statement cnt(db_, "SELECT count(*) FROM projects "
                               "WHERE (?1 = '' OR (display_name LIKE ?2 ESCAPE '\\' OR canonical_path LIKE ?2 ESCAPE '\\')) "
                               "  AND (?3 = 0 OR (?3 = 1 AND closed = 0) OR (?3 = 2 AND closed != 0));");
            Bind(cnt.value, 1, query.filterText);
            Bind(cnt.value, 2, pattern);
            sqlite3_bind_int(cnt.value, 3, status);
            int rc = sqlite3_step(cnt.value);
            Check(rc, db_);
            result.totalMatching = static_cast<size_t>(sqlite3_column_int64(cnt.value, 0));

            // 2. Data query with deterministic ordering and bounded pagination
            Statement q(db_, "SELECT id, display_name, canonical_path, draft, closed, version, "
                             "coalesce(last_opened_at, ''), coalesce(filesystem_identity, ''), domain_id, "
                             "approved_epoch, coalesce(closure_status, CASE WHEN closed!=0 THEN 'CLOSED' ELSE 'OPEN' END), admission_fence_generation "
                             "FROM projects "
                             "WHERE (?1 = '' OR (display_name LIKE ?2 ESCAPE '\\' OR canonical_path LIKE ?2 ESCAPE '\\')) "
                             "  AND (?3 = 0 OR (?3 = 1 AND closed = 0) OR (?3 = 2 AND closed != 0)) "
                             "ORDER BY (CASE WHEN last_opened_at IS NOT NULL AND last_opened_at != '' THEN 0 ELSE 1 END), "
                             "last_opened_at DESC, id ASC LIMIT ?4 OFFSET ?5;");
            Bind(q.value, 1, query.filterText);
            Bind(q.value, 2, pattern);
            sqlite3_bind_int(q.value, 3, status);
            sqlite3_bind_int(q.value, 4, static_cast<int>(query.pageSize + 1));
            sqlite3_bind_int(q.value, 5, static_cast<int>(query.offset));

            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                result.items.push_back({
                    Text(q.value, 0),
                    Text(q.value, 1),
                    Text(q.value, 2),
                    ReadDraft(Text(q.value, 3)),
                    sqlite3_column_int(q.value, 4) != 0,
                    sqlite3_column_int(q.value, 5),
                    Text(q.value, 6),
                    Text(q.value, 7), Text(q.value, 8),
                    static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 9)),
                    Text(q.value, 10),
                    static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 11))
                });
            }
            Check(rc, db_);
            result.hasMore = result.items.size() > query.pageSize;
            if (result.hasMore) result.items.pop_back();
            result.isComplete = true;
        }
        catch (std::exception const& e)
        {
            result.isComplete = false;
            result.errorMessage = e.what();
        }
        return result;
    }
    std::optional<ProjectRecord> Storage::ProjectByDomainId(std::string const& id)
    {
        std::string key;
        {
            std::lock_guard lock(mutex_);
            Statement q(db_, "SELECT id FROM projects WHERE domain_id=?1;");
            Bind(q.value, 1, id);
            int rc = sqlite3_step(q.value); Check(rc, db_);
            if (rc == SQLITE_DONE) return std::nullopt;
            key = Text(q.value, 0);
        }
        return Project(key);
    }

    SelectionReceipt Storage::CommitSelection(SelectionCommit const& c)
    {
        std::lock_guard lock(mutex_);
        if (!IsUuid(c.operationId) || !IsUuid(c.proposedId) || c.requestBytes.size() > 262144)
            throw std::runtime_error("Invalid selection identity or payload bound");
        auto read = [&](std::string const& key) -> ProjectRecord
        {
            Statement q(db_, "SELECT id,display_name,canonical_path,draft,closed,version,coalesce(last_opened_at,''),filesystem_identity,domain_id,"
                             "approved_epoch,coalesce(closure_status,CASE WHEN closed!=0 THEN 'CLOSED' ELSE 'OPEN' END),admission_fence_generation FROM projects WHERE id=?1;");
            Bind(q.value, 1, key);
            if (sqlite3_step(q.value) != SQLITE_ROW) throw std::runtime_error("Project record unavailable");
            return {Text(q.value,0),Text(q.value,1),Text(q.value,2),ReadDraft(Text(q.value,3)),sqlite3_column_int(q.value,4)!=0,
                sqlite3_column_int(q.value,5),Text(q.value,6),Text(q.value,7),Text(q.value,8),
                static_cast<std::uint64_t>(sqlite3_column_int64(q.value,9)),Text(q.value,10),
                static_cast<std::uint64_t>(sqlite3_column_int64(q.value,11))};
        };
        Exec("BEGIN IMMEDIATE;");
        try
        {
            {
                Statement receipt(db_, "SELECT request_bytes,project_id,transferred FROM selection_receipts WHERE operation_id=?1;");
                Bind(receipt.value,1,c.operationId);
                int rc = sqlite3_step(receipt.value); Check(rc,db_);
                if (rc == SQLITE_ROW)
                {
                    if (ReadDraft(Text(receipt.value,0)) != c.requestBytes) throw std::runtime_error("Selection identity reused with changed input");
                    SelectionReceipt result; result.project = read(Text(receipt.value,1));
                    if(result.project.filesystemIdentity!=c.filesystemIdentity)
                        throw std::runtime_error("Selection receipt refers to a different folder identity");
                    result.duplicate = true; result.transferred = sqlite3_column_int(receipt.value,2)!=0;
                    Exec("COMMIT;"); return result;
                }
            }
            std::string key;
            {
                Statement find(db_, "SELECT id FROM projects WHERE filesystem_identity=?1;");
                Bind(find.value,1,c.filesystemIdentity);
                int rc = sqlite3_step(find.value); Check(rc,db_);
                if (rc == SQLITE_ROW) key=Text(find.value,0);
            }
            if (!c.expectedProject.empty() && key != c.expectedProject)
                throw std::runtime_error("Folder identity differs; original project history is preserved. Use Locate folder");
            ProjectRecord project;
            if (!key.empty())
            {
                project=read(key);
                if (c.expectedVersion >= 0 && project.version != c.expectedVersion)
                    throw std::runtime_error("Project changed during selection; select it again");
            }
            else { key=c.proposedId; project={key,c.name,c.path,"",false,0,"",c.filesystemIdentity,c.proposedId}; }
            std::string prebind;
            {
                Statement q(db_, "SELECT prebinding_draft FROM ui_state WHERE singleton=1;");
                int rc=sqlite3_step(q.value); Check(rc,db_);
                if(rc==SQLITE_ROW) prebind=ReadDraft(Text(q.value,0));
            }
            if (savedDraftRevision_ != requestedDraftRevision_.load()) throw std::runtime_error("Selector draft save is not confirmed");
            bool pending=false;
            {
                Statement q(db_, "SELECT 1 FROM pending_submissions WHERE project_id=?1;"); Bind(q.value,1,key);
                int rc=sqlite3_step(q.value); Check(rc,db_); pending=rc==SQLITE_ROW;
            }
            SelectionReceipt result; result.project=project; result.pending=pending; result.selectorDraft=prebind;
            if (!project.closed && !prebind.empty() && (pending || !project.draft.empty()) && c.draftChoice==DraftChoice::Automatic)
            { result.collision=true; Exec("ROLLBACK;"); return result; }
            if (c.draftChoice==DraftChoice::UseSelector &&
                (project.closed || pending || prebind!=c.expectedSelectorDraft || project.draft!=c.expectedTargetDraft))
                throw std::runtime_error("Drafts changed or target is locked; both drafts were preserved");
            bool transfer=!project.closed && !prebind.empty() && c.draftChoice!=DraftChoice::KeepProject && !pending;
            {
                Statement q(db_, "INSERT INTO projects(id,display_name,canonical_path,draft,closed,version,last_opened_at,filesystem_identity,domain_id) VALUES(?1,?2,?3,?4,0,0,strftime('%Y-%m-%dT%H:%M:%fZ','now'),?5,?6) ON CONFLICT(id) DO UPDATE SET display_name=excluded.display_name,canonical_path=excluded.canonical_path,draft=excluded.draft,version=projects.version+1,last_opened_at=excluded.last_opened_at;");
                Bind(q.value,1,key);Bind(q.value,2,c.name);Bind(q.value,3,c.path);
                Bind(q.value,4,ProtectDraft(transfer?prebind:project.draft));Bind(q.value,5,c.filesystemIdentity);Bind(q.value,6,project.domainId);
                Check(sqlite3_step(q.value),db_);
            }
            {
                Statement q(db_, "INSERT INTO ui_state(singleton,last_project,prebinding_draft) VALUES(1,?1,?2) ON CONFLICT(singleton) DO UPDATE SET last_project=excluded.last_project,prebinding_draft=excluded.prebinding_draft;");
                result.selectorDraft=transfer?(c.draftChoice==DraftChoice::UseSelector?project.draft:""):prebind;
                Bind(q.value,1,key);Bind(q.value,2,ProtectDraft(result.selectorDraft));Check(sqlite3_step(q.value),db_);
            }
            {
                Statement q(db_, "INSERT INTO selection_receipts(operation_id,request_bytes,project_id,transferred) VALUES(?1,?2,?3,?4);");
                Bind(q.value,1,c.operationId);Bind(q.value,2,ProtectDraft(c.requestBytes));Bind(q.value,3,key);sqlite3_bind_int(q.value,4,transfer?1:0);Check(sqlite3_step(q.value),db_);
                Statement e(db_, "INSERT INTO selection_events(operation_id,owner,event_type,project_id) VALUES(?1,'PROJECT_SERVICE','ProjectSelected',?2);");
                Bind(e.value,1,c.operationId);Bind(e.value,2,key);Check(sqlite3_step(e.value),db_);
            }
            if (!c.creationOperation.empty())
            {
                Statement q(db_, "UPDATE directory_operations SET state='BOUND',error_message='',updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE operation_id=?1 AND observed_identity=?2 AND state IN ('CREATED','BOUND');");
                Bind(q.value,1,c.creationOperation);Bind(q.value,2,c.filesystemIdentity);Check(sqlite3_step(q.value),db_);
                if(sqlite3_changes(db_)!=1) throw std::runtime_error("Creation observation no longer matches binding");
            }
            result.project=read(key); result.transferred=transfer;
            Exec("COMMIT;");
            return result;
        }
        catch (...)
        {
            // Checked cleanup: assume nothing about the physical transaction state. A
            // rollback that cannot be proven leaves the connection quarantined (R02),
            // so a later write refuses instead of silently joining the unresolved
            // transaction and vanishing with it.
            RollbackAfterFailure_locked();
            throw;
        }
    }

    // ----------------------------------------------------------------------
    // Gate I1: durable delivery
    // ----------------------------------------------------------------------

    namespace
    {
        // Joins with a separator SQLite can split on. Recipients and event ids
        // are both `^[A-Za-z0-9._:-]+$`-safe in practice but this is not relied
        // on: a value containing the separator is refused at insert time by
        // delivery::Validate for recipients, and event ids are Uuids.
        std::string JoinValues(std::vector<std::string> const& values)
        {
            std::string joined;
            for (std::size_t i = 0; i < values.size(); ++i)
            {
                if (i) joined.push_back('\n');
                joined.append(values[i]);
            }
            return joined;
        }

        std::vector<std::string> SplitValues(std::string const& joined)
        {
            std::vector<std::string> values;
            if (joined.empty()) return values;
            std::size_t start = 0;
            for (;;)
            {
                auto const at = joined.find('\n', start);
                if (at == std::string::npos) { values.push_back(joined.substr(start)); break; }
                values.push_back(joined.substr(start, at - start));
                start = at + 1;
            }
            return values;
        }
    }

    delivery::CommandReceipt Storage::CommitCommand(CommandCommit const& command)
    {
        using namespace mayasaba::delivery;

        std::lock_guard lock(mutex_);

        // Admission before any statement is prepared, per AGENTS.md §11. A
        // quarantined or over-capacity store refuses here rather than midway
        // through the transaction.
        AdmitWrite_locked();

        auto nowReceipt = [&](ResultKind kind) -> CommandReceipt
        {
            CommandReceipt receipt;
            receipt.receiptId = NewUuid();
            receipt.commandId = command.commandId;
            receipt.operationId = command.operationId;
            receipt.resultKind = kind;
            receipt.owner = command.owner;
            receipt.recordedAtUtc = command.recordedAtUtc;
            receipt.physicalOutcome = command.physicalOutcome;
            return receipt;
        };

        auto insertReceipt = [&](CommandReceipt const& receipt, std::string const& requestDigest)
        {
            Statement q(db_, "INSERT INTO command_receipts(receipt_id,command_id,operation_id,request_bytes,request_digest,"
                             "result_kind,owner,result_record_id,result_record_version,event_ids,error_code,error_message,"
                             "retry_kind,source_owner,original_receipt_id,original_receipt_digest,physical_outcome,recorded_at_utc) "
                             "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18);");
            Bind(q.value, 1, receipt.receiptId);
            Bind(q.value, 2, receipt.commandId);
            Bind(q.value, 3, receipt.operationId);
            Bind(q.value, 4, ProtectDraft(command.canonicalRequestBytes));
            Bind(q.value, 5, requestDigest);
            Bind(q.value, 6, ResultKindText(receipt.resultKind));
            Bind(q.value, 7, receipt.owner);
            Bind(q.value, 8, receipt.resultRecordId);
            Bind(q.value, 9, receipt.resultRecordVersion);
            Bind(q.value, 10, JoinValues(receipt.eventIds));
            Bind(q.value, 11, receipt.errorCode);
            Bind(q.value, 12, receipt.errorMessage);
            Bind(q.value, 13, RetryKindText(receipt.retryKind));
            Bind(q.value, 14, receipt.sourceOwner);
            Bind(q.value, 15, receipt.originalReceiptId);
            Bind(q.value, 16, receipt.originalReceiptDigest);
            Bind(q.value, 17, receipt.physicalOutcome);
            Bind(q.value, 18, receipt.recordedAtUtc);
            Check(sqlite3_step(q.value), db_);
        };

        // The digest is computed before the transaction opens so a hash failure
        // cannot leave a half-written command. An unavailable digest fails closed:
        // without it the idempotency comparison has no basis.
        auto const requestDigest = Sha256Hex(command.canonicalRequestBytes);
        if (!requestDigest.has_value())
            throw std::runtime_error("Command identity digest unavailable; the command was not recorded");

        Exec("BEGIN IMMEDIATE;");
        try
        {
            // C09 step 4. The comparison is on canonical bytes, never on a
            // parsed value, so a re-spelling is a duplicate and a different
            // command under the same id is a conflict.
            {
                Statement prior(db_, "SELECT receipt_id,request_bytes,result_kind,owner,result_record_id,"
                                     "result_record_version,event_ids,error_code,error_message,retry_kind,"
                                     "source_owner,original_receipt_id,original_receipt_digest,physical_outcome,"
                                     "recorded_at_utc FROM command_receipts WHERE operation_id=?1 "
                                     "ORDER BY rowid ASC LIMIT 1;");
                Bind(prior.value, 1, command.operationId);
                int const rc = sqlite3_step(prior.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW)
                {
                    std::string const priorBytes = ReadDraft(Text(prior.value, 1));
                    auto const decision = DecideIdempotency(priorBytes, command.canonicalRequestBytes);

                    if (decision == IdempotencyDecision::Conflict)
                    {
                        // Different bytes under one identity. Refused, and the
                        // original receipt is left exactly as it was.
                        auto receipt = nowReceipt(ResultKind::Refused);
                        receipt.errorCode = "IDEMPOTENCY_CONFLICT";
                        receipt.errorMessage = "This operation identity was already used with different input; "
                                               "the original receipt is unchanged.";
                        receipt.retryKind = RetryKind::AfterUserAction;
                        receipt.sourceOwner = command.owner;
                        // A refusal is a known outcome: nothing was applied.
                        receipt.physicalOutcome = "NOT_STARTED";
                        insertReceipt(receipt, *requestDigest);
                        Exec("COMMIT;");
                        return receipt;
                    }

                    // A duplicate returns a linkage receipt naming the original,
                    // per C09 step 4. The original is NOT rewritten: a reader
                    // that followed the link must find what it read the first
                    // time.
                    auto receipt = nowReceipt(ResultKind::Duplicate);
                    receipt.originalReceiptId = Text(prior.value, 0);
                    receipt.originalReceiptDigest = priorBytes.empty()
                        ? std::string{}
                        : Sha256Hex(priorBytes).value_or(std::string{});
                    receipt.retryKind = RetryKind::Never;
                    // The duplicate's physical outcome is the original's, because
                    // that is the effect the caller is asking about.
                    receipt.physicalOutcome = Text(prior.value, 13);
                    insertReceipt(receipt, *requestDigest);
                    Exec("COMMIT;");
                    return receipt;
                }
            }

            // The owner's own write. A throw here rolls back everything,
            // including any envelope that had already been written.
            std::string resultRecordId;
            std::string resultRecordVersion;
            try
            {
                if (command.applyMutation)
                    command.applyMutation(resultRecordId, resultRecordVersion);
            }
            catch (std::exception const& e)
            {
                auto receipt = nowReceipt(ResultKind::Refused);
                receipt.errorCode = "PRECONDITION_FAILED";
                receipt.errorMessage = e.what();
                receipt.retryKind = RetryKind::AfterUserAction;
                receipt.sourceOwner = command.owner;
                receipt.physicalOutcome = "NOT_STARTED";
                insertReceipt(receipt, *requestDigest);
                Exec("COMMIT;");
                return receipt;
            }

            // C09 step 7: causal envelopes in the same transaction. Validated
            // here rather than at the caller so a malformed envelope cannot be
            // recorded beside a committed state change.
            for (auto const& envelope : command.envelopes)
            {
                auto const error = Validate(envelope);
                if (error != EnvelopeError::None)
                    throw std::runtime_error(std::string("Outbox envelope refused: ") + EnvelopeErrorText(error));

                Statement q(db_, "INSERT INTO outbox_envelopes(envelope_id,original_envelope_id,message_class,sender,"
                                 "recipients,project_id,approved_epoch,operation_id,effect_id,ordering_scope,sequence,"
                                 "correlation_id,payload_type,payload_digest,payload,managed_artifact_id,created_at_utc,"
                                 "ack_required) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18);");
                Bind(q.value, 1, envelope.envelopeId);
                Bind(q.value, 2, envelope.originalEnvelopeId);
                Bind(q.value, 3, envelope.messageClass);
                Bind(q.value, 4, envelope.sender);
                Bind(q.value, 5, JoinValues(envelope.recipients));
                Bind(q.value, 6, envelope.projectId);
                Bind(q.value, 7, envelope.approvedEpoch);
                Bind(q.value, 8, envelope.operationId);
                Bind(q.value, 9, envelope.effectId);
                Bind(q.value, 10, envelope.orderingScope);
                sqlite3_bind_int64(q.value, 11, static_cast<sqlite3_int64>(envelope.sequence));
                Bind(q.value, 12, envelope.correlationId);
                Bind(q.value, 13, envelope.payloadType);
                Bind(q.value, 14, envelope.payloadDigest);
                Bind(q.value, 15, envelope.payload);
                Bind(q.value, 16, envelope.managedArtifactId);
                Bind(q.value, 17, envelope.createdAtUtc);
                sqlite3_bind_int(q.value, 18, envelope.ackRequired ? 1 : 0);
                Check(sqlite3_step(q.value), db_);
            }

            auto receipt = nowReceipt(ResultKind::Committed);
            receipt.resultRecordId = resultRecordId;
            receipt.resultRecordVersion = resultRecordVersion;
            receipt.eventIds = command.eventIds;
            receipt.retryKind = RetryKind::Never;

            // Validate the receipt before persisting it: a COMMITTED receipt
            // without a record identity would be schema-invalid, and recording
            // one would put an unreadable row in the audit trail.
            auto const receiptError = Validate(receipt);
            if (receiptError != ReceiptError::None)
                throw std::runtime_error(std::string("Command receipt refused: ") + ReceiptErrorText(receiptError));

            insertReceipt(receipt, *requestDigest);
            Exec("COMMIT;");
            return receipt;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    bool Storage::AdmitInboxEnvelope(delivery::OutboxEnvelope const& envelope)
    {
        using namespace mayasaba::delivery;

        std::lock_guard lock(mutex_);
        AdmitWrite_locked();

        auto const error = Validate(envelope);
        if (error != EnvelopeError::None)
            throw std::runtime_error(std::string("Inbox envelope refused: ") + EnvelopeErrorText(error));

        Exec("BEGIN IMMEDIATE;");
        try
        {
            // Admission is durable before any receiver effect, which is what makes
            // at-least-once delivery safe to apply. A second admission of the same
            // id is a no-op: the sender is entitled to retry, and refusing the
            // retry would turn a lost ACK into a lost message.
            {
                Statement existing(db_, "SELECT 1 FROM inbox_envelopes WHERE envelope_id=?1;");
                Bind(existing.value, 1, envelope.envelopeId);
                int const rc = sqlite3_step(existing.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW) { Exec("COMMIT;"); return false; }
            }

            Statement q(db_, "INSERT INTO inbox_envelopes(envelope_id,message_class,sender,project_id,approved_epoch,"
                             "ordering_scope,sequence,payload_digest,payload,received_at_utc,admitted,applied) "
                             "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,1,0);");
            Bind(q.value, 1, envelope.envelopeId);
            Bind(q.value, 2, envelope.messageClass);
            Bind(q.value, 3, envelope.sender);
            Bind(q.value, 4, envelope.projectId);
            Bind(q.value, 5, envelope.approvedEpoch);
            Bind(q.value, 6, envelope.orderingScope);
            sqlite3_bind_int64(q.value, 7, static_cast<sqlite3_int64>(envelope.sequence));
            Bind(q.value, 8, envelope.payloadDigest);
            Bind(q.value, 9, envelope.payload);
            Bind(q.value, 10, envelope.createdAtUtc);
            Check(sqlite3_step(q.value), db_);

            Exec("COMMIT;");
            return true;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::optional<delivery::CommandReceipt> Storage::ReceiptForOperation(std::string const& operationId)
    {
        std::lock_guard lock(mutex_);

        Statement q(db_, "SELECT receipt_id,command_id,operation_id,result_kind,owner,result_record_id,"
                         "result_record_version,event_ids,error_code,error_message,retry_kind,source_owner,"
                         "original_receipt_id,original_receipt_digest,physical_outcome,recorded_at_utc "
                         "FROM command_receipts WHERE operation_id=?1 ORDER BY rowid ASC LIMIT 1;");
        Bind(q.value, 1, operationId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);

        delivery::CommandReceipt receipt;
        receipt.receiptId = Text(q.value, 0);
        receipt.commandId = Text(q.value, 1);
        receipt.operationId = Text(q.value, 2);
        receipt.resultKind = delivery::ParseResultKind(Text(q.value, 3)).value_or(delivery::ResultKind::Unknown);
        if (!delivery::ParseResultKind(Text(q.value, 3)).has_value()) receipt.resultKindUnreadable = true;
        receipt.owner = Text(q.value, 4);
        receipt.resultRecordId = Text(q.value, 5);
        receipt.resultRecordVersion = Text(q.value, 6);
        receipt.eventIds = SplitValues(Text(q.value, 7));
        receipt.errorCode = Text(q.value, 8);
        receipt.errorMessage = Text(q.value, 9);
        // Retry kind is parsed back from its registry spelling rather than
        // defaulted. A row this build cannot read leaves the policy unknown, and
        // the flag says so, because defaulting to NEVER would present an
        // unreadable policy as the strictest one and quietly forbid a retry the
        // recorded receipt might have allowed.
        if (auto const parsed = delivery::ParseRetryKind(Text(q.value, 10)); parsed.has_value())
            receipt.retryKind = *parsed;
        else
            receipt.retryKindUnreadable = true;
        receipt.sourceOwner = Text(q.value, 11);
        receipt.originalReceiptId = Text(q.value, 12);
        receipt.originalReceiptDigest = Text(q.value, 13);
        receipt.physicalOutcome = Text(q.value, 14);
        receipt.recordedAtUtc = Text(q.value, 15);
        return receipt;
    }

    std::vector<delivery::OutboxEnvelope> Storage::QueuedOutbox(std::string const& projectId, std::size_t limit)
    {
        std::lock_guard lock(mutex_);

        std::vector<delivery::OutboxEnvelope> queued;
        Statement q(db_, "SELECT envelope_id,original_envelope_id,message_class,sender,recipients,project_id,"
                         "approved_epoch,operation_id,effect_id,ordering_scope,sequence,correlation_id,payload_type,"
                         "payload_digest,payload,managed_artifact_id,created_at_utc,ack_required "
                         "FROM outbox_envelopes WHERE project_id=?1 AND dispatched=0 ORDER BY sequence LIMIT ?2;");
        Bind(q.value, 1, projectId);
        sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(limit));
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            delivery::OutboxEnvelope envelope;
            envelope.envelopeId = Text(q.value, 0);
            envelope.originalEnvelopeId = Text(q.value, 1);
            envelope.messageClass = Text(q.value, 2);
            envelope.sender = Text(q.value, 3);
            envelope.recipients = SplitValues(Text(q.value, 4));
            envelope.projectId = Text(q.value, 5);
            envelope.approvedEpoch = Text(q.value, 6);
            envelope.operationId = Text(q.value, 7);
            envelope.effectId = Text(q.value, 8);
            envelope.orderingScope = Text(q.value, 9);
            envelope.sequence = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 10));
            envelope.correlationId = Text(q.value, 11);
            envelope.payloadType = Text(q.value, 12);
            envelope.payloadDigest = Text(q.value, 13);
            envelope.payload = Text(q.value, 14);
            envelope.managedArtifactId = Text(q.value, 15);
            envelope.createdAtUtc = Text(q.value, 16);
            envelope.ackRequired = sqlite3_column_int(q.value, 17) != 0;
            queued.push_back(std::move(envelope));
        }
        Check(rc, db_);
        return queued;
    }

    bool Storage::MarkEnvelopeDispatched(std::string const& envelopeId)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();

        Statement q(db_, "UPDATE outbox_envelopes SET dispatched=1 WHERE envelope_id=?1 AND dispatched=0;");
        Bind(q.value, 1, envelopeId);
        Check(sqlite3_step(q.value), db_);
        return sqlite3_changes(db_) == 1;
    }

    std::uint64_t Storage::LastDeliveredSequence(std::string const& orderingScope)
    {
        std::lock_guard lock(mutex_);

        Statement q(db_, "SELECT coalesce(max(sequence),0) FROM outbox_envelopes WHERE ordering_scope=?1 AND dispatched=1;");
        Bind(q.value, 1, orderingScope);
        int const rc = sqlite3_step(q.value);
        if (rc != SQLITE_ROW) { Check(rc, db_); return 0; }
        return static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
    }

    // ----------------------------------------------------------------------
    // Schema v6: MCF-v2 extended envelope, retry, ACK, dead-letter & replay
    //
    // Every rule about what an envelope or receipt may contain lives in
    // DeliveryContract; these methods store and sequence the durable facts. Each
    // mutation follows the storage protocol in AGENTS.md section 11: admission
    // before the first statement, BEGIN IMMEDIATE, a checked rollback that
    // quarantines an unproven transaction, and the quarantine explanation
    // translated at prepare, step and exec alike (Statement/Exec/Check do that).
    // ----------------------------------------------------------------------
    namespace
    {
        // One column list for every MCF outbox read, so the row mapping below is
        // the only place the order is written down.
        char const* const kMcfOutboxColumns =
            "envelope_id,original_envelope_id,message_class,sender,recipients,project_id,approved_epoch,"
            "operation_id,effect_id,ordering_scope,sequence,correlation_id,payload_type,payload_digest,payload,"
            "managed_artifact_id,created_at_utc,ack_required,retry_count,ack_state,superseded,next_retry_at_utc,"
            "last_error,updated_at_utc,session_id,contribution_id,context_digest";

        // A free helper cannot call Storage's private static Text(), so it reads
        // through the SQLite C API directly.
        std::string ColumnText(sqlite3_stmt* statement, int column)
        {
            auto const* ptr = sqlite3_column_text(statement, column);
            auto const length = sqlite3_column_bytes(statement, column);
            if (!ptr || length <= 0) return {};
            return { reinterpret_cast<char const*>(ptr), static_cast<std::size_t>(length) };
        }

        McfOutboxRecord ReadMcfOutboxRecord(sqlite3_stmt* q)
        {
            McfOutboxRecord record;
            auto& e = record.envelope;
            e.envelopeId = ColumnText(q, 0);
            e.originalEnvelopeId = ColumnText(q, 1);
            e.messageClass = ColumnText(q, 2);
            e.sender = ColumnText(q, 3);
            e.recipients = SplitValues(ColumnText(q, 4));
            e.projectId = ColumnText(q, 5);
            e.approvedEpoch = ColumnText(q, 6);
            e.operationId = ColumnText(q, 7);
            e.effectId = ColumnText(q, 8);
            e.orderingScope = ColumnText(q, 9);
            e.sequence = static_cast<std::uint64_t>(sqlite3_column_int64(q, 10));
            e.correlationId = ColumnText(q, 11);
            e.payloadType = ColumnText(q, 12);
            e.payloadDigest = ColumnText(q, 13);
            e.payload = ColumnText(q, 14);
            e.managedArtifactId = ColumnText(q, 15);
            e.createdAtUtc = ColumnText(q, 16);
            e.ackRequired = sqlite3_column_int(q, 17) != 0;
            record.retryCount = sqlite3_column_int(q, 18);
            record.ackState = ColumnText(q, 19);
            record.superseded = sqlite3_column_int(q, 20) != 0;
            record.nextRetryAtUtc = ColumnText(q, 21);
            record.lastError = ColumnText(q, 22);
            record.updatedAtUtc = ColumnText(q, 23);
            record.sessionId = ColumnText(q, 24);
            record.contributionId = ColumnText(q, 25);
            record.contextDigest = ColumnText(q, 26);
            return record;
        }

        McfInboxReceiptRecord ReadMcfInboxReceipt(sqlite3_stmt* q)
        {
            McfInboxReceiptRecord receipt;
            receipt.receiptId = ColumnText(q, 0);
            receipt.envelopeId = ColumnText(q, 1);
            receipt.projectId = ColumnText(q, 2);
            receipt.approvedEpoch = ColumnText(q, 3);
            receipt.sessionId = ColumnText(q, 4);
            receipt.contributionId = ColumnText(q, 5);
            receipt.contextDigest = ColumnText(q, 6);
            receipt.orderingScope = ColumnText(q, 7);
            receipt.sequence = static_cast<std::uint64_t>(sqlite3_column_int64(q, 8));
            receipt.payloadDigest = ColumnText(q, 9);
            receipt.ackState = ColumnText(q, 10);
            receipt.receivedAtUtc = ColumnText(q, 11);
            receipt.acknowledgedAtUtc = ColumnText(q, 12);
            return receipt;
        }

        McfDeadLetterRecord ReadMcfDeadLetter(sqlite3_stmt* q)
        {
            McfDeadLetterRecord dead;
            dead.deadLetterId = ColumnText(q, 0);
            dead.envelopeId = ColumnText(q, 1);
            dead.projectId = ColumnText(q, 2);
            dead.approvedEpoch = ColumnText(q, 3);
            dead.messageClass = ColumnText(q, 4);
            dead.operationId = ColumnText(q, 5);
            dead.effectId = ColumnText(q, 6);
            dead.sessionId = ColumnText(q, 7);
            dead.contributionId = ColumnText(q, 8);
            dead.contextDigest = ColumnText(q, 9);
            dead.retryCount = sqlite3_column_int(q, 10);
            dead.reason = ColumnText(q, 11);
            dead.replayedEnvelopeId = ColumnText(q, 12);
            dead.superseded = sqlite3_column_int(q, 13) != 0;
            dead.deadLetteredAtUtc = ColumnText(q, 14);
            dead.replayAuthorizationRef = ColumnText(q, 15);
            return dead;
        }

        // SQLite's own clock, used only when a caller supplies no timestamp. A
        // caller-supplied time is recorded verbatim so a replay records the
        // original moment rather than the moment of the replay.
        std::string CurrentUtcNow(sqlite3* db)
        {
            Statement clock(db, "SELECT strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            if (sqlite3_step(clock.value) != SQLITE_ROW) return {};
            return ColumnText(clock.value, 0);
        }

        // Retry ordering compares timestamps as text, which is only chronological
        // for the fixed-width canonical form. A supplied value that is not
        // canonical is refused rather than compared lexically and mis-ordered.
        std::string RequireTimestampOrNow(sqlite3* db, std::string const& supplied)
        {
            if (supplied.empty()) return CurrentUtcNow(db);
            if (!canonical::IsCanonicalUtcTimestamp(supplied))
                throw std::runtime_error("A UTC timestamp must be canonical (YYYY-MM-DDTHH:MM:SS.mmmZ)");
            return supplied;
        }

        bool IsRegisteredOutboxAckState(std::string_view state)
        {
            return state == "QUEUED" || state == "SENDING" || state == "RECEIVED" ||
                   state == "ACKNOWLEDGED" || state == "RETRY_WAIT" || state == "DEAD_LETTERED" ||
                   state == "EXPIRED_DISPOSABLE" || state == "BLOCKED";
        }

        // A terminal state is never overwritten: a late failure or acknowledgement
        // must not rewrite the recorded outcome of an envelope that already ended.
        bool IsTerminalOutboxAckState(std::string_view state)
        {
            return state == "ACKNOWLEDGED" || state == "DEAD_LETTERED" || state == "EXPIRED_DISPOSABLE";
        }

        // Records an outcome against the most recent attempt, or adds one when a
        // failure is reported without a preceding Begin. Free function: raw C API
        // only, because Check/Text are Storage members.
        void RecordOutboxAttemptOutcome(sqlite3* db, std::string const& envelopeId,
                                        std::string const& outcome, std::string const& errorMessage,
                                        std::string const& attemptedAtUtc)
        {
            {
                Statement update(db, "UPDATE outbox_attempts SET outcome=?2, error_message=?3 "
                                     "WHERE envelope_id=?1 AND attempt_number=(SELECT max(attempt_number) "
                                     "FROM outbox_attempts WHERE envelope_id=?1);");
                sqlite3_bind_text(update.value, 1, envelopeId.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(update.value, 2, outcome.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(update.value, 3, errorMessage.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(update.value) != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(db));
                if (sqlite3_changes(db) != 0) return;
            }
            Statement next(db, "SELECT coalesce(max(attempt_number),0)+1 FROM outbox_attempts WHERE envelope_id=?1;");
            sqlite3_bind_text(next.value, 1, envelopeId.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(next.value) != SQLITE_ROW) throw std::runtime_error(sqlite3_errmsg(db));
            int const attemptNumber = sqlite3_column_int(next.value, 0);

            std::string const attemptId = NewUuid();
            Statement insert(db, "INSERT INTO outbox_attempts(attempt_id,envelope_id,attempt_number,outcome,"
                                 "error_message,attempted_at_utc) VALUES(?1,?2,?3,?4,?5,?6);");
            sqlite3_bind_text(insert.value, 1, attemptId.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insert.value, 2, envelopeId.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(insert.value, 3, attemptNumber);
            sqlite3_bind_text(insert.value, 4, outcome.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insert.value, 5, errorMessage.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insert.value, 6, attemptedAtUtc.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(insert.value) != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(db));
        }

        // Bounds an untrusted value before it is written to the rejection log.
        std::string BoundedForAudit(std::string const& value, std::size_t limit = 256)
        {
            return value.size() <= limit ? value : value.substr(0, limit);
        }
    }

    delivery::CommandReceipt Storage::EnqueueMcfEnvelope(CommandCommit const& command, McfOutboxRecord const& record)
    {
        using namespace mayasaba::delivery;

        auto const envelopeError = Validate(record.envelope);
        if (envelopeError != EnvelopeError::None)
            throw std::runtime_error(std::string("MCF outbox envelope refused: ") + EnvelopeErrorText(envelopeError));
        if (record.retryCount < 0)
            throw std::runtime_error("MCF outbox retry count cannot be negative");
        // The retry time is compared as text when the queue is read, which is
        // only chronological for the canonical form.
        if (!record.nextRetryAtUtc.empty() && !canonical::IsCanonicalUtcTimestamp(record.nextRetryAtUtc))
            throw std::runtime_error("A UTC timestamp must be canonical (YYYY-MM-DDTHH:MM:SS.mmmZ)");
        std::string const ackState = record.ackState.empty() ? std::string("QUEUED") : record.ackState;
        if (!IsRegisteredOutboxAckState(ackState))
            throw std::runtime_error("MCF outbox acknowledgement state is not registered: " + ackState);

        // The outbox row and the receipt for the command that produced it are
        // written by one CommitCommand transaction (C09 steps 7-9), so a crash
        // can never leave an effect with no envelope or an envelope with no
        // receipt. The row is inserted from the mutation callback because the v6
        // bookkeeping columns are not part of the base envelope insert; the
        // caller's own mutation, if any, still runs first.
        CommandCommit commit = command;
        auto const ownerMutation = command.applyMutation;
        commit.applyMutation = [&](std::string& resultRecordId, std::string& resultRecordVersion)
        {
            if (ownerMutation) ownerMutation(resultRecordId, resultRecordVersion);

            auto const& e = record.envelope;
            std::string const updatedAt = record.updatedAtUtc.empty() ? command.recordedAtUtc : record.updatedAtUtc;
            Statement q(db_, "INSERT INTO outbox_envelopes(envelope_id,original_envelope_id,message_class,sender,"
                             "recipients,project_id,approved_epoch,operation_id,effect_id,ordering_scope,sequence,"
                             "correlation_id,payload_type,payload_digest,payload,managed_artifact_id,created_at_utc,"
                             "ack_required,dispatched,retry_count,ack_state,superseded,next_retry_at_utc,last_error,"
                             "updated_at_utc,session_id,contribution_id,context_digest) "
                             "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?28,?19,?20,?21,?22,?23,?24,?25,?26,?27);");
            Bind(q.value, 1, e.envelopeId);
            Bind(q.value, 2, e.originalEnvelopeId);
            Bind(q.value, 3, e.messageClass);
            Bind(q.value, 4, e.sender);
            Bind(q.value, 5, JoinValues(e.recipients));
            Bind(q.value, 6, e.projectId);
            Bind(q.value, 7, e.approvedEpoch);
            Bind(q.value, 8, e.operationId);
            Bind(q.value, 9, e.effectId);
            Bind(q.value, 10, e.orderingScope);
            sqlite3_bind_int64(q.value, 11, static_cast<sqlite3_int64>(e.sequence));
            Bind(q.value, 12, e.correlationId);
            Bind(q.value, 13, e.payloadType);
            Bind(q.value, 14, e.payloadDigest);
            Bind(q.value, 15, e.payload);
            Bind(q.value, 16, e.managedArtifactId);
            Bind(q.value, 17, e.createdAtUtc);
            sqlite3_bind_int(q.value, 18, e.ackRequired ? 1 : 0);
            // A row already handed to a receiver is not queued again, even when
            // the legacy dispatched flag, not the ack state, is what says so.
            sqlite3_bind_int(q.value, 28, (ackState == "ACKNOWLEDGED" || ackState == "RECEIVED") ? 1 : 0);
            sqlite3_bind_int(q.value, 19, record.retryCount);
            Bind(q.value, 20, ackState);
            sqlite3_bind_int(q.value, 21, record.superseded ? 1 : 0);
            Bind(q.value, 22, record.nextRetryAtUtc);
            Bind(q.value, 23, record.lastError);
            Bind(q.value, 24, updatedAt);
            Bind(q.value, 25, record.sessionId);
            Bind(q.value, 26, record.contributionId);
            Bind(q.value, 27, record.contextDigest);
            Check(sqlite3_step(q.value), db_);

            // With no owner mutation the envelope itself is the resulting record,
            // and a COMMITTED receipt requires a record identity and version.
            if (resultRecordId.empty())
            {
                resultRecordId = e.envelopeId;
                resultRecordVersion = std::to_string(e.sequence);
            }
        };
        return CommitCommand(commit);
    }

    std::optional<McfOutboxRecord> Storage::LoadMcfOutboxEnvelope(std::string const& envelopeId)
    {
        std::lock_guard lock(mutex_);
        std::string const sql = std::string("SELECT ") + kMcfOutboxColumns +
                               " FROM outbox_envelopes WHERE envelope_id=?1;";
        Statement q(db_, sql.c_str());
        Bind(q.value, 1, envelopeId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadMcfOutboxRecord(q.value);
    }

    std::vector<McfOutboxRecord> Storage::LoadDueMcfOutbox(std::string const& projectId, std::string const& nowUtc,
                                                           std::size_t limit)
    {
        std::lock_guard lock(mutex_);
        // An empty timestamp means "as of now", resolved by SQLite's own clock
        // rather than by comparing against the empty string, which would wrongly
        // exclude every row waiting for a retry.
        std::string const now = RequireTimestampOrNow(db_, nowUtc);
        // C09 B5 fairness: the priority lanes are served highest first, so a
        // bulk backlog cannot consume the whole limit and starve control
        // traffic. A scope is class-specific (B5 defines each ordering scope
        // per class), so within a scope this cannot reorder anything: the same
        // class still orders by sequence. Bounded round-robin within one class
        // needs a persisted rotation cursor and is not implemented here; strict
        // priority is what this query provides.
        std::string const sql = std::string("SELECT ") + kMcfOutboxColumns +
                                " FROM outbox_envelopes WHERE project_id=?1 AND superseded=0 AND dispatched=0 "
                                "AND ack_state IN ('QUEUED','RETRY_WAIT') "
                                "AND (next_retry_at_utc='' OR next_retry_at_utc<=?2) "
                                "ORDER BY CASE message_class "
                                "WHEN 'EMERGENCY_CONTROL' THEN 0 WHEN 'SYNCHRONIZATION' THEN 1 "
                                "WHEN 'TASK_CONTROL' THEN 2 WHEN 'RECOVERY' THEN 3 "
                                "WHEN 'COUNCIL' THEN 4 WHEN 'PROGRESS' THEN 5 "
                                "WHEN 'HEARTBEAT_DISPOSABLE' THEN 6 WHEN 'BULK' THEN 7 ELSE 8 END, "
                                "ordering_scope ASC, sequence ASC LIMIT ?3;";
        Statement q(db_, sql.c_str());
        Bind(q.value, 1, projectId);
        Bind(q.value, 2, now);
        sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(limit));

        std::vector<McfOutboxRecord> due;
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW) due.push_back(ReadMcfOutboxRecord(q.value));
        Check(rc, db_);
        return due;
    }

    bool Storage::BeginMcfOutboxAttempt(std::string const& envelopeId, std::string const& nowUtc)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        std::string const now = RequireTimestampOrNow(db_, nowUtc);

        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::string ackState;
            bool superseded = false;
            {
                Statement s(db_, "SELECT ack_state,superseded FROM outbox_envelopes WHERE envelope_id=?1;");
                Bind(s.value, 1, envelopeId);
                int const rc = sqlite3_step(s.value);
                Check(rc, db_);
                if (rc == SQLITE_DONE) { Exec("COMMIT;"); return false; }
                ackState = Text(s.value, 0);
                superseded = sqlite3_column_int(s.value, 1) != 0;
            }
            if (superseded || IsTerminalOutboxAckState(ackState))
            {
                Exec("COMMIT;");
                return false;
            }

            int attemptNumber = 1;
            {
                Statement n(db_, "SELECT coalesce(max(attempt_number),0)+1 FROM outbox_attempts WHERE envelope_id=?1;");
                Bind(n.value, 1, envelopeId);
                int const rc = sqlite3_step(n.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW) attemptNumber = sqlite3_column_int(n.value, 0);
            }
            {
                std::string const attemptId = NewUuid();
                Statement i(db_, "INSERT INTO outbox_attempts(attempt_id,envelope_id,attempt_number,outcome,"
                                 "error_message,attempted_at_utc) VALUES(?1,?2,?3,'SENDING','',?4);");
                Bind(i.value, 1, attemptId);
                Bind(i.value, 2, envelopeId);
                sqlite3_bind_int(i.value, 3, attemptNumber);
                Bind(i.value, 4, now);
                Check(sqlite3_step(i.value), db_);
            }
            {
                Statement u(db_, "UPDATE outbox_envelopes SET ack_state='SENDING', updated_at_utc=?2 "
                                 "WHERE envelope_id=?1;");
                Bind(u.value, 1, envelopeId);
                Bind(u.value, 2, now);
                Check(sqlite3_step(u.value), db_);
            }
            Exec("COMMIT;");
            return true;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    bool Storage::AcknowledgeMcfOutboxEnvelope(std::string const& envelopeId, std::string const& nowUtc)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        std::string const now = RequireTimestampOrNow(db_, nowUtc);

        Exec("BEGIN IMMEDIATE;");
        try
        {
            bool acknowledged = false;
            {
                Statement q(db_, "UPDATE outbox_envelopes SET ack_state='ACKNOWLEDGED', dispatched=1, "
                                 "next_retry_at_utc='', last_error='', updated_at_utc=?2 "
                                 "WHERE envelope_id=?1 AND superseded=0 "
                                 "AND ack_state IN ('QUEUED','SENDING','RETRY_WAIT','BLOCKED');");
                Bind(q.value, 1, envelopeId);
                Bind(q.value, 2, now);
                Check(sqlite3_step(q.value), db_);
                acknowledged = sqlite3_changes(db_) == 1;
            }
            if (acknowledged) RecordOutboxAttemptOutcome(db_, envelopeId, "ACKNOWLEDGED", "", now);
            Exec("COMMIT;");
            return acknowledged;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    bool Storage::RecordMcfOutboxFailure(std::string const& envelopeId, std::string const& outcome,
                                         std::string const& errorMessage, std::string const& nextRetryAtUtc,
                                         int maxRetries, std::string const& nowUtc)
    {
        if (outcome != "TIMEOUT" && outcome != "FAILED" && outcome != "DEAD_LETTERED" &&
            outcome != "EXPIRED_DISPOSABLE")
            throw std::runtime_error("MCF outbox attempt outcome is not registered: " + outcome);
        if (!nextRetryAtUtc.empty() && !canonical::IsCanonicalUtcTimestamp(nextRetryAtUtc))
            throw std::runtime_error("A UTC timestamp must be canonical (YYYY-MM-DDTHH:MM:SS.mmmZ)");

        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        std::string const now = RequireTimestampOrNow(db_, nowUtc);

        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::string ackState, projectId, approvedEpoch, messageClass, operationId, effectId;
            std::string sessionId, contributionId, contextDigest;
            int retryCount = 0;
            bool superseded = false;
            {
                Statement s(db_, "SELECT ack_state,retry_count,superseded,project_id,approved_epoch,message_class,"
                                 "operation_id,effect_id,session_id,contribution_id,context_digest "
                                 "FROM outbox_envelopes WHERE envelope_id=?1;");
                Bind(s.value, 1, envelopeId);
                int const rc = sqlite3_step(s.value);
                Check(rc, db_);
                if (rc == SQLITE_DONE) { Exec("COMMIT;"); return false; }
                ackState = Text(s.value, 0);
                retryCount = sqlite3_column_int(s.value, 1);
                superseded = sqlite3_column_int(s.value, 2) != 0;
                projectId = Text(s.value, 3);
                approvedEpoch = Text(s.value, 4);
                messageClass = Text(s.value, 5);
                operationId = Text(s.value, 6);
                effectId = Text(s.value, 7);
                sessionId = Text(s.value, 8);
                contributionId = Text(s.value, 9);
                contextDigest = Text(s.value, 10);
            }
            if (superseded || IsTerminalOutboxAckState(ackState))
            {
                Exec("COMMIT;");
                return false;
            }

            int const newRetryCount = retryCount + 1;
            RecordOutboxAttemptOutcome(db_, envelopeId, outcome, errorMessage, now);

            bool const forceExpire = outcome == "EXPIRED_DISPOSABLE";
            bool const forceDeadLetter = outcome == "DEAD_LETTERED";
            // A non-positive bound means no retry is permitted, so the first
            // failure is already the last one.
            bool const retriesExhausted = maxRetries <= 0 || newRetryCount >= maxRetries;

            if (forceExpire)
            {
                Statement u(db_, "UPDATE outbox_envelopes SET ack_state='EXPIRED_DISPOSABLE', retry_count=?2, "
                                 "last_error=?3, next_retry_at_utc='', updated_at_utc=?4 WHERE envelope_id=?1;");
                Bind(u.value, 1, envelopeId);
                sqlite3_bind_int(u.value, 2, newRetryCount);
                Bind(u.value, 3, errorMessage);
                Bind(u.value, 4, now);
                Check(sqlite3_step(u.value), db_);
            }
            else if (forceDeadLetter || retriesExhausted)
            {
                Statement u(db_, "UPDATE outbox_envelopes SET ack_state='DEAD_LETTERED', retry_count=?2, "
                                 "last_error=?3, next_retry_at_utc='', updated_at_utc=?4 WHERE envelope_id=?1;");
                Bind(u.value, 1, envelopeId);
                sqlite3_bind_int(u.value, 2, newRetryCount);
                Bind(u.value, 3, errorMessage);
                Bind(u.value, 4, now);
                Check(sqlite3_step(u.value), db_);

                bool alreadyDeadLettered = false;
                {
                    Statement d(db_, "SELECT 1 FROM dead_letters WHERE envelope_id=?1;");
                    Bind(d.value, 1, envelopeId);
                    int const rc = sqlite3_step(d.value);
                    Check(rc, db_);
                    alreadyDeadLettered = rc == SQLITE_ROW;
                }
                if (!alreadyDeadLettered)
                {
                    std::string const reason = errorMessage.empty() ? outcome : outcome + ": " + errorMessage;
                    Statement i(db_, "INSERT INTO dead_letters(dead_letter_id,envelope_id,project_id,approved_epoch,"
                                     "message_class,operation_id,effect_id,session_id,contribution_id,context_digest,"
                                     "retry_count,reason,replayed_envelope_id,superseded,dead_lettered_at_utc) "
                                     "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,'',0,?13);");
                    Bind(i.value, 1, NewUuid());
                    Bind(i.value, 2, envelopeId);
                    Bind(i.value, 3, projectId);
                    Bind(i.value, 4, approvedEpoch);
                    Bind(i.value, 5, messageClass);
                    Bind(i.value, 6, operationId);
                    Bind(i.value, 7, effectId);
                    Bind(i.value, 8, sessionId);
                    Bind(i.value, 9, contributionId);
                    Bind(i.value, 10, contextDigest);
                    sqlite3_bind_int(i.value, 11, newRetryCount);
                    Bind(i.value, 12, reason);
                    Bind(i.value, 13, now);
                    Check(sqlite3_step(i.value), db_);
                }
            }
            else
            {
                Statement u(db_, "UPDATE outbox_envelopes SET ack_state='RETRY_WAIT', retry_count=?2, "
                                 "next_retry_at_utc=?3, last_error=?4, updated_at_utc=?5 WHERE envelope_id=?1;");
                Bind(u.value, 1, envelopeId);
                sqlite3_bind_int(u.value, 2, newRetryCount);
                Bind(u.value, 3, nextRetryAtUtc);
                Bind(u.value, 4, errorMessage);
                Bind(u.value, 5, now);
                Check(sqlite3_step(u.value), db_);
            }
            Exec("COMMIT;");
            return true;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    bool Storage::ExpireDisposableMcfEnvelope(std::string const& envelopeId, std::string const& nowUtc,
                                              std::string const& createdBeforeUtc)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        std::string const now = RequireTimestampOrNow(db_, nowUtc);
        // The age bound is part of the decision this transaction commits, not a
        // check a caller may have made against a stale read: an unprovable
        // threshold fails closed rather than expiring on a guess.
        if (!canonical::IsCanonicalUtcTimestamp(createdBeforeUtc)) return false;

        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::string messageClass, ackState, createdAt;
            bool superseded = false;
            {
                Statement s(db_, "SELECT message_class,ack_state,superseded,created_at_utc FROM outbox_envelopes "
                                 "WHERE envelope_id=?1;");
                Bind(s.value, 1, envelopeId);
                int const rc = sqlite3_step(s.value);
                Check(rc, db_);
                if (rc == SQLITE_DONE) { Exec("COMMIT;"); return false; }
                messageClass = Text(s.value, 0);
                ackState = Text(s.value, 1);
                superseded = sqlite3_column_int(s.value, 2) != 0;
                createdAt = Text(s.value, 3);
            }
            // Only a disposable class may expire. Expiring a control message
            // because the caller asked would silently drop work, so the class is
            // checked here rather than trusted from the call site.
            //
            // The state is re-read inside this transaction, so an acknowledgement
            // or supersession that committed first is seen here and wins: exactly
            // one terminal disposition is ever written. A row still SENDING is
            // expirable (C08 permits it for declared heartbeat traffic); the
            // in-flight reply is then discarded by the dispatcher, which reports
            // that truthfully instead of claiming delivery.
            //
            // Both timestamps are canonical fixed-width UTC, so the text
            // comparison is chronological (the same argument the retry queue
            // relies on).
            if (superseded || IsTerminalOutboxAckState(ackState) || messageClass != "HEARTBEAT_DISPOSABLE" ||
                !canonical::IsCanonicalUtcTimestamp(createdAt) || createdAt > createdBeforeUtc)
            {
                Exec("COMMIT;");
                return false;
            }
            {
                Statement u(db_, "UPDATE outbox_envelopes SET ack_state='EXPIRED_DISPOSABLE', "
                                 "next_retry_at_utc='', updated_at_utc=?2 WHERE envelope_id=?1;");
                Bind(u.value, 1, envelopeId);
                Bind(u.value, 2, now);
                Check(sqlite3_step(u.value), db_);
            }
            RecordOutboxAttemptOutcome(db_, envelopeId, "EXPIRED_DISPOSABLE", "", now);
            Exec("COMMIT;");
            return true;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    McfSendingReconcileResult Storage::ReconcileMcfOutboxSending(std::string const& envelopeId,
                                                                 std::string const& nowUtc)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        std::string const now = RequireTimestampOrNow(db_, nowUtc);

        McfSendingReconcileResult result;
        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::string ackState, projectId, orderingScope, originalEnvelopeId, sessionId, contributionId;
            bool found = false;
            {
                Statement q(db_, "SELECT ack_state,project_id,ordering_scope,original_envelope_id,session_id,"
                                 "contribution_id FROM outbox_envelopes WHERE envelope_id=?1;");
                Bind(q.value, 1, envelopeId);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW)
                {
                    found = true;
                    ackState = Text(q.value, 0);
                    projectId = Text(q.value, 1);
                    orderingScope = Text(q.value, 2);
                    originalEnvelopeId = Text(q.value, 3);
                    sessionId = Text(q.value, 4);
                    contributionId = Text(q.value, 5);
                }
            }
            if (!found)
            {
                Exec("COMMIT;");
                result.outcome = McfSendingReconciliation::NotFound;
                result.reasonEn = "No outbound envelope exists with that identity.";
                return result;
            }
            if (ackState != "SENDING")
            {
                Exec("COMMIT;");
                result.outcome = McfSendingReconciliation::NotSending;
                result.ackState = ackState;
                result.reasonEn =
                    "The envelope is not awaiting a transport outcome (" + ackState + "); nothing was reconciled.";
                return result;
            }

            // The exact reply identity the interrupted attempt would have
            // written, derived the same way CompleteDelivery derives it. A
            // replay successor's scope is unique to its envelope; an ordinary
            // dispatch's is disambiguated by project, session and contribution,
            // which the reply copies from the outbound row.
            std::string const replyScope = originalEnvelopeId.empty()
                                               ? orderingScope + ":reply"
                                               : "replay-reply:" + envelopeId;
            bool replyAdmitted = false;
            {
                Statement q(db_, "SELECT 1 FROM inbox_receipts r JOIN inbox_envelopes i "
                                 "ON i.envelope_id=r.envelope_id "
                                 "WHERE r.ordering_scope=?1 AND r.project_id=?2 AND r.session_id=?3 "
                                 "AND r.contribution_id=?4 AND i.admitted=1 LIMIT 1;");
                Bind(q.value, 1, replyScope);
                Bind(q.value, 2, projectId);
                Bind(q.value, 3, sessionId);
                Bind(q.value, 4, contributionId);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                replyAdmitted = rc == SQLITE_ROW;
            }

            if (replyAdmitted)
            {
                Statement u(db_, "UPDATE outbox_envelopes SET ack_state='ACKNOWLEDGED', dispatched=1, "
                                 "next_retry_at_utc='', last_error='', updated_at_utc=?2 "
                                 "WHERE envelope_id=?1 AND ack_state='SENDING';");
                Bind(u.value, 1, envelopeId);
                Bind(u.value, 2, now);
                Check(sqlite3_step(u.value), db_);
                RecordOutboxAttemptOutcome(db_, envelopeId, "ACKNOWLEDGED", "", now);
                Exec("COMMIT;");
                result.outcome = McfSendingReconciliation::ReplyAdmitted;
                result.ackState = "ACKNOWLEDGED";
                result.reasonEn = "The reply was durably admitted; the outbound prompt is acknowledged.";
                return result;
            }

            // No reply evidence. The transport may or may not have run, so its
            // outcome is unknown and no retry is permitted: repetition is how
            // an unknown side effect becomes a duplicated one. BLOCKED is the
            // operational disposition that keeps the row visible and out of the
            // retry queue; a later explicit action with evidence may still
            // acknowledge or supersede it.
            std::string const unknown = "The delivery outcome is unknown after an interruption; "
                                        "the reply was not observed. Reconcile before retrying.";
            {
                Statement u(db_, "UPDATE outbox_envelopes SET ack_state='BLOCKED', last_error=?2, "
                                 "updated_at_utc=?3 WHERE envelope_id=?1 AND ack_state='SENDING';");
                Bind(u.value, 1, envelopeId);
                Bind(u.value, 2, unknown);
                Bind(u.value, 3, now);
                Check(sqlite3_step(u.value), db_);
            }
            RecordOutboxAttemptOutcome(db_, envelopeId, "UNKNOWN", unknown, now);
            Exec("COMMIT;");
            result.outcome = McfSendingReconciliation::Unresolved;
            result.ackState = "BLOCKED";
            result.reasonEn = unknown;
            return result;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::optional<McfOutboxRecord> Storage::ReplayDeadLetterMcfEnvelope(
        std::string const& deadLetterEnvelopeId, std::string const& newEnvelopeId,
        std::string const& currentApprovedEpoch, std::string const& authorizationRef,
        std::string const& nowUtc)
    {
        using namespace mayasaba::delivery;

        if (!canonical::IsCanonicalUuid(newEnvelopeId)) return std::nullopt;
        if (newEnvelopeId == deadLetterEnvelopeId) return std::nullopt;
        // A replay is never automatic: without the identity of the explicit
        // action that authorized it there is nothing to audit after a restart,
        // so the write is refused rather than recorded anonymously.
        if (authorizationRef.empty()) return std::nullopt;
        if (authorizationRef.size() > 512) return std::nullopt;

        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        std::string const now = RequireTimestampOrNow(db_, nowUtc);

        Exec("BEGIN IMMEDIATE;");
        try
        {
            McfDeadLetterRecord dead;
            bool found = false;
            {
                Statement q(db_, "SELECT dead_letter_id,envelope_id,project_id,approved_epoch,message_class,"
                                 "operation_id,effect_id,session_id,contribution_id,context_digest,retry_count,"
                                 "reason,replayed_envelope_id,superseded,dead_lettered_at_utc,"
                                 "replay_authorization_ref "
                                 "FROM dead_letters WHERE envelope_id=?1;");
                Bind(q.value, 1, deadLetterEnvelopeId);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW) { dead = ReadMcfDeadLetter(q.value); found = true; }
            }
            // A dead letter is replayed at most once. A second replay would fork
            // the delivery into two successors that both claim to be the replay.
            if (!found || !dead.replayedEnvelopeId.empty() ||
                dead.approvedEpoch != currentApprovedEpoch)
            {
                Exec("COMMIT;");
                return std::nullopt;
            }
            // The supplied epoch is a claim; when the project record exists it is
            // checked against the authoritative value instead of trusted.
            {
                Statement p(db_, "SELECT approved_epoch FROM projects WHERE id=?1;");
                Bind(p.value, 1, dead.projectId);
                int const rc = sqlite3_step(p.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW)
                {
                    std::string const stored = std::to_string(sqlite3_column_int64(p.value, 0));
                    if (stored != currentApprovedEpoch) { Exec("COMMIT;"); return std::nullopt; }
                }
            }
            {
                Statement used(db_, "SELECT 1 FROM outbox_envelopes WHERE envelope_id=?1;");
                Bind(used.value, 1, newEnvelopeId);
                int const rc = sqlite3_step(used.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW) { Exec("COMMIT;"); return std::nullopt; }
            }

            McfOutboxRecord original;
            bool haveOriginal = false;
            {
                std::string const sql = std::string("SELECT ") + kMcfOutboxColumns +
                                       " FROM outbox_envelopes WHERE envelope_id=?1;";
                Statement q(db_, sql.c_str());
                Bind(q.value, 1, deadLetterEnvelopeId);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW) { original = ReadMcfOutboxRecord(q.value); haveOriginal = true; }
            }
            if (!haveOriginal) { Exec("COMMIT;"); return std::nullopt; }

            std::uint64_t newSequence = 1;
            {
                Statement s(db_, "SELECT coalesce(max(sequence),0)+1 FROM outbox_envelopes WHERE ordering_scope=?1;");
                Bind(s.value, 1, original.envelope.orderingScope);
                int const rc = sqlite3_step(s.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW) newSequence = static_cast<std::uint64_t>(sqlite3_column_int64(s.value, 0));
            }
            std::string const createdAt = canonical::IsCanonicalUtcTimestamp(now)
                                              ? now
                                              : original.envelope.createdAtUtc;

            McfOutboxRecord replay = original;
            replay.envelope.envelopeId = newEnvelopeId;
            replay.envelope.originalEnvelopeId = deadLetterEnvelopeId;
            replay.envelope.sequence = newSequence;
            replay.envelope.approvedEpoch = currentApprovedEpoch;
            replay.envelope.createdAtUtc = createdAt;
            replay.retryCount = 0;
            replay.ackState = "QUEUED";
            replay.superseded = false;
            replay.nextRetryAtUtc.clear();
            replay.lastError.clear();
            replay.updatedAtUtc = createdAt;

            auto const error = Validate(replay.envelope);
            if (error != EnvelopeError::None) { Exec("COMMIT;"); return std::nullopt; }

            auto const& e = replay.envelope;
            Statement q(db_, "INSERT INTO outbox_envelopes(envelope_id,original_envelope_id,message_class,sender,"
                             "recipients,project_id,approved_epoch,operation_id,effect_id,ordering_scope,sequence,"
                             "correlation_id,payload_type,payload_digest,payload,managed_artifact_id,created_at_utc,"
                             "ack_required,dispatched,retry_count,ack_state,superseded,next_retry_at_utc,last_error,"
                             "updated_at_utc,session_id,contribution_id,context_digest) "
                             "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,0,0,'QUEUED',0,'','',?19,?20,?21,?22);");
            Bind(q.value, 1, e.envelopeId);
            Bind(q.value, 2, e.originalEnvelopeId);
            Bind(q.value, 3, e.messageClass);
            Bind(q.value, 4, e.sender);
            Bind(q.value, 5, JoinValues(e.recipients));
            Bind(q.value, 6, e.projectId);
            Bind(q.value, 7, e.approvedEpoch);
            Bind(q.value, 8, e.operationId);
            Bind(q.value, 9, e.effectId);
            Bind(q.value, 10, e.orderingScope);
            sqlite3_bind_int64(q.value, 11, static_cast<sqlite3_int64>(e.sequence));
            Bind(q.value, 12, e.correlationId);
            Bind(q.value, 13, e.payloadType);
            Bind(q.value, 14, e.payloadDigest);
            Bind(q.value, 15, e.payload);
            Bind(q.value, 16, e.managedArtifactId);
            Bind(q.value, 17, e.createdAtUtc);
            sqlite3_bind_int(q.value, 18, e.ackRequired ? 1 : 0);
            Bind(q.value, 19, createdAt);
            Bind(q.value, 20, replay.sessionId);
            Bind(q.value, 21, replay.contributionId);
            Bind(q.value, 22, replay.contextDigest);
            Check(sqlite3_step(q.value), db_);

            {
                // The successor link and the authorization that produced it are
                // written together: a link without its authorization is an
                // unauditable replay, and a crash between two writes could
                // leave exactly that.
                Statement m(db_, "UPDATE dead_letters SET replayed_envelope_id=?2, "
                                 "replay_authorization_ref=?3 WHERE envelope_id=?1;");
                Bind(m.value, 1, deadLetterEnvelopeId);
                Bind(m.value, 2, newEnvelopeId);
                Bind(m.value, 3, authorizationRef);
                Check(sqlite3_step(m.value), db_);
            }
            Exec("COMMIT;");
            return replay;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::vector<McfOutboxAttemptRecord> Storage::LoadMcfOutboxAttempts(std::string const& envelopeId)
    {
        std::lock_guard lock(mutex_);
        std::vector<McfOutboxAttemptRecord> attempts;
        Statement q(db_, "SELECT attempt_id,envelope_id,attempt_number,outcome,error_message,attempted_at_utc "
                         "FROM outbox_attempts WHERE envelope_id=?1 ORDER BY attempt_number ASC;");
        Bind(q.value, 1, envelopeId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            McfOutboxAttemptRecord attempt;
            attempt.attemptId = Text(q.value, 0);
            attempt.envelopeId = Text(q.value, 1);
            attempt.attemptNumber = sqlite3_column_int(q.value, 2);
            attempt.outcome = Text(q.value, 3);
            attempt.errorMessage = Text(q.value, 4);
            attempt.attemptedAtUtc = Text(q.value, 5);
            attempts.push_back(std::move(attempt));
        }
        Check(rc, db_);
        return attempts;
    }

    std::vector<McfDeadLetterRecord> Storage::LoadMcfDeadLetters(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<McfDeadLetterRecord> dead;
        Statement q(db_, "SELECT dead_letter_id,envelope_id,project_id,approved_epoch,message_class,operation_id,"
                         "effect_id,session_id,contribution_id,context_digest,retry_count,reason,"
                         "replayed_envelope_id,superseded,dead_lettered_at_utc,replay_authorization_ref "
                         "FROM dead_letters "
                         "WHERE project_id=?1 ORDER BY dead_lettered_at_utc ASC, envelope_id ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW) dead.push_back(ReadMcfDeadLetter(q.value));
        Check(rc, db_);
        return dead;
    }

    std::optional<McfInboxReceiptRecord> Storage::LoadMcfInboxReceipt(std::string const& envelopeId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT receipt_id,envelope_id,project_id,approved_epoch,session_id,contribution_id,"
                         "context_digest,ordering_scope,sequence,payload_digest,ack_state,received_at_utc,"
                         "acknowledged_at_utc FROM inbox_receipts WHERE envelope_id=?1;");
        Bind(q.value, 1, envelopeId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadMcfInboxReceipt(q.value);
    }

    McfInboundResult Storage::AdmitMcfInboxEnvelope(McfOutboxRecord const& incoming,
                                                    McfInboundExpectation const& expected,
                                                    std::string const& nowUtc)
    {
        using namespace mayasaba::delivery;

        std::lock_guard lock(mutex_);
        AdmitWrite_locked();

        auto const& env = incoming.envelope;
        std::string const now = RequireTimestampOrNow(db_, nowUtc);

        McfInboundResult result;
        // A refusal is a durable fact too, so it is recorded in its own table and
        // the reason is returned even when that record cannot be written. The
        // rejection log is deliberately not inbox_envelopes: that table's
        // ordering key must never be occupied by traffic that was refused.
        auto reject = [&](std::string code, std::string reason, bool conflict = false) -> McfInboundResult
        {
            result = McfInboundResult{};
            result.conflict = conflict;
            result.rejectionCode = std::move(code);
            result.reasonEn = std::move(reason);
            try
            {
                Exec("BEGIN IMMEDIATE;");
                Statement q(db_, "INSERT INTO mcf_inbox_rejections(rejection_id,envelope_id,project_id,"
                                 "approved_epoch,code,reason_en,rejected_at_utc) VALUES(?1,?2,?3,?4,?5,?6,?7);");
                Bind(q.value, 1, NewUuid());
                Bind(q.value, 2, BoundedForAudit(env.envelopeId));
                Bind(q.value, 3, BoundedForAudit(env.projectId));
                Bind(q.value, 4, BoundedForAudit(env.approvedEpoch));
                Bind(q.value, 5, result.rejectionCode);
                Bind(q.value, 6, result.reasonEn);
                Bind(q.value, 7, now);
                Check(sqlite3_step(q.value), db_);
                Exec("COMMIT;");
            }
            catch (std::exception const& error)
            {
                RollbackAfterFailure_locked();
                result.reasonEn += std::string(" The refusal could not be recorded: ") + error.what();
            }
            return result;
        };

        auto const envelopeError = Validate(env);
        if (envelopeError != EnvelopeError::None)
            return reject(EnvelopeErrorText(envelopeError),
                          std::string("The envelope was refused: ") + EnvelopeErrorText(envelopeError) + ".");
        if (!expected.projectId.empty() && env.projectId != expected.projectId)
            return reject("CROSS_PROJECT", "The envelope names a different project than the receiving scope.");
        if (!expected.approvedEpoch.empty() && env.approvedEpoch != expected.approvedEpoch)
            return reject("EPOCH_MISMATCH", "The envelope was produced under a different approved epoch.");
        if (expected.requireSessionMatch && incoming.sessionId != expected.sessionId)
            return reject("SESSION_MISMATCH", "The envelope names a different agent session.");
        if (expected.requireContributionMatch && incoming.contributionId != expected.contributionId)
            return reject("CONTRIBUTION_MISMATCH", "The envelope names a different contribution.");
        if (expected.requireContextMatch && incoming.contextDigest != expected.contextDigest)
            return reject("CONTEXT_MISMATCH", "The envelope was built from a different context snapshot.");

        auto insertReceipt = [&](std::string const& envelopeId, std::string const& projectId,
                                 std::string const& approvedEpoch, std::string const& sessionId,
                                 std::string const& contributionId, std::string const& contextDigest,
                                 std::string const& orderingScope, std::uint64_t sequence,
                                 std::string const& payloadDigest, std::string const& receivedAt)
        {
            McfInboxReceiptRecord receipt;
            receipt.receiptId = NewUuid();
            receipt.envelopeId = envelopeId;
            receipt.projectId = projectId;
            receipt.approvedEpoch = approvedEpoch;
            receipt.sessionId = sessionId;
            receipt.contributionId = contributionId;
            receipt.contextDigest = contextDigest;
            receipt.orderingScope = orderingScope;
            receipt.sequence = sequence;
            receipt.payloadDigest = payloadDigest;
            receipt.ackState = "RECEIVED";
            receipt.receivedAtUtc = receivedAt;

            Statement q(db_, "INSERT INTO inbox_receipts(receipt_id,envelope_id,project_id,approved_epoch,"
                             "session_id,contribution_id,context_digest,ordering_scope,sequence,payload_digest,"
                             "ack_state,received_at_utc,acknowledged_at_utc) "
                             "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,'RECEIVED',?11,'');");
            Bind(q.value, 1, receipt.receiptId);
            Bind(q.value, 2, receipt.envelopeId);
            Bind(q.value, 3, receipt.projectId);
            Bind(q.value, 4, receipt.approvedEpoch);
            Bind(q.value, 5, receipt.sessionId);
            Bind(q.value, 6, receipt.contributionId);
            Bind(q.value, 7, receipt.contextDigest);
            Bind(q.value, 8, receipt.orderingScope);
            sqlite3_bind_int64(q.value, 9, static_cast<sqlite3_int64>(receipt.sequence));
            Bind(q.value, 10, receipt.payloadDigest);
            Bind(q.value, 11, receipt.receivedAtUtc);
            Check(sqlite3_step(q.value), db_);
            return receipt;
        };

        Exec("BEGIN IMMEDIATE;");
        try
        {
            // Stable envelope identity. A redelivery is the same message; a
            // different document under one id is a conflict whose original must
            // stay untouched.
            bool exists = false, same = false, wasAdmitted = false;
            {
                Statement q(db_, "SELECT payload_digest,project_id,approved_epoch,ordering_scope,sequence,admitted,"
                                 "managed_artifact_id FROM inbox_envelopes WHERE envelope_id=?1;");
                Bind(q.value, 1, env.envelopeId);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW)
                {
                    exists = true;
                    same = Text(q.value, 0) == env.payloadDigest && Text(q.value, 1) == env.projectId &&
                           Text(q.value, 2) == env.approvedEpoch && Text(q.value, 3) == env.orderingScope &&
                           static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4)) == env.sequence &&
                           Text(q.value, 6) == env.managedArtifactId;
                    wasAdmitted = sqlite3_column_int(q.value, 5) != 0;
                }
            }
            if (exists)
            {
                if (!same)
                {
                    Exec("COMMIT;");
                    return reject("IDEMPOTENCY_CONFLICT",
                                  "The envelope identity was already used for a different message; the original is unchanged.",
                                  true);
                }
                std::optional<McfInboxReceiptRecord> receipt;
                {
                    Statement r(db_, "SELECT receipt_id,envelope_id,project_id,approved_epoch,session_id,"
                                     "contribution_id,context_digest,ordering_scope,sequence,payload_digest,"
                                     "ack_state,received_at_utc,acknowledged_at_utc FROM inbox_receipts WHERE envelope_id=?1;");
                    Bind(r.value, 1, env.envelopeId);
                    int const rrc = sqlite3_step(r.value);
                    Check(rrc, db_);
                    if (rrc == SQLITE_ROW) receipt = ReadMcfInboxReceipt(r.value);
                }
                Exec("COMMIT;");
                result.duplicate = true;
                result.heldForGap = !wasAdmitted;
                result.receipt = receipt;
                result.reasonEn = wasAdmitted
                    ? "The envelope was already admitted; no second effect was recorded."
                    : "The envelope was already received and is held for an earlier sequence.";
                return result;
            }

            // A different envelope id at an occupied (scope, sequence) would
            // violate the durable ordering key, so it is refused explicitly.
            {
                Statement q(db_, "SELECT envelope_id FROM inbox_envelopes WHERE ordering_scope=?1 AND sequence=?2;");
                Bind(q.value, 1, env.orderingScope);
                sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(env.sequence));
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW)
                {
                    Exec("COMMIT;");
                    return reject("SEQUENCE_CONFLICT",
                                  "Another envelope already occupies this sequence in the ordering scope.", true);
                }
            }

            std::uint64_t lastDelivered = 0;
            {
                Statement q(db_, "SELECT coalesce(max(sequence),0) FROM inbox_envelopes "
                                 "WHERE ordering_scope=?1 AND admitted=1;");
                Bind(q.value, 1, env.orderingScope);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW)
                    lastDelivered = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
            }
            auto const decision = DecideSequence(lastDelivered, env.sequence);
            if (decision == SequenceDecision::Duplicate)
            {
                Exec("COMMIT;");
                return reject("SEQUENCE_CONFLICT",
                              "An earlier message in this ordering scope already claimed this sequence.", true);
            }
            bool const held = decision == SequenceDecision::HoldForGap;

            // Persist before returning. A held row is durable but not admitted;
            // only its missing predecessor releases it.
            {
                Statement q(db_, "INSERT INTO inbox_envelopes(envelope_id,message_class,sender,project_id,"
                                 "approved_epoch,ordering_scope,sequence,payload_digest,payload,received_at_utc,"
                                 "admitted,applied,session_id,contribution_id,context_digest,superseded,"
                                 "ack_state,rejected_reason,managed_artifact_id) "
                                 "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,0,?12,?13,?14,0,'RECEIVED','',?15);");
                Bind(q.value, 1, env.envelopeId);
                Bind(q.value, 2, env.messageClass);
                Bind(q.value, 3, env.sender);
                Bind(q.value, 4, env.projectId);
                Bind(q.value, 5, env.approvedEpoch);
                Bind(q.value, 6, env.orderingScope);
                sqlite3_bind_int64(q.value, 7, static_cast<sqlite3_int64>(env.sequence));
                Bind(q.value, 8, env.payloadDigest);
                Bind(q.value, 9, env.payload);
                Bind(q.value, 10, now);
                sqlite3_bind_int(q.value, 11, held ? 0 : 1);
                Bind(q.value, 12, incoming.sessionId);
                Bind(q.value, 13, incoming.contributionId);
                Bind(q.value, 14, incoming.contextDigest);
                Bind(q.value, 15, env.managedArtifactId);
                Check(sqlite3_step(q.value), db_);
            }

            if (held)
            {
                Exec("COMMIT;");
                result.heldForGap = true;
                result.reasonEn = "A later sequence arrived before its predecessor; the envelope is held until the gap is filled.";
                return result;
            }

            result.receipt = insertReceipt(env.envelopeId, env.projectId, env.approvedEpoch, incoming.sessionId,
                                           incoming.contributionId, incoming.contextDigest, env.orderingScope,
                                           env.sequence, env.payloadDigest, now);
            result.admitted = true;
            result.reasonEn = "The envelope was admitted and its receipt was persisted.";

            // Release held successors in sequence order, so a gap that is now
            // filled admits everything it was blocking and nothing out of order.
            std::uint64_t next = env.sequence;
            for (;;)
            {
                std::string heldId, heldProject, heldEpoch, heldSession, heldContribution, heldContextDigest;
                std::string heldScope, heldPayloadDigest, heldReceived;
                std::uint64_t heldSequence = 0;
                {
                    Statement q(db_, "SELECT envelope_id,project_id,approved_epoch,session_id,contribution_id,"
                                     "context_digest,ordering_scope,sequence,payload_digest,received_at_utc "
                                     "FROM inbox_envelopes WHERE ordering_scope=?1 AND admitted=0 AND superseded=0 "
                                     "AND rejected_reason='' AND sequence=?2;");
                    Bind(q.value, 1, env.orderingScope);
                    sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(next + 1));
                    int const rc = sqlite3_step(q.value);
                    Check(rc, db_);
                    if (rc != SQLITE_ROW) break;
                    heldId = Text(q.value, 0);
                    heldProject = Text(q.value, 1);
                    heldEpoch = Text(q.value, 2);
                    heldSession = Text(q.value, 3);
                    heldContribution = Text(q.value, 4);
                    heldContextDigest = Text(q.value, 5);
                    heldScope = Text(q.value, 6);
                    heldSequence = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 7));
                    heldPayloadDigest = Text(q.value, 8);
                    heldReceived = Text(q.value, 9);
                }
                {
                    Statement u(db_, "UPDATE inbox_envelopes SET admitted=1 WHERE envelope_id=?1;");
                    Bind(u.value, 1, heldId);
                    Check(sqlite3_step(u.value), db_);
                }
                insertReceipt(heldId, heldProject, heldEpoch, heldSession, heldContribution, heldContextDigest,
                              heldScope, heldSequence, heldPayloadDigest, heldReceived);
                ++next;
            }
            Exec("COMMIT;");
            return result;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::size_t Storage::SupersedeMcfEnvelopes(std::string const& projectId, std::string const& reason,
                                               std::optional<std::string> const& approvedEpoch,
                                               std::optional<std::string> const& contextDigest,
                                               std::optional<std::string> const& sessionId)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        std::string const now = CurrentUtcNow(db_);

        Exec("BEGIN IMMEDIATE;");
        try
        {
            // History is marked, never deleted: the row keeps its payload, its
            // attempts and its receipt, and the flag says it will not be sent.
            std::string sql = "UPDATE outbox_envelopes SET superseded=1, last_error=?2, updated_at_utc=?3 "
                              "WHERE project_id=?1 AND superseded=0 AND ack_state IN ('QUEUED','RETRY_WAIT')";
            if (approvedEpoch) sql += " AND approved_epoch=?4";
            if (contextDigest) sql += " AND context_digest=?5";
            if (sessionId) sql += " AND session_id=?6";
            sql += ";";
            Statement q(db_, sql.c_str());
            Bind(q.value, 1, projectId);
            Bind(q.value, 2, reason);
            Bind(q.value, 3, now);
            if (approvedEpoch) Bind(q.value, 4, *approvedEpoch);
            if (contextDigest) Bind(q.value, 5, *contextDigest);
            if (sessionId) Bind(q.value, 6, *sessionId);
            Check(sqlite3_step(q.value), db_);
            std::size_t const count = static_cast<std::size_t>(sqlite3_changes(db_));
            Exec("COMMIT;");
            return count;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::uint64_t Storage::NextMcfOutboxSequence(std::string const& orderingScope)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        if (orderingScope.empty() || orderingScope.size() > 256)
            throw std::runtime_error("An ordering scope is required to allocate a sequence");

        Exec("BEGIN IMMEDIATE;");
        try
        {
            // The allocation is durable before it is returned, so two concurrent
            // callers cannot receive the same number: the second sees the first's
            // committed counter. The outbox maximum is folded in so envelopes
            // inserted with an explicit sequence are never collided with.
            std::int64_t counter = 0;
            {
                Statement q(db_, "SELECT last_allocated FROM mcf_ordering_sequences WHERE ordering_scope=?1;");
                Bind(q.value, 1, orderingScope);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW) counter = sqlite3_column_int64(q.value, 0);
            }
            std::int64_t highest = 0;
            {
                Statement q(db_, "SELECT coalesce(max(sequence),0) FROM outbox_envelopes WHERE ordering_scope=?1;");
                Bind(q.value, 1, orderingScope);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW) highest = sqlite3_column_int64(q.value, 0);
            }
            std::int64_t const next = std::max(counter, highest) + 1;
            {
                Statement u(db_, "INSERT INTO mcf_ordering_sequences(ordering_scope,last_allocated) VALUES(?1,?2) "
                                 "ON CONFLICT(ordering_scope) DO UPDATE SET last_allocated=excluded.last_allocated;");
                Bind(u.value, 1, orderingScope);
                sqlite3_bind_int64(u.value, 2, next);
                Check(sqlite3_step(u.value), db_);
            }
            Exec("COMMIT;");
            return static_cast<std::uint64_t>(next);
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::TouchProjectOpened(std::string const& id)
    {        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "UPDATE projects SET last_opened_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE id=?1;");
            Bind(q.value, 1, id);
            Check(sqlite3_step(q.value), db_);
            Statement u(db_, "INSERT INTO ui_state(singleton, last_project) VALUES(1, ?1) "
                             "ON CONFLICT(singleton) DO UPDATE SET last_project=excluded.last_project;");
            Bind(u.value, 1, id);
            Check(sqlite3_step(u.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }
    void Storage::RelocateProject(std::string const& id, std::string const& newCanonicalPath, std::string const& newDisplayName)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Statement q(db_, "UPDATE projects SET canonical_path=?2, display_name=?3 WHERE id=?1;");
        Bind(q.value, 1, id);
        Bind(q.value, 2, newCanonicalPath);
        Bind(q.value, 3, newDisplayName);
        Check(sqlite3_step(q.value), db_);
    }
    void Storage::SavePrebindDraft(std::string const& body)
    {
        SavePrebindDraft(body, ReservePrebindRevision());
    }
    bool Storage::SavePrebindDraft(std::string const& body, uint64_t revision)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        if (revision != requestedDraftRevision_.load()) return false;
        Statement q(db_, "INSERT INTO ui_state(singleton, last_project, prebinding_draft) VALUES(1, '', ?1) "
                         "ON CONFLICT(singleton) DO UPDATE SET prebinding_draft=excluded.prebinding_draft;");
        Bind(q.value, 1, ProtectDraft(body));
        Check(sqlite3_step(q.value), db_);
        savedDraftRevision_ = revision;
        return true;
    }
    std::string Storage::GetPrebindDraft()
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT coalesce(prebinding_draft, '') FROM ui_state WHERE singleton=1;");
        int rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return {};
        Check(rc, db_);
        return ReadDraft(Text(q.value, 0));
    }
    void Storage::ClearPrebindDraft()
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "UPDATE ui_state SET prebinding_draft='' WHERE singleton=1;");
        Check(sqlite3_step(q.value), db_);
    }
    bool Storage::TransferPrebindDraftToProject(std::string const& projectId, bool overwrite)
    {
        std::lock_guard lock(mutex_);
        if (savedDraftRevision_ != requestedDraftRevision_.load()) return false;
        std::string prebind;
        {
            Statement q(db_, "SELECT coalesce(prebinding_draft, '') FROM ui_state WHERE singleton=1;");
            if (sqlite3_step(q.value) == SQLITE_ROW) prebind = ReadDraft(Text(q.value, 0));
        }
        if (prebind.empty()) return true;

        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement p(db_, "SELECT draft, closed, version FROM projects WHERE id=?1;");
            Bind(p.value, 1, projectId);
            if (sqlite3_step(p.value) != SQLITE_ROW)
            {
                Exec("ROLLBACK;");
                return false;
            }
            bool closed = sqlite3_column_int(p.value, 1) != 0;
            if (closed)
            {
                // Never write draft into closed project!
                Exec("ROLLBACK;");
                return false;
            }
            int currentVersion = sqlite3_column_int(p.value, 2);
            std::string targetDraft = ReadDraft(Text(p.value, 0));

            // Check if project has a pending submission
            {
                Statement pend(db_, "SELECT count(*) FROM pending_submissions WHERE project_id=?1;");
                Bind(pend.value, 1, projectId);
                if (sqlite3_step(pend.value) == SQLITE_ROW && sqlite3_column_int(pend.value, 0) > 0)
                {
                    // Locked due to unresolved pending submission
                    Exec("ROLLBACK;");
                    return false;
                }
            }

            if (!targetDraft.empty() && !overwrite)
            {
                // Collision: target already has a draft and overwrite is false
                Exec("ROLLBACK;");
                return false;
            }

            // Atomic version-checked update
            Statement upd(db_, "UPDATE projects SET draft=?2, version=version+1 WHERE id=?1 AND version=?3;");
            Bind(upd.value, 1, projectId);
            Bind(upd.value, 2, ProtectDraft(prebind));
            sqlite3_bind_int(upd.value, 3, currentVersion);
            Check(sqlite3_step(upd.value), db_);
            if (sqlite3_changes(db_) != 1)
            {
                // Version mismatch or concurrent edit
                Exec("ROLLBACK;");
                return false;
            }

            // Only clear prebinding draft AFTER target draft update succeeds
            Statement clr(db_, "UPDATE ui_state SET prebinding_draft='' WHERE singleton=1;");
            Check(sqlite3_step(clr.value), db_);
            Exec("COMMIT;");
            auto expected = savedDraftRevision_;
            if (requestedDraftRevision_.compare_exchange_strong(expected, expected + 1))
                ++savedDraftRevision_;
            return true;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::RecordDirectoryIntent(std::string const& opId, std::string const& parentPath, std::string const& folderName, std::string const& targetPath)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Statement q(db_, "INSERT INTO directory_operations(operation_id, parent_path, folder_name, target_path, state) "
                         "VALUES(?1, ?2, ?3, ?4, 'INTENDED');");
        Bind(q.value, 1, opId);
        Bind(q.value, 2, parentPath);
        Bind(q.value, 3, folderName);
        Bind(q.value, 4, targetPath);
        Check(sqlite3_step(q.value), db_);
    }

    void Storage::RecordDirectoryCreated(std::string const& opId, std::string const& observedIdentity)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Statement q(db_, "UPDATE directory_operations SET state='CREATED', observed_identity=?2, "
                         "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE operation_id=?1;");
        Bind(q.value, 1, opId);
        Bind(q.value, 2, observedIdentity);
        Check(sqlite3_step(q.value), db_);
    }

    void Storage::RecordDirectoryBound(std::string const& opId)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Statement q(db_, "UPDATE directory_operations SET state='BOUND', "
                         "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE operation_id=?1;");
        Bind(q.value, 1, opId);
        Check(sqlite3_step(q.value), db_);
    }

    void Storage::RecordDirectoryFailed(std::string const& opId, std::string const& errorMessage)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Statement q(db_, "UPDATE directory_operations SET state='FAILED', error_message=?2, "
                         "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE operation_id=?1;");
        Bind(q.value, 1, opId);
        Bind(q.value, 2, errorMessage);
        Check(sqlite3_step(q.value), db_);
    }

    std::optional<DirectoryOperationRecord> Storage::GetDirectoryOperation(std::string const& opId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT operation_id, parent_path, folder_name, target_path, state, "
                         "coalesce(observed_identity,''), coalesce(error_message,''), created_at, updated_at "
                         "FROM directory_operations WHERE operation_id=?1;");
        Bind(q.value, 1, opId);
        if (sqlite3_step(q.value) != SQLITE_ROW) return std::nullopt;
        return DirectoryOperationRecord{
            Text(q.value, 0), Text(q.value, 1), Text(q.value, 2), ReadDraft(Text(q.value, 3)),
            Text(q.value, 4), Text(q.value, 5), Text(q.value, 6), Text(q.value, 7), Text(q.value, 8)
        };
    }

    std::vector<DirectoryOperationRecord> Storage::UnreconciledDirectoryOperations()
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT operation_id, parent_path, folder_name, target_path, state, "
                         "coalesce(observed_identity,''), coalesce(error_message,''), created_at, updated_at "
                         "FROM directory_operations WHERE state NOT IN ('BOUND', 'FAILED') ORDER BY created_at ASC;");
        std::vector<DirectoryOperationRecord> result;
        while (sqlite3_step(q.value) == SQLITE_ROW)
        {
            result.push_back({
                Text(q.value, 0), Text(q.value, 1), Text(q.value, 2), ReadDraft(Text(q.value, 3)),
                Text(q.value, 4), Text(q.value, 5), Text(q.value, 6), Text(q.value, 7), Text(q.value, 8)
            });
        }
        return result;
    }

    void Storage::RecordDirectoryUncertain(std::string const& opId, std::string const& errorMessage)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Statement q(db_, "UPDATE directory_operations SET error_message=?2, updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE operation_id=?1 AND state NOT IN ('BOUND','FAILED');");
        Bind(q.value, 1, opId); Bind(q.value, 2, errorMessage);
        Check(sqlite3_step(q.value), db_);
    }
    void Storage::ReconcileCrashOperations()
    {
        std::lock_guard lock(mutex_);
        BeginRecoveryTransaction_locked();
        try
        {
            // 1. Directory operations: Storage does not originate project binding authority.
            // Keep observations for an explicit Project-service recovery; restart must not adopt roots.
            Exec("UPDATE directory_operations SET error_message='PHYSICAL_OUTCOME_UNKNOWN', "
                 "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE state='INTENDED';");
            Exec("UPDATE directory_operations SET error_message='CREATED_DIRECTORY_REQUIRES_EXPLICIT_SELECTION', "
                 "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE state='CREATED';");

            // 2. Tasks in RUNNING or VERIFYING cannot continue across process restart:
            // transition safely to BLOCKED and bump minimum_valid_fencing_version + fencing_watermarks by +1.
            struct CrashedTaskInfo
            {
                std::string taskId;
                std::string projectId;
                std::uint64_t minValidFence{1};
            };
            std::vector<CrashedTaskInfo> crashedTasks;
            {
                Statement q(db_, "SELECT task_id, project_id, minimum_valid_fencing_version "
                                 "FROM tasks WHERE state IN ('RUNNING', 'VERIFYING');");
                int rc{};
                while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
                {
                    CrashedTaskInfo info;
                    info.taskId = Text(q.value, 0);
                    info.projectId = Text(q.value, 1);
                    info.minValidFence = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 2));
                    crashedTasks.push_back(std::move(info));
                }
                Check(rc, db_);
            }

            // 3. Leases in ACTIVE, REQUESTED, EXPIRING, or REVOKING from a prior process
            // transition to EXPIRED (or REVOKED if REVOKING) with fenced = 1.
            struct CrashedLeaseInfo
            {
                std::string leaseId;
                std::string projectId;
                std::string taskId;
                std::string cliKey;
                std::string state;
                std::uint64_t fencingVersion{1};
            };
            std::vector<CrashedLeaseInfo> crashedLeases;
            {
                Statement q(db_, "SELECT lease_id, project_id, task_id, cli_key, state, fencing_version "
                                 "FROM leases WHERE state IN ('ACTIVE', 'REQUESTED', 'EXPIRING', 'REVOKING');");
                int rc{};
                while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
                {
                    CrashedLeaseInfo info;
                    info.leaseId = Text(q.value, 0);
                    info.projectId = Text(q.value, 1);
                    info.taskId = Text(q.value, 2);
                    info.cliKey = Text(q.value, 3);
                    info.state = Text(q.value, 4);
                    info.fencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 5));
                    crashedLeases.push_back(std::move(info));
                }
                Check(rc, db_);
            }

            std::unordered_map<std::string, std::uint64_t> maxCrashedLeaseFenceByTask;
            for (auto const& l : crashedLeases)
            {
                auto& cur = maxCrashedLeaseFenceByTask[l.taskId];
                cur = std::max(cur, l.fencingVersion);
            }

            auto bumpTaskWatermark_locked = [&](std::string const& projectId,
                                                std::string const& taskId,
                                                std::uint64_t newMinFence)
            {
                Statement updWm(db_,
                    "UPDATE fencing_watermarks SET "
                    "min_valid_fencing_version=MAX(min_valid_fencing_version+1, ?2), "
                    "next_fencing_version=MAX(next_fencing_version, MAX(min_valid_fencing_version+1, ?2)), "
                    "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                    "WHERE task_id=?1;");
                Bind(updWm.value, 1, taskId);
                sqlite3_bind_int64(updWm.value, 2, static_cast<sqlite3_int64>(newMinFence));
                Check(sqlite3_step(updWm.value), db_);
                if (sqlite3_changes(db_) == 0)
                {
                    std::string const scopeKey = TaskFencingScopeKey(projectId, taskId);
                    Statement insWm(db_,
                        "INSERT INTO fencing_watermarks(scope_key, project_id, task_id, min_valid_fencing_version, next_fencing_version) "
                        "VALUES(?1,?2,?3,?4,?4) "
                        "ON CONFLICT(scope_key) DO UPDATE SET "
                        "min_valid_fencing_version=MAX(fencing_watermarks.min_valid_fencing_version+1, excluded.min_valid_fencing_version), "
                        "next_fencing_version=MAX(fencing_watermarks.next_fencing_version, MAX(fencing_watermarks.min_valid_fencing_version+1, excluded.min_valid_fencing_version)), "
                        "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
                    Bind(insWm.value, 1, scopeKey);
                    Bind(insWm.value, 2, projectId);
                    Bind(insWm.value, 3, taskId);
                    sqlite3_bind_int64(insWm.value, 4, static_cast<sqlite3_int64>(newMinFence));
                    Check(sqlite3_step(insWm.value), db_);
                }
            };

            std::unordered_set<std::string> bumpedTasks;
            for (auto const& t : crashedTasks)
            {
                std::uint64_t const maxLeaseFence = maxCrashedLeaseFenceByTask.count(t.taskId)
                    ? maxCrashedLeaseFenceByTask[t.taskId] : 0;
                std::uint64_t const newMinFence = std::max(t.minValidFence, maxLeaseFence) + 1;

                Statement upd(db_,
                    "UPDATE tasks SET state='BLOCKED', "
                    "last_error_en='Interrupted by application restart; explicit recovery required before resuming.', "
                    "minimum_valid_fencing_version=?2, "
                    "record_version=record_version+1, "
                    "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                    "WHERE task_id=?1;");
                Bind(upd.value, 1, t.taskId);
                sqlite3_bind_int64(upd.value, 2, static_cast<sqlite3_int64>(newMinFence));
                Check(sqlite3_step(upd.value), db_);

                bumpTaskWatermark_locked(t.projectId, t.taskId, newMinFence);
                bumpedTasks.insert(t.taskId);
            }

            for (auto const& l : crashedLeases)
            {
                std::string const nextState = (l.state == "REVOKING") ? "REVOKED" : "EXPIRED";
                Statement updL(db_,
                    "UPDATE leases SET state=?2, fenced=1, record_version=record_version+1, "
                    "last_error_en='Lease invalidated by application restart; explicit recovery required before resuming.', "
                    "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE lease_id=?1;");
                Bind(updL.value, 1, l.leaseId);
                Bind(updL.value, 2, nextState);
                Check(sqlite3_step(updL.value), db_);

                if (bumpedTasks.find(l.taskId) == bumpedTasks.end())
                {
                    std::uint64_t curTaskFence = 1;
                    {
                        Statement qt(db_, "SELECT minimum_valid_fencing_version FROM tasks WHERE task_id=?1;");
                        Bind(qt.value, 1, l.taskId);
                        if (sqlite3_step(qt.value) == SQLITE_ROW)
                            curTaskFence = static_cast<std::uint64_t>(sqlite3_column_int64(qt.value, 0));
                    }
                    std::uint64_t const newMinFence = std::max(curTaskFence, l.fencingVersion) + 1;
                    Statement updT(db_,
                        "UPDATE tasks SET minimum_valid_fencing_version=?2, record_version=record_version+1, "
                        "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE task_id=?1;");
                    Bind(updT.value, 1, l.taskId);
                    sqlite3_bind_int64(updT.value, 2, static_cast<sqlite3_int64>(newMinFence));
                    Check(sqlite3_step(updT.value), db_);

                    bumpTaskWatermark_locked(l.projectId, l.taskId, newMinFence);
                    bumpedTasks.insert(l.taskId);
                }
            }

            // 4. Non-terminal handoffs (#9): preserve hold_active = 1, ensure active scheduling_holds
            // row exists, and keep/bump source fences intact.
            struct ActiveHandoffInfo
            {
                std::string handoffId;
                std::string projectId;
                std::string cliKey;
                std::string sourceSessionId;
                std::uint64_t sourceFenceFloor{0};
            };
            std::vector<ActiveHandoffInfo> activeHandoffs;
            {
                Statement qh(db_,
                    "SELECT handoff_id, project_id, cli_key, source_session_id, source_fence_floor "
                    "FROM handoffs WHERE state IN ('FENCING_SOURCE', 'AWAITING_SUCCESSOR', 'SYNCHRONIZING', 'READY_TO_RELEASE', 'BLOCKED');");
                int rc{};
                while ((rc = sqlite3_step(qh.value)) == SQLITE_ROW)
                {
                    ActiveHandoffInfo h;
                    h.handoffId = Text(qh.value, 0);
                    h.projectId = Text(qh.value, 1);
                    h.cliKey = Text(qh.value, 2);
                    h.sourceSessionId = Text(qh.value, 3);
                    h.sourceFenceFloor = static_cast<std::uint64_t>(sqlite3_column_int64(qh.value, 4));
                    activeHandoffs.push_back(std::move(h));
                }
                Check(rc, db_);
            }
            for (auto const& h : activeHandoffs)
            {
                Statement fl(db_,
                    "UPDATE leases SET fenced=1, "
                    "state=CASE WHEN state IN ('ACTIVE','REQUESTED','EXPIRING','REVOKING') THEN 'REVOKED' ELSE state END, "
                    "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                    "WHERE project_id=?1 AND cli_key=?2 AND (?3='' OR session_id=?3);");
                Bind(fl.value, 1, h.projectId);
                Bind(fl.value, 2, h.cliKey);
                Bind(fl.value, 3, h.sourceSessionId);
                Check(sqlite3_step(fl.value), db_);

                std::uint64_t maxFence = std::max<std::uint64_t>(h.sourceFenceFloor, 1);
                {
                    Statement qf(db_, "SELECT COALESCE(MAX(fencing_version), 0) FROM leases WHERE project_id=?1 AND cli_key=?2;");
                    Bind(qf.value, 1, h.projectId);
                    Bind(qf.value, 2, h.cliKey);
                    if (sqlite3_step(qf.value) == SQLITE_ROW)
                    {
                        maxFence = std::max(maxFence, static_cast<std::uint64_t>(sqlite3_column_int64(qf.value, 0)));
                    }
                }

                Statement uh(db_,
                    "UPDATE handoffs SET hold_active=1, source_leases_fenced=1, source_fence_floor=?2, "
                    "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE handoff_id=?1;");
                Bind(uh.value, 1, h.handoffId);
                sqlite3_bind_int64(uh.value, 2, static_cast<sqlite3_int64>(maxFence));
                Check(sqlite3_step(uh.value), db_);

                std::string const holdId = "handoff:" + h.handoffId;
                Statement sh(db_,
                    "INSERT INTO scheduling_holds(hold_id, project_id, hold_kind, owner_id, active, reason_en) "
                    "VALUES(?1, ?2, 'HANDOFF', ?3, 1, 'Orchestrator Handoff #9 hold preserved across restart.') "
                    "ON CONFLICT(hold_id) DO UPDATE SET active=1, released_at_utc='', "
                    "reason_en='Orchestrator Handoff #9 hold preserved across restart.';");
                Bind(sh.value, 1, holdId);
                Bind(sh.value, 2, h.projectId);
                Bind(sh.value, 3, h.cliKey);
                Check(sqlite3_step(sh.value), db_);
            }

            // 5. publication_journals in COMMITTING / INTERRUPTED_UNKNOWN are preserved visibly
            // for RecoverInterruptedPublication reconciliation (no silent deletion or mutation).

            // 6. Active workflow_runs remain active=1 and flagged for explicit Start + recovery resume.
            Exec("UPDATE workflow_runs SET "
                 "blocked_reason_en=CASE WHEN blocked_reason_en='' THEN "
                 "'Interrupted by application restart; explicit Start and recovery resume required.' "
                 "ELSE blocked_reason_en END, "
                 "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                 "WHERE active=1;");

            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }
    std::optional<std::string> Storage::LastBoundProject()
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT last_project FROM ui_state WHERE singleton=1;");
        int rc=sqlite3_step(q.value);
        if (rc==SQLITE_DONE) return std::nullopt;
        Check(rc,db_);
        return Text(q.value,0);
    }
    void Storage::SaveDraft(std::string const& id, std::string const& body)
    {
        if (!TrySaveDraft(id, body)) throw std::runtime_error("Draft project not found");
    }
    bool Storage::TrySaveDraft(std::string const& id, std::string const& body)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Statement q(db_, "UPDATE projects SET draft=?2 WHERE id=?1;");
        Bind(q.value,1,id); Bind(q.value,2,ProtectDraft(body));
        Check(sqlite3_step(q.value),db_);
        // Zero changed rows means the id matches no project. That is a fact about
        // the binding, not about the attempt, so it is reported rather than thrown:
        // a caller that can unbind and continue needs to distinguish it from a store
        // refusal it should simply retry. Every other failure still throws through
        // Check/AdmitWrite_locked, so a refusal can never look like a save.
        return sqlite3_changes(db_)==1;
    }
    std::optional<PendingSubmission> Storage::Pending(std::string const& id)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT submission_id,body,attachment_manifest FROM pending_submissions WHERE project_id=?1;");
        Bind(q.value,1,id);
        int rc=sqlite3_step(q.value);
        if (rc==SQLITE_DONE) return std::nullopt;
        Check(rc,db_);
        return PendingSubmission{Text(q.value,0),ReadDraft(Text(q.value,1)),Text(q.value,2)};
    }
    std::string Storage::StageSubmission(std::string const& id, std::string const& proposed, std::string const& body)
    {
        if (id.empty() || proposed.empty()) throw std::runtime_error("Invalid submission");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            // Query EVERY draft attachment of the project, not only the READY ones.
            // Counting only READY rows let a lower-level caller stage a submission whose
            // manifest silently omitted a rejected, timed-out or source-changed sibling:
            // the ready count matched the supplied count and the omission was invisible.
            // A draft is one payload; if any part of it is unresolved, none of it may be
            // admitted as if it were complete.
            std::vector<AttachmentRecord> drafts;
            std::string unresolvedStatus;
            std::string unresolvedId;
            {
                Statement qDrafts(db_, "SELECT attachment_id, file_size, sha256, status FROM draft_attachments WHERE project_id=?1 ORDER BY attachment_id;");
                Bind(qDrafts.value, 1, id);
                int rc{};
                while ((rc = sqlite3_step(qDrafts.value)) == SQLITE_ROW)
                {
                    std::string const status = Text(qDrafts.value, 3);
                    if (status != "READY" && unresolvedStatus.empty())
                    {
                        unresolvedStatus = status;
                        unresolvedId = Text(qDrafts.value, 0);
                    }
                    AttachmentRecord r;
                    r.id = Text(qDrafts.value, 0);
                    r.fileSize = static_cast<uint64_t>(sqlite3_column_int64(qDrafts.value, 1));
                    r.sha256 = Text(qDrafts.value, 2);
                    drafts.push_back(std::move(r));
                }
                Check(rc, db_);
            }

            if (!unresolvedStatus.empty())
            {
                throw std::runtime_error(
                    "An attachment in this draft is not ready (" + unresolvedStatus + "). The submission was "
                    "refused so the incomplete set is not silently omitted; remove or re-attach the affected "
                    "attachment and try again.");
            }

            if (drafts.size() > 50)
            {
                throw std::runtime_error("Attachment count exceeds maximum 50 files limit");
            }

            if (body.empty() && drafts.empty())
            {
                throw std::runtime_error("Submission cannot be empty: must provide text or attachments");
            }

            {
                Statement project(db_, "SELECT closed FROM projects WHERE id=?1;");
                Bind(project.value,1,id);
                int rc=sqlite3_step(project.value);
                if (rc==SQLITE_DONE) throw std::runtime_error("Missing project");
                Check(rc,db_);
                if (sqlite3_column_int(project.value,0))
                    throw std::runtime_error("Closed project");
            }

            std::string const currentManifest = ComputeAttachmentManifest(drafts);
            std::string winner=proposed;
            {
                Statement q(db_, "SELECT submission_id,body,attachment_manifest FROM pending_submissions WHERE project_id=?1;");
                Bind(q.value,1,id);
                if(sqlite3_step(q.value)==SQLITE_ROW)
                {
                    if(ReadDraft(Text(q.value,1))!=body)
                        throw std::runtime_error("Different source text while prior submission is unresolved");
                    if(Text(q.value,2)!=currentManifest)
                        throw std::runtime_error("Different attachment manifest while prior submission is unresolved");
                    winner=Text(q.value,0);
                }
                else
                {
                    bool alreadyCommitted = false;
                    {
                        Statement chk(db_, "SELECT 1 FROM contributions WHERE submission_id=?1;");
                        Bind(chk.value, 1, proposed);
                        alreadyCommitted = (sqlite3_step(chk.value) == SQLITE_ROW);
                    }
                    Statement add(db_, "INSERT INTO pending_submissions(project_id,submission_id,body,attachment_manifest) VALUES(?1,?2,?3,?4);");
                    Bind(add.value,1,id);Bind(add.value,2,proposed);Bind(add.value,3,ProtectDraft(body));Bind(add.value,4,currentManifest);
                    Check(sqlite3_step(add.value),db_);
                    // Do not resurrect an already-cleared (or overwrite a newer) project draft
                    // when staging a replay of a submission that is already committed.
                    if (!alreadyCommitted)
                    {
                        Statement draft(db_, "UPDATE projects SET draft=?2 WHERE id=?1;");
                        Bind(draft.value,1,id);Bind(draft.value,2,ProtectDraft(body));
                        Check(sqlite3_step(draft.value),db_);
                    }
                }
            }
            Exec("COMMIT;");
            return winner;
        }
        catch(...)
        {
            // Checked cleanup, shared with every other transaction owner (R01): an
            // unconfirmed rollback quarantines the connection so the next write refuses
            // with a precise reason rather than reporting success on an unknown state.
            RollbackAfterFailure_locked();
            throw;
        }
    }
    bool Storage::SetClosure(std::string const& id, int version, bool closed)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Statement q(db_, "UPDATE projects SET closed=?3,version=version+1 WHERE id=?1 AND version=?2;");
        Bind(q.value,1,id);
        Check(sqlite3_bind_int(q.value,2,version),db_);
        Check(sqlite3_bind_int(q.value,3,closed?1:0),db_);
        Check(sqlite3_step(q.value),db_);
        return sqlite3_changes(db_)==1;
    }

    // ----------------------------------------------------------------------
    // Project closure owner path (C08 machine #1, AGENTS.md §8)
    //
    // Closure is an explicit authorized action recorded durably here after a
    // quiescence check drawn from the owner records themselves. It is never
    // implied by switching projects, inactivity or exit. A refusal writes
    // nothing; a committed closure writes its history row and the project
    // update in the same transaction.
    // ----------------------------------------------------------------------

    namespace
    {
        // Council phases are persisted as the integer values of
        // CouncilRoundPhase (CouncilEngine.h). Storage is a lower layer and
        // must not include a service header, so the values this check needs
        // are restated here with their source named. A test pins the
        // in-flight/complete distinction.
        constexpr int kCouncilRoundPhaseComplete = 7;

        char const* CouncilPhaseNameForClosure(int phase) noexcept
        {
            switch (phase)
            {
            case 0: return "ALLOCATED";
            case 1: return "COLLECTING_PROPOSALS";
            case 2: return "PROPOSALS_FROZEN";
            case 3: return "COLLECTING_CRITIQUES";
            case 4: return "COLLECTING_REBUTTALS";
            case 5: return "SYNTHESIZING";
            case 6: return "AWAITING_SYNTHESIS_REVIEWS";
            case 7: return "COMPLETE";
            case 8: return "BLOCKED";
            case 9: return "PAUSED";
            }
            return "UNRECOGNIZED";
        }
    }

    ProjectClosureCheck Storage::CanCloseProject(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        return CanCloseProject_locked(projectId);
    }

    ProjectClosureCheck Storage::CanCloseProject_locked(std::string const& projectId)
    {
        ProjectClosureCheck check;
        {
            Statement q(db_, "SELECT version, approved_epoch, closed, "
                             "coalesce(closure_status, CASE WHEN closed!=0 THEN 'CLOSED' ELSE 'OPEN' END) "
                             "FROM projects WHERE id=?1;");
            Bind(q.value, 1, projectId);
            int const rc = sqlite3_step(q.value);
            Check(rc, db_);
            if (rc != SQLITE_ROW)
            {
                check.summaryEn = "Project " + projectId + " was not found.";
                return check;
            }
            check.projectFound = true;
            check.currentVersion = sqlite3_column_int(q.value, 0);
            check.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 1));
            check.alreadyClosed = sqlite3_column_int(q.value, 2) != 0 || Text(q.value, 3) == "CLOSED";
        }

        auto addBlocker = [&check](std::string klass, std::string owner, std::string type,
                                  std::string id, std::string state, std::string reason)
        {
            check.blockers.push_back(ProjectClosureBlocker{std::move(klass), std::move(owner), std::move(type),
                                                           std::move(id), std::move(state), std::move(reason)});
        };
        auto addPending = [&check](std::string klass, std::string owner, std::string type,
                                   std::string id, std::string state, std::string reason)
        {
            check.pendingItems.push_back(ProjectClosureBlocker{std::move(klass), std::move(owner), std::move(type),
                                                               std::move(id), std::move(state), std::move(reason)});
        };

        // 1. Active leases. RELEASED, EXPIRED and REVOKED are terminal; every
        //    other state (including BLOCKED and UNKNOWN) still holds work.
        {
            Statement q(db_, "SELECT lease_id, state, task_id, cli_key FROM leases "
                             "WHERE project_id=?1 AND state NOT IN ('RELEASED','EXPIRED','REVOKED') "
                             "ORDER BY lease_id;");
            Bind(q.value, 1, projectId);
            int rc{};
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                std::string const id = Text(q.value, 0);
                std::string const state = Text(q.value, 1);
                addBlocker("ACTIVE_LEASE", "TASK_DAG_ENGINE", "Lease", id, state,
                    "Lease " + id + " for task " + Text(q.value, 2) + " assigned to " + Text(q.value, 3) +
                    " is " + state + "; it must be released, expired or revoked before the project can close.");
            }
            Check(rc, db_);
        }

        // 2. Running processes: the durable agent-session record is the process
        //    record this schema has. STOPPED, FAILED, ABSENT and RETIRED own no
        //    live process; every other state, including UNKNOWN, is treated as
        //    still running.
        {
            Statement q(db_, "SELECT session_id, state, cli_key FROM agent_sessions "
                             "WHERE project_id=?1 AND state NOT IN ('STOPPED','FAILED','ABSENT','RETIRED') "
                             "ORDER BY cli_key;");
            Bind(q.value, 1, projectId);
            int rc{};
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                std::string const id = Text(q.value, 0);
                std::string const state = Text(q.value, 1);
                addBlocker("RUNNING_PROCESS", "AGENT_GATEWAY", "AgentSession", id, state,
                    "Agent session " + id + " for " + Text(q.value, 2) + " is " + state +
                    "; stop it and confirm the process has exited before closing.");
            }
            Check(rc, db_);
        }

        // 3. Non-terminal publication journals. PUBLISHED and ROLLED_BACK are
        //    settled; INTENDED through INTERRUPTED_UNKNOWN and CONFLICT_DETECTED
        //    are not, and must go through publication recovery first.
        {
            Statement q(db_, "SELECT publication_id, state, task_id FROM publication_journals "
                             "WHERE project_id=?1 AND state NOT IN ('PUBLISHED','ROLLED_BACK') "
                             "ORDER BY publication_id;");
            Bind(q.value, 1, projectId);
            int rc{};
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                std::string const id = Text(q.value, 0);
                std::string const state = Text(q.value, 1);
                addBlocker("PUBLICATION_IN_FLIGHT", "WORKSPACE_MANAGER", "PublicationJournal", id, state,
                    "Publication " + id + " for task " + Text(q.value, 2) + " is " + state +
                    "; resolve it through publication recovery before closing.");
            }
            Check(rc, db_);
        }

        // 4. Unresolved operation outcomes. A staged submission has no recorded
        //    final outcome until it is reconciled, and the project-scoped owner
        //    record is the pending row itself. (command_receipts is an
        //    append-only attempt log with no project column, so an UNKNOWN
        //    receipt there cannot be attributed to a project without inventing
        //    a join; the project-scoped pending submission is the authoritative
        //    unresolved-outcome record.)
        {
            Statement q(db_, "SELECT submission_id FROM pending_submissions WHERE project_id=?1 "
                             "ORDER BY submission_id;");
            Bind(q.value, 1, projectId);
            int rc{};
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                std::string const id = Text(q.value, 0);
                addBlocker("UNKNOWN_OPERATION_OUTCOME", "MESSAGE_CONTRIBUTION_SERVICE", "PendingSubmission",
                    id, "PENDING",
                    "Submission " + id + " has no recorded outcome; reconcile it before closing so it is not lost.");
            }
            Check(rc, db_);
        }

        // 5. In-flight council rounds: the latest round of a non-terminal
        //    decision point that is not COMPLETE. BLOCKED and PAUSED are
        //    reported with their exact state and still block, because the
        //    decision point is unresolved and closure must not certify it.
        {
            Statement q(db_, "SELECT r.round_id, r.phase, r.round_number, p.decision_point_id "
                             "FROM council_rounds r "
                             "JOIN council_decision_points p ON p.decision_point_id=r.decision_point_id "
                             "WHERE p.project_id=?1 AND p.terminal=0 "
                             "  AND r.round_number=(SELECT MAX(x.round_number) FROM council_rounds x "
                             "                      WHERE x.decision_point_id=r.decision_point_id) "
                             "  AND r.phase<>?2 "
                             "ORDER BY p.project_point_ordinal, r.round_number;");
            Bind(q.value, 1, projectId);
            Check(sqlite3_bind_int(q.value, 2, kCouncilRoundPhaseComplete), db_);
            int rc{};
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                std::string const id = Text(q.value, 0);
                int const phase = sqlite3_column_int(q.value, 1);
                std::string const state = CouncilPhaseNameForClosure(phase);
                addBlocker("COUNCIL_ROUND_IN_FLIGHT", "COUNCIL_ENGINE", "CouncilRound", id, state,
                    "Council round " + std::to_string(sqlite3_column_int(q.value, 2)) + " for decision point " +
                    Text(q.value, 3) + " is " + state + "; let it complete or record its outcome before closing.");
            }
            Check(rc, db_);
        }

        // Pending questions and approvals are preserved and listed, but they are
        // not work in flight and do not independently block closure.
        {
            Statement q(db_, "SELECT question_id, question_text_en FROM material_questions "
                             "WHERE project_id=?1 AND resolved=0 AND timed_out=0 ORDER BY question_id;");
            Bind(q.value, 1, projectId);
            int rc{};
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                std::string const id = Text(q.value, 0);
                addPending("PENDING_QUESTION", "REQUIREMENT_SERVICE", "MaterialQuestion", id, "OPEN",
                    "Question " + id + " awaits an answer; it is preserved and does not block closure: " +
                    Text(q.value, 1));
            }
            Check(rc, db_);
        }
        {
            Statement q(db_, "SELECT requirement_id, status FROM requirements "
                             "WHERE project_id=?1 AND status='PROPOSED' ORDER BY requirement_id;");
            Bind(q.value, 1, projectId);
            int rc{};
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                std::string const id = Text(q.value, 0);
                addPending("PENDING_APPROVAL", "REQUIREMENT_SERVICE", "Requirement", id, Text(q.value, 1),
                    "Requirement " + id + " awaits user approval; it is preserved and does not block closure.");
            }
            Check(rc, db_);
        }
        {
            Statement q(db_, "SELECT work_request_id, status FROM work_requests "
                             "WHERE project_id=?1 AND status IN ('REQUESTED','BLOCKED') ORDER BY work_request_id;");
            Bind(q.value, 1, projectId);
            int rc{};
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                std::string const id = Text(q.value, 0);
                addPending("PENDING_APPROVAL", "WORK_REQUEST_AUTHORITY_SERVICE", "WorkRequest", id, Text(q.value, 1),
                    "Work request " + id + " awaits authorization; it is preserved and does not block closure.");
            }
            Check(rc, db_);
        }

        check.canClose = !check.alreadyClosed && check.blockers.empty();
        if (check.alreadyClosed)
            check.summaryEn = "Project is already closed; no closure is needed.";
        else if (!check.blockers.empty())
            check.summaryEn = "Closure is refused: " + std::to_string(check.blockers.size()) +
                (check.blockers.size() == 1 ? " record must" : " records must") + " settle first.";
        else
            check.summaryEn = "Project is quiescent and can be closed.";
        if (!check.pendingItems.empty())
            check.summaryEn += " " + std::to_string(check.pendingItems.size()) +
                " pending question or approval record(s) will be preserved.";
        return check;
    }

    ProjectClosureOutcome Storage::CloseProject(std::string const& projectId, int expectedVersion,
                                                std::string const& operationId, std::string const& reason)
    {
        std::lock_guard lock(mutex_);
        return ChangeProjectClosure_locked(projectId, expectedVersion, true, operationId, reason);
    }

    ProjectClosureOutcome Storage::ReopenProject(std::string const& projectId, int expectedVersion,
                                                 std::string const& operationId, std::string const& reason)
    {
        std::lock_guard lock(mutex_);
        return ChangeProjectClosure_locked(projectId, expectedVersion, false, operationId, reason);
    }

    ProjectClosureOutcome Storage::ChangeProjectClosure_locked(std::string const& projectId, int expectedVersion,
                                                               bool close, std::string const& operationId,
                                                               std::string const& reason)
    {
        ProjectClosureOutcome outcome;
        std::string const action = close ? "COMMIT_CLOSE" : "REOPEN";
        std::string const opId = operationId.empty() ? NewUuid() : operationId;
        if (!IsUuid(opId))
            throw std::runtime_error("Invalid project closure operation identity");

        // Admission precedes every statement (AGENTS.md §11).
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            int version{};
            std::uint64_t fenceGeneration{};
            {
                Statement q(db_, "SELECT version, closed, "
                                 "coalesce(closure_status, CASE WHEN closed!=0 THEN 'CLOSED' ELSE 'OPEN' END), "
                                 "admission_fence_generation FROM projects WHERE id=?1;");
                Bind(q.value, 1, projectId);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc != SQLITE_ROW)
                {
                    Exec("ROLLBACK;");
                    outcome.reasonEn = "Project " + projectId + " was not found; no closure was recorded.";
                    return outcome;
                }
                version = sqlite3_column_int(q.value, 0);
                bool const closed = sqlite3_column_int(q.value, 1) != 0;
                std::string const closureStatus = Text(q.value, 2);
                fenceGeneration = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 3)) + 1;
                outcome.version = version;
                outcome.alreadyInTargetState = close ? (closed || closureStatus == "CLOSED")
                                                     : (!closed && closureStatus != "CLOSED");
            }

            // Operation replay is authoritative even if the project state moved
            // afterwards, so it is checked before the target state and version.
            {
                Statement q(db_, "SELECT closure_id, action, resulting_version FROM project_closures "
                                 "WHERE operation_id=?1 ORDER BY rowid ASC LIMIT 1;");
                Bind(q.value, 1, opId);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW)
                {
                    std::string const recordedAction = Text(q.value, 1);
                    if (recordedAction != action)
                        throw std::runtime_error("Closure operation identity was already used for action " +
                                                 recordedAction);
                    outcome.ok = true;
                    outcome.closureId = Text(q.value, 0);
                    outcome.version = sqlite3_column_int(q.value, 2);
                    outcome.reasonEn = "Closure operation was already recorded; no change was made.";
                    Exec("COMMIT;");
                    return outcome;
                }
            }

            if (outcome.alreadyInTargetState)
            {
                outcome.ok = true;
                outcome.reasonEn = close ? "Project is already closed; no closure was recorded."
                                         : "Project is already open; no reopening was recorded.";
                Exec("COMMIT;");
                return outcome;
            }

            // A new closure must be bound to the version the caller observed.
            // There is no sentinel that skips this check: an operation replay was
            // already answered above, and everything else gets the stale result.
            if (expectedVersion != version)
            {
                outcome.staleVersion = true;
                outcome.reasonEn = "Project version changed from " + std::to_string(expectedVersion) + " to " +
                                   std::to_string(version) + "; reload the project and try again.";
                Exec("COMMIT;");
                return outcome;
            }

            if (close)
            {
                ProjectClosureCheck const check = CanCloseProject_locked(projectId);
                outcome.pendingItems = check.pendingItems;
                if (!check.blockers.empty())
                {
                    outcome.blockers = check.blockers;
                    outcome.refusedQuiescence = true;
                    outcome.reasonEn = check.summaryEn;
                    Exec("COMMIT;");
                    return outcome;
                }
            }

            std::string predecessor;
            {
                Statement q(db_, "SELECT closure_id FROM project_closures WHERE project_id=?1 "
                                 "ORDER BY rowid DESC LIMIT 1;");
                Bind(q.value, 1, projectId);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                if (rc == SQLITE_ROW) predecessor = Text(q.value, 0);
            }

            std::string const reasonEn = reason.empty()
                ? (close ? "User requested project closure." : "User requested project reopening.")
                : reason;
            outcome.closureId = NewUuid();
            {
                Statement q(db_, "INSERT INTO project_closures(closure_id, project_id, action, operation_id, "
                                 "expected_version, resulting_version, predecessor_closure_id, fence_generation, "
                                 "blockers_json, reason_en) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,'[]',?9);");
                Bind(q.value, 1, outcome.closureId);
                Bind(q.value, 2, projectId);
                Bind(q.value, 3, action);
                Bind(q.value, 4, opId);
                // The version the update is conditional on, recorded as the basis.
                Check(sqlite3_bind_int(q.value, 5, version), db_);
                Check(sqlite3_bind_int(q.value, 6, version + 1), db_);
                Bind(q.value, 7, predecessor);
                sqlite3_bind_int64(q.value, 8, static_cast<sqlite3_int64>(fenceGeneration));
                Bind(q.value, 9, reasonEn);
                Check(sqlite3_step(q.value), db_);
            }
            {
                Statement q(db_, "UPDATE projects SET closed=?3, closure_status=?4, version=version+1, "
                                 "admission_fence_generation=?5 WHERE id=?1 AND version=?2;");
                Bind(q.value, 1, projectId);
                Check(sqlite3_bind_int(q.value, 2, version), db_);
                Check(sqlite3_bind_int(q.value, 3, close ? 1 : 0), db_);
                Bind(q.value, 4, close ? "CLOSED" : "OPEN");
                sqlite3_bind_int64(q.value, 5, static_cast<sqlite3_int64>(fenceGeneration));
                Check(sqlite3_step(q.value), db_);
                if (sqlite3_changes(db_) != 1)
                    throw std::runtime_error("Project version changed during closure");
            }
            Exec("COMMIT;");
            outcome.ok = true;
            outcome.version = version + 1;
            outcome.reasonEn = close ? "Project closed." : "Project reopened.";
            return outcome;
        }
        catch (...)
        {
            // Checked cleanup: a refusal must leave every record and byte
            // untouched, and an unproven rollback quarantines the store.
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::vector<ProjectClosureRecord> Storage::LoadProjectClosures(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        // Append-only history is read in durable insertion order. Recorded
        // timestamps can tie at millisecond resolution, so rowid is the order;
        // nothing here is ever rewritten or deleted.
        Statement q(db_, "SELECT closure_id, project_id, action, operation_id, expected_version, "
                         "resulting_version, predecessor_closure_id, fence_generation, blockers_json, "
                         "reason_en, recorded_at_utc FROM project_closures WHERE project_id=?1 "
                         "ORDER BY rowid ASC;");
        Bind(q.value, 1, projectId);
        std::vector<ProjectClosureRecord> records;
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            ProjectClosureRecord r;
            r.closureId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.action = Text(q.value, 2);
            r.operationId = Text(q.value, 3);
            r.expectedVersion = sqlite3_column_int(q.value, 4);
            r.resultingVersion = sqlite3_column_int(q.value, 5);
            r.predecessorClosureId = Text(q.value, 6);
            r.fenceGeneration = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 7));
            r.blockersJson = Text(q.value, 8);
            r.reasonEn = Text(q.value, 9);
            r.recordedAtUtc = Text(q.value, 10);
            records.push_back(std::move(r));
        }
        Check(rc, db_);
        return records;
    }
    SaveDisposition Storage::SaveContribution(std::string const& id, std::string const& submission, std::string const& body)
    {
        return SaveContribution(id, submission, body, {});
    }

    SaveDisposition Storage::SaveContribution(std::string const& id, std::string const& submission, std::string const& body, std::vector<AttachmentRecord> const& attachments)
    {
        SaveContributionDetail ignored;
        return SaveContribution(id, submission, body, attachments, ignored);
    }

    SaveDisposition Storage::SaveContribution(std::string const& id, std::string const& submission, std::string const& body, std::vector<AttachmentRecord> const& attachments, SaveContributionDetail& detail)
    {
        return SaveContribution(id, submission, body, attachments, detail, false);
    }

    SaveDisposition Storage::SaveContribution(std::string const& id, std::string const& submission, std::string const& body, std::vector<AttachmentRecord> const& attachments, SaveContributionDetail& detail, bool isControlOnly)
    {
        detail = SaveContributionDetail{};
        auto reject = [&detail](SaveDisposition d, std::string reason) {
            detail.reasonEn = std::move(reason);
            return d;
        };

        if (submission.empty() || (body.empty() && attachments.empty()))
            return reject(SaveDisposition::Conflict, "Submission identity or payload is empty.");
        // P0: Enforce 50-file limit inside Storage boundary
        if (attachments.size() > 50)
            return reject(SaveDisposition::Conflict, "The submission exceeds the 50-attachment limit.");

        // Phase 1: Pre-transaction validation, exclusive write-protection locking, and cryptographic hashing
        // Staged files are locked with FILE_SHARE_READ so that no concurrent process can modify, truncate, or overwrite them.
#ifdef _WIN32
        struct ProtectedFileLock
        {
            HANDLE handle{ INVALID_HANDLE_VALUE };
            std::wstring path{};
            bool sealed{ false };

            ~ProtectedFileLock()
            {
                if (handle != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(handle);
                }
            }
        };

        std::vector<std::unique_ptr<ProtectedFileLock>> openLocks;
        openLocks.reserve(attachments.size());
#endif
        uint64_t aggregateBytes = 0;
        for (auto const& att : attachments)
        {
            if ((!att.projectId.empty() && att.projectId != id) ||
                (!att.submissionId.empty() && att.submissionId != submission))
            {
                return reject(SaveDisposition::Conflict, "An attachment does not belong to this project and submission.");
            }
            if (att.fileSize == 0 || att.fileSize > 100ULL * 1024ULL * 1024ULL) // 100 MiB limit
            {
                return reject(SaveDisposition::Conflict, "An attachment is empty or exceeds the 100 MiB per-file limit.");
            }
            if (att.sha256.size() != 64)
            {
                return reject(SaveDisposition::Conflict, "An attachment is missing a complete SHA-256 integrity value.");
            }
            aggregateBytes += att.fileSize;
            if (aggregateBytes > 500ULL * 1024ULL * 1024ULL) // 500 MiB aggregate limit
            {
                return reject(SaveDisposition::Conflict, "The attachments exceed the 500 MiB aggregate limit.");
            }

#ifdef _WIN32
            // Verified-byte admission lock: open with exclusive write protection (FILE_SHARE_READ only).
            // This prevents any concurrent process or thread from modifying, truncating, deleting, or renaming the file.
            std::wstring stagedW = Utf8ToWide(att.storagePath);
            std::filesystem::path stagedP(stagedW);
            std::error_code ec;
            if (!std::filesystem::exists(stagedP, ec) || std::filesystem::is_directory(stagedP, ec))
            {
                return reject(SaveDisposition::Conflict,
                    "A staged attachment is missing or is not a regular file; nothing was saved.");
            }

            HANDLE h = CreateFileW(stagedW.c_str(),
                GENERIC_READ | FILE_WRITE_ATTRIBUTES,
                FILE_SHARE_READ,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (h == INVALID_HANDLE_VALUE)
            {
                // If it is already read-only (e.g. during an identical replay check), open with FILE_ATTRIBUTE_READONLY
                h = CreateFileW(stagedW.c_str(),
                    GENERIC_READ | FILE_WRITE_ATTRIBUTES,
                    FILE_SHARE_READ,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_ATTRIBUTE_READONLY,
                    nullptr);
            }
            if (h == INVALID_HANDLE_VALUE)
            {
                return reject(SaveDisposition::Conflict,
                    "A staged attachment could not be opened for verified admission; nothing was saved.");
            }

            LARGE_INTEGER sizeLi{};
            if (!GetFileSizeEx(h, &sizeLi) || static_cast<uint64_t>(sizeLi.QuadPart) != att.fileSize)
            {
                CloseHandle(h);
                return reject(SaveDisposition::Conflict,
                    "A staged attachment no longer matches its recorded size; nothing was saved.");
            }

            // Finalization independently verifies that the opened object belongs to the
            // controller-managed attachment boundary (R04). Matching recorded size and
            // digest is integrity evidence, not ownership proof: a caller that supplies
            // metadata matching an outside file is refused here, before any hashing,
            // sealing or admission. The check runs on the open handle's own final path, so
            // the object verified is the object admitted.
            {
                auto managedRootDir = ManagedAttachmentRoot();
                std::error_code rootEc;
                std::wstring canonicalRoot;
                if (std::filesystem::exists(managedRootDir, rootEc) && !rootEc)
                {
                    canonicalRoot = GetCanonicalDirectoryPath(managedRootDir.wstring());
                    if (!canonicalRoot.empty() && canonicalRoot.back() != L'\\') canonicalRoot += L'\\';
                }
                bool contained = false;
                BY_HANDLE_FILE_INFORMATION handleInfo{};
                if (!canonicalRoot.empty() && GetFileInformationByHandle(h, &handleInfo) &&
                    !(handleInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                    !(handleInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                {
                    std::wstring const canonicalFile = GetCanonicalPathFromHandle(h);
                    contained = canonicalFile.size() >= canonicalRoot.size() &&
                        _wcsnicmp(canonicalFile.c_str(), canonicalRoot.c_str(), canonicalRoot.size()) == 0;
                }
                if (!contained)
                {
                    CloseHandle(h);
                    return reject(SaveDisposition::Conflict,
                        "A staged attachment is not inside the controller-managed attachment storage boundary, "
                        "so its bytes cannot be admitted as a managed copy; nothing was saved.");
                }
            }

            // Read directly through the protected handle to compute SHA-256
            BCRYPT_ALG_HANDLE hAlg = nullptr;
            NTSTATUS bStatus = BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
            if (!BCRYPT_SUCCESS(bStatus))
            {
                CloseHandle(h);
                return reject(SaveDisposition::Conflict,
                    "The SHA-256 provider is unavailable, so attachment integrity could not be verified; nothing was saved.");
            }

            DWORD hashObjSize = 0, dataLen = 0;
            bStatus = BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, (PBYTE)&hashObjSize, sizeof(DWORD), &dataLen, 0);
            if (!BCRYPT_SUCCESS(bStatus))
            {
                BCryptCloseAlgorithmProvider(hAlg, 0);
                CloseHandle(h);
                return reject(SaveDisposition::Conflict,
                    "The SHA-256 provider could not report its state, so attachment integrity could not be verified; nothing was saved.");
            }

            std::vector<BYTE> hashObj(hashObjSize);
            BCRYPT_HASH_HANDLE hHash = nullptr;
            bStatus = BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0);
            if (!BCRYPT_SUCCESS(bStatus))
            {
                BCryptCloseAlgorithmProvider(hAlg, 0);
                CloseHandle(h);
                return reject(SaveDisposition::Conflict,
                    "A SHA-256 operation could not be started, so attachment integrity could not be verified; nothing was saved.");
            }

            constexpr DWORD BUFFER_SIZE = 64 * 1024;
            std::vector<BYTE> buffer(BUFFER_SIZE);
            DWORD bytesRead = 0;
            uint64_t actualBytes = 0;
            SetFilePointer(h, 0, nullptr, FILE_BEGIN);
            // A failed read is NOT end-of-file. The previous loop
            // (ReadFile(...) && bytesRead > 0) treated a read error as a clean EOF and
            // ignored the BCryptHashData result, so a truncated or partly unreadable
            // attachment could still produce a digest that was compared as if complete.
            for (;;)
            {
                if (!ReadFile(h, buffer.data(), BUFFER_SIZE, &bytesRead, nullptr))
                {
                    BCryptDestroyHash(hHash);
                    BCryptCloseAlgorithmProvider(hAlg, 0);
                    CloseHandle(h);
                    return reject(SaveDisposition::Conflict,
                        "A staged attachment could not be read in full, so its integrity is unverified; nothing was saved.");
                }
                if (bytesRead == 0) break;

                actualBytes += bytesRead;
                bStatus = BCryptHashData(hHash, buffer.data(), bytesRead, 0);
                if (!BCRYPT_SUCCESS(bStatus))
                {
                    BCryptDestroyHash(hHash);
                    BCryptCloseAlgorithmProvider(hAlg, 0);
                    CloseHandle(h);
                    return reject(SaveDisposition::Conflict,
                        "A SHA-256 operation failed while verifying a staged attachment; nothing was saved.");
                }
            }

            if (actualBytes != att.fileSize)
            {
                BCryptDestroyHash(hHash);
                BCryptCloseAlgorithmProvider(hAlg, 0);
                CloseHandle(h);
                return reject(SaveDisposition::Conflict,
                    "A staged attachment is not the length it was recorded with, so its integrity is unverified; nothing was saved.");
            }

            BYTE hashBytes[32];
            bStatus = BCryptFinishHash(hHash, hashBytes, 32, 0);
            BCryptDestroyHash(hHash);
            BCryptCloseAlgorithmProvider(hAlg, 0);
            if (!BCRYPT_SUCCESS(bStatus))
            {
                CloseHandle(h);
                return reject(SaveDisposition::Conflict,
                    "The SHA-256 digest of a staged attachment could not be finalized, so integrity is unverified; nothing was saved.");
            }

            std::ostringstream ss;
            for (int i = 0; i < 32; ++i)
            {
                ss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hashBytes[i]);
            }
            std::string computedHash = ss.str();
            if (computedHash != att.sha256)
            {
                CloseHandle(h);
                return reject(SaveDisposition::Conflict,
                    "A staged attachment no longer matches its recorded SHA-256 digest; nothing was saved.");
            }

            auto lockPtr = std::make_unique<ProtectedFileLock>();
            lockPtr->handle = h;
            lockPtr->path = stagedW;
            openLocks.push_back(std::move(lockPtr));
#endif
        }

        std::string const currentManifest = ComputeAttachmentManifest(attachments);

        // Phase 2: Short, lightweight SQLite write transaction
        std::lock_guard lock(mutex_);
        bool began=false;
        bool duplicate=false;

        // Rolls back and reports the PROVEN physical transaction state. A ROLLBACK that
        // reports failure does not by itself prove a transaction is still open, so the
        // connection's own autocommit state decides. Only a connection that is still inside
        // a transaction is quarantined; that case can no longer be used safely and every
        // later transaction attempt fails closed with an explicit reason.
        // Restores the attributes of files this operation sealed. Called only when the
        // transaction outcome is proven to be "not committed": on an unknown commit the
        // sealed state may be the only remaining evidence that these bytes were bound to a
        // contribution, so it is preserved and the outcome is reconciled instead.
        auto compensateSealedFiles = [&]() -> bool {
            bool allRestored = true;
#ifdef _WIN32
            for (auto& lockPtr : openLocks)
            {
                if (!lockPtr->sealed) continue;
                // The return code is checked: an attribute restore that silently failed
                // would leave a file the reader can no longer remove or re-attach, and the
                // caller must be told that rather than assume a clean rollback.
                if (SetFileAttributesW(lockPtr->path.c_str(), FILE_ATTRIBUTE_NORMAL))
                {
                    lockPtr->sealed = false;
                }
                else
                {
                    allRestored = false;
                }
            }
#endif
            return allRestored;
        };

        auto rollbackAndReject = [&](SaveDisposition disposition, std::string reason) -> SaveDisposition {
            detail.reasonEn = std::move(reason);
            char* message = nullptr;
            int rc = SQLITE_OK;
            if (forceRollbackFailureForTesting_)
            {
                // Inject the observable failure mode: the rollback reports an error while the
                // connection is still inside the transaction. SQLITE_ERROR is 1 and is not
                // declared by every SDK shim, so the value is named locally.
                constexpr int kInjectedRollbackError = 1;
                forceRollbackFailureForTesting_ = false;
                rc = kInjectedRollbackError;
            }
            else
            {
                rc = sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &message);
            }
            if (rc != SQLITE_OK)
            {
                std::string failure = message ? message : sqlite3_errmsg(db_);
                if (message) sqlite3_free(message);

                if (sqlite3_get_autocommit(db_) != 0)
                {
                    // No transaction remains open; the rollback is effective even though
                    // SQLite reported an error (for example "no transaction is active").
                    detail.rollbackConfirmed = true;
                    detail.connectionUsable = true;
                }
                else
                {
                    detail.rollbackConfirmed = false;
                    detail.connectionUsable = false;
                    poisoned_ = true;
                    detail.reasonEn += " The transaction rollback could not be confirmed (" + failure +
                        "); the physical outcome is UNKNOWN. The store is quarantined until it is "
                        "reopened and the submission outcome is reconciled.";
                    return SaveDisposition::Unknown;
                }
            }
            // The rollback is proven, so no file this operation sealed is bound to a
            // contribution any more: restore it. Before this compensation existed, a
            // failure on the second attachment left the first one read-only for good, which
            // also made it unremovable through the ordinary path.
            if (!compensateSealedFiles())
            {
                detail.reasonEn += " One or more already-sealed attachments could not have their "
                    "read-only attribute restored; they may still be read-only on disk.";
            }
            return disposition;
        };

        try
        {
            Exec("BEGIN IMMEDIATE;"); began=true;
            {
                Statement p(db_, "SELECT closed FROM projects WHERE id=?1;");
                Bind(p.value,1,id);
                if (sqlite3_step(p.value)!=SQLITE_ROW || sqlite3_column_int(p.value,0)!=0)
                {
                    return rollbackAndReject(SaveDisposition::RejectedClosed,
                        "The project is closed; an explicit Reopen Project is required before saving.");
                }
            }

            // Check if contribution is already committed (replay / duplicate check)
            bool alreadyCommitted = false;
            std::string storedProject;
            std::string storedBody;
            {
                Statement stored(db_, "SELECT project_id,body FROM contributions WHERE submission_id=?1;");
                Bind(stored.value,1,submission);
                if (sqlite3_step(stored.value)==SQLITE_ROW)
                {
                    alreadyCommitted = true;
                    storedProject = Text(stored.value,0);
                    storedBody = Text(stored.value,1);
                }
            }

            // Check pending submission
            {
                Statement pending(db_, "SELECT submission_id,body,attachment_manifest FROM pending_submissions WHERE project_id=?1;");
                Bind(pending.value,1,id);
                if(sqlite3_step(pending.value)==SQLITE_ROW)
                {
                    if(Text(pending.value,0)!=submission ||
                       ReadDraft(Text(pending.value,1))!=body ||
                       Text(pending.value,2)!=currentManifest)
                    {
                        return rollbackAndReject(SaveDisposition::Conflict,
                            "Another submission is pending for this project, or this submission's text or attachments changed. "
                            "The pending submission was left untouched.");
                    }
                }
                else
                {
                    // Pending retired only by a successful commit; identical replay is allowed.
                    if (!alreadyCommitted)
                    {
                        return rollbackAndReject(SaveDisposition::Conflict,
                            "This submission was never staged for this project and cannot be saved. Recreate the message and try again.");
                    }
                    if (storedProject != id)
                    {
                        return rollbackAndReject(SaveDisposition::Conflict,
                            "This submission identity already belongs to a different project; it was not reused.");
                    }
                    if (storedBody != body)
                    {
                        return rollbackAndReject(SaveDisposition::Conflict,
                            "This submission is already saved with different message text; it was not treated as a replay.");
                    }
                }
            }

            if (alreadyCommitted)
            {
                if (storedProject!=id || storedBody!=body)
                {
                    return rollbackAndReject(SaveDisposition::Conflict,
                        "This submission identity already belongs to a different project or message text; it was not overwritten.");
                }

                // Bind submission identity to the complete attachment set
                Statement commAtt(db_, "SELECT attachment_id, file_size, sha256 FROM attachments WHERE submission_id=?1 ORDER BY attachment_id;");
                Bind(commAtt.value, 1, submission);
                std::vector<AttachmentRecord> existingAtts;
                int arc{};
                while ((arc = sqlite3_step(commAtt.value)) == SQLITE_ROW)
                {
                    AttachmentRecord ar;
                    ar.id = Text(commAtt.value, 0);
                    ar.fileSize = static_cast<uint64_t>(sqlite3_column_int64(commAtt.value, 1));
                    ar.sha256 = Text(commAtt.value, 2);
                    existingAtts.push_back(std::move(ar));
                }
                Check(arc, db_);
                std::string existingManifest = ComputeAttachmentManifest(existingAtts);
                if (existingManifest != currentManifest)
                {
                    // Reject changed payloads instead of reporting them as duplicates
                    return rollbackAndReject(SaveDisposition::Conflict,
                        "This submission is already saved with a different attachment set; it was not treated as a replay.");
                }
                duplicate=true;
            }
            else
            {
                // Validate exact staging identity, ownership, draft status, and manifest completeness.
                // The completeness test counts EVERY draft row, not only the READY ones. A
                // READY-only count is satisfied by supplying the ready subset while a
                // rejected sibling is quietly left behind, which would commit a payload the
                // reader never approved.
                {
                    Statement draftTotals(db_, "SELECT coalesce(count(*),0), coalesce(sum(CASE WHEN status='READY' THEN 1 ELSE 0 END),0) FROM draft_attachments WHERE project_id=?1;");
                    Bind(draftTotals.value, 1, id);
                    if (sqlite3_step(draftTotals.value) != SQLITE_ROW)
                    {
                        return rollbackAndReject(SaveDisposition::Conflict,
                            "The draft attachment set could not be read; the message was not submitted.");
                    }
                    int const totalDrafts = sqlite3_column_int(draftTotals.value, 0);
                    int const readyDrafts = sqlite3_column_int(draftTotals.value, 1);
                    if (totalDrafts != readyDrafts)
                    {
                        return rollbackAndReject(SaveDisposition::Conflict,
                            "One or more draft attachments are not ready, so the draft is incomplete. "
                            "The message was not submitted and the original draft is preserved; remove or "
                            "re-attach the affected attachment and try again.");
                    }
                    if (readyDrafts != static_cast<int>(attachments.size()))
                    {
                        return rollbackAndReject(SaveDisposition::Conflict,
                            "The draft attachment set changed before it could be saved; the message was not submitted.");
                    }
                }

                for (auto const& att : attachments)
                {
                    Statement checkDraft(db_, "SELECT file_size, sha256, staged_path, status FROM draft_attachments WHERE project_id=?1 AND attachment_id=?2;");
                    Bind(checkDraft.value, 1, id);
                    Bind(checkDraft.value, 2, att.id);
                    if (sqlite3_step(checkDraft.value) != SQLITE_ROW)
                    {
                        return rollbackAndReject(SaveDisposition::Conflict,
                            "A submitted attachment is no longer a draft of this project; the message was not submitted.");
                    }
                    if (Text(checkDraft.value, 3) != "READY" ||
                        static_cast<uint64_t>(sqlite3_column_int64(checkDraft.value, 0)) != att.fileSize ||
                        Text(checkDraft.value, 1) != att.sha256 ||
                        Text(checkDraft.value, 2) != att.storagePath)
                    {
                        return rollbackAndReject(SaveDisposition::Conflict,
                            "A submitted attachment is not ready or no longer matches its verified size, digest or staging path; the message was not submitted.");
                    }
                }

                Statement p(db_, "INSERT INTO contributions(project_id,submission_id,body,is_control_only) VALUES(?1,?2,?3,?4);");
                Bind(p.value,1,id); Bind(p.value,2,submission); Bind(p.value,3,body);
                sqlite3_bind_int(p.value,4,isControlOnly ? 1 : 0);
                Check(sqlite3_step(p.value),db_);

                // Atomically link verified attachments to this submission
                for (auto const& att : attachments)
                {
                    Statement ins(db_, "INSERT INTO attachments(attachment_id,project_id,submission_id,file_name,file_size,sha256,detected_type,storage_path,source_path,status,error_message,version) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12);");
                    Bind(ins.value,1,att.id);
                    Bind(ins.value,2,id);
                    Bind(ins.value,3,submission);
                    Bind(ins.value,4,att.fileName);
                    sqlite3_bind_int64(ins.value,5,static_cast<sqlite3_int64>(att.fileSize));
                    Bind(ins.value,6,att.sha256);
                    Bind(ins.value,7,att.detectedType);
                    Bind(ins.value,8,att.storagePath);
                    Bind(ins.value,9,att.sourcePath);
                    Bind(ins.value,10,"COMMITTED");
                    Bind(ins.value,11,att.errorMessage);
                    sqlite3_bind_int64(ins.value,12,static_cast<sqlite3_int64>(att.version > 0 ? att.version : 1));
                    Check(sqlite3_step(ins.value),db_);
                }
                // Verified-byte finalization gate: seal committed files and verify attribute before transaction commit
#ifdef _WIN32
                std::size_t sealIndex = 0;
                for (auto& lockPtr : openLocks)
                {
                    // Injected failure: skip the seal for one attachment so the verification
                    // below fails, exercising the compensation path deterministically.
                    bool const injectSealFailure = (sealIndex == sealFailureIndexForTesting_);
                    ++sealIndex;

                    FILE_BASIC_INFO basicInfo{};
                    if (!injectSealFailure &&
                        GetFileInformationByHandleEx(lockPtr->handle, FileBasicInfo, &basicInfo, sizeof(basicInfo)))
                    {
                        basicInfo.FileAttributes |= FILE_ATTRIBUTE_READONLY;
                        SetFileInformationByHandle(lockPtr->handle, FileBasicInfo, &basicInfo, sizeof(basicInfo));
                    }
                    if (!injectSealFailure)
                    {
                        SetFileAttributesW(lockPtr->path.c_str(), FILE_ATTRIBUTE_READONLY);
                    }
                    DWORD attr = GetFileAttributesW(lockPtr->path.c_str());
                    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_READONLY))
                    {
                        return rollbackAndReject(SaveDisposition::Conflict,
                            "A verified attachment could not be sealed read-only before commit; the message was not submitted.");
                    }
                    lockPtr->sealed = true;
                }
#endif
            }

            // Draft and draft-attachment cleanup belongs to the ORIGINAL submission only.
            // On an identical replay the contribution is already committed and any newer
            // draft or newer draft attachments written since that commit must survive
            // unchanged; clearing them would silently destroy unsent user work.
            if (!duplicate)
            {
                {
                    Statement p(db_, "UPDATE projects SET draft='' WHERE id=?1;");
                    Bind(p.value,1,id);Check(sqlite3_step(p.value),db_);
                }
                {
                    Statement clrDraft(db_, "DELETE FROM draft_attachments WHERE project_id=?1;");
                    Bind(clrDraft.value,1,id);Check(sqlite3_step(clrDraft.value),db_);
                }
            }
            // The pending row is scoped to this exact submission, so retiring it is safe on
            // both paths: an unrelated newer pending submission cannot be reached here
            // (it is refused as a Conflict above), and this row has already been verified
            // to belong to the submission being saved or replayed.
            {
                Statement cleared(db_, "DELETE FROM pending_submissions WHERE project_id=?1 AND submission_id=?2;");
                Bind(cleared.value,1,id);Bind(cleared.value,2,submission);Check(sqlite3_step(cleared.value),db_);
            }
            Exec("COMMIT;");
            detail.rollbackConfirmed = true;
            detail.connectionUsable = true;
            detail.reasonEn = duplicate ? "This submission was already saved; its existing outcome is returned."
                                        : "The contribution was committed.";
        }
        catch (std::exception const& e)
        {
            // Compensation happens AFTER the transaction state is established, not before.
            // Unsealing first would turn a file back into a writable object even when the
            // commit outcome is unknown and the bytes may already be bound to a contribution.
            // Preserve the reason instead of returning a bare Unknown, and establish the
            // actual transaction state. A failure to roll back is NOT reported as a definite
            // rollback: if a transaction is still open the connection is quarantined and the
            // outcome stays UNKNOWN so the caller reconciles instead of retrying blindly.
            std::string reason = e.what();
            detail.reasonEn = reason;

            bool const wasInTransaction = (sqlite3_get_autocommit(db_) == 0);
            if (!began && !wasInTransaction)
            {
                // The failure happened before the transaction started; nothing was written
                // and nothing was sealed.
                detail.rollbackConfirmed = true;
                detail.connectionUsable = !poisoned_;
                detail.reasonEn = "The submission could not be prepared for saving: " + reason +
                    ". Nothing was written.";
                return SaveDisposition::Unknown;
            }

            char* message = nullptr;
            int const rc = sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &message);
            if (rc != SQLITE_OK)
            {
                std::string rollbackFailure = message ? message : sqlite3_errmsg(db_);
                if (message) sqlite3_free(message);
                reason += " (rollback failed: " + rollbackFailure + ")";
            }

            bool const stillInTransaction = (sqlite3_get_autocommit(db_) == 0);
            detail.rollbackConfirmed = !stillInTransaction;
            detail.connectionUsable = !stillInTransaction;
            if (stillInTransaction)
            {
                poisoned_ = true;
                detail.reasonEn = "The submission outcome is UNKNOWN: " + reason +
                    ". The transaction could not be rolled back, so the store is quarantined; "
                    "the submission must be reconciled before it is retried.";
            }
            else
            {
                // Proven not committed, so the sealed files are bound to nothing.
                detail.reasonEn = "The submission was not saved: " + reason +
                    ". The transaction was rolled back and the store is usable; the message can be retried safely.";
                if (!compensateSealedFiles())
                {
                    detail.reasonEn += " One or more already-sealed attachments could not have their "
                        "read-only attribute restored; they may still be read-only on disk.";
                }
            }
            return SaveDisposition::Unknown;
        }

        return duplicate ? SaveDisposition::Duplicate : SaveDisposition::Saved;
    }

    // Helper: fetch attachments for a batch of submission IDs in one query.
// Returns false (without throwing) if the statement cannot be prepared; callers
// treat that as "no attachment info available" for those submissions, which is
// the safe degrade-closed behavior for a read-only projection. A stepping
// failure throws so it cannot be silently mistaken for an empty result set.
// Uses raw SQLite C API so it can be a free function (not a Storage member).
    static bool FetchAttachmentsForSubmissions(sqlite3* db, const std::vector<std::string>& submissionIds, std::unordered_map<std::string, std::vector<AttachmentRecord>>& outAttachments)
    {
        if (submissionIds.empty()) return true;

        struct StatementCloser
        {
            sqlite3_stmt* stmt{nullptr};
            ~StatementCloser() { if (stmt) sqlite3_finalize(stmt); }
        };

        auto columnText = [](sqlite3_stmt* stmt, int column) -> std::string
        {
            auto const* ptr = sqlite3_column_text(stmt, column);
            auto length = sqlite3_column_bytes(stmt, column);
            if (!ptr || length <= 0) return {};
            return {reinterpret_cast<char const*>(ptr), static_cast<size_t>(length)};
        };

        std::string placeholders;
        placeholders.reserve(submissionIds.size() * 2);
        for (size_t i = 0; i < submissionIds.size(); ++i)
        {
            if (i > 0) placeholders += ",";
            placeholders += "?";
        }
        std::string sql = "SELECT attachment_id,project_id,submission_id,file_name,file_size,sha256,detected_type,storage_path,source_path,status,error_message,version,created_at FROM attachments WHERE submission_id IN (" + placeholders + ") ORDER BY rowid;";

        StatementCloser closer{};
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &closer.stmt, nullptr) != SQLITE_OK)
        {
            return false;
        }

        for (size_t i = 0; i < submissionIds.size(); ++i)
        {
            int bindRc = sqlite3_bind_text(closer.stmt, static_cast<int>(i + 1), submissionIds[i].c_str(), -1, SQLITE_TRANSIENT);
            if (bindRc != SQLITE_OK)
            {
                throw std::runtime_error(sqlite3_errmsg(db));
            }
        }

        int attRc = SQLITE_OK;
        while ((attRc = sqlite3_step(closer.stmt)) == SQLITE_ROW)
        {
            AttachmentRecord attRec{
                columnText(closer.stmt, 0),
                columnText(closer.stmt, 1),
                columnText(closer.stmt, 2),
                columnText(closer.stmt, 3),
                static_cast<uint64_t>(sqlite3_column_int64(closer.stmt, 4)),
                columnText(closer.stmt, 5),
                columnText(closer.stmt, 6),
                columnText(closer.stmt, 7),
                columnText(closer.stmt, 8),
                columnText(closer.stmt, 9),
                columnText(closer.stmt, 10),
                static_cast<uint64_t>(sqlite3_column_int64(closer.stmt, 11)),
                columnText(closer.stmt, 12)
            };
            outAttachments[attRec.submissionId].push_back(std::move(attRec));
        }
        if (attRc != SQLITE_DONE && attRc != SQLITE_OK)
        {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        return true;
    }

    ContributionsPage Storage::ContributionsPaged(ContributionsQuery const& query)
    {
        ContributionsPage page;
        if (query.projectId.empty() || query.limit == 0)
        {
            page.errorMessage = "Invalid query: projectId empty or limit zero";
            return page;
        }

        std::lock_guard lock(mutex_);

        size_t limit = query.limit;
        if (limit > 200) limit = 200; // hard cap

        std::string sql;
        if (query.beforeRowId == 0)
        {
            // Newest page: fetch latest N contributions, ordered newest-first for display
            sql = "SELECT row_id, submission_id, body, created_at, is_control_only FROM contributions WHERE project_id = ?1 ORDER BY row_id DESC LIMIT ?2;";
        }
        else
        {
            // Older page: fetch N contributions before the given row_id, ordered newest-first
            sql = "SELECT row_id, submission_id, body, created_at, is_control_only FROM contributions WHERE project_id = ?1 AND row_id < ?2 ORDER BY row_id DESC LIMIT ?3;";
        }

        Statement p(db_, sql.c_str());
        if (query.beforeRowId == 0)
        {
            Bind(p.value, 1, query.projectId);
            sqlite3_bind_int64(p.value, 2, static_cast<sqlite3_int64>(limit));
        }
        else
        {
            Bind(p.value, 1, query.projectId);
            sqlite3_bind_int64(p.value, 2, query.beforeRowId);
            sqlite3_bind_int64(p.value, 3, static_cast<sqlite3_int64>(limit));
        }

        std::vector<Contribution> contributions;
        contributions.reserve(limit);
        std::vector<std::string> submissionIds;
        submissionIds.reserve(limit);
        std::int64_t oldestRowId = 0;

        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(p.value)) == SQLITE_ROW)
        {
            std::int64_t rowId = sqlite3_column_int64(p.value, 0);
            std::string subId = Text(p.value, 1);
            std::string body = Text(p.value, 2);
            std::string createdAt = Text(p.value, 3);

            Contribution c{subId, body, createdAt};
            c.isControlOnly = sqlite3_column_int(p.value, 4) != 0;
            contributions.push_back(std::move(c));
            submissionIds.push_back(subId);
            oldestRowId = rowId;
        }
        Check(rc, db_);

        // Fetch all attachments for this page in one batched query
        std::unordered_map<std::string, std::vector<AttachmentRecord>> attachmentsBySubmission;

        // Attach to contributions. SQL returns newest-first; reverse to
        // oldest-first for presentation so the timeline reads chronologically
        // top-to-bottom. oldestRowId is the row_id of the oldest item in the
        // page (the first item after reversal) and serves as the keyset cursor
        // for fetching even older messages.
        bool attachmentsOk = true;
        if (!FetchAttachmentsForSubmissions(db_, submissionIds, attachmentsBySubmission))
        {
            attachmentsOk = false;
        }
        for (std::size_t i = contributions.size(); i-- > 0;)
        {
            auto& c = contributions[i];
            auto it = attachmentsBySubmission.find(c.submissionId);
            if (it != attachmentsBySubmission.end())
            {
                c.attachments = std::move(it->second);
            }
            page.items.push_back(std::move(c));
        }

        // oldestRowId must be the row_id of the oldest item in this page.
        // We already walked newest-first, so track the last rowId seen.
        // Determine if there are more older messages before this page's oldest.
        if (page.items.size() == limit && !page.items.empty())
        {
            std::string countSql = "SELECT 1 FROM contributions WHERE project_id = ?1 AND row_id < ?2 LIMIT 1;";
            Statement countStmt(db_, countSql.c_str());
            Bind(countStmt.value, 1, query.projectId);
            sqlite3_bind_int64(countStmt.value, 2, oldestRowId);
            int countRc = sqlite3_step(countStmt.value);
            if (countRc == SQLITE_ROW)
            {
                page.hasMore = true;
                page.oldestRowId = oldestRowId;
            }
            Check(countRc, db_);
        }

        if (!attachmentsOk)
        {
            page.errorMessage = "Attachment records could not be read for this page.";
        }

        return page;
    }

    // Legacy full-load kept for compatibility; NOT recommended for production use
        // with large histories. Pages through ContributionsPaged until complete so
        // callers get every contribution rather than a silently truncated page.
        std::vector<Contribution> Storage::Contributions(std::string const& id)
        {
            std::vector<Contribution> result;
            std::int64_t beforeRowId = 0;
            bool hasMore = true;
            while (hasMore)
            {
                ContributionsQuery query;
                query.projectId = id;
                query.limit = 200;
                query.beforeRowId = beforeRowId;
                ContributionsPage page = ContributionsPaged(query);
                if (!page.errorMessage.empty())
                {
                    // A page whose attachment batch could not be read leaves the
                    // composite result incomplete. A caller of this legacy method
                    // expects the whole history; returning what was collected so
                    // far would silently turn a complete-history read into a
                    // partial one. Throw instead — partial success is refused.
                    throw std::runtime_error("History could not be read completely: " + page.errorMessage);
                }
                result.insert(result.begin(), std::make_move_iterator(page.items.begin()), std::make_move_iterator(page.items.end()));
                hasMore = page.hasMore;
                beforeRowId = page.oldestRowId;
                if (!hasMore || page.items.empty())
                {
                    break;
                }
            }
            return result;
        }

    // Resolves the storage row identity of one saved contribution. Serialized
    // under the store mutex like every other SQL user of db_: the value is a
    // cursor for a subsequent bounded read, so a racing save merely means the
    // resolved window is built from the ordering that existed at that read.
        std::optional<std::int64_t> Storage::RowIdForSubmission(std::string const& projectId, std::string const& submissionId)
        {
            if (projectId.empty() || submissionId.empty()) return std::nullopt;
            std::lock_guard lock(mutex_);
            Statement q(db_, "SELECT row_id FROM contributions WHERE project_id=?1 AND submission_id=?2 LIMIT 1;");
            Bind(q.value, 1, projectId);
            Bind(q.value, 2, submissionId);
            int rc = sqlite3_step(q.value);
            if (rc == SQLITE_ROW)
            {
                return std::optional<std::int64_t>{sqlite3_column_int64(q.value, 0)};
            }
            Check(rc, db_);
            return std::nullopt;
        }

    // Loads a bounded window centered on a row identity already resolved for the
    // same project. The older half is fetched newest-first (rows <= center) and
    // reversed, the same keyset discipline as ContributionsPaged; the newer half
    // is fetched ascending (rows > center). The halves are disjoint by row_id, so
    // the concatenation holds exactly one entry per row with no duplicates and no
    // gap. The center row itself is always included, so the caller navigates by
    // the exact submission id and finds it in the rebuilt timeline.
        ContributionsPage Storage::ContributionsWindow(ContributionsWindowQuery const& query)
    {
        ContributionsPage page;
        // Zero-count behavior: beforeCount must be >= 1 because it counts messages at or older
        // than centerRowId inclusive of centerRowId; a count of 0 would exclude the center row.
        // centerRowId must be > 0 and projectId non-empty.
        if (query.projectId.empty() || query.centerRowId <= 0 || query.beforeCount == 0)
        {
            page.errorMessage = "The history window request is not valid.";
            return page;
        }

        // Bounded window limits: clamp each half to kMaxWindowHalfCount (50).
        // Total items cannot exceed kMaxWindowTotalCount (100).
        // SIZE_MAX and any count > 50 safely clamp to 50, avoiding negative SQLite LIMIT values.
        size_t const beforeLimit = (query.beforeCount > kMaxWindowHalfCount)
            ? kMaxWindowHalfCount
            : query.beforeCount;
        size_t const afterLimit = (query.afterCount > kMaxWindowHalfCount)
            ? kMaxWindowHalfCount
            : query.afterCount;

        // Same serialization discipline as ContributionsPaged: every SQL user
        // of db_ holds the store mutex. Nothing below re-acquires it.
        std::lock_guard lock(mutex_);

        std::int64_t oldestRowId = query.centerRowId;
        std::vector<Contribution> older; // fetched newest-first; rows <= center
        bool centerRowSeen = false;
        {
            Statement p(db_, "SELECT row_id,submission_id,body,created_at,is_control_only FROM contributions WHERE project_id=?1 AND row_id<=?2 ORDER BY row_id DESC LIMIT ?3;");
            Bind(p.value, 1, query.projectId);
            sqlite3_bind_int64(p.value, 2, query.centerRowId);
            sqlite3_bind_int64(p.value, 3, static_cast<sqlite3_int64>(beforeLimit));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(p.value)) == SQLITE_ROW)
            {
                std::int64_t rowId = sqlite3_column_int64(p.value, 0);
                if (rowId == query.centerRowId) centerRowSeen = true;
                Contribution oc{Text(p.value, 1), Text(p.value, 2), Text(p.value, 3)};
                oc.isControlOnly = sqlite3_column_int(p.value, 4) != 0;
                older.push_back(std::move(oc));
                oldestRowId = rowId; // rows walk down to the oldest included
            }
            Check(rc, db_);
        }

        // The center row must belong to this project; a foreign or vanished
        // row identity is an explicit refusal, never an arbitrary window.
        if (!centerRowSeen)
        {
            page.errorMessage = "That saved message is no longer part of this project's recorded history.";
            return page;
        }

        std::vector<std::string> olderIds;
        olderIds.reserve(older.size());
        for (auto const& c : older) olderIds.push_back(c.submissionId);
        std::unordered_map<std::string, std::vector<AttachmentRecord>> olderAtts;
        bool attachmentsOk = FetchAttachmentsForSubmissions(db_, olderIds, olderAtts);
        // Merge attachments while still newest-first, then reverse to ascending.
        for (auto& c : older)
        {
            auto it = olderAtts.find(c.submissionId);
            if (it != olderAtts.end()) c.attachments = std::move(it->second);
        }
        std::reverse(older.begin(), older.end());

        std::vector<Contribution> newer; // ascending; rows > center
        if (afterLimit > 0)
        {
            Statement p(db_, "SELECT row_id,submission_id,body,created_at,is_control_only FROM contributions WHERE project_id=?1 AND row_id>?2 ORDER BY row_id ASC LIMIT ?3;");
            Bind(p.value, 1, query.projectId);
            sqlite3_bind_int64(p.value, 2, query.centerRowId);
            sqlite3_bind_int64(p.value, 3, static_cast<sqlite3_int64>(afterLimit));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(p.value)) == SQLITE_ROW)
            {
                Contribution nc{Text(p.value, 1), Text(p.value, 2), Text(p.value, 3)};
                nc.isControlOnly = sqlite3_column_int(p.value, 4) != 0;
                newer.push_back(std::move(nc));
            }
            Check(rc, db_);
        }

        std::vector<std::string> newerIds;
        newerIds.reserve(newer.size());
        for (auto const& c : newer) newerIds.push_back(c.submissionId);
        std::unordered_map<std::string, std::vector<AttachmentRecord>> newerAtts;
        if (!newerIds.empty() && !FetchAttachmentsForSubmissions(db_, newerIds, newerAtts)) attachmentsOk = false;
        for (auto& c : newer)
        {
            auto it = newerAtts.find(c.submissionId);
            if (it != newerAtts.end()) c.attachments = std::move(it->second);
        }

        page.items = std::move(older);
        for (auto& c : newer) page.items.push_back(std::move(c));

        // hasMore reports whether even older rows exist, so a jumped-to window
        // continues the ordinary older-history keyset cursor without a special case.
        {
            Statement p(db_, "SELECT 1 FROM contributions WHERE project_id=?1 AND row_id<?2 LIMIT 1;");
            Bind(p.value, 1, query.projectId);
            sqlite3_bind_int64(p.value, 2, oldestRowId);
            int rc = sqlite3_step(p.value);
            if (rc == SQLITE_ROW)
            {
                page.hasMore = true;
                page.oldestRowId = oldestRowId;
            }
            Check(rc, db_);
        }

        if (!attachmentsOk)
        {
            page.errorMessage = "Attachment records could not be read for this history window.";
        }

        return page;
    }

    MessageSearchResult Storage::SearchUserMessages(MessageSearchQuery const& query)
    {
        MessageSearchResult result;
        if (query.projectId.empty())
        {
            return result;
        }

        std::string queryText = query.queryText;
        if (queryText.size() > 1000)
        {
            queryText = queryText.substr(0, 1000);
        }

        if (queryText.empty())
        {
            result.isComplete = true;
            result.totalMatches = 0;
            result.hasMore = false;
            return result;
        }

        size_t limit = query.limit;
        if (limit == 0) limit = 20;
        if (limit > 100) limit = 100;
        size_t offset = (query.offset > 1000000) ? 1000000 : query.offset;

        std::lock_guard lock(mutex_);
        try
        {
            std::string pattern = "%" + EscapeLike(queryText) + "%";

            // Count total matches
            {
                Statement countStmt(db_, "SELECT count(*) FROM contributions WHERE project_id = ?1 AND body LIKE ?2 ESCAPE '\\';");
                Bind(countStmt.value, 1, query.projectId);
                Bind(countStmt.value, 2, pattern);
                int rc = sqlite3_step(countStmt.value);
                if (rc == SQLITE_ROW)
                {
                    result.totalMatches = static_cast<size_t>(sqlite3_column_int64(countStmt.value, 0));
                }
            }

            // Fetch matching page
            {
                Statement dataStmt(db_, "SELECT submission_id, body, created_at FROM contributions WHERE project_id = ?1 AND body LIKE ?2 ESCAPE '\\' ORDER BY row_id ASC LIMIT ?3 OFFSET ?4;");
                Bind(dataStmt.value, 1, query.projectId);
                Bind(dataStmt.value, 2, pattern);
                sqlite3_bind_int64(dataStmt.value, 3, static_cast<sqlite3_int64>(limit));
                sqlite3_bind_int64(dataStmt.value, 4, static_cast<sqlite3_int64>(offset));

                int rc = SQLITE_OK;
                while ((rc = sqlite3_step(dataStmt.value)) == SQLITE_ROW)
                {
                    result.matches.push_back(MessageMatch{
                        Text(dataStmt.value, 0),
                        Text(dataStmt.value, 1),
                        Text(dataStmt.value, 2)
                    });
                }
                Check(rc, db_);
            }

            result.hasMore = (offset + result.matches.size() < result.totalMatches);
            result.isComplete = true;
        }
        catch (std::exception const& e)
        {
            result.isComplete = false;
            result.errorMessage = e.what();
        }
        return result;
    }

    void Storage::RefusePendingManifestMutation_locked(
        std::string const& projectId,
        std::string const& attachmentId,
        std::string const& newStatus,
        std::string const& newSha256,
        std::uint64_t newSize,
        std::string const& newPath)
    {
        Statement pending(db_, "SELECT submission_id FROM pending_submissions WHERE project_id=?1;");
        Bind(pending.value, 1, projectId);
        if (sqlite3_step(pending.value) != SQLITE_ROW) return; // nothing is locked

        Statement current(db_, "SELECT status, sha256, file_size, staged_path FROM draft_attachments WHERE project_id=?1 AND attachment_id=?2;");
        Bind(current.value, 1, projectId);
        Bind(current.value, 2, attachmentId);
        if (sqlite3_step(current.value) != SQLITE_ROW)
        {
            // A brand-new row. A non-READY row is not part of the locked manifest, so
            // recording a failed attachment is still allowed while a submission is
            // pending - the Action Center is expected to show both obligation kinds.
            // A READY row would widen the payload the reader is being asked to reconcile,
            // and is refused.
            if (newStatus != "READY") return;
            throw std::runtime_error(
                "An unresolved submission is locked for this project, so a new attachment cannot be added to "
                "its draft. Reconcile the pending submission first; nothing was changed.");
        }

        std::string const oldStatus = Text(current.value, 0);
        std::string const oldSha = Text(current.value, 1);
        auto const oldSize = static_cast<std::uint64_t>(sqlite3_column_int64(current.value, 2));
        std::string const oldPath = Text(current.value, 3);

        // Rows outside the locked manifest are not constrained by it.
        if (oldStatus != "READY") return;

        bool const identityUnchanged = (newSha256 == oldSha) && (newSize == oldSize) && (newPath == oldPath);
        // A no-op rewrite, or a truthful degradation of a READY row, is permitted: the
        // manifest keeps meaning what it meant, and the pending submission is still
        // refused at commit time because the row is no longer READY.
        if (identityUnchanged) return;

        throw std::runtime_error(
            "An unresolved submission is locked for this project; this attachment is part of the payload it "
            "was admitted with, so its identity cannot be replaced (" + oldStatus + " -> " + newStatus +
            "). Nothing was changed.");
    }

    void Storage::RefusePendingManifestDeletion_locked(std::string const& projectId, std::string const& attachmentId)
    {
        Statement pending(db_, "SELECT submission_id FROM pending_submissions WHERE project_id=?1;");
        Bind(pending.value, 1, projectId);
        if (sqlite3_step(pending.value) != SQLITE_ROW) return;

        Statement current(db_, "SELECT status FROM draft_attachments WHERE project_id=?1 AND attachment_id=?2;");
        Bind(current.value, 1, projectId);
        Bind(current.value, 2, attachmentId);
        if (sqlite3_step(current.value) != SQLITE_ROW) return;

        if (Text(current.value, 0) != "READY") return;

        throw std::runtime_error(
            "An unresolved submission is locked for this project and this attachment is part of its payload, "
            "so it cannot be removed. Reconcile the pending submission first; nothing was changed.");
    }

    void Storage::SaveDraftAttachment(std::string const& projectId, AttachmentRecord const& att)
    {
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();

        // The ownership check, the pending-manifest check and the upsert are one
        // transactional operation. Previously this path wrote with no transaction at all,
        // and the upsert matched on attachment_id alone, so a record naming another project
        // silently rewrote that project's row while the caller was told it succeeded.
        Exec("BEGIN IMMEDIATE;");
        try
        {
            RefuseForeignAttachmentIdentity_locked(projectId, att.id);
            RefusePendingManifestMutation_locked(projectId, att.id, att.status, att.sha256, att.fileSize, att.storagePath);
            // An admission that resumes after a cleanup deleted its bytes must not claim a
            // valid READY reference to nothing. Checked in the same transaction as the
            // insert, under the same mutex the cleanup held while it deleted.
            RefuseCleanedPathAdmission_locked(att.status, att.storagePath);
            Statement q(db_, "INSERT INTO draft_attachments(attachment_id,project_id,file_name,file_size,sha256,detected_type,staged_path,source_path,status,error_message,version) "
                             "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,1) "
                             "ON CONFLICT(attachment_id) DO UPDATE SET file_size=excluded.file_size,sha256=excluded.sha256,staged_path=excluded.staged_path,status=excluded.status,error_message=excluded.error_message,version=draft_attachments.version+1;");
            Bind(q.value,1,att.id);
            Bind(q.value,2,projectId);
            Bind(q.value,3,att.fileName);
            sqlite3_bind_int64(q.value,4,static_cast<sqlite3_int64>(att.fileSize));
            Bind(q.value,5,att.sha256);
            Bind(q.value,6,att.detectedType);
            Bind(q.value,7,att.storagePath);
            Bind(q.value,8,att.sourcePath);
            Bind(q.value,9,att.status);
            Bind(q.value,10,att.errorMessage);
            Check(sqlite3_step(q.value),db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::SaveDraftAttachments(std::string const& projectId, std::vector<AttachmentRecord> const& atts)
    {
        if (atts.empty()) return;

        // Every caller of this operation runs on the controlled background lane, so this
        // waits on the store mutex instead of polling it for a fixed 100 ms budget. The
        // previous bounded polling did not bound SQLite contention: it could fail early
        // under a transient C++ lock and, worse, let a caller proceed to BEGIN IMMEDIATE
        // while another connection held the write lock, where the real wait happens under
        // SQLite's own busy timeout. Blocking here, off the interface thread, is the honest
        // behaviour: the caller is told the truth by completing or by a real error.
        std::lock_guard<std::mutex> lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            size_t idx = 0;
            for (auto const& att : atts)
            {
                // Every write in the batch is checked against the locked manifest inside
                // this transaction, so a partially-applied widening is impossible. The same
                // transaction also refuses an identity another project owns, so a rejected
                // batch leaves no partial update behind.
                RefuseForeignAttachmentIdentity_locked(projectId, att.id);
                RefusePendingManifestMutation_locked(projectId, att.id, att.status, att.sha256, att.fileSize, att.storagePath);
                RefuseCleanedPathAdmission_locked(att.status, att.storagePath);
                if (saveDraftAttachmentsItemHook_)
                {
                    saveDraftAttachmentsItemHook_(idx, att.id);
                }
                Statement q(db_, "INSERT INTO draft_attachments(attachment_id,project_id,file_name,file_size,sha256,detected_type,staged_path,source_path,status,error_message,version) "
                                 "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,1) "
                                 "ON CONFLICT(attachment_id) DO UPDATE SET file_size=excluded.file_size,sha256=excluded.sha256,staged_path=excluded.staged_path,status=excluded.status,error_message=excluded.error_message,version=draft_attachments.version+1;");
                Bind(q.value,1,att.id);
                Bind(q.value,2,projectId);
                Bind(q.value,3,att.fileName);
                sqlite3_bind_int64(q.value,4,static_cast<sqlite3_int64>(att.fileSize));
                Bind(q.value,5,att.sha256);
                Bind(q.value,6,att.detectedType);
                Bind(q.value,7,att.storagePath);
                Bind(q.value,8,att.sourcePath);
                Bind(q.value,9,att.status);
                Bind(q.value,10,att.errorMessage);
                Check(sqlite3_step(q.value),db_);
                idx++;
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            // A rollback that was assumed rather than proven is how a connection ends up
            // presented as usable while still inside a transaction. The state is
            // established here, and an unresolved one quarantines the store.
            RollbackAfterFailure_locked();
            throw;
        }
    }

    Storage::DraftAttachmentRemoval Storage::RemoveDraftAttachmentGuarded(std::string const& projectId, std::string const& attachmentId, StagedBytesDeleter const& deleteBytes)
    {
        std::lock_guard lock(mutex_);
        DraftAttachmentRemoval outcome;

        std::optional<std::string> staged;
        StagedObjectIdentity expectedIdentity;
        bool shared = false;
        int otherRefs = 0;

        // Authorization, retirement and shared-reference accounting happen inside a
        // single write transaction. Physical bytes are deleted only after that
        // transaction commits, so a failed COMMIT can never leave a retained record
        // pointing at bytes that were already removed.
        Exec("BEGIN IMMEDIATE;");
        try
        {
            RefusePendingManifestDeletion_locked(projectId, attachmentId);

            {
                Statement q(db_, "SELECT staged_path FROM draft_attachments WHERE project_id=?1 AND attachment_id=?2;");
                Bind(q.value, 1, projectId);
                Bind(q.value, 2, attachmentId);
                int const rc = sqlite3_step(q.value);
                if (rc == SQLITE_ROW) staged = Text(q.value, 0);
                else Check(rc, db_);
            }
            if (!staged)
            {
                Exec("COMMIT;");
                return outcome;
            }
            outcome.recordFound = true;
            outcome.stagedPath = *staged;

            {
                Statement q(db_, "DELETE FROM draft_attachments WHERE project_id=?1 AND attachment_id=?2;");
                Bind(q.value, 1, projectId);
                Bind(q.value, 2, attachmentId);
                Check(sqlite3_step(q.value), db_);
            }

            if (!staged->empty())
            {
                otherRefs = CountOtherProtectedReferences_locked(*staged, projectId, attachmentId);
                if (otherRefs > 0)
                {
                    shared = true;
                }
            }

            if (shared)
            {
                outcome.bytesShared = true;
                outcome.recordRemoved = true;
                if (otherRefs == INT_MAX)
                {
                    outcome.reasonEn = "Reference safety for the staged copy could not be established "
                        "(path canonicalization failed), so its bytes were retained.";
                }
                else
                {
                    outcome.reasonEn = "The staged copy is still referenced by " + std::to_string(otherRefs) +
                        " other protected attachment record(s), so its bytes were retained.";
                }
                Exec("COMMIT;");
                return outcome;
            }

            outcome.recordRemoved = true;
            // The intent to remove this exact object is recorded before the bytes are
            // touched and inside the transaction that established eligibility, so an
            // interruption after this COMMIT leaves a durable record of what was about
            // to happen rather than an unexplained absence.
            if (!staged->empty())
            {
                expectedIdentity = CaptureStagedObjectIdentity(*staged);
                RecordCleanupIntent_locked(projectId, *staged, "PENDING",
                    "Cleanup established that no other protected record references these bytes.");
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }

        // Physical cleanup follows the committed retirement. A failure here leaves
        // the bytes untracked and reclaimable by reconciliation; it never restores
        // a record or deletes a different object.
        if (staged && !staged->empty() && deleteBytes)
        {
            std::uint64_t const removedBytes = CaptureStagedFileSize(*staged);
            std::string deletionReason;
            if (deleteBytes(*staged, expectedIdentity, &deletionReason))
            {
                outcome.bytesRemoved = true;
                AccountManagedRemoval_locked(removedBytes, CleanupStorageClass::StagedAttachment);
                ResolveCleanup(projectId, *staged, "DELETED",
                    "The recorded object was removed by this cleanup.");
            }
            else
            {
                outcome.reasonEn = "The staged copy could not be removed (" + deletionReason +
                    "); its bytes are now untracked and reclaimable by reconciliation.";
                ResolveCleanup(projectId, *staged, "FAILED", outcome.reasonEn);
            }
        }
        else if (staged && !staged->empty())
        {
            outcome.bytesRemoved = false;
        }

        return outcome;
    }
    std::optional<std::string> Storage::RemoveDraftAttachment(std::string const& projectId, std::string const& attachmentId)
    {
        // Record-only wrapper kept for callers that do not delete bytes through Storage:
        // it now also reference-accounts (R03) and reports an empty path when the bytes
        // are still protected by another record, so a path returned here is the exact
        // authorization to delete the bytes.
        auto outcome = RemoveDraftAttachmentGuarded(projectId, attachmentId, nullptr);
        if (!outcome.recordFound) return std::nullopt;
        if (outcome.bytesShared || outcome.stagedPath.empty()) return std::string{};
        return outcome.stagedPath;
    }

    Storage::DraftAttachmentClear Storage::ClearDraftAttachmentsGuarded(std::string const& projectId, StagedBytesDeleter const& deleteBytes)
    {
        std::lock_guard lock(mutex_);
        DraftAttachmentClear outcome;

        std::vector<std::string> staged;
        std::vector<std::string> toDelete;
        std::vector<StagedObjectIdentity> toDeleteIdentities;

        // Pending-submission guard, row retirement and shared-reference accounting
        // happen inside a single write transaction. Physical bytes are deleted only
        // after that transaction commits.
        Exec("BEGIN IMMEDIATE;");
        try
        {
            {
                Statement pending(db_, "SELECT count(*) FROM pending_submissions WHERE project_id=?1;");
                Bind(pending.value, 1, projectId);
                if (sqlite3_step(pending.value) == SQLITE_ROW && sqlite3_column_int(pending.value, 0) > 0)
                {
                    Statement ready(db_, "SELECT count(*) FROM draft_attachments WHERE project_id=?1 AND status='READY';");
                    Bind(ready.value, 1, projectId);
                    if (sqlite3_step(ready.value) == SQLITE_ROW && sqlite3_column_int(ready.value, 0) > 0)
                    {
                        throw std::runtime_error(
                            "An unresolved submission is locked for this project and its attachments are part of its "
                            "payload, so the draft set cannot be cleared. Reconcile the pending submission first; "
                            "nothing was changed.");
                    }
                }
            }

            {
                Statement q(db_, "SELECT staged_path FROM draft_attachments WHERE project_id=?1;");
                Bind(q.value, 1, projectId);
                int rc = SQLITE_OK;
                while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
                {
                    std::string path = Text(q.value, 0);
                    if (!path.empty()) staged.push_back(std::move(path));
                }
                Check(rc, db_);
            }

            Statement q(db_, "DELETE FROM draft_attachments WHERE project_id=?1;");
            Bind(q.value, 1, projectId);
            Check(sqlite3_step(q.value), db_);

            for (auto const& path : staged)
            {
                if (CountOtherProtectedReferences_locked(path, projectId, "") > 0)
                {
                    outcome.sharedPaths.push_back(path);
                }
                else
                {
                    toDelete.push_back(path);
                    // Capture the identity that justifies eligibility HERE, while the
                    // decision is being made, and carry it to the deletion phase. Taking a
                    // fresh identity after the retirement commit would let an object
                    // replaced in that window become the expected object, which would then
                    // be deleted under the previous object's authorization.
                    toDeleteIdentities.push_back(CaptureStagedObjectIdentity(path));
                    // Durable intent, recorded while the bytes are still there, for every
                    // path this clear is about to remove. It is committed with the
                    // retirement below, before any byte is touched.
                    RecordCleanupIntent_locked(projectId, path, "PENDING",
                        "Draft clear established that no other protected record references these bytes.");
                }
            }

            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }

        // Physical cleanup follows the committed retirement.
        if (clearDeletionPhaseHook_) clearDeletionPhaseHook_();
        std::string firstFailure;
        for (std::size_t i = 0; i < toDelete.size(); ++i)
        {
            auto const& path = toDelete[i];
            if (deleteBytes)
            {
                // The eligibility identity captured inside the retirement transaction, not
                // a fresh observation of whatever is at the path now.
                auto const expectedIdentity = i < toDeleteIdentities.size()
                    ? toDeleteIdentities[i]
                    : StagedObjectIdentity{};
                std::uint64_t const removedBytes = CaptureStagedFileSize(path);
                std::string deletionReason;
                if (deleteBytes(path, expectedIdentity, &deletionReason))
                {
                    outcome.stagedPaths.push_back(path);
                    AccountManagedRemoval_locked(removedBytes, CleanupStorageClass::StagedAttachment);
                    ResolveCleanup(projectId, path, "DELETED", "The recorded object was removed by draft clear.");
                }
                else
                {
                    if (firstFailure.empty()) firstFailure = deletionReason;
                    ResolveCleanup(projectId, path, "FAILED",
                        "The staged copy could not be removed (" + deletionReason + ").");
                }
            }
            else
            {
                outcome.stagedPaths.push_back(path);
            }
        }
        if (!firstFailure.empty())
        {
            outcome.reasonEn = "One or more staged copies could not be deleted (" + firstFailure +
                "); their bytes are now untracked and reclaimable by reconciliation.";
        }

        return outcome;
    }
    std::vector<std::string> Storage::ClearDraftAttachments(std::string const& projectId)
    {
        // Record-only wrapper: returns only paths that no other protected record still
        // references (R03), so a returned path is the exact authorization to delete it.
        return ClearDraftAttachmentsGuarded(projectId, nullptr).stagedPaths;
    }

    std::vector<AttachmentRecord> Storage::GetDraftAttachments(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT attachment_id,project_id,'',file_name,file_size,sha256,detected_type,staged_path,source_path,status,error_message,version,created_at FROM draft_attachments WHERE project_id=?1 ORDER BY rowid;");
        Bind(q.value,1,projectId);
        std::vector<AttachmentRecord> result;
        int rc=SQLITE_OK;
        while ((rc=sqlite3_step(q.value))==SQLITE_ROW)
        {
            result.push_back({
                Text(q.value,0),
                Text(q.value,1),
                Text(q.value,2),
                Text(q.value,3),
                static_cast<uint64_t>(sqlite3_column_int64(q.value,4)),
                Text(q.value,5),
                Text(q.value,6),
                Text(q.value,7),
                Text(q.value,8),
                Text(q.value,9),
                Text(q.value,10),
                static_cast<uint64_t>(sqlite3_column_int64(q.value,11)),
                Text(q.value,12)
            });
        }
        Check(rc,db_);
        return result;
    }

    std::vector<AttachmentRecord> Storage::GetAttachmentsForContribution(std::string const& submissionId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT attachment_id,project_id,submission_id,file_name,file_size,sha256,detected_type,storage_path,source_path,status,error_message,version,created_at FROM attachments WHERE submission_id=?1 ORDER BY rowid;");
        Bind(q.value,1,submissionId);
        std::vector<AttachmentRecord> result;
        int rc=SQLITE_OK;
        while ((rc=sqlite3_step(q.value))==SQLITE_ROW)
        {
            result.push_back({
                Text(q.value,0),
                Text(q.value,1),
                Text(q.value,2),
                Text(q.value,3),
                static_cast<uint64_t>(sqlite3_column_int64(q.value,4)),
                Text(q.value,5),
                Text(q.value,6),
                Text(q.value,7),
                Text(q.value,8),
                Text(q.value,9),
                Text(q.value,10),
                static_cast<uint64_t>(sqlite3_column_int64(q.value,11)),
                Text(q.value,12)
            });
        }
        Check(rc,db_);
        return result;
    }

    std::vector<AttachmentRecord> Storage::GetCommittedAttachmentsForProject(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT attachment_id,project_id,submission_id,file_name,file_size,sha256,detected_type,storage_path,source_path,status,error_message,version,created_at FROM attachments WHERE project_id=?1 ORDER BY rowid;");
        Bind(q.value,1,projectId);
        std::vector<AttachmentRecord> result;
        int rc=SQLITE_OK;
        while ((rc=sqlite3_step(q.value))==SQLITE_ROW)
        {
            result.push_back({
                Text(q.value,0),
                Text(q.value,1),
                Text(q.value,2),
                Text(q.value,3),
                static_cast<uint64_t>(sqlite3_column_int64(q.value,4)),
                Text(q.value,5),
                Text(q.value,6),
                Text(q.value,7),
                Text(q.value,8),
                Text(q.value,9),
                Text(q.value,10),
                static_cast<uint64_t>(sqlite3_column_int64(q.value,11)),
                Text(q.value,12)
            });
        }
        Check(rc,db_);
        return result;
    }

    std::optional<std::string> Storage::ComputeSha256HexForTesting(std::string_view input)
    {
        return ComputeStringHashHex(input);
    }

    std::string Storage::ComputeAttachmentManifest(std::vector<AttachmentRecord> const& attachments)
    {
        if (attachments.empty()) return {};
        auto sorted = attachments;
        std::sort(sorted.begin(), sorted.end(), [](auto const& a, auto const& b) {
            return a.id < b.id;
        });
        std::ostringstream ss;
        for (auto const& att : sorted)
        {
            ss << att.id << ":" << att.fileSize << ":" << att.sha256 << ";";
        }
        return ss.str();
        }

    ActionCenterResult Storage::QueryActionCenter(ActionCenterQuery const& query)
    {
        std::lock_guard lock(mutex_);
        ActionCenterResult result;
        try
        {
            if (query.pageSize < 1 || query.pageSize > 200)
                throw std::runtime_error("Action Center query exceeds page bounds");

            if (query.projectId.empty())
                throw std::runtime_error("Project ID cannot be empty");

            // Execute all queries within a single consistent SQLite read transaction/snapshot
            struct ReadTxGuard
            {
                sqlite3* db;
                bool* quarantined;
                bool forceCommitFailure;
                bool* forceRollbackFailure;
                bool active{true};

                ReadTxGuard(sqlite3* d, bool* quarantinedFlag, bool forceFailure, bool* rollbackRefusal)
                    : db(d), quarantined(quarantinedFlag), forceCommitFailure(forceFailure),
                      forceRollbackFailure(rollbackRefusal)
                {
                    char* err = nullptr;
                    int rc = sqlite3_exec(db, "BEGIN DEFERRED;", nullptr, nullptr, &err);
                    if (rc != SQLITE_OK)
                    {
                        std::string msg = err ? err : "Failed to begin read transaction";
                        sqlite3_free(err);
                        throw std::runtime_error(msg);
                    }
                }
                ~ReadTxGuard()
                {
                    if (active && db)
                    {
                        // Destructor cleanup must be non-throwing AND proven. A ROLLBACK whose
                        // outcome cannot be confirmed (A01) must not be silently assumed: an
                        // unconfirmed cleanup quarantines the store through the same poisoned
                        // pointer the write paths use, so a later write refuses instead of
                        // reporting success while trapped inside this unresolved transaction.
                        if (forceRollbackFailure && *forceRollbackFailure)
                        {
                            *forceRollbackFailure = false;
                        }
                        else
                        {
                            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
                        }
                        if (sqlite3_get_autocommit(db) == 0 && quarantined)
                        {
                            *quarantined = true;
                        }
                    }
                }
                void Commit()
                {
                    if (!active || !db) return;

                    if (forceCommitFailure)
                    {
                        // Injected: report a failed commit WITHOUT completing it. The
                        // transaction is deliberately left open, which is exactly the state
                        // the previous bookkeeping forgot about: it cleared `active` before
                        // establishing whether SQLite had finished, so the destructor
                        // declined to clean up and the transaction leaked into the next
                        // operation on this connection.
                        active = true; // guard still owns it; the destructor cleans up
                        throw std::runtime_error("Injected read-transaction commit failure");
                    }

                    char* err = nullptr;
                    int rc = sqlite3_exec(db, "COMMIT;", nullptr, nullptr, &err);
                    if (rc == SQLITE_OK)
                    {
                        active = false;
                        return;
                    }

                    std::string msg = err ? err : sqlite3_errmsg(db);
                    if (err) sqlite3_free(err);

                    // Ownership of the transaction is only relinquished once it is PROVEN
                    // to have ended. If a transaction is still open, clean it up here; if
                    // that also fails the connection can no longer be trusted and the store
                    // is quarantined, matching the write path's policy.
                    if (sqlite3_get_autocommit(db) == 0)
                    {
                        sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
                        if (sqlite3_get_autocommit(db) == 0)
                        {
                            if (quarantined) *quarantined = true;
                            msg += " The read transaction could not be closed, so the store is quarantined "
                                   "until it is reopened.";
                        }
                        else
                        {
                            active = false;
                        }
                    }
                    else
                    {
                        active = false;
                    }
                    throw std::runtime_error(msg);
                }
            } tx(db_, &poisoned_, forceActionCenterCommitFailureForTesting_, &forceRollbackFailureForTesting_);

            std::string consistencyDigestInput;
            consistencyDigestInput.reserve(512);

            int currentProjectVersion = 0;
            int currentProjectClosed = 0;
            {
                Statement qVer(db_, "SELECT version, closed FROM projects WHERE id=?1;");
                Bind(qVer.value, 1, query.projectId);
                int rcVer = sqlite3_step(qVer.value);
                if (rcVer != SQLITE_ROW)
                {
                    if (rcVer == SQLITE_DONE)
                        throw std::runtime_error("Project not found");
                    Check(rcVer, db_);
                }
                currentProjectVersion = sqlite3_column_int(qVer.value, 0);
                currentProjectClosed = sqlite3_column_int(qVer.value, 1);
            }
            consistencyDigestInput += "proj:" + std::to_string(currentProjectVersion) + ":" + std::to_string(currentProjectClosed) + ";";

            {
                Statement qSubs(db_, "SELECT submission_id FROM pending_submissions WHERE project_id=?1 ORDER BY submission_id;");
                Bind(qSubs.value, 1, query.projectId);
                int rcSubs = SQLITE_OK;
                while ((rcSubs = sqlite3_step(qSubs.value)) == SQLITE_ROW)
                {
                    consistencyDigestInput += "sub:" + Text(qSubs.value, 0) + ";";
                }
                if (rcSubs != SQLITE_DONE)
                {
                    Check(rcSubs, db_);
                }
            }

            {
                Statement qAtts(db_, "SELECT attachment_id, version, status FROM draft_attachments WHERE project_id=?1 AND (status='REJECTED' OR status='SOURCE_CHANGED' OR status='TIMED_OUT') ORDER BY rowid;");
                Bind(qAtts.value, 1, query.projectId);
                int rcAtts = SQLITE_OK;
                while ((rcAtts = sqlite3_step(qAtts.value)) == SQLITE_ROW)
                {
                    consistencyDigestInput += "att:" + Text(qAtts.value, 0) + ":" + std::to_string(sqlite3_column_int64(qAtts.value, 1)) + ":" + Text(qAtts.value, 2) + ";";
                }
                if (rcAtts != SQLITE_DONE)
                {
                    Check(rcAtts, db_);
                }
            }

            std::optional<std::string> consistencySignature;
            if (!forceHashFailureForTesting_)
            {
                consistencySignature = ComputeStringHashHex(consistencyDigestInput);
            }
            if (!consistencySignature.has_value())
            {
                // Fail the query closed rather than emit a token whose integrity signature
                // could not be computed. No page is returned and no continuation token is
                // issued, so a caller cannot resume from unverified snapshot state.
                throw std::runtime_error(
                    "Action Center snapshot signature unavailable: SHA-256 computation failed; "
                    "no page or continuation token was issued. Recheck after storage is healthy.");
            }

            size_t offset = 0;
            if (!query.continuationToken.empty())
            {
                std::string const& token = query.continuationToken;
                std::vector<std::string> parts;
                size_t start = 0;
                while (start < token.size())
                {
                    size_t pos = token.find(':', start);
                    if (pos == std::string::npos) { parts.push_back(token.substr(start)); break; }
                    parts.push_back(token.substr(start, pos - start));
                    start = pos + 1;
                }
                if (parts.size() != 5 || parts[0] != "ac" || (parts[1] != "v2" && parts[1] != "v1"))
                {
                    throw std::runtime_error("Invalid continuation token: format invalid");
                }
                if (parts[2] != query.projectId)
                {
                    throw std::runtime_error("Invalid continuation token: project mismatch");
                }
                if (parts[1] == "v2")
                {
                    if (parts[3] != *consistencySignature)
                    {
                        throw std::runtime_error("Continuation token expired: participating record set mutated between pages");
                    }
                }
                else
                {
                    if (parts[3] != std::to_string(currentProjectVersion))
                    {
                        throw std::runtime_error("Continuation token expired: project state mutated");
                    }
                }
                try {
                    offset = std::stoull(parts[4]);
                } catch (...) {
                    throw std::runtime_error("Invalid continuation token: offset malformed");
                }
            }

            // Testing hook for external writer concurrency testing if registered
            if (queryActionCenterSnapshotHook_)
            {
                queryActionCenterSnapshotHook_();
            }

            char const* unifiedSql =
                "WITH candidates AS ("
                "  SELECT 1 AS source_rank, rowid AS sub_rank, 'unresolved-sub-' || submission_id AS item_id, "
                "         'MESSAGE_CONTRIBUTION_SERVICE' AS source_owner, submission_id AS source_record_id, "
                "         '1' AS source_record_version, 'UNKNOWN_EFFECT' AS state, "
                "         'Unresolved submission awaiting reconciliation' AS title_en, "
                "         'A Send outcome could not be confirmed. The draft and submission identity are retained; use the existing reconciliation path before resending. No duplicate contribution will be created.' AS explanation_en, "
                "         'pending_submissions.' || submission_id AS source_reference, 'Recheck outcome' AS available_action, 0 AS kind_int "
                "  FROM pending_submissions WHERE project_id=?1 "
                "  UNION ALL "
                "  SELECT 2 AS source_rank, rowid AS sub_rank, 'failed-att-' || attachment_id AS item_id, "
                "         'SQLITE_STORAGE' AS source_owner, attachment_id AS source_record_id, "
                "         CAST(version AS TEXT) AS source_record_version, 'COMPLETE' AS state, "
                "         'Attachment requires attention: ' || file_name AS title_en, "
                "         CASE WHEN error_message IS NOT NULL AND error_message != '' "
                "              THEN 'Attachment preparation failed or the source file changed. Remove or re-attach it before sending; nothing is sent automatically. Detail: ' || error_message "
                "              ELSE 'Attachment preparation failed or the source file changed. Remove or re-attach it before sending; nothing is sent automatically.' END AS explanation_en, "
                "         'draft_attachments.' || attachment_id AS source_reference, 'Remove or re-attach' AS available_action, 1 AS kind_int "
                "  FROM draft_attachments WHERE project_id=?1 AND (status='REJECTED' OR status='SOURCE_CHANGED' OR status='TIMED_OUT') "
                "  UNION ALL "
                "  SELECT 3 AS source_rank, rowid AS sub_rank, 'closed-project-' || id AS item_id, "
                "         'PROJECT_SERVICE' AS source_owner, id AS source_record_id, "
                "         CAST(version AS TEXT) AS source_record_version, 'COMPLETE' AS state, "
                "         'Project is closed' AS title_en, "
                "         'Work is blocked until an explicit, authorized Reopen Project action is taken. History remains readable; Send and Start remain gated.' AS explanation_en, "
                "         'projects.' || id AS source_reference, 'Reopen Project' AS available_action, 2 AS kind_int "
                "  FROM projects WHERE id=?1 AND closed != 0 "
                ") "
                "SELECT item_id, source_owner, source_record_id, source_record_version, state, title_en, explanation_en, source_reference, available_action, kind_int "
                "FROM candidates ORDER BY source_rank, sub_rank LIMIT ?2 OFFSET ?3;";

            Statement q(db_, unifiedSql);
            Bind(q.value, 1, query.projectId);
            sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(query.pageSize + 1));
            sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(offset));

            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                ActionCenterItem item;
                item.itemId = Text(q.value, 0);
                item.projectId = query.projectId;
                item.sourceOwner = Text(q.value, 1);
                item.sourceRecordId = Text(q.value, 2);
                item.sourceRecordVersion = Text(q.value, 3);
                item.state = Text(q.value, 4);
                item.titleEn = Text(q.value, 5);
                item.explanationEn = Text(q.value, 6);
                item.sourceReference = Text(q.value, 7);
                item.availableAction = Text(q.value, 8);
                int kindInt = sqlite3_column_int(q.value, 9);
                switch (kindInt)
                {
                    case 0: item.kind = ActionCenterKind::UnresolvedSubmission; break;
                    case 1: item.kind = ActionCenterKind::FailedAttachment; break;
                    case 2: item.kind = ActionCenterKind::ClosedProjectRestriction; break;
                    default: item.kind = ActionCenterKind::StorageFailure; break;
                }
                result.items.push_back(std::move(item));
            }
            if (rc != SQLITE_DONE)
            {
                Check(rc, db_);
            }

            tx.Commit();

            if (result.items.size() > query.pageSize)
            {
                result.items.pop_back();
                result.isComplete = false;
                result.continuationToken = "ac:v2:" + query.projectId + ":" +
                    *consistencySignature + ":" + std::to_string(offset + query.pageSize);
            }
            else
            {
                result.isComplete = true;
                result.continuationToken = "";
            }

            for (auto const& itm : result.items)
            {
                result.ownerRecordVersions.push_back(itm.sourceOwner + ":" + itm.sourceRecordId + ":" + itm.sourceRecordVersion);
            }
        }
        catch (std::exception const& e)
        {
            result.isComplete = false;
            result.errorMessage = e.what();
            result.ownerUnavailable = false;
        }
        return result;
    }

    AttachmentInspectionResult Storage::InspectAttachment(AttachmentInspectionQuery const& query)
    {
        AttachmentInspectionResult result;

        struct RecordSnapshot
        {
            bool found{false};
            std::string attachmentId;
            std::string projectId;
            std::string sourceRecordId;
            std::string sourceRecordVersion;
            std::string fileName;
            uint64_t fileSize{0};
            std::string sha256;
            std::string detectedType;
            std::string storagePath;
            std::string sourcePath;
            std::string status;
            std::string errorMessage;
            bool isCommitted{false};
        } snap;

        // Step 1: Query database records under storage mutex lock
        {
            std::lock_guard lock(mutex_);
            try
            {
                // Look in draft attachments first
                Statement q(db_, "SELECT attachment_id,project_id,file_name,file_size,sha256,detected_type,staged_path,source_path,status,error_message,version "
                                 "FROM draft_attachments WHERE attachment_id=?1 AND project_id=?2;");
                Bind(q.value, 1, query.attachmentId);
                Bind(q.value, 2, query.projectId);
                int rc = sqlite3_step(q.value);
                if (rc == SQLITE_ROW)
                {
                    snap.found = true;
                    snap.attachmentId = Text(q.value, 0);
                    snap.projectId = Text(q.value, 1);
                    snap.sourceRecordId = query.attachmentId;
                    snap.sourceRecordVersion = std::to_string(sqlite3_column_int64(q.value, 10));
                    snap.fileName = Text(q.value, 2);
                    snap.fileSize = static_cast<uint64_t>(sqlite3_column_int64(q.value, 3));
                    snap.sha256 = Text(q.value, 4);
                    snap.detectedType = Text(q.value, 5);
                    snap.storagePath = Text(q.value, 6);
                    snap.sourcePath = Text(q.value, 7);
                    snap.status = Text(q.value, 8);
                    snap.errorMessage = Text(q.value, 9);
                    snap.isCommitted = false;
                }
                else
                {
                    // Look in committed attachments
                    Statement q2(db_, "SELECT attachment_id,project_id,submission_id,file_name,file_size,sha256,detected_type,storage_path,source_path,status,error_message,version "
                                      "FROM attachments WHERE attachment_id=?1 AND project_id=?2;");
                    Bind(q2.value, 1, query.attachmentId);
                    Bind(q2.value, 2, query.projectId);
                    rc = sqlite3_step(q2.value);
                    if (rc == SQLITE_ROW)
                    {
                        snap.found = true;
                        snap.attachmentId = Text(q2.value, 0);
                        snap.projectId = Text(q2.value, 1);
                        snap.sourceRecordId = query.attachmentId;
                        snap.sourceRecordVersion = std::to_string(sqlite3_column_int64(q2.value, 11));
                        snap.fileName = Text(q2.value, 3);
                        snap.fileSize = static_cast<uint64_t>(sqlite3_column_int64(q2.value, 4));
                        snap.sha256 = Text(q2.value, 5);
                        snap.detectedType = Text(q2.value, 6);
                        snap.storagePath = Text(q2.value, 7);
                        snap.sourcePath = Text(q2.value, 8);
                        snap.status = Text(q2.value, 9);
                        snap.errorMessage = Text(q2.value, 10);
                        snap.isCommitted = true;
                    }
                }
                Check(rc, db_);
            }
            catch (std::exception const& e)
            {
                result.found = false;
                result.errorMessage = e.what();
                return result;
            }
        } // Storage mutex lock released! File I/O and hashing happen completely outside lock!

        if (!snap.found)
        {
            result.found = false;
            return result;
        }

        result.found = true;
        result.inspection.attachmentId = snap.attachmentId;
        result.inspection.projectId = snap.projectId;
        result.inspection.sourceRecordId = snap.sourceRecordId;
        result.inspection.sourceRecordVersion = snap.sourceRecordVersion;
        result.inspection.fileName = snap.fileName;
        result.inspection.fileSize = snap.fileSize;
        result.inspection.sha256 = snap.sha256;
        result.inspection.detectedType = snap.detectedType;
        result.inspection.storagePath = snap.storagePath;
        result.inspection.status = snap.status;
        result.inspection.titleEn = "Attachment: " + snap.fileName;
        result.inspection.explanationEn = snap.isCommitted ?
            "Read-only inspection of managed attachment bytes. Original source path is not reopened for reading; only the verified managed copy is exposed." :
            "Read-only inspection of staged draft attachment bytes. Original source path is not reopened for reading; only the verified managed copy is exposed.";

        // Step 2: Establish managed-path identity outside storage mutex through open handle
        // DO NOT mutate the filesystem: do not create directories if absent.
        auto managedRootDir = ManagedAttachmentRoot();
        std::error_code ec;
        bool managedRootExists = std::filesystem::exists(managedRootDir, ec) && !ec;
        std::wstring canonicalManagedRoot;
        if (managedRootExists)
        {
            canonicalManagedRoot = GetCanonicalDirectoryPath(managedRootDir.wstring());
            if (!canonicalManagedRoot.empty() && canonicalManagedRoot.back() != L'\\')
            {
                canonicalManagedRoot += L'\\';
            }
        }

        bool isManaged = false;
        bool integrityVerified = false;
        std::string previewContent;
        bool previewEligible = false;
        std::string previewUnavailableReasonEn;

        std::wstring stagedW = Utf8ToWide(snap.storagePath);
        std::wstring sourceW = Utf8ToWide(snap.sourcePath);
        bool const aliasesSource = (!snap.storagePath.empty() && !snap.sourcePath.empty() &&
                                    (snap.storagePath == snap.sourcePath || _wcsicmp(stagedW.c_str(), sourceW.c_str()) == 0));

        if (!managedRootExists || canonicalManagedRoot.empty())
        {
            previewUnavailableReasonEn = "Managed attachment storage directory is unavailable.";
        }
        else if (snap.storagePath.empty())
        {
            previewUnavailableReasonEn = "Managed copy path is empty.";
        }
        else if (aliasesSource)
        {
            previewUnavailableReasonEn = "Storage path aliases source path; unisolated files cannot be previewed.";
        }
        else if (snap.storagePath.find("..") != std::string::npos)
        {
            previewUnavailableReasonEn = "Storage path contains directory traversal.";
        }
        else
        {
            HANDLE hFile = CreateFileW(stagedW.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile == INVALID_HANDLE_VALUE && snap.isCommitted)
            {
                hFile = CreateFileW(stagedW.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_READONLY, nullptr);
            }
            if (hFile != INVALID_HANDLE_VALUE)
            {
                BY_HANDLE_FILE_INFORMATION info{};
                if (GetFileInformationByHandle(hFile, &info) &&
                    !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                    !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                {
                    if (!snap.isCommitted || (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY))
                    {
                        std::wstring canonicalFile = GetCanonicalPathFromHandle(hFile);
                        if (canonicalFile.size() >= canonicalManagedRoot.size() &&
                            _wcsnicmp(canonicalFile.c_str(), canonicalManagedRoot.c_str(), canonicalManagedRoot.size()) == 0)
                        {
                            // Managed file established via open handle containment inside canonicalManagedRoot
                            // without reopening original source file!
                            isManaged = true;

                            // Step 3: Compute digest directly from verified open handle (prevents file replacement during inspection)
                            auto hashRes = ComputeSha256FromHandle(hFile);
                            if (hashRes.success && hashRes.size == snap.fileSize &&
                                hashRes.sha256 == snap.sha256 && !snap.sha256.empty())
                            {
                                integrityVerified = true;
                            }
                            else
                            {
                                integrityVerified = false;
                            }

                            // Step 4: Preview evaluation with 10 MiB ceiling, status, renderer, and English-safety check
                            if (snap.fileSize > 10ULL * 1024ULL * 1024ULL) // 10 MiB ceiling
                            {
                                previewEligible = false;
                                previewUnavailableReasonEn = "File size (" + std::to_string(snap.fileSize) +
                                    " bytes) exceeds the 10 MiB content preview ceiling; metadata inspection only.";
                            }
                            else if (!integrityVerified)
                            {
                                previewEligible = false;
                                previewUnavailableReasonEn = "Attachment bytes failed integrity verification: size or SHA-256 digest mismatch.";
                            }
                            else if (snap.status != "READY" && snap.status != "COMMITTED")
                            {
                                previewEligible = false;
                                previewUnavailableReasonEn = "Attachment is in non-ready status (" + snap.status + ") and cannot be previewed.";
                            }
                            else if (snap.detectedType != "text/plain" && snap.detectedType != "text/markdown")
                            {
                                previewEligible = false;
                                previewUnavailableReasonEn = "No approved preview renderer for content type " +
                                    (snap.detectedType.empty() ? "(unspecified)" : snap.detectedType);
                            }
                            else
                            {
                                // Read file content from the verified open handle for preview
                                LARGE_INTEGER zeroOffset{};
                                SetFilePointerEx(hFile, zeroOffset, nullptr, FILE_BEGIN);
                                std::string contentBytes(static_cast<size_t>(snap.fileSize), '\0');
                                DWORD bytesRead = 0;
                                if (ReadFile(hFile, contentBytes.data(), static_cast<DWORD>(snap.fileSize), &bytesRead, nullptr) &&
                                    bytesRead == snap.fileSize)
                                {
                                    if (IsEnglishSafeText(contentBytes))
                                    {
                                        previewEligible = true;
                                        previewContent = std::move(contentBytes);
                                        previewUnavailableReasonEn = "";
                                    }
                                    else
                                    {
                                        previewEligible = false;
                                        previewUnavailableReasonEn = "Attachment contains non-English characters or unverifiable prose; English-only preview rule applies. Metadata inspection is preserved.";
                                    }
                                }
                                else
                                {
                                    previewEligible = false;
                                    previewUnavailableReasonEn = "Failed to read attachment bytes for content preview.";
                                }
                            }
                        }
                        else
                        {
                            previewUnavailableReasonEn = "Attachment is located outside approved managed storage boundary.";
                        }
                    }
                    else
                    {
                        previewUnavailableReasonEn = "Committed attachment is missing required read-only attribute.";
                    }
                }
                else
                {
                    previewUnavailableReasonEn = "Attachment file is invalid or a reparse point / directory.";
                }
                CloseHandle(hFile);
            }
            else
            {
                previewUnavailableReasonEn = "Cannot open managed copy on disk.";
            }
        }

        // Step 5: Revalidate record under storage mutex lock after file work completes
        // Ensures that if the attachment was removed, replaced, or changed while inspection was in flight,
        // stale content is withheld.
        if (inspectionFileHashedHook_)
        {
            inspectionFileHashedHook_();
        }

        {
            std::lock_guard lock(mutex_);
            try
            {
                bool stillValid = false;
                if (!snap.isCommitted)
                {
                    Statement q(db_, "SELECT version, file_size, sha256, staged_path, status FROM draft_attachments WHERE attachment_id=?1 AND project_id=?2;");
                    Bind(q.value, 1, query.attachmentId);
                    Bind(q.value, 2, query.projectId);
                    if (sqlite3_step(q.value) == SQLITE_ROW)
                    {
                        std::string curVer = std::to_string(sqlite3_column_int64(q.value, 0));
                        uint64_t curSize = static_cast<uint64_t>(sqlite3_column_int64(q.value, 1));
                        std::string curSha = Text(q.value, 2);
                        std::string curPath = Text(q.value, 3);
                        std::string curStatus = Text(q.value, 4);

                        if (curVer == snap.sourceRecordVersion &&
                            curSize == snap.fileSize &&
                            curSha == snap.sha256 &&
                            curPath == snap.storagePath &&
                            curStatus == snap.status)
                        {
                            stillValid = true;
                        }
                    }
                }
                else
                {
                    Statement q2(db_, "SELECT version, file_size, sha256, storage_path, status FROM attachments WHERE attachment_id=?1 AND project_id=?2;");
                    Bind(q2.value, 1, query.attachmentId);
                    Bind(q2.value, 2, query.projectId);
                    if (sqlite3_step(q2.value) == SQLITE_ROW)
                    {
                        std::string curVer = std::to_string(sqlite3_column_int64(q2.value, 0));
                        uint64_t curSize = static_cast<uint64_t>(sqlite3_column_int64(q2.value, 1));
                        std::string curSha = Text(q2.value, 2);
                        std::string curPath = Text(q2.value, 3);
                        std::string curStatus = Text(q2.value, 4);

                        if (curVer == snap.sourceRecordVersion &&
                            curSize == snap.fileSize &&
                            curSha == snap.sha256 &&
                            curPath == snap.storagePath &&
                            curStatus == snap.status)
                        {
                            stillValid = true;
                        }
                    }
                }

                if (!stillValid)
                {
                    result.found = false;
                    result.inspection = AttachmentInspection{};
                    result.errorMessage = "Attachment record was removed, replaced, or changed during inspection; stale inspection withheld.";
                    return result;
                }
            }
            catch (std::exception const& e)
            {
                result.found = false;
                result.inspection = AttachmentInspection{};
                result.errorMessage = e.what();
                return result;
            }
        }

        result.inspection.isManaged = isManaged;
        result.inspection.integrityVerified = integrityVerified;
        result.inspection.previewEligible = previewEligible;
        result.inspection.previewUnavailableReasonEn = previewUnavailableReasonEn;
        result.inspection.previewContent = std::move(previewContent);

        return result;
    }

    // ----------------------------------------------------------------------
    // Three-CLI Pins, Project-Scoped Sessions & Conversational Turns
    // ----------------------------------------------------------------------

    std::string Storage::WriterCliForOrdinal(std::uint64_t turnOrdinal)
    {
        switch (turnOrdinal % 3)
        {
        case 0: return "hermes";
        case 1: return "kilo-code";
        default: return "claude-code";
        }
    }

    namespace
    {
        std::string CliDisplayForKey(std::string const& key)
        {
            if (key == "hermes") return "Hermes Agent CLI";
            if (key == "kilo-code") return "Kilo Code CLI";
            if (key == "claude-code") return "Claude Code CLI";
            return key;
        }

        bool IsValidCliKey(std::string const& key)
        {
            return key == "hermes" || key == "kilo-code" || key == "claude-code";
        }

        std::string ComputeUtf8Sha256Hex(std::string_view input)
        {
            return mayasaba::Sha256Hex(input).value_or(std::string{});
        }
    }

    void Storage::SaveCliPin(CliPinRecord const& pin)
    {
        if (!IsValidCliKey(pin.cliKey) || pin.canonicalPath.empty())
            throw std::runtime_error("Invalid CLI pin record");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement stmt(db_,
                "INSERT INTO cli_pins(cli_key, canonical_path, stable_identity, sha256, updated_at) "
                "VALUES(?1, ?2, ?3, ?4, strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                "ON CONFLICT(cli_key) DO UPDATE SET canonical_path=excluded.canonical_path,"
                "stable_identity=excluded.stable_identity,sha256=excluded.sha256,updated_at=excluded.updated_at;");
            Bind(stmt.value, 1, pin.cliKey);
            Bind(stmt.value, 2, pin.canonicalPath);
            Bind(stmt.value, 3, pin.stableIdentity);
            Bind(stmt.value, 4, pin.sha256);
            Check(sqlite3_step(stmt.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    void Storage::ClearCliPin(std::string const& cliKey)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement stmt(db_, "DELETE FROM cli_pins WHERE cli_key=?1;");
            Bind(stmt.value, 1, cliKey);
            Check(sqlite3_step(stmt.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::vector<CliPinRecord> Storage::LoadCliPins()
    {
        std::lock_guard lock(mutex_);
        std::vector<CliPinRecord> out;
        Statement stmt(db_, "SELECT cli_key, canonical_path, stable_identity, sha256, updated_at FROM cli_pins ORDER BY cli_key;");
        int rc{};
        while ((rc = sqlite3_step(stmt.value)) == SQLITE_ROW)
        {
            CliPinRecord r;
            r.cliKey = Text(stmt.value, 0);
            r.canonicalPath = Text(stmt.value, 1);
            r.stableIdentity = Text(stmt.value, 2);
            r.sha256 = Text(stmt.value, 3);
            r.updatedAt = Text(stmt.value, 4);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::UpsertAgentSession(AgentSessionRecord const& session)
    {
        if (session.sessionId.empty() || session.projectId.empty() || !IsValidCliKey(session.cliKey))
            throw std::runtime_error("Invalid agent session record");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement stmt(db_,
                "INSERT INTO agent_sessions(session_id, project_id, cli_key, state, approved_epoch, "
                "pinned_path, pinned_sha256, cli_session_ref, workspace_root, stop_hold, last_error, started_at, updated_at) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,strftime('%Y-%m-%dT%H:%M:%fZ','now'),strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                "ON CONFLICT(project_id, cli_key) DO UPDATE SET "
                "session_id=excluded.session_id,state=excluded.state,approved_epoch=excluded.approved_epoch,"
                "pinned_path=excluded.pinned_path,pinned_sha256=excluded.pinned_sha256,"
                "cli_session_ref=excluded.cli_session_ref,workspace_root=excluded.workspace_root,"
                "stop_hold=excluded.stop_hold,last_error=excluded.last_error,"
                "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(stmt.value, 1, session.sessionId);
            Bind(stmt.value, 2, session.projectId);
            Bind(stmt.value, 3, session.cliKey);
            Bind(stmt.value, 4, session.state);
            sqlite3_bind_int64(stmt.value, 5, static_cast<sqlite3_int64>(session.approvedEpoch));
            Bind(stmt.value, 6, session.pinnedPath);
            Bind(stmt.value, 7, session.pinnedSha256);
            Bind(stmt.value, 8, session.cliSessionRef);
            Bind(stmt.value, 9, session.workspaceRoot);
            sqlite3_bind_int(stmt.value, 10, session.stopHold ? 1 : 0);
            Bind(stmt.value, 11, session.lastError);
            Check(sqlite3_step(stmt.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::vector<AgentSessionRecord> Storage::LoadAgentSessions(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<AgentSessionRecord> out;
        Statement stmt(db_,
            "SELECT session_id, project_id, cli_key, state, approved_epoch, pinned_path, pinned_sha256, "
            "cli_session_ref, workspace_root, stop_hold, last_error, started_at, updated_at "
            "FROM agent_sessions WHERE project_id=?1 ORDER BY cli_key;");
        Bind(stmt.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(stmt.value)) == SQLITE_ROW)
        {
            AgentSessionRecord r;
            r.sessionId = Text(stmt.value, 0);
            r.projectId = Text(stmt.value, 1);
            r.cliKey = Text(stmt.value, 2);
            r.state = Text(stmt.value, 3);
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.value, 4));
            r.pinnedPath = Text(stmt.value, 5);
            r.pinnedSha256 = Text(stmt.value, 6);
            r.cliSessionRef = Text(stmt.value, 7);
            r.workspaceRoot = Text(stmt.value, 8);
            r.stopHold = sqlite3_column_int(stmt.value, 9) != 0;
            r.lastError = Text(stmt.value, 10);
            r.startedAt = Text(stmt.value, 11);
            r.updatedAt = Text(stmt.value, 12);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::SetProjectStopHold(std::string const& projectId, bool stopHold,
                                     std::string const& sessionStateOnHold, std::string const& reason)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement stmt(db_,
                "UPDATE agent_sessions SET stop_hold=?2, "
                "state=CASE WHEN ?3<>'' AND state IN ('STARTING','IDLE','BUSY','PAUSING','PAUSED','STOPPING') THEN ?3 ELSE state END, "
                "last_error=CASE WHEN ?4<>'' THEN ?4 ELSE last_error END, "
                "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE project_id=?1;");
            Bind(stmt.value, 1, projectId);
            sqlite3_bind_int(stmt.value, 2, stopHold ? 1 : 0);
            Bind(stmt.value, 3, sessionStateOnHold);
            Bind(stmt.value, 4, reason);
            Check(sqlite3_step(stmt.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::size_t Storage::ReconcileSessionsOnLaunch()
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            // Non-terminal sessions from a previous application process cannot remain
            // live across process termination: mark BUSY/PAUSING/STOPPING as UNKNOWN
            // and STARTING/IDLE/PAUSED as STOPPED so fresh Start is always required.
            Statement q(db_, "SELECT COUNT(*) FROM agent_sessions WHERE state IN ('STARTING','IDLE','BUSY','PAUSING','PAUSED','STOPPING');");
            Check(sqlite3_step(q.value), db_);
            std::size_t const affected = static_cast<std::size_t>(sqlite3_column_int64(q.value, 0));
            if (affected > 0)
            {
                Exec("UPDATE agent_sessions SET state='UNKNOWN', last_error='Application restarted while session operation was active; reconcile and Start fresh.', updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE state IN ('BUSY','PAUSING','STOPPING');");
                Exec("UPDATE agent_sessions SET state='STOPPED', last_error='Previous application run ended; fresh explicit Start required.', updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE state IN ('STARTING','IDLE','PAUSED');");
                Exec("UPDATE chat_turns SET state='STOPPED', failure_reason='Application restarted before turn finalized; Start to resume.', updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE state IN ('COLLECTING_RESPONSES','DRAFTING','REVIEWING','REVISING');");
            }
            Exec("COMMIT;");
            return affected;
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    ChatTurnRecord Storage::AllocateChatTurn(std::string const& projectId,
                                             std::string const& contributionId,
                                             std::string const& submissionId,
                                             std::uint64_t approvedEpoch,
                                             std::string const& contextDigest)
    {
        if (projectId.empty() || contributionId.empty() || submissionId.empty() || contextDigest.empty())
            throw std::runtime_error("Invalid parameters for AllocateChatTurn");

        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            // Idempotent return on submission_id
            {
                Statement existing(db_,
                    "SELECT turn_id, project_id, contribution_id, submission_id, turn_ordinal, writer_cli, "
                    "approved_epoch, context_digest, state, failure_reason, revision_count, created_at, updated_at "
                    "FROM chat_turns WHERE submission_id=?1;");
                Bind(existing.value, 1, submissionId);
                if (sqlite3_step(existing.value) == SQLITE_ROW)
                {
                    ChatTurnRecord r;
                    r.turnId = Text(existing.value, 0);
                    r.projectId = Text(existing.value, 1);
                    r.contributionId = Text(existing.value, 2);
                    r.submissionId = Text(existing.value, 3);
                    r.turnOrdinal = static_cast<std::uint64_t>(sqlite3_column_int64(existing.value, 4));
                    r.writerCli = Text(existing.value, 5);
                    r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(existing.value, 6));
                    r.contextDigest = Text(existing.value, 7);
                    r.state = Text(existing.value, 8);
                    r.failureReason = Text(existing.value, 9);
                    r.revisionCount = sqlite3_column_int(existing.value, 10);
                    r.createdAt = Text(existing.value, 11);
                    r.updatedAt = Text(existing.value, 12);
                    Exec("COMMIT;");
                    return r;
                }
            }

            // Verify project exists and is open, and contribution is persisted
            {
                Statement p(db_, "SELECT closed FROM projects WHERE id=?1;");
                Bind(p.value, 1, projectId);
                int const prc = sqlite3_step(p.value);
                if (prc == SQLITE_DONE) throw std::runtime_error("Missing project");
                Check(prc, db_);
                if (sqlite3_column_int(p.value, 0) != 0)
                    throw std::runtime_error("Project is closed; explicit Reopen Project required before allocating a turn");
            }
            {
                Statement c(db_, "SELECT project_id FROM contributions WHERE submission_id=?1;");
                Bind(c.value, 1, submissionId);
                int const crc = sqlite3_step(c.value);
                if (crc == SQLITE_DONE || Text(c.value, 0) != projectId)
                    throw std::runtime_error("Cannot allocate turn before persisted contribution exists for this project");
            }

            std::uint64_t ordinal = 0;
            {
                Statement qOrd(db_, "SELECT COALESCE(MAX(turn_ordinal) + 1, 0) FROM chat_turns WHERE project_id=?1;");
                Bind(qOrd.value, 1, projectId);
                Check(sqlite3_step(qOrd.value), db_);
                ordinal = static_cast<std::uint64_t>(sqlite3_column_int64(qOrd.value, 0));
            }

            std::string const turnId = NewUuid();
            std::string const writerCli = WriterCliForOrdinal(ordinal);
            Statement ins(db_,
                "INSERT INTO chat_turns(turn_id, project_id, contribution_id, submission_id, turn_ordinal, "
                "writer_cli, approved_epoch, context_digest, state, failure_reason, revision_count) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,'WAITING','',0);");
            Bind(ins.value, 1, turnId);
            Bind(ins.value, 2, projectId);
            Bind(ins.value, 3, contributionId);
            Bind(ins.value, 4, submissionId);
            sqlite3_bind_int64(ins.value, 5, static_cast<sqlite3_int64>(ordinal));
            Bind(ins.value, 6, writerCli);
            sqlite3_bind_int64(ins.value, 7, static_cast<sqlite3_int64>(approvedEpoch));
            Bind(ins.value, 8, contextDigest);
            Check(sqlite3_step(ins.value), db_);

            Statement fetch(db_,
                "SELECT turn_id, project_id, contribution_id, submission_id, turn_ordinal, writer_cli, "
                "approved_epoch, context_digest, state, failure_reason, revision_count, created_at, updated_at "
                "FROM chat_turns WHERE turn_id=?1;");
            Bind(fetch.value, 1, turnId);
            Check(sqlite3_step(fetch.value), db_);
            ChatTurnRecord created;
            created.turnId = Text(fetch.value, 0);
            created.projectId = Text(fetch.value, 1);
            created.contributionId = Text(fetch.value, 2);
            created.submissionId = Text(fetch.value, 3);
            created.turnOrdinal = static_cast<std::uint64_t>(sqlite3_column_int64(fetch.value, 4));
            created.writerCli = Text(fetch.value, 5);
            created.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(fetch.value, 6));
            created.contextDigest = Text(fetch.value, 7);
            created.state = Text(fetch.value, 8);
            created.failureReason = Text(fetch.value, 9);
            created.revisionCount = sqlite3_column_int(fetch.value, 10);
            created.createdAt = Text(fetch.value, 11);
            created.updatedAt = Text(fetch.value, 12);
            Exec("COMMIT;");
            return created;
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<ChatTurnRecord> Storage::LoadChatTurnBySubmission(std::string const& submissionId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT turn_id, project_id, contribution_id, submission_id, turn_ordinal, writer_cli, "
            "approved_epoch, context_digest, state, failure_reason, revision_count, created_at, updated_at "
            "FROM chat_turns WHERE submission_id=?1;");
        Bind(q.value, 1, submissionId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        ChatTurnRecord r;
        r.turnId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.contributionId = Text(q.value, 2);
        r.submissionId = Text(q.value, 3);
        r.turnOrdinal = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
        r.writerCli = Text(q.value, 5);
        r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 6));
        r.contextDigest = Text(q.value, 7);
        r.state = Text(q.value, 8);
        r.failureReason = Text(q.value, 9);
        r.revisionCount = sqlite3_column_int(q.value, 10);
        r.createdAt = Text(q.value, 11);
        r.updatedAt = Text(q.value, 12);
        return r;
    }

    std::vector<ChatTurnRecord> Storage::LoadChatTurns(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<ChatTurnRecord> out;
        Statement q(db_,
            "SELECT turn_id, project_id, contribution_id, submission_id, turn_ordinal, writer_cli, "
            "approved_epoch, context_digest, state, failure_reason, revision_count, created_at, updated_at "
            "FROM chat_turns WHERE project_id=?1 ORDER BY turn_ordinal ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            ChatTurnRecord r;
            r.turnId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.contributionId = Text(q.value, 2);
            r.submissionId = Text(q.value, 3);
            r.turnOrdinal = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
            r.writerCli = Text(q.value, 5);
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 6));
            r.contextDigest = Text(q.value, 7);
            r.state = Text(q.value, 8);
            r.failureReason = Text(q.value, 9);
            r.revisionCount = sqlite3_column_int(q.value, 10);
            r.createdAt = Text(q.value, 11);
            r.updatedAt = Text(q.value, 12);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::UpdateChatTurnState(std::string const& turnId, std::string const& newState,
                                      std::string const& failureReason, int revisionCount)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "UPDATE chat_turns SET state=?2, failure_reason=?3, "
                "revision_count=CASE WHEN ?4>=0 THEN ?4 ELSE revision_count END, "
                "updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE turn_id=?1;");
            Bind(q.value, 1, turnId);
            Bind(q.value, 2, newState);
            Bind(q.value, 3, failureReason);
            sqlite3_bind_int(q.value, 4, revisionCount);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    void Storage::SaveAgentChatResponse(AgentChatResponseRecord const& response,
                                        std::vector<std::string> const& allowedTokens)
    {
        if (response.turnId.empty() || response.projectId.empty() || !IsValidCliKey(response.cliKey))
            throw std::runtime_error("Invalid agent chat response record");
        if (response.status == "ACCEPTED" && !IsEnglishAgentProse(response.body, allowedTokens))
            throw std::runtime_error("Blocked non-English or unverifiable agent response prose");

        std::string const digest = response.bodyDigest.empty()
            ? ComputeUtf8Sha256Hex(response.body)
            : response.bodyDigest;
        if (digest.empty() && !response.body.empty())
            throw std::runtime_error("Could not compute SHA-256 digest for agent response");

        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement qt(db_, "SELECT project_id, context_digest FROM chat_turns WHERE turn_id=?1;");
            Bind(qt.value, 1, response.turnId);
            int const trc = sqlite3_step(qt.value);
            if (trc == SQLITE_DONE) throw std::runtime_error("Unknown turn_id for response");
            Check(trc, db_);
            if (Text(qt.value, 0) != response.projectId || Text(qt.value, 1) != response.contextDigest)
                throw std::runtime_error("Stale or cross-project response rejected before persistence");

            std::string const rowId = response.responseId.empty() ? NewUuid() : response.responseId;
            Statement stmt(db_,
                "INSERT INTO agent_chat_responses(response_id, turn_id, project_id, cli_key, session_id, "
                "context_digest, body, body_digest, status, error_message) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10) "
                "ON CONFLICT(turn_id, cli_key) DO UPDATE SET "
                "session_id=excluded.session_id,context_digest=excluded.context_digest,"
                "body=excluded.body,body_digest=excluded.body_digest,status=excluded.status,"
                "error_message=excluded.error_message;");
            Bind(stmt.value, 1, rowId);
            Bind(stmt.value, 2, response.turnId);
            Bind(stmt.value, 3, response.projectId);
            Bind(stmt.value, 4, response.cliKey);
            Bind(stmt.value, 5, response.sessionId);
            Bind(stmt.value, 6, response.contextDigest);
            Bind(stmt.value, 7, response.body);
            Bind(stmt.value, 8, digest);
            Bind(stmt.value, 9, response.status);
            Bind(stmt.value, 10, response.errorMessage);
            Check(sqlite3_step(stmt.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::vector<AgentChatResponseRecord> Storage::LoadAgentChatResponses(std::string const& turnId)
    {
        std::lock_guard lock(mutex_);
        std::vector<AgentChatResponseRecord> out;
        Statement q(db_,
            "SELECT response_id, turn_id, project_id, cli_key, session_id, context_digest, "
            "body, body_digest, status, error_message, created_at "
            "FROM agent_chat_responses WHERE turn_id=?1 ORDER BY cli_key;");
        Bind(q.value, 1, turnId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            AgentChatResponseRecord r;
            r.responseId = Text(q.value, 0);
            r.turnId = Text(q.value, 1);
            r.projectId = Text(q.value, 2);
            r.cliKey = Text(q.value, 3);
            r.sessionId = Text(q.value, 4);
            r.contextDigest = Text(q.value, 5);
            r.body = Text(q.value, 6);
            r.bodyDigest = Text(q.value, 7);
            r.status = Text(q.value, 8);
            r.errorMessage = Text(q.value, 9);
            r.createdAt = Text(q.value, 10);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::SaveChatReplyDraft(ChatReplyDraftRecord const& draft,
                                     std::vector<std::string> const& allowedTokens)
    {
        if (draft.draftId.empty() || draft.turnId.empty() || draft.projectId.empty())
            throw std::runtime_error("Invalid chat reply draft record");
        if (draft.revisionNum < 0 || draft.revisionNum > 1)
            throw std::runtime_error("Draft revision exceeds turn bound (at most 1 revision permitted)");
        if (!IsEnglishAgentProse(draft.body, allowedTokens))
            throw std::runtime_error("Blocked non-English or unverifiable writer draft prose");

        std::string const computedDigest = ComputeUtf8Sha256Hex(draft.body);
        if (computedDigest.empty())
            throw std::runtime_error("Failed to compute draft digest");
        if (!draft.bodyDigest.empty() && draft.bodyDigest != computedDigest)
            throw std::runtime_error("Draft digest mismatch");

        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement qt(db_, "SELECT project_id, writer_cli FROM chat_turns WHERE turn_id=?1;");
            Bind(qt.value, 1, draft.turnId);
            int const trc = sqlite3_step(qt.value);
            if (trc == SQLITE_DONE) throw std::runtime_error("Unknown turn_id for draft");
            Check(trc, db_);
            if (Text(qt.value, 0) != draft.projectId || Text(qt.value, 1) != draft.writerCli)
                throw std::runtime_error("Draft writer or project disagrees with immutable turn assignment");

            Statement stmt(db_,
                "INSERT INTO chat_reply_drafts(draft_id, turn_id, project_id, revision_num, writer_cli, "
                "body, body_digest, response_ids_json) VALUES(?1,?2,?3,?4,?5,?6,?7,?8) "
                "ON CONFLICT(turn_id, revision_num) DO UPDATE SET "
                "draft_id=excluded.draft_id,body=excluded.body,body_digest=excluded.body_digest,"
                "response_ids_json=excluded.response_ids_json;");
            Bind(stmt.value, 1, draft.draftId);
            Bind(stmt.value, 2, draft.turnId);
            Bind(stmt.value, 3, draft.projectId);
            sqlite3_bind_int(stmt.value, 4, draft.revisionNum);
            Bind(stmt.value, 5, draft.writerCli);
            Bind(stmt.value, 6, draft.body);
            Bind(stmt.value, 7, computedDigest);
            Bind(stmt.value, 8, draft.responseIdsJson);
            Check(sqlite3_step(stmt.value), db_);

            Statement upd(db_, "UPDATE chat_turns SET revision_count=?2, updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE turn_id=?1;");
            Bind(upd.value, 1, draft.turnId);
            sqlite3_bind_int(upd.value, 2, draft.revisionNum);
            Check(sqlite3_step(upd.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::vector<ChatReplyDraftRecord> Storage::LoadChatReplyDrafts(std::string const& turnId)
    {
        std::lock_guard lock(mutex_);
        std::vector<ChatReplyDraftRecord> out;
        Statement q(db_,
            "SELECT draft_id, turn_id, project_id, revision_num, writer_cli, body, body_digest, response_ids_json, created_at "
            "FROM chat_reply_drafts WHERE turn_id=?1 ORDER BY revision_num ASC;");
        Bind(q.value, 1, turnId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            ChatReplyDraftRecord r;
            r.draftId = Text(q.value, 0);
            r.turnId = Text(q.value, 1);
            r.projectId = Text(q.value, 2);
            r.revisionNum = sqlite3_column_int(q.value, 3);
            r.writerCli = Text(q.value, 4);
            r.body = Text(q.value, 5);
            r.bodyDigest = Text(q.value, 6);
            r.responseIdsJson = Text(q.value, 7);
            r.createdAt = Text(q.value, 8);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::SaveChatReplyReview(ChatReplyReviewRecord const& review,
                                      std::vector<std::string> const& allowedTokens)
    {
        if (review.turnId.empty() || review.draftId.empty() || review.draftDigest.empty() ||
            !IsValidCliKey(review.reviewerCli))
            throw std::runtime_error("Invalid chat reply review record");
        if (review.disposition != "APPROVED" && review.disposition != "BLOCKED")
            throw std::runtime_error("Review disposition must be APPROVED or BLOCKED");
        if (!review.concerns.empty() && !IsEnglishAgentProse(review.concerns, allowedTokens))
            throw std::runtime_error("Blocked non-English review concerns");
        if (!review.blockingReason.empty() && !IsEnglishAgentProse(review.blockingReason, allowedTokens))
            throw std::runtime_error("Blocked non-English review blocking reason");
        if (review.disposition == "BLOCKED" && review.blockingReason.empty())
            throw std::runtime_error("BLOCKED review must record an explicit blocking reason");

        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement qd(db_, "SELECT project_id, writer_cli, body_digest FROM chat_reply_drafts WHERE draft_id=?1 AND turn_id=?2;");
            Bind(qd.value, 1, review.draftId);
            Bind(qd.value, 2, review.turnId);
            int const drc = sqlite3_step(qd.value);
            if (drc == SQLITE_DONE) throw std::runtime_error("Draft not found for review");
            Check(drc, db_);
            if (Text(qd.value, 0) != review.projectId)
                throw std::runtime_error("Cross-project review rejected");
            if (Text(qd.value, 1) == review.reviewerCli)
                throw std::runtime_error("Writer cannot review its own reply draft");
            if (Text(qd.value, 2) != review.draftDigest)
                throw std::runtime_error("Peer review must match exact final draft digest");

            std::string const rowId = review.reviewId.empty() ? NewUuid() : review.reviewId;
            Statement stmt(db_,
                "INSERT INTO chat_reply_reviews(review_id, turn_id, draft_id, draft_digest, project_id, "
                "reviewer_cli, disposition, concerns, blocking_reason) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9) "
                "ON CONFLICT(draft_id, reviewer_cli) DO UPDATE SET "
                "draft_digest=excluded.draft_digest,disposition=excluded.disposition,"
                "concerns=excluded.concerns,blocking_reason=excluded.blocking_reason;");
            Bind(stmt.value, 1, rowId);
            Bind(stmt.value, 2, review.turnId);
            Bind(stmt.value, 3, review.draftId);
            Bind(stmt.value, 4, review.draftDigest);
            Bind(stmt.value, 5, review.projectId);
            Bind(stmt.value, 6, review.reviewerCli);
            Bind(stmt.value, 7, review.disposition);
            Bind(stmt.value, 8, review.concerns);
            Bind(stmt.value, 9, review.blockingReason);
            Check(sqlite3_step(stmt.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::vector<ChatReplyReviewRecord> Storage::LoadChatReplyReviews(std::string const& draftId)
    {
        std::lock_guard lock(mutex_);
        std::vector<ChatReplyReviewRecord> out;
        Statement q(db_,
            "SELECT review_id, turn_id, draft_id, draft_digest, project_id, reviewer_cli, "
            "disposition, concerns, blocking_reason, created_at "
            "FROM chat_reply_reviews WHERE draft_id=?1 ORDER BY reviewer_cli;");
        Bind(q.value, 1, draftId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            ChatReplyReviewRecord r;
            r.reviewId = Text(q.value, 0);
            r.turnId = Text(q.value, 1);
            r.draftId = Text(q.value, 2);
            r.draftDigest = Text(q.value, 3);
            r.projectId = Text(q.value, 4);
            r.reviewerCli = Text(q.value, 5);
            r.disposition = Text(q.value, 6);
            r.concerns = Text(q.value, 7);
            r.blockingReason = Text(q.value, 8);
            r.createdAt = Text(q.value, 9);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    ConsolidatedChatReplyRecord Storage::FinalizeConsolidatedReply(
        std::string const& turnId, std::vector<std::string> const& allowedTokens)
    {
        if (turnId.empty()) throw std::runtime_error("Missing turnId");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            // Idempotent read if already finalized
            {
                Statement ex(db_,
                    "SELECT reply_id, turn_id, project_id, contribution_id, turn_ordinal, writer_cli, "
                    "final_draft_id, final_draft_digest, review_ids_json, response_ids_json, body, "
                    "attribution, details_text, context_digest, created_at "
                    "FROM consolidated_chat_replies WHERE turn_id=?1;");
                Bind(ex.value, 1, turnId);
                if (sqlite3_step(ex.value) == SQLITE_ROW)
                {
                    ConsolidatedChatReplyRecord r;
                    r.replyId = Text(ex.value, 0);
                    r.turnId = Text(ex.value, 1);
                    r.projectId = Text(ex.value, 2);
                    r.contributionId = Text(ex.value, 3);
                    r.turnOrdinal = static_cast<std::uint64_t>(sqlite3_column_int64(ex.value, 4));
                    r.writerCli = Text(ex.value, 5);
                    r.finalDraftId = Text(ex.value, 6);
                    r.finalDraftDigest = Text(ex.value, 7);
                    r.reviewIdsJson = Text(ex.value, 8);
                    r.responseIdsJson = Text(ex.value, 9);
                    r.body = Text(ex.value, 10);
                    r.attribution = Text(ex.value, 11);
                    r.detailsText = Text(ex.value, 12);
                    r.contextDigest = Text(ex.value, 13);
                    r.createdAt = Text(ex.value, 14);
                    Exec("COMMIT;");
                    return r;
                }
            }

            ChatTurnRecord turn;
            {
                Statement qt(db_,
                    "SELECT project_id, contribution_id, submission_id, turn_ordinal, writer_cli, approved_epoch, context_digest, state "
                    "FROM chat_turns WHERE turn_id=?1;");
                Bind(qt.value, 1, turnId);
                int const rc = sqlite3_step(qt.value);
                if (rc == SQLITE_DONE) throw std::runtime_error("Turn not found for finalization");
                Check(rc, db_);
                turn.turnId = turnId;
                turn.projectId = Text(qt.value, 0);
                turn.contributionId = Text(qt.value, 1);
                turn.submissionId = Text(qt.value, 2);
                turn.turnOrdinal = static_cast<std::uint64_t>(sqlite3_column_int64(qt.value, 3));
                turn.writerCli = Text(qt.value, 4);
                turn.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(qt.value, 5));
                turn.contextDigest = Text(qt.value, 6);
                turn.state = Text(qt.value, 7);
            }
            if (turn.state == "STOPPED")
                throw std::runtime_error("Cannot finalize a stopped turn without resuming under fresh Start");

            // 1. Verify all 3 isolated ACCEPTED responses exist matching contextDigest
            std::vector<AgentChatResponseRecord> responses;
            {
                Statement qr(db_,
                    "SELECT response_id, cli_key, body, body_digest, context_digest, status "
                    "FROM agent_chat_responses WHERE turn_id=?1 ORDER BY cli_key;");
                Bind(qr.value, 1, turnId);
                int rc{};
                while ((rc = sqlite3_step(qr.value)) == SQLITE_ROW)
                {
                    AgentChatResponseRecord rec;
                    rec.responseId = Text(qr.value, 0);
                    rec.cliKey = Text(qr.value, 1);
                    rec.body = Text(qr.value, 2);
                    rec.bodyDigest = Text(qr.value, 3);
                    rec.contextDigest = Text(qr.value, 4);
                    rec.status = Text(qr.value, 5);
                    if (rec.status == "ACCEPTED" && rec.contextDigest == turn.contextDigest)
                        responses.push_back(std::move(rec));
                }
                Check(rc, db_);
            }
            if (responses.size() != 3)
                throw std::runtime_error("Cannot finalize consolidated reply without all three current-context independent responses");

            // 2. Load latest ChatReplyDraft
            ChatReplyDraftRecord finalDraft;
            {
                Statement qd(db_,
                    "SELECT draft_id, revision_num, writer_cli, body, body_digest, response_ids_json "
                    "FROM chat_reply_drafts WHERE turn_id=?1 ORDER BY revision_num DESC LIMIT 1;");
                Bind(qd.value, 1, turnId);
                int const rc = sqlite3_step(qd.value);
                if (rc == SQLITE_DONE) throw std::runtime_error("Cannot finalize turn without writer reply draft");
                Check(rc, db_);
                finalDraft.draftId = Text(qd.value, 0);
                finalDraft.turnId = turnId;
                finalDraft.projectId = turn.projectId;
                finalDraft.revisionNum = sqlite3_column_int(qd.value, 1);
                finalDraft.writerCli = Text(qd.value, 2);
                finalDraft.body = Text(qd.value, 3);
                finalDraft.bodyDigest = Text(qd.value, 4);
                finalDraft.responseIdsJson = Text(qd.value, 5);
            }
            if (!IsEnglishAgentProse(finalDraft.body, allowedTokens))
                throw std::runtime_error("Blocked non-English final draft prose");

            // 3. Verify BOTH non-writer peer reviews approved this exact draft_digest
            std::vector<ChatReplyReviewRecord> reviews;
            std::vector<std::string> expectedReviewers;
            for (char const* key : { "hermes", "kilo-code", "claude-code" })
            {
                if (turn.writerCli != key) expectedReviewers.emplace_back(key);
            }
            {
                Statement qrev(db_,
                    "SELECT review_id, reviewer_cli, draft_digest, disposition, concerns "
                    "FROM chat_reply_reviews WHERE draft_id=?1 ORDER BY reviewer_cli;");
                Bind(qrev.value, 1, finalDraft.draftId);
                int rc{};
                while ((rc = sqlite3_step(qrev.value)) == SQLITE_ROW)
                {
                    ChatReplyReviewRecord rev;
                    rev.reviewId = Text(qrev.value, 0);
                    rev.reviewerCli = Text(qrev.value, 1);
                    rev.draftDigest = Text(qrev.value, 2);
                    rev.disposition = Text(qrev.value, 3);
                    rev.concerns = Text(qrev.value, 4);
                    if (rev.draftDigest == finalDraft.bodyDigest && rev.disposition == "APPROVED")
                        reviews.push_back(std::move(rev));
                }
                Check(rc, db_);
            }
            if (reviews.size() != 2)
                throw std::runtime_error("Cannot finalize reply without both non-writer peer approvals matching exact final draft digest");
            for (auto const& exp : expectedReviewers)
            {
                bool found = std::any_of(reviews.begin(), reviews.end(),
                    [&](ChatReplyReviewRecord const& r) { return r.reviewerCli == exp; });
                if (!found)
                    throw std::runtime_error("Missing required peer approval from " + exp);
            }

            // Build attribution and full provenance details
            std::string const attribution =
                "Turn " + std::to_string(turn.turnOrdinal) +
                " · Writer: " + CliDisplayForKey(turn.writerCli) +
                " · Peer reviewers: " + CliDisplayForKey(expectedReviewers[0]) +
                " & " + CliDisplayForKey(expectedReviewers[1]);

            std::string responseIdsJson = "[";
            std::string reviewIdsJson = "[";
            std::ostringstream details;
            details << "### Turn provenance\n"
                    << "- Turn ordinal: " << turn.turnOrdinal << "\n"
                    << "- Rotating writer: " << CliDisplayForKey(turn.writerCli) << "\n"
                    << "- Final draft digest (sha256): " << finalDraft.bodyDigest << "\n"
                    << "- Context digest (sha256): " << turn.contextDigest << "\n\n"
                    << "### Independent responses\n";
            for (std::size_t i = 0; i < responses.size(); ++i)
            {
                if (i > 0) responseIdsJson += ",";
                responseIdsJson += "\"" + responses[i].responseId + "\"";
                details << "**" << CliDisplayForKey(responses[i].cliKey) << "** (" << responses[i].responseId << "):\n"
                        << responses[i].body << "\n\n";
            }
            responseIdsJson += "]";

            details << "### Peer reviews of exact final draft\n";
            for (std::size_t i = 0; i < reviews.size(); ++i)
            {
                if (i > 0) reviewIdsJson += ",";
                reviewIdsJson += "\"" + reviews[i].reviewId + "\"";
                details << "- **" << CliDisplayForKey(reviews[i].reviewerCli) << "**: "
                        << reviews[i].disposition
                        << (reviews[i].concerns.empty() ? "" : (" — " + reviews[i].concerns))
                        << "\n";
            }
            reviewIdsJson += "]";

            std::string const replyId = NewUuid();
            Statement ins(db_,
                "INSERT INTO consolidated_chat_replies(reply_id, turn_id, project_id, contribution_id, turn_ordinal, "
                "writer_cli, final_draft_id, final_draft_digest, review_ids_json, response_ids_json, "
                "body, attribution, details_text, context_digest) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14);");
            Bind(ins.value, 1, replyId);
            Bind(ins.value, 2, turnId);
            Bind(ins.value, 3, turn.projectId);
            Bind(ins.value, 4, turn.contributionId);
            sqlite3_bind_int64(ins.value, 5, static_cast<sqlite3_int64>(turn.turnOrdinal));
            Bind(ins.value, 6, turn.writerCli);
            Bind(ins.value, 7, finalDraft.draftId);
            Bind(ins.value, 8, finalDraft.bodyDigest);
            Bind(ins.value, 9, reviewIdsJson);
            Bind(ins.value, 10, responseIdsJson);
            Bind(ins.value, 11, finalDraft.body);
            Bind(ins.value, 12, attribution);
            Bind(ins.value, 13, details.str());
            Bind(ins.value, 14, turn.contextDigest);
            Check(sqlite3_step(ins.value), db_);

            Statement upd(db_, "UPDATE chat_turns SET state='COMPLETED', failure_reason='', updated_at=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE turn_id=?1;");
            Bind(upd.value, 1, turnId);
            Check(sqlite3_step(upd.value), db_);

            Statement fetch(db_, "SELECT created_at FROM consolidated_chat_replies WHERE reply_id=?1;");
            Bind(fetch.value, 1, replyId);
            Check(sqlite3_step(fetch.value), db_);

            ConsolidatedChatReplyRecord out;
            out.replyId = replyId;
            out.turnId = turnId;
            out.projectId = turn.projectId;
            out.contributionId = turn.contributionId;
            out.turnOrdinal = turn.turnOrdinal;
            out.writerCli = turn.writerCli;
            out.finalDraftId = finalDraft.draftId;
            out.finalDraftDigest = finalDraft.bodyDigest;
            out.reviewIdsJson = reviewIdsJson;
            out.responseIdsJson = responseIdsJson;
            out.body = finalDraft.body;
            out.attribution = attribution;
            out.detailsText = details.str();
            out.contextDigest = turn.contextDigest;
            out.createdAt = Text(fetch.value, 0);
            Exec("COMMIT;");
            return out;
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::vector<ConsolidatedChatReplyRecord> Storage::LoadConsolidatedReplies(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<ConsolidatedChatReplyRecord> out;
        Statement q(db_,
            "SELECT reply_id, turn_id, project_id, contribution_id, turn_ordinal, writer_cli, "
            "final_draft_id, final_draft_digest, review_ids_json, response_ids_json, "
            "body, attribution, details_text, context_digest, created_at "
            "FROM consolidated_chat_replies WHERE project_id=?1 ORDER BY turn_ordinal ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            ConsolidatedChatReplyRecord r;
            r.replyId = Text(q.value, 0);
            r.turnId = Text(q.value, 1);
            r.projectId = Text(q.value, 2);
            r.contributionId = Text(q.value, 3);
            r.turnOrdinal = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
            r.writerCli = Text(q.value, 5);
            r.finalDraftId = Text(q.value, 6);
            r.finalDraftDigest = Text(q.value, 7);
            r.reviewIdsJson = Text(q.value, 8);
            r.responseIdsJson = Text(q.value, 9);
            r.body = Text(q.value, 10);
            r.attribution = Text(q.value, 11);
            r.detailsText = Text(q.value, 12);
            r.contextDigest = Text(q.value, 13);
            r.createdAt = Text(q.value, 14);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    // ----------------------------------------------------------------------
    // Schema v7: Tasks, Leases, Fencing, Holds, Handoff #9, WorkflowRuns,
    // Workspaces, Evidence, Validation/Repair, PublicationJournal, Delivery
    // ----------------------------------------------------------------------

    void Storage::SetProjectApprovedEpoch(std::string const& projectId, std::uint64_t approvedEpoch)
    {
        if (projectId.empty()) throw std::runtime_error("SetProjectApprovedEpoch requires non-empty projectId");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "UPDATE projects SET approved_epoch=?2, version=version+1 WHERE id=?1;");
            Bind(q.value, 1, projectId);
            sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(approvedEpoch));
            Check(sqlite3_step(q.value), db_);
            if (sqlite3_changes(db_) == 0)
                throw std::runtime_error("Project not found for SetProjectApprovedEpoch");
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::string Storage::TaskFencingScopeKey(std::string const& projectId, std::string const& taskId)
    {
        return "task:" + projectId + ":" + taskId;
    }

    void Storage::UpsertTask(TaskRecord const& task)
    {
        if (task.taskId.empty() || task.projectId.empty())
            throw std::runtime_error("Invalid TaskRecord: taskId and projectId are required");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::uint64_t existingMinFence = 1;
            {
                Statement qf(db_, "SELECT minimum_valid_fencing_version FROM tasks WHERE task_id=?1;");
                Bind(qf.value, 1, task.taskId);
                if (sqlite3_step(qf.value) == SQLITE_ROW)
                    existingMinFence = static_cast<std::uint64_t>(sqlite3_column_int64(qf.value, 0));
            }
            std::uint64_t const effectiveMinFence = std::max<std::uint64_t>({1ULL, existingMinFence, task.minimumValidFencingVersion});

            Statement q(db_,
                "INSERT INTO tasks(task_id, project_id, approved_epoch, graph_revision, task_contract_digest, "
                "state, assigned_cli, record_version, created_at_utc, updated_at_utc, work_request_id, "
                "snapshot_digest, dependencies_json, read_scope_json, write_scope_json, forbidden_paths_json, "
                "allowed_capabilities_json, blocking_criteria_json, write_capable, max_active_duration_ms, "
                "attempt_sequence, active_attempt_id, active_lease_id, minimum_valid_fencing_version, last_error_en) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,"
                "CASE WHEN ?9='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?9 END,"
                "strftime('%Y-%m-%dT%H:%M:%fZ','now'),"
                "?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,?24) "
                "ON CONFLICT(task_id) DO UPDATE SET "
                "approved_epoch=excluded.approved_epoch, graph_revision=excluded.graph_revision, "
                "task_contract_digest=excluded.task_contract_digest, state=excluded.state, "
                "assigned_cli=excluded.assigned_cli, record_version=excluded.record_version, "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now'), "
                "work_request_id=excluded.work_request_id, snapshot_digest=excluded.snapshot_digest, "
                "dependencies_json=excluded.dependencies_json, read_scope_json=excluded.read_scope_json, "
                "write_scope_json=excluded.write_scope_json, forbidden_paths_json=excluded.forbidden_paths_json, "
                "allowed_capabilities_json=excluded.allowed_capabilities_json, "
                "blocking_criteria_json=excluded.blocking_criteria_json, write_capable=excluded.write_capable, "
                "max_active_duration_ms=excluded.max_active_duration_ms, attempt_sequence=excluded.attempt_sequence, "
                "active_attempt_id=excluded.active_attempt_id, active_lease_id=excluded.active_lease_id, "
                "minimum_valid_fencing_version=MAX(tasks.minimum_valid_fencing_version, excluded.minimum_valid_fencing_version), "
                "last_error_en=excluded.last_error_en;");
            Bind(q.value, 1, task.taskId);
            Bind(q.value, 2, task.projectId);
            sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(task.approvedEpoch));
            sqlite3_bind_int64(q.value, 4, static_cast<sqlite3_int64>(task.graphRevision));
            Bind(q.value, 5, task.taskContractDigest);
            Bind(q.value, 6, task.state);
            Bind(q.value, 7, task.assignedCli);
            sqlite3_bind_int64(q.value, 8, static_cast<sqlite3_int64>(task.recordVersion));
            Bind(q.value, 9, task.createdAtUtc);
            Bind(q.value, 10, task.workRequestId);
            Bind(q.value, 11, task.snapshotDigest);
            Bind(q.value, 12, task.dependenciesJson);
            Bind(q.value, 13, task.readScopeJson);
            Bind(q.value, 14, task.writeScopeJson);
            Bind(q.value, 15, task.forbiddenPathsJson);
            Bind(q.value, 16, task.allowedCapabilitiesJson);
            Bind(q.value, 17, task.blockingCriteriaJson);
            sqlite3_bind_int(q.value, 18, task.writeCapable ? 1 : 0);
            sqlite3_bind_int64(q.value, 19, static_cast<sqlite3_int64>(task.maxActiveDurationMs));
            sqlite3_bind_int64(q.value, 20, static_cast<sqlite3_int64>(task.attemptSequence));
            Bind(q.value, 21, task.activeAttemptId);
            Bind(q.value, 22, task.activeLeaseId);
            sqlite3_bind_int64(q.value, 23, static_cast<sqlite3_int64>(effectiveMinFence));
            Bind(q.value, 24, task.lastErrorEn);
            Check(sqlite3_step(q.value), db_);

            std::string const scopeKey = TaskFencingScopeKey(task.projectId, task.taskId);
            Statement wm(db_,
                "INSERT INTO fencing_watermarks(scope_key, project_id, task_id, min_valid_fencing_version, next_fencing_version) "
                "VALUES(?1,?2,?3,?4,?4) "
                "ON CONFLICT(scope_key) DO UPDATE SET "
                "min_valid_fencing_version=MAX(fencing_watermarks.min_valid_fencing_version, excluded.min_valid_fencing_version), "
                "next_fencing_version=MAX(fencing_watermarks.next_fencing_version, excluded.min_valid_fencing_version), "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(wm.value, 1, scopeKey);
            Bind(wm.value, 2, task.projectId);
            Bind(wm.value, 3, task.taskId);
            sqlite3_bind_int64(wm.value, 4, static_cast<sqlite3_int64>(effectiveMinFence));
            Check(sqlite3_step(wm.value), db_);

            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    namespace
    {
        TaskRecord ReadTaskRow(sqlite3_stmt* s)
        {
            TaskRecord t;
            t.taskId = reinterpret_cast<char const*>(sqlite3_column_text(s, 0)) ? std::string(reinterpret_cast<char const*>(sqlite3_column_text(s, 0)), static_cast<std::size_t>(sqlite3_column_bytes(s, 0))) : "";
            auto col = [&](int idx) -> std::string {
                auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(s, idx));
                int const len = sqlite3_column_bytes(s, idx);
                return (!ptr || len <= 0) ? std::string{} : std::string(ptr, static_cast<std::size_t>(len));
            };
            t.projectId = col(1);
            t.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 2));
            t.graphRevision = static_cast<std::uint64_t>(sqlite3_column_int64(s, 3));
            t.taskContractDigest = col(4);
            t.state = col(5);
            t.assignedCli = col(6);
            t.recordVersion = static_cast<std::uint64_t>(sqlite3_column_int64(s, 7));
            t.createdAtUtc = col(8);
            t.updatedAtUtc = col(9);
            t.workRequestId = col(10);
            t.snapshotDigest = col(11);
            t.dependenciesJson = col(12);
            t.readScopeJson = col(13);
            t.writeScopeJson = col(14);
            t.forbiddenPathsJson = col(15);
            t.allowedCapabilitiesJson = col(16);
            t.blockingCriteriaJson = col(17);
            t.writeCapable = sqlite3_column_int(s, 18) != 0;
            t.maxActiveDurationMs = static_cast<std::uint64_t>(sqlite3_column_int64(s, 19));
            t.attemptSequence = static_cast<std::uint64_t>(sqlite3_column_int64(s, 20));
            t.activeAttemptId = col(21);
            t.activeLeaseId = col(22);
            t.minimumValidFencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(s, 23));
            t.lastErrorEn = col(24);
            return t;
        }

        LeaseRecord ReadLeaseRow(sqlite3_stmt* s)
        {
            auto col = [&](int idx) -> std::string {
                auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(s, idx));
                int const len = sqlite3_column_bytes(s, idx);
                return (!ptr || len <= 0) ? std::string{} : std::string(ptr, static_cast<std::size_t>(len));
            };
            LeaseRecord l;
            l.leaseId = col(0);
            l.projectId = col(1);
            l.taskId = col(2);
            l.attemptId = col(3);
            l.cliKey = col(4);
            l.sessionId = col(5);
            l.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 6));
            l.fencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(s, 7));
            l.state = col(8);
            l.consumedActiveMs = static_cast<std::uint64_t>(sqlite3_column_int64(s, 9));
            l.createdAtUtc = col(10);
            l.updatedAtUtc = col(11);
            l.recordVersion = static_cast<std::uint64_t>(sqlite3_column_int64(s, 12));
            l.renewCount = static_cast<std::uint64_t>(sqlite3_column_int64(s, 13));
            l.fenced = sqlite3_column_int(s, 14) != 0;
            l.issuedAtActiveMs = static_cast<std::uint64_t>(sqlite3_column_int64(s, 15));
            l.expiresAtActiveMs = static_cast<std::uint64_t>(sqlite3_column_int64(s, 16));
            l.maxExpiresAtActiveMs = static_cast<std::uint64_t>(sqlite3_column_int64(s, 17));
            l.lastErrorEn = col(18);
            return l;
        }
    }

    std::optional<TaskRecord> Storage::GetTask(std::string const& taskId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT task_id, project_id, approved_epoch, graph_revision, task_contract_digest, state, "
            "assigned_cli, record_version, created_at_utc, updated_at_utc, work_request_id, snapshot_digest, "
            "dependencies_json, read_scope_json, write_scope_json, forbidden_paths_json, allowed_capabilities_json, "
            "blocking_criteria_json, write_capable, max_active_duration_ms, attempt_sequence, active_attempt_id, "
            "active_lease_id, minimum_valid_fencing_version, last_error_en "
            "FROM tasks WHERE task_id=?1;");
        Bind(q.value, 1, taskId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadTaskRow(q.value);
    }

    std::vector<TaskRecord> Storage::LoadTasks(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<TaskRecord> out;
        Statement q(db_,
            "SELECT task_id, project_id, approved_epoch, graph_revision, task_contract_digest, state, "
            "assigned_cli, record_version, created_at_utc, updated_at_utc, work_request_id, snapshot_digest, "
            "dependencies_json, read_scope_json, write_scope_json, forbidden_paths_json, allowed_capabilities_json, "
            "blocking_criteria_json, write_capable, max_active_duration_ms, attempt_sequence, active_attempt_id, "
            "active_lease_id, minimum_valid_fencing_version, last_error_en "
            "FROM tasks WHERE project_id=?1 ORDER BY created_at_utc ASC, task_id ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadTaskRow(q.value));
        Check(rc, db_);
        return out;
    }

    void Storage::UpsertLease(LeaseRecord const& lease)
    {
        if (lease.leaseId.empty() || lease.projectId.empty() || lease.taskId.empty())
            throw std::runtime_error("Invalid LeaseRecord: leaseId, projectId, and taskId are required");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            if (lease.state == "ACTIVE" || lease.state == "REQUESTED")
            {
                std::uint64_t minValid = 1;
                {
                    Statement qt(db_, "SELECT minimum_valid_fencing_version FROM tasks WHERE task_id=?1;");
                    Bind(qt.value, 1, lease.taskId);
                    if (sqlite3_step(qt.value) == SQLITE_ROW)
                        minValid = std::max(minValid, static_cast<std::uint64_t>(sqlite3_column_int64(qt.value, 0)));
                }
                {
                    Statement qw(db_, "SELECT COALESCE(MAX(min_valid_fencing_version), 1) FROM fencing_watermarks WHERE task_id=?1;");
                    Bind(qw.value, 1, lease.taskId);
                    if (sqlite3_step(qw.value) == SQLITE_ROW)
                        minValid = std::max(minValid, static_cast<std::uint64_t>(sqlite3_column_int64(qw.value, 0)));
                }
                if (lease.fencingVersion < minValid)
                {
                    throw std::runtime_error("Stale fencingVersion rejected on UpsertLease (" +
                        std::to_string(lease.fencingVersion) + " < " + std::to_string(minValid) + ").");
                }
            }

            Statement q(db_,
                "INSERT INTO leases(lease_id, project_id, task_id, attempt_id, cli_key, session_id, "
                "approved_epoch, fencing_version, state, consumed_active_ms, created_at_utc, updated_at_utc, "
                "record_version, renew_count, fenced, issued_at_active_ms, expires_at_active_ms, "
                "max_expires_at_active_ms, last_error_en) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,"
                "CASE WHEN ?11='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?11 END,"
                "strftime('%Y-%m-%dT%H:%M:%fZ','now'),"
                "?12,?13,?14,?15,?16,?17,?18) "
                "ON CONFLICT(lease_id) DO UPDATE SET "
                "session_id=excluded.session_id, approved_epoch=excluded.approved_epoch, "
                "fencing_version=excluded.fencing_version, state=excluded.state, "
                "consumed_active_ms=excluded.consumed_active_ms, "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now'), "
                "record_version=excluded.record_version, renew_count=excluded.renew_count, "
                "fenced=excluded.fenced, issued_at_active_ms=excluded.issued_at_active_ms, "
                "expires_at_active_ms=excluded.expires_at_active_ms, "
                "max_expires_at_active_ms=excluded.max_expires_at_active_ms, "
                "last_error_en=excluded.last_error_en;");
            Bind(q.value, 1, lease.leaseId);
            Bind(q.value, 2, lease.projectId);
            Bind(q.value, 3, lease.taskId);
            Bind(q.value, 4, lease.attemptId);
            Bind(q.value, 5, lease.cliKey);
            Bind(q.value, 6, lease.sessionId);
            sqlite3_bind_int64(q.value, 7, static_cast<sqlite3_int64>(lease.approvedEpoch));
            sqlite3_bind_int64(q.value, 8, static_cast<sqlite3_int64>(lease.fencingVersion));
            Bind(q.value, 9, lease.state);
            sqlite3_bind_int64(q.value, 10, static_cast<sqlite3_int64>(lease.consumedActiveMs));
            Bind(q.value, 11, lease.createdAtUtc);
            sqlite3_bind_int64(q.value, 12, static_cast<sqlite3_int64>(lease.recordVersion));
            sqlite3_bind_int64(q.value, 13, static_cast<sqlite3_int64>(lease.renewCount));
            sqlite3_bind_int(q.value, 14, lease.fenced ? 1 : 0);
            sqlite3_bind_int64(q.value, 15, static_cast<sqlite3_int64>(lease.issuedAtActiveMs));
            sqlite3_bind_int64(q.value, 16, static_cast<sqlite3_int64>(lease.expiresAtActiveMs));
            sqlite3_bind_int64(q.value, 17, static_cast<sqlite3_int64>(lease.maxExpiresAtActiveMs));
            Bind(q.value, 18, lease.lastErrorEn);
            Check(sqlite3_step(q.value), db_);

            std::string const scopeKey = TaskFencingScopeKey(lease.projectId, lease.taskId);
            Statement wm(db_,
                "INSERT INTO fencing_watermarks(scope_key, project_id, task_id, min_valid_fencing_version, next_fencing_version) "
                "VALUES(?1,?2,?3,1,?4) "
                "ON CONFLICT(scope_key) DO UPDATE SET "
                "next_fencing_version=MAX(fencing_watermarks.next_fencing_version, excluded.next_fencing_version), "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(wm.value, 1, scopeKey);
            Bind(wm.value, 2, lease.projectId);
            Bind(wm.value, 3, lease.taskId);
            sqlite3_bind_int64(wm.value, 4, static_cast<sqlite3_int64>(lease.fencingVersion + 1));
            Check(sqlite3_step(wm.value), db_);

            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<LeaseRecord> Storage::GetLease(std::string const& leaseId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT lease_id, project_id, task_id, attempt_id, cli_key, session_id, approved_epoch, "
            "fencing_version, state, consumed_active_ms, created_at_utc, updated_at_utc, record_version, "
            "renew_count, fenced, issued_at_active_ms, expires_at_active_ms, max_expires_at_active_ms, last_error_en "
            "FROM leases WHERE lease_id=?1;");
        Bind(q.value, 1, leaseId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadLeaseRow(q.value);
    }

    std::vector<LeaseRecord> Storage::LoadLeases(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<LeaseRecord> out;
        Statement q(db_,
            "SELECT lease_id, project_id, task_id, attempt_id, cli_key, session_id, approved_epoch, "
            "fencing_version, state, consumed_active_ms, created_at_utc, updated_at_utc, record_version, "
            "renew_count, fenced, issued_at_active_ms, expires_at_active_ms, max_expires_at_active_ms, last_error_en "
            "FROM leases WHERE project_id=?1 ORDER BY created_at_utc ASC, lease_id ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadLeaseRow(q.value));
        Check(rc, db_);
        return out;
    }

    TaskGraphSnapshot Storage::LoadTaskGraph(std::string const& projectId)
    {
        if (projectId.empty())
            throw std::runtime_error("LoadTaskGraph requires a non-empty projectId");

        std::lock_guard lock(mutex_);
        TaskGraphSnapshot out;
        out.projectId = projectId;

        // One deferred read transaction around both statements. Each statement
        // in WAL mode reads its own snapshot, so without the transaction a
        // lease committed between them could be read beside a task list that
        // does not contain its task -- and the projection would then report a
        // dependency as MISSING from a torn read rather than from the store.
        // A read transaction takes no write lock and mutates nothing.
        Exec("BEGIN DEFERRED;");
        try
        {
            {
                Statement q(db_,
                    "SELECT task_id, project_id, approved_epoch, graph_revision, task_contract_digest, state, "
                    "assigned_cli, record_version, created_at_utc, updated_at_utc, work_request_id, snapshot_digest, "
                    "dependencies_json, read_scope_json, write_scope_json, forbidden_paths_json, allowed_capabilities_json, "
                    "blocking_criteria_json, write_capable, max_active_duration_ms, attempt_sequence, active_attempt_id, "
                    "active_lease_id, minimum_valid_fencing_version, last_error_en "
                    "FROM tasks WHERE project_id=?1 ORDER BY created_at_utc ASC, task_id ASC LIMIT ?2;");
                Bind(q.value, 1, projectId);
                // Read one past the bound so truncation is observable instead of assumed.
                sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(kTaskGraphRowBound + 1));
                int rc{};
                while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
                    out.tasks.push_back(ReadTaskRow(q.value));
                Check(rc, db_);
            }
            {
                Statement q(db_,
                    "SELECT lease_id, project_id, task_id, attempt_id, cli_key, session_id, approved_epoch, "
                    "fencing_version, state, consumed_active_ms, created_at_utc, updated_at_utc, record_version, "
                    "renew_count, fenced, issued_at_active_ms, expires_at_active_ms, max_expires_at_active_ms, last_error_en "
                    "FROM leases WHERE project_id=?1 ORDER BY created_at_utc ASC, lease_id ASC LIMIT ?2;");
                Bind(q.value, 1, projectId);
                sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(kTaskGraphRowBound + 1));
                int rc{};
                while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
                    out.leases.push_back(ReadLeaseRow(q.value));
                Check(rc, db_);
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            // A read transaction holds no durable effect, but leaving it open
            // would make every later statement on this connection join it. The
            // shared cleanup proves the rollback instead of assuming it, and
            // quarantines the connection if the transaction survived.
            RollbackAfterFailure_locked();
            throw;
        }

        std::string incomplete;
        if (out.tasks.size() > kTaskGraphRowBound)
        {
            out.tasks.resize(kTaskGraphRowBound);
            incomplete += "task rows";
        }
        if (out.leases.size() > kTaskGraphRowBound)
        {
            out.leases.resize(kTaskGraphRowBound);
            incomplete += incomplete.empty() ? "lease rows" : " and lease rows";
        }
        if (!incomplete.empty())
        {
            out.complete = false;
            out.incompleteReasonEn = "The task graph read reached its " + std::to_string(kTaskGraphRowBound) +
                "-row bound for " + incomplete + "; this snapshot is incomplete and must not be read as the whole project.";
        }
        return out;
    }

    FencingWatermarkRecord Storage::UpsertFencingWatermark(FencingWatermarkRecord const& watermark)
    {
        if (watermark.scopeKey.empty() || watermark.projectId.empty())
            throw std::runtime_error("FencingWatermarkRecord requires non-empty scopeKey and projectId");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::uint64_t const minValid = std::max<std::uint64_t>(1, watermark.minValidFencingVersion);
            std::uint64_t const nextVer = std::max<std::uint64_t>(minValid, watermark.nextFencingVersion);
            Statement ins(db_,
                "INSERT INTO fencing_watermarks(scope_key, project_id, task_id, min_valid_fencing_version, next_fencing_version) "
                "VALUES(?1,?2,?3,?4,?5) "
                "ON CONFLICT(scope_key) DO UPDATE SET "
                "project_id=excluded.project_id, "
                "task_id=CASE WHEN excluded.task_id<>'' THEN excluded.task_id ELSE fencing_watermarks.task_id END, "
                "min_valid_fencing_version=MAX(fencing_watermarks.min_valid_fencing_version, excluded.min_valid_fencing_version), "
                "next_fencing_version=MAX(fencing_watermarks.next_fencing_version, excluded.next_fencing_version, "
                "  MAX(fencing_watermarks.min_valid_fencing_version, excluded.min_valid_fencing_version)), "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(ins.value, 1, watermark.scopeKey);
            Bind(ins.value, 2, watermark.projectId);
            Bind(ins.value, 3, watermark.taskId);
            sqlite3_bind_int64(ins.value, 4, static_cast<sqlite3_int64>(minValid));
            sqlite3_bind_int64(ins.value, 5, static_cast<sqlite3_int64>(nextVer));
            Check(sqlite3_step(ins.value), db_);

            Statement fetch(db_,
                "SELECT scope_key, project_id, task_id, min_valid_fencing_version, next_fencing_version, updated_at_utc "
                "FROM fencing_watermarks WHERE scope_key=?1;");
            Bind(fetch.value, 1, watermark.scopeKey);
            Check(sqlite3_step(fetch.value), db_);
            FencingWatermarkRecord out;
            out.scopeKey = Text(fetch.value, 0);
            out.projectId = Text(fetch.value, 1);
            out.taskId = Text(fetch.value, 2);
            out.minValidFencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(fetch.value, 3));
            out.nextFencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(fetch.value, 4));
            out.updatedAtUtc = Text(fetch.value, 5);
            Exec("COMMIT;");
            return out;
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<FencingWatermarkRecord> Storage::GetFencingWatermark(std::string const& scopeKey)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT scope_key, project_id, task_id, min_valid_fencing_version, next_fencing_version, updated_at_utc "
            "FROM fencing_watermarks WHERE scope_key=?1;");
        Bind(q.value, 1, scopeKey);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        FencingWatermarkRecord r;
        r.scopeKey = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.taskId = Text(q.value, 2);
        r.minValidFencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 3));
        r.nextFencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
        r.updatedAtUtc = Text(q.value, 5);
        return r;
    }

    std::vector<FencingWatermarkRecord> Storage::LoadFencingWatermarks(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<FencingWatermarkRecord> out;
        Statement q(db_,
            "SELECT scope_key, project_id, task_id, min_valid_fencing_version, next_fencing_version, updated_at_utc "
            "FROM fencing_watermarks WHERE project_id=?1 ORDER BY scope_key;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            FencingWatermarkRecord r;
            r.scopeKey = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.taskId = Text(q.value, 2);
            r.minValidFencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 3));
            r.nextFencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
            r.updatedAtUtc = Text(q.value, 5);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    std::uint64_t Storage::AllocateFencingVersion(
        std::string const& scopeKey,
        std::string const& projectId,
        std::string const& taskId)
    {
        if (scopeKey.empty() || projectId.empty())
            throw std::runtime_error("AllocateFencingVersion requires non-empty scopeKey and projectId");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::uint64_t allocated = 1;
            {
                Statement q(db_,
                    "SELECT min_valid_fencing_version, next_fencing_version "
                    "FROM fencing_watermarks WHERE scope_key=?1;");
                Bind(q.value, 1, scopeKey);
                if (sqlite3_step(q.value) == SQLITE_ROW)
                {
                    auto const minValid = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
                    auto const nextVer = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 1));
                    allocated = std::max(minValid, nextVer);
                }
            }
            if (!taskId.empty())
            {
                Statement qt(db_, "SELECT minimum_valid_fencing_version FROM tasks WHERE task_id=?1;");
                Bind(qt.value, 1, taskId);
                if (sqlite3_step(qt.value) == SQLITE_ROW)
                {
                    allocated = std::max(allocated, static_cast<std::uint64_t>(sqlite3_column_int64(qt.value, 0)));
                }
            }

            Statement up(db_,
                "INSERT INTO fencing_watermarks(scope_key, project_id, task_id, min_valid_fencing_version, next_fencing_version) "
                "VALUES(?1,?2,?3,1,?4) "
                "ON CONFLICT(scope_key) DO UPDATE SET "
                "next_fencing_version=MAX(fencing_watermarks.next_fencing_version, excluded.next_fencing_version), "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(up.value, 1, scopeKey);
            Bind(up.value, 2, projectId);
            Bind(up.value, 3, taskId);
            sqlite3_bind_int64(up.value, 4, static_cast<sqlite3_int64>(allocated + 1));
            Check(sqlite3_step(up.value), db_);

            Exec("COMMIT;");
            return allocated;
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    bool Storage::ValidateFencingVersion(
        std::string const& scopeKey,
        std::uint64_t fencingVersion,
        std::string* reasonEn)
    {
        std::lock_guard lock(mutex_);
        if (fencingVersion == 0)
        {
            if (reasonEn) *reasonEn = "Fencing version 0 is invalid and rejected fail-closed.";
            return false;
        }
        Statement q(db_,
            "SELECT min_valid_fencing_version, task_id FROM fencing_watermarks WHERE scope_key=?1;");
        Bind(q.value, 1, scopeKey);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_ROW)
        {
            auto const minValid = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
            std::string const taskId = Text(q.value, 1);
            std::uint64_t effectiveMin = minValid;
            if (!taskId.empty())
            {
                Statement qt(db_, "SELECT minimum_valid_fencing_version FROM tasks WHERE task_id=?1;");
                Bind(qt.value, 1, taskId);
                if (sqlite3_step(qt.value) == SQLITE_ROW)
                    effectiveMin = std::max(effectiveMin, static_cast<std::uint64_t>(sqlite3_column_int64(qt.value, 0)));
            }
            if (fencingVersion < effectiveMin)
            {
                if (reasonEn)
                {
                    *reasonEn = "Stale fencing version (" + std::to_string(fencingVersion) +
                        ") is below minimum valid watermark (" + std::to_string(effectiveMin) + ").";
                }
                return false;
            }
            return true;
        }
        Check(rc, db_);
        return true;
    }

    bool Storage::ValidateTaskFencingVersion(
        std::string const& projectId,
        std::string const& taskId,
        std::uint64_t fencingVersion,
        std::string* reasonEn)
    {
        std::lock_guard lock(mutex_);
        if (fencingVersion == 0)
        {
            if (reasonEn) *reasonEn = "Fencing version 0 is invalid and rejected fail-closed.";
            return false;
        }
        std::uint64_t minValid = 1;
        {
            Statement qt(db_, "SELECT minimum_valid_fencing_version FROM tasks WHERE task_id=?1;");
            Bind(qt.value, 1, taskId);
            int const rc = sqlite3_step(qt.value);
            if (rc == SQLITE_ROW)
                minValid = std::max(minValid, static_cast<std::uint64_t>(sqlite3_column_int64(qt.value, 0)));
            else
                Check(rc, db_);
        }
        {
            Statement qw(db_, "SELECT COALESCE(MAX(min_valid_fencing_version), 1) FROM fencing_watermarks WHERE task_id=?1 OR scope_key=?2;");
            Bind(qw.value, 1, taskId);
            Bind(qw.value, 2, TaskFencingScopeKey(projectId, taskId));
            int const rc = sqlite3_step(qw.value);
            if (rc == SQLITE_ROW)
                minValid = std::max(minValid, static_cast<std::uint64_t>(sqlite3_column_int64(qw.value, 0)));
            else
                Check(rc, db_);
        }
        if (fencingVersion < minValid)
        {
            if (reasonEn)
            {
                *reasonEn = "Stale task fencing version (" + std::to_string(fencingVersion) +
                    ") is below minimum valid watermark (" + std::to_string(minValid) + ").";
            }
            return false;
        }
        return true;
    }

    void Storage::UpsertSchedulingHold(SchedulingHoldRecord const& hold)
    {
        if (hold.holdId.empty() || hold.projectId.empty() || hold.holdKind.empty() || hold.ownerId.empty())
            throw std::runtime_error("Invalid SchedulingHoldRecord");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO scheduling_holds(hold_id, project_id, hold_kind, owner_id, active, reason_en, created_at_utc, released_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,"
                "CASE WHEN ?7='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?7 END, ?8) "
                "ON CONFLICT(hold_id) DO UPDATE SET "
                "hold_kind=excluded.hold_kind, owner_id=excluded.owner_id, active=excluded.active, "
                "reason_en=excluded.reason_en, released_at_utc=excluded.released_at_utc;");
            Bind(q.value, 1, hold.holdId);
            Bind(q.value, 2, hold.projectId);
            Bind(q.value, 3, hold.holdKind);
            Bind(q.value, 4, hold.ownerId);
            sqlite3_bind_int(q.value, 5, hold.active ? 1 : 0);
            Bind(q.value, 6, hold.reasonEn);
            Bind(q.value, 7, hold.createdAtUtc);
            Bind(q.value, 8, hold.releasedAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<SchedulingHoldRecord> Storage::GetSchedulingHold(std::string const& holdId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT hold_id, project_id, hold_kind, owner_id, active, reason_en, created_at_utc, released_at_utc "
            "FROM scheduling_holds WHERE hold_id=?1;");
        Bind(q.value, 1, holdId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        SchedulingHoldRecord r;
        r.holdId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.holdKind = Text(q.value, 2);
        r.ownerId = Text(q.value, 3);
        r.active = sqlite3_column_int(q.value, 4) != 0;
        r.reasonEn = Text(q.value, 5);
        r.createdAtUtc = Text(q.value, 6);
        r.releasedAtUtc = Text(q.value, 7);
        return r;
    }

    std::vector<SchedulingHoldRecord> Storage::LoadSchedulingHolds(std::string const& projectId, bool activeOnly)
    {
        std::lock_guard lock(mutex_);
        std::vector<SchedulingHoldRecord> out;
        Statement q(db_, activeOnly
            ? "SELECT hold_id, project_id, hold_kind, owner_id, active, reason_en, created_at_utc, released_at_utc "
              "FROM scheduling_holds WHERE project_id=?1 AND active=1 ORDER BY created_at_utc ASC;"
            : "SELECT hold_id, project_id, hold_kind, owner_id, active, reason_en, created_at_utc, released_at_utc "
              "FROM scheduling_holds WHERE project_id=?1 ORDER BY created_at_utc ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            SchedulingHoldRecord r;
            r.holdId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.holdKind = Text(q.value, 2);
            r.ownerId = Text(q.value, 3);
            r.active = sqlite3_column_int(q.value, 4) != 0;
            r.reasonEn = Text(q.value, 5);
            r.createdAtUtc = Text(q.value, 6);
            r.releasedAtUtc = Text(q.value, 7);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    bool Storage::ReleaseSchedulingHold(std::string const& holdId, std::string const& reasonEn)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "UPDATE scheduling_holds SET active=0, "
                "reason_en=CASE WHEN ?2<>'' THEN ?2 ELSE reason_en END, "
                "released_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE hold_id=?1;");
            Bind(q.value, 1, holdId);
            Bind(q.value, 2, reasonEn);
            Check(sqlite3_step(q.value), db_);
            bool const changed = sqlite3_changes(db_) > 0;
            Exec("COMMIT;");
            return changed;
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    namespace
    {
        HandoffStorageRecord ReadHandoffRow(sqlite3_stmt* s)
        {
            auto col = [&](int idx) -> std::string {
                auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(s, idx));
                int const len = sqlite3_column_bytes(s, idx);
                return (!ptr || len <= 0) ? std::string{} : std::string(ptr, static_cast<std::size_t>(len));
            };
            HandoffStorageRecord h;
            h.handoffId = col(0);
            h.idempotencyKey = col(1);
            h.requestDigest = col(2);
            h.projectId = col(3);
            h.cliKey = col(4);
            h.sourceSessionId = col(5);
            h.successorSessionId = col(6);
            h.rejectedSuccessorsJson = col(7);
            h.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 8));
            h.graphRevision = static_cast<std::uint64_t>(sqlite3_column_int64(s, 9));
            h.snapshotDigest = col(10);
            h.affectedOperationsJson = col(11);
            h.state = col(12);
            h.resumeTargetPhase = col(13);
            h.holdActive = sqlite3_column_int(s, 14) != 0;
            h.recordVersion = static_cast<std::uint64_t>(sqlite3_column_int64(s, 15));
            h.startedAtActiveMs = static_cast<std::uint64_t>(sqlite3_column_int64(s, 16));
            h.deadlineActiveMs = static_cast<std::uint64_t>(sqlite3_column_int64(s, 17));
            h.sourceLeasesFenced = sqlite3_column_int(s, 18) != 0;
            h.sourceFenceFloor = static_cast<std::uint64_t>(sqlite3_column_int64(s, 19));
            h.sourceRetiredByGateway = sqlite3_column_int(s, 20) != 0;
            h.sourceEffectsCeased = sqlite3_column_int(s, 21) != 0;
            h.successorProbed = sqlite3_column_int(s, 22) != 0;
            h.contextAndBarrierApplied = sqlite3_column_int(s, 23) != 0;
            h.blockedErrorCode = col(24);
            h.blockedMessageEn = col(25);
            h.updatedAtUtc = col(26);
            return h;
        }
    }

    void Storage::UpsertHandoff(HandoffStorageRecord const& h)
    {
        if (h.handoffId.empty() || h.projectId.empty() || h.cliKey.empty() || h.sourceSessionId.empty())
            throw std::runtime_error("Invalid HandoffStorageRecord");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO handoffs(handoff_id, idempotency_key, request_digest, project_id, cli_key, "
                "source_session_id, successor_session_id, rejected_successors_json, approved_epoch, "
                "graph_revision, snapshot_digest, affected_operations_json, state, resume_target_phase, "
                "hold_active, record_version, started_at_active_ms, deadline_active_ms, "
                "source_leases_fenced, source_fence_floor, source_retired_by_gateway, source_effects_ceased, "
                "successor_probed, context_and_barrier_applied, blocked_error_code, blocked_message_en, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,?24,?25,?26,"
                "strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                "ON CONFLICT(handoff_id) DO UPDATE SET "
                "successor_session_id=excluded.successor_session_id, "
                "rejected_successors_json=excluded.rejected_successors_json, "
                "approved_epoch=excluded.approved_epoch, graph_revision=excluded.graph_revision, "
                "snapshot_digest=excluded.snapshot_digest, affected_operations_json=excluded.affected_operations_json, "
                "state=excluded.state, resume_target_phase=excluded.resume_target_phase, "
                "hold_active=excluded.hold_active, record_version=excluded.record_version, "
                "started_at_active_ms=excluded.started_at_active_ms, deadline_active_ms=excluded.deadline_active_ms, "
                "source_leases_fenced=excluded.source_leases_fenced, source_fence_floor=excluded.source_fence_floor, "
                "source_retired_by_gateway=excluded.source_retired_by_gateway, source_effects_ceased=excluded.source_effects_ceased, "
                "successor_probed=excluded.successor_probed, context_and_barrier_applied=excluded.context_and_barrier_applied, "
                "blocked_error_code=excluded.blocked_error_code, blocked_message_en=excluded.blocked_message_en, "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(q.value, 1, h.handoffId);
            Bind(q.value, 2, h.idempotencyKey);
            Bind(q.value, 3, h.requestDigest);
            Bind(q.value, 4, h.projectId);
            Bind(q.value, 5, h.cliKey);
            Bind(q.value, 6, h.sourceSessionId);
            Bind(q.value, 7, h.successorSessionId);
            Bind(q.value, 8, h.rejectedSuccessorsJson);
            sqlite3_bind_int64(q.value, 9, static_cast<sqlite3_int64>(h.approvedEpoch));
            sqlite3_bind_int64(q.value, 10, static_cast<sqlite3_int64>(h.graphRevision));
            Bind(q.value, 11, h.snapshotDigest);
            Bind(q.value, 12, h.affectedOperationsJson);
            Bind(q.value, 13, h.state);
            Bind(q.value, 14, h.resumeTargetPhase);
            sqlite3_bind_int(q.value, 15, h.holdActive ? 1 : 0);
            sqlite3_bind_int64(q.value, 16, static_cast<sqlite3_int64>(h.recordVersion));
            sqlite3_bind_int64(q.value, 17, static_cast<sqlite3_int64>(h.startedAtActiveMs));
            sqlite3_bind_int64(q.value, 18, static_cast<sqlite3_int64>(h.deadlineActiveMs));
            sqlite3_bind_int(q.value, 19, h.sourceLeasesFenced ? 1 : 0);
            sqlite3_bind_int64(q.value, 20, static_cast<sqlite3_int64>(h.sourceFenceFloor));
            sqlite3_bind_int(q.value, 21, h.sourceRetiredByGateway ? 1 : 0);
            sqlite3_bind_int(q.value, 22, h.sourceEffectsCeased ? 1 : 0);
            sqlite3_bind_int(q.value, 23, h.successorProbed ? 1 : 0);
            sqlite3_bind_int(q.value, 24, h.contextAndBarrierApplied ? 1 : 0);
            Bind(q.value, 25, h.blockedErrorCode);
            Bind(q.value, 26, h.blockedMessageEn);
            Check(sqlite3_step(q.value), db_);

            std::string const holdId = "handoff:" + h.handoffId;
            if (h.holdActive)
            {
                Statement sh(db_,
                    "INSERT INTO scheduling_holds(hold_id, project_id, hold_kind, owner_id, active, reason_en) "
                    "VALUES(?1,?2,'HANDOFF',?3,1,'Orchestrator Handoff #9 scheduling hold active.') "
                    "ON CONFLICT(hold_id) DO UPDATE SET active=1, released_at_utc='';");
                Bind(sh.value, 1, holdId);
                Bind(sh.value, 2, h.projectId);
                Bind(sh.value, 3, h.cliKey);
                Check(sqlite3_step(sh.value), db_);
            }
            else
            {
                Statement rh(db_,
                    "UPDATE scheduling_holds SET active=0, released_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                    "WHERE hold_id=?1;");
                Bind(rh.value, 1, holdId);
                Check(sqlite3_step(rh.value), db_);
            }
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<HandoffStorageRecord> Storage::GetHandoff(std::string const& handoffId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT handoff_id, idempotency_key, request_digest, project_id, cli_key, source_session_id, "
            "successor_session_id, rejected_successors_json, approved_epoch, graph_revision, snapshot_digest, "
            "affected_operations_json, state, resume_target_phase, hold_active, record_version, "
            "started_at_active_ms, deadline_active_ms, source_leases_fenced, source_fence_floor, "
            "source_retired_by_gateway, source_effects_ceased, successor_probed, context_and_barrier_applied, "
            "blocked_error_code, blocked_message_en, updated_at_utc "
            "FROM handoffs WHERE handoff_id=?1;");
        Bind(q.value, 1, handoffId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadHandoffRow(q.value);
    }

    std::optional<HandoffStorageRecord> Storage::FindHandoffByIdempotency(std::string const& idempotencyKey)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT handoff_id, idempotency_key, request_digest, project_id, cli_key, source_session_id, "
            "successor_session_id, rejected_successors_json, approved_epoch, graph_revision, snapshot_digest, "
            "affected_operations_json, state, resume_target_phase, hold_active, record_version, "
            "started_at_active_ms, deadline_active_ms, source_leases_fenced, source_fence_floor, "
            "source_retired_by_gateway, source_effects_ceased, successor_probed, context_and_barrier_applied, "
            "blocked_error_code, blocked_message_en, updated_at_utc "
            "FROM handoffs WHERE idempotency_key=?1 LIMIT 1;");
        Bind(q.value, 1, idempotencyKey);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadHandoffRow(q.value);
    }

    std::vector<HandoffStorageRecord> Storage::LoadHandoffs(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<HandoffStorageRecord> out;
        Statement q(db_,
            "SELECT handoff_id, idempotency_key, request_digest, project_id, cli_key, source_session_id, "
            "successor_session_id, rejected_successors_json, approved_epoch, graph_revision, snapshot_digest, "
            "affected_operations_json, state, resume_target_phase, hold_active, record_version, "
            "started_at_active_ms, deadline_active_ms, source_leases_fenced, source_fence_floor, "
            "source_retired_by_gateway, source_effects_ceased, successor_probed, context_and_barrier_applied, "
            "blocked_error_code, blocked_message_en, updated_at_utc "
            "FROM handoffs WHERE project_id=?1 ORDER BY updated_at_utc ASC, handoff_id ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadHandoffRow(q.value));
        Check(rc, db_);
        return out;
    }

    void Storage::UpsertWorkflowRun(WorkflowRunRecord const& run)
    {
        if (run.workflowId.empty() || run.projectId.empty())
            throw std::runtime_error("Invalid WorkflowRunRecord");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO workflow_runs(workflow_id, project_id, contribution_id, submission_id, request_id, "
                "work_kind, phase, approved_epoch, graph_revision, context_digest, active, blocked_reason_en, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                "ON CONFLICT(workflow_id) DO UPDATE SET "
                "request_id=excluded.request_id, work_kind=excluded.work_kind, phase=excluded.phase, "
                "approved_epoch=excluded.approved_epoch, graph_revision=excluded.graph_revision, "
                "context_digest=excluded.context_digest, active=excluded.active, "
                "blocked_reason_en=excluded.blocked_reason_en, "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(q.value, 1, run.workflowId);
            Bind(q.value, 2, run.projectId);
            Bind(q.value, 3, run.contributionId);
            Bind(q.value, 4, run.submissionId);
            Bind(q.value, 5, run.requestId);
            Bind(q.value, 6, run.workKind);
            Bind(q.value, 7, run.phase);
            sqlite3_bind_int64(q.value, 8, static_cast<sqlite3_int64>(run.approvedEpoch));
            sqlite3_bind_int64(q.value, 9, static_cast<sqlite3_int64>(run.graphRevision));
            Bind(q.value, 10, run.contextDigest);
            sqlite3_bind_int(q.value, 11, run.active ? 1 : 0);
            Bind(q.value, 12, run.blockedReasonEn);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<WorkflowRunRecord> Storage::GetWorkflowRun(std::string const& workflowId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT workflow_id, project_id, contribution_id, submission_id, request_id, work_kind, phase, "
            "approved_epoch, graph_revision, context_digest, active, blocked_reason_en, updated_at_utc "
            "FROM workflow_runs WHERE workflow_id=?1;");
        Bind(q.value, 1, workflowId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        WorkflowRunRecord r;
        r.workflowId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.contributionId = Text(q.value, 2);
        r.submissionId = Text(q.value, 3);
        r.requestId = Text(q.value, 4);
        r.workKind = Text(q.value, 5);
        r.phase = Text(q.value, 6);
        r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 7));
        r.graphRevision = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 8));
        r.contextDigest = Text(q.value, 9);
        r.active = sqlite3_column_int(q.value, 10) != 0;
        r.blockedReasonEn = Text(q.value, 11);
        r.updatedAtUtc = Text(q.value, 12);
        return r;
    }

    std::vector<WorkflowRunRecord> Storage::LoadWorkflowRuns(std::string const& projectId, bool activeOnly)
    {
        std::lock_guard lock(mutex_);
        std::vector<WorkflowRunRecord> out;
        Statement q(db_, activeOnly
            ? "SELECT workflow_id, project_id, contribution_id, submission_id, request_id, work_kind, phase, "
              "approved_epoch, graph_revision, context_digest, active, blocked_reason_en, updated_at_utc "
              "FROM workflow_runs WHERE project_id=?1 AND active=1 ORDER BY updated_at_utc ASC;"
            : "SELECT workflow_id, project_id, contribution_id, submission_id, request_id, work_kind, phase, "
              "approved_epoch, graph_revision, context_digest, active, blocked_reason_en, updated_at_utc "
              "FROM workflow_runs WHERE project_id=?1 ORDER BY updated_at_utc ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            WorkflowRunRecord r;
            r.workflowId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.contributionId = Text(q.value, 2);
            r.submissionId = Text(q.value, 3);
            r.requestId = Text(q.value, 4);
            r.workKind = Text(q.value, 5);
            r.phase = Text(q.value, 6);
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 7));
            r.graphRevision = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 8));
            r.contextDigest = Text(q.value, 9);
            r.active = sqlite3_column_int(q.value, 10) != 0;
            r.blockedReasonEn = Text(q.value, 11);
            r.updatedAtUtc = Text(q.value, 12);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::UpsertTaskWorkspace(TaskWorkspaceStorageRecord const& ws)
    {
        if (ws.workspaceId.empty() || ws.projectId.empty() || ws.taskId.empty())
            throw std::runtime_error("Invalid TaskWorkspaceStorageRecord");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO task_workspaces(workspace_id, project_id, task_id, attempt_id, canonical_project_root, "
                "staging_root, allowed_write_scope_json, forbidden_paths_json, baseline_json, active, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                "ON CONFLICT(workspace_id) DO UPDATE SET "
                "attempt_id=excluded.attempt_id, canonical_project_root=excluded.canonical_project_root, "
                "staging_root=excluded.staging_root, allowed_write_scope_json=excluded.allowed_write_scope_json, "
                "forbidden_paths_json=excluded.forbidden_paths_json, baseline_json=excluded.baseline_json, "
                "active=excluded.active, updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(q.value, 1, ws.workspaceId);
            Bind(q.value, 2, ws.projectId);
            Bind(q.value, 3, ws.taskId);
            Bind(q.value, 4, ws.attemptId);
            Bind(q.value, 5, ws.canonicalProjectRoot);
            Bind(q.value, 6, ws.stagingRoot);
            Bind(q.value, 7, ws.allowedWriteScopeJson);
            Bind(q.value, 8, ws.forbiddenPathsJson);
            Bind(q.value, 9, ws.baselineJson);
            sqlite3_bind_int(q.value, 10, ws.active ? 1 : 0);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<TaskWorkspaceStorageRecord> Storage::GetTaskWorkspace(std::string const& workspaceId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT workspace_id, project_id, task_id, attempt_id, canonical_project_root, staging_root, "
            "allowed_write_scope_json, forbidden_paths_json, baseline_json, active, updated_at_utc "
            "FROM task_workspaces WHERE workspace_id=?1;");
        Bind(q.value, 1, workspaceId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        TaskWorkspaceStorageRecord r;
        r.workspaceId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.taskId = Text(q.value, 2);
        r.attemptId = Text(q.value, 3);
        r.canonicalProjectRoot = Text(q.value, 4);
        r.stagingRoot = Text(q.value, 5);
        r.allowedWriteScopeJson = Text(q.value, 6);
        r.forbiddenPathsJson = Text(q.value, 7);
        r.baselineJson = Text(q.value, 8);
        r.active = sqlite3_column_int(q.value, 9) != 0;
        r.updatedAtUtc = Text(q.value, 10);
        return r;
    }

    std::vector<TaskWorkspaceStorageRecord> Storage::LoadTaskWorkspaces(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<TaskWorkspaceStorageRecord> out;
        Statement q(db_,
            "SELECT workspace_id, project_id, task_id, attempt_id, canonical_project_root, staging_root, "
            "allowed_write_scope_json, forbidden_paths_json, baseline_json, active, updated_at_utc "
            "FROM task_workspaces WHERE project_id=?1 ORDER BY updated_at_utc ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            TaskWorkspaceStorageRecord r;
            r.workspaceId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.taskId = Text(q.value, 2);
            r.attemptId = Text(q.value, 3);
            r.canonicalProjectRoot = Text(q.value, 4);
            r.stagingRoot = Text(q.value, 5);
            r.allowedWriteScopeJson = Text(q.value, 6);
            r.forbiddenPathsJson = Text(q.value, 7);
            r.baselineJson = Text(q.value, 8);
            r.active = sqlite3_column_int(q.value, 9) != 0;
            r.updatedAtUtc = Text(q.value, 10);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::SaveEvidenceManifest(EvidenceManifestStorageRecord const& m)
    {
        if (m.manifestId.empty() || m.projectId.empty() || m.taskId.empty())
            throw std::runtime_error("Invalid EvidenceManifestStorageRecord");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO evidence_manifests(manifest_id, project_id, task_id, attempt_id, fencing_version, "
                "manifest_digest, payload_json, created_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,CASE WHEN ?8='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?8 END) "
                "ON CONFLICT(manifest_id) DO UPDATE SET "
                "manifest_digest=excluded.manifest_digest, payload_json=excluded.payload_json;");
            Bind(q.value, 1, m.manifestId);
            Bind(q.value, 2, m.projectId);
            Bind(q.value, 3, m.taskId);
            Bind(q.value, 4, m.attemptId);
            sqlite3_bind_int64(q.value, 5, static_cast<sqlite3_int64>(m.fencingVersion));
            Bind(q.value, 6, m.manifestDigest);
            Bind(q.value, 7, m.payloadJson);
            Bind(q.value, 8, m.createdAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<EvidenceManifestStorageRecord> Storage::GetEvidenceManifest(std::string const& manifestId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT manifest_id, project_id, task_id, attempt_id, fencing_version, manifest_digest, payload_json, created_at_utc "
            "FROM evidence_manifests WHERE manifest_id=?1;");
        Bind(q.value, 1, manifestId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        EvidenceManifestStorageRecord r;
        r.manifestId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.taskId = Text(q.value, 2);
        r.attemptId = Text(q.value, 3);
        r.fencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
        r.manifestDigest = Text(q.value, 5);
        r.payloadJson = Text(q.value, 6);
        r.createdAtUtc = Text(q.value, 7);
        return r;
    }

    std::vector<EvidenceManifestStorageRecord> Storage::LoadEvidenceManifests(std::string const& projectId, std::string const& taskId)
    {
        std::lock_guard lock(mutex_);
        std::vector<EvidenceManifestStorageRecord> out;
        Statement q(db_, taskId.empty()
            ? "SELECT manifest_id, project_id, task_id, attempt_id, fencing_version, manifest_digest, payload_json, created_at_utc "
              "FROM evidence_manifests WHERE project_id=?1 ORDER BY created_at_utc ASC;"
            : "SELECT manifest_id, project_id, task_id, attempt_id, fencing_version, manifest_digest, payload_json, created_at_utc "
              "FROM evidence_manifests WHERE project_id=?1 AND task_id=?2 ORDER BY created_at_utc ASC;");
        Bind(q.value, 1, projectId);
        if (!taskId.empty()) Bind(q.value, 2, taskId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            EvidenceManifestStorageRecord r;
            r.manifestId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.taskId = Text(q.value, 2);
            r.attemptId = Text(q.value, 3);
            r.fencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
            r.manifestDigest = Text(q.value, 5);
            r.payloadJson = Text(q.value, 6);
            r.createdAtUtc = Text(q.value, 7);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::SaveValidationVerdict(ValidationVerdictStorageRecord const& v)
    {
        if (v.matrixId.empty() || v.projectId.empty() || v.taskId.empty())
            throw std::runtime_error("Invalid ValidationVerdictStorageRecord");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO validation_verdicts(matrix_id, project_id, task_id, attempt_id, work_kind, state, "
                "all_blocking_passed, manifest_digest, payload_json, created_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,CASE WHEN ?10='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?10 END) "
                "ON CONFLICT(matrix_id) DO UPDATE SET "
                "state=excluded.state, all_blocking_passed=excluded.all_blocking_passed, "
                "manifest_digest=excluded.manifest_digest, payload_json=excluded.payload_json;");
            Bind(q.value, 1, v.matrixId);
            Bind(q.value, 2, v.projectId);
            Bind(q.value, 3, v.taskId);
            Bind(q.value, 4, v.attemptId);
            Bind(q.value, 5, v.workKind);
            Bind(q.value, 6, v.state);
            sqlite3_bind_int(q.value, 7, v.allBlockingPassed ? 1 : 0);
            Bind(q.value, 8, v.manifestDigest);
            Bind(q.value, 9, v.payloadJson);
            Bind(q.value, 10, v.createdAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<ValidationVerdictStorageRecord> Storage::GetValidationVerdict(std::string const& matrixId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT matrix_id, project_id, task_id, attempt_id, work_kind, state, all_blocking_passed, "
            "manifest_digest, payload_json, created_at_utc FROM validation_verdicts WHERE matrix_id=?1;");
        Bind(q.value, 1, matrixId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        ValidationVerdictStorageRecord r;
        r.matrixId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.taskId = Text(q.value, 2);
        r.attemptId = Text(q.value, 3);
        r.workKind = Text(q.value, 4);
        r.state = Text(q.value, 5);
        r.allBlockingPassed = sqlite3_column_int(q.value, 6) != 0;
        r.manifestDigest = Text(q.value, 7);
        r.payloadJson = Text(q.value, 8);
        r.createdAtUtc = Text(q.value, 9);
        return r;
    }

    std::vector<ValidationVerdictStorageRecord> Storage::LoadValidationVerdicts(std::string const& projectId, std::string const& taskId)
    {
        std::lock_guard lock(mutex_);
        std::vector<ValidationVerdictStorageRecord> out;
        Statement q(db_, taskId.empty()
            ? "SELECT matrix_id, project_id, task_id, attempt_id, work_kind, state, all_blocking_passed, "
              "manifest_digest, payload_json, created_at_utc FROM validation_verdicts WHERE project_id=?1 ORDER BY created_at_utc ASC;"
            : "SELECT matrix_id, project_id, task_id, attempt_id, work_kind, state, all_blocking_passed, "
              "manifest_digest, payload_json, created_at_utc FROM validation_verdicts WHERE project_id=?1 AND task_id=?2 ORDER BY created_at_utc ASC;");
        Bind(q.value, 1, projectId);
        if (!taskId.empty()) Bind(q.value, 2, taskId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            ValidationVerdictStorageRecord r;
            r.matrixId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.taskId = Text(q.value, 2);
            r.attemptId = Text(q.value, 3);
            r.workKind = Text(q.value, 4);
            r.state = Text(q.value, 5);
            r.allBlockingPassed = sqlite3_column_int(q.value, 6) != 0;
            r.manifestDigest = Text(q.value, 7);
            r.payloadJson = Text(q.value, 8);
            r.createdAtUtc = Text(q.value, 9);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::SaveRepairAttempt(RepairAttemptStorageRecord const& a)
    {
        if (a.repairId.empty() || a.projectId.empty() || a.taskId.empty())
            throw std::runtime_error("Invalid RepairAttemptStorageRecord");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO repair_attempts(repair_id, project_id, task_id, attempt_id, attempt_number, "
                "state, failure_signature, payload_json, created_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,CASE WHEN ?9='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?9 END) "
                "ON CONFLICT(repair_id) DO UPDATE SET "
                "state=excluded.state, failure_signature=excluded.failure_signature, payload_json=excluded.payload_json;");
            Bind(q.value, 1, a.repairId);
            Bind(q.value, 2, a.projectId);
            Bind(q.value, 3, a.taskId);
            Bind(q.value, 4, a.attemptId);
            sqlite3_bind_int64(q.value, 5, static_cast<sqlite3_int64>(a.attemptNumber));
            Bind(q.value, 6, a.state);
            Bind(q.value, 7, a.failureSignature);
            Bind(q.value, 8, a.payloadJson);
            Bind(q.value, 9, a.createdAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::vector<RepairAttemptStorageRecord> Storage::LoadRepairAttempts(std::string const& projectId, std::string const& taskId)
    {
        std::lock_guard lock(mutex_);
        std::vector<RepairAttemptStorageRecord> out;
        Statement q(db_, taskId.empty()
            ? "SELECT repair_id, project_id, task_id, attempt_id, attempt_number, state, failure_signature, payload_json, created_at_utc "
              "FROM repair_attempts WHERE project_id=?1 ORDER BY attempt_number ASC, created_at_utc ASC;"
            : "SELECT repair_id, project_id, task_id, attempt_id, attempt_number, state, failure_signature, payload_json, created_at_utc "
              "FROM repair_attempts WHERE project_id=?1 AND task_id=?2 ORDER BY attempt_number ASC, created_at_utc ASC;");
        Bind(q.value, 1, projectId);
        if (!taskId.empty()) Bind(q.value, 2, taskId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            RepairAttemptStorageRecord r;
            r.repairId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.taskId = Text(q.value, 2);
            r.attemptId = Text(q.value, 3);
            r.attemptNumber = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
            r.state = Text(q.value, 5);
            r.failureSignature = Text(q.value, 6);
            r.payloadJson = Text(q.value, 7);
            r.createdAtUtc = Text(q.value, 8);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::UpsertPublicationJournal(PublicationJournalStorageRecord const& j)
    {
        if (j.publicationId.empty() || j.projectId.empty() || j.taskId.empty())
            throw std::runtime_error("Invalid PublicationJournalStorageRecord");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO publication_journals(publication_id, project_id, task_id, attempt_id, fencing_version, "
                "state, journal_directory, payload_json, created_at_utc, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,"
                "CASE WHEN ?9='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?9 END,"
                "strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                "ON CONFLICT(publication_id) DO UPDATE SET "
                "state=excluded.state, journal_directory=excluded.journal_directory, "
                "payload_json=excluded.payload_json, updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(q.value, 1, j.publicationId);
            Bind(q.value, 2, j.projectId);
            Bind(q.value, 3, j.taskId);
            Bind(q.value, 4, j.attemptId);
            sqlite3_bind_int64(q.value, 5, static_cast<sqlite3_int64>(j.fencingVersion));
            Bind(q.value, 6, j.state);
            Bind(q.value, 7, j.journalDirectory);
            Bind(q.value, 8, j.payloadJson);
            Bind(q.value, 9, j.createdAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<PublicationJournalStorageRecord> Storage::GetPublicationJournal(std::string const& publicationId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT publication_id, project_id, task_id, attempt_id, fencing_version, state, "
            "journal_directory, payload_json, created_at_utc, updated_at_utc "
            "FROM publication_journals WHERE publication_id=?1;");
        Bind(q.value, 1, publicationId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        PublicationJournalStorageRecord r;
        r.publicationId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.taskId = Text(q.value, 2);
        r.attemptId = Text(q.value, 3);
        r.fencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
        r.state = Text(q.value, 5);
        r.journalDirectory = Text(q.value, 6);
        r.payloadJson = Text(q.value, 7);
        r.createdAtUtc = Text(q.value, 8);
        r.updatedAtUtc = Text(q.value, 9);
        return r;
    }

    std::vector<PublicationJournalStorageRecord> Storage::LoadPublicationJournals(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<PublicationJournalStorageRecord> out;
        Statement q(db_,
            "SELECT publication_id, project_id, task_id, attempt_id, fencing_version, state, "
            "journal_directory, payload_json, created_at_utc, updated_at_utc "
            "FROM publication_journals WHERE project_id=?1 ORDER BY created_at_utc ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            PublicationJournalStorageRecord r;
            r.publicationId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.taskId = Text(q.value, 2);
            r.attemptId = Text(q.value, 3);
            r.fencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
            r.state = Text(q.value, 5);
            r.journalDirectory = Text(q.value, 6);
            r.payloadJson = Text(q.value, 7);
            r.createdAtUtc = Text(q.value, 8);
            r.updatedAtUtc = Text(q.value, 9);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    std::vector<PublicationJournalStorageRecord> Storage::LoadUnreconciledPublicationJournals(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<PublicationJournalStorageRecord> out;
        Statement q(db_, projectId.empty()
            ? "SELECT publication_id, project_id, task_id, attempt_id, fencing_version, state, "
              "journal_directory, payload_json, created_at_utc, updated_at_utc "
              "FROM publication_journals WHERE state IN ('COMMITTING', 'INTERRUPTED_UNKNOWN') ORDER BY created_at_utc ASC;"
            : "SELECT publication_id, project_id, task_id, attempt_id, fencing_version, state, "
              "journal_directory, payload_json, created_at_utc, updated_at_utc "
              "FROM publication_journals WHERE project_id=?1 AND state IN ('COMMITTING', 'INTERRUPTED_UNKNOWN') ORDER BY created_at_utc ASC;");
        if (!projectId.empty()) Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            PublicationJournalStorageRecord r;
            r.publicationId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.taskId = Text(q.value, 2);
            r.attemptId = Text(q.value, 3);
            r.fencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
            r.state = Text(q.value, 5);
            r.journalDirectory = Text(q.value, 6);
            r.payloadJson = Text(q.value, 7);
            r.createdAtUtc = Text(q.value, 8);
            r.updatedAtUtc = Text(q.value, 9);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::SaveDeliverySummary(DeliverySummaryStorageRecord const& d)
    {
        if (d.summaryId.empty() || d.projectId.empty() || d.taskId.empty())
            throw std::runtime_error("Invalid DeliverySummaryStorageRecord");
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO delivery_summaries(summary_id, publication_id, project_id, task_id, attempt_id, "
                "disposition, card_title_en, summary_en, payload_json, created_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,CASE WHEN ?10='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?10 END) "
                "ON CONFLICT(summary_id) DO UPDATE SET "
                "disposition=excluded.disposition, card_title_en=excluded.card_title_en, "
                "summary_en=excluded.summary_en, payload_json=excluded.payload_json;");
            Bind(q.value, 1, d.summaryId);
            Bind(q.value, 2, d.publicationId);
            Bind(q.value, 3, d.projectId);
            Bind(q.value, 4, d.taskId);
            Bind(q.value, 5, d.attemptId);
            Bind(q.value, 6, d.disposition);
            Bind(q.value, 7, d.cardTitleEn);
            Bind(q.value, 8, d.summaryEn);
            Bind(q.value, 9, d.payloadJson);
            Bind(q.value, 10, d.createdAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<DeliverySummaryStorageRecord> Storage::GetDeliverySummary(std::string const& summaryId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT summary_id, publication_id, project_id, task_id, attempt_id, disposition, "
            "card_title_en, summary_en, payload_json, created_at_utc FROM delivery_summaries WHERE summary_id=?1;");
        Bind(q.value, 1, summaryId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        DeliverySummaryStorageRecord r;
        r.summaryId = Text(q.value, 0);
        r.publicationId = Text(q.value, 1);
        r.projectId = Text(q.value, 2);
        r.taskId = Text(q.value, 3);
        r.attemptId = Text(q.value, 4);
        r.disposition = Text(q.value, 5);
        r.cardTitleEn = Text(q.value, 6);
        r.summaryEn = Text(q.value, 7);
        r.payloadJson = Text(q.value, 8);
        r.createdAtUtc = Text(q.value, 9);
        return r;
    }

    std::vector<DeliverySummaryStorageRecord> Storage::LoadDeliverySummaries(std::string const& projectId, std::string const& taskId)
    {
        std::lock_guard lock(mutex_);
        std::vector<DeliverySummaryStorageRecord> out;
        Statement q(db_, taskId.empty()
            ? "SELECT summary_id, publication_id, project_id, task_id, attempt_id, disposition, "
              "card_title_en, summary_en, payload_json, created_at_utc FROM delivery_summaries WHERE project_id=?1 ORDER BY created_at_utc ASC;"
            : "SELECT summary_id, publication_id, project_id, task_id, attempt_id, disposition, "
              "card_title_en, summary_en, payload_json, created_at_utc FROM delivery_summaries WHERE project_id=?1 AND task_id=?2 ORDER BY created_at_utc ASC;");
        Bind(q.value, 1, projectId);
        if (!taskId.empty()) Bind(q.value, 2, taskId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            DeliverySummaryStorageRecord r;
            r.summaryId = Text(q.value, 0);
            r.publicationId = Text(q.value, 1);
            r.projectId = Text(q.value, 2);
            r.taskId = Text(q.value, 3);
            r.attemptId = Text(q.value, 4);
            r.disposition = Text(q.value, 5);
            r.cardTitleEn = Text(q.value, 6);
            r.summaryEn = Text(q.value, 7);
            r.payloadJson = Text(q.value, 8);
            r.createdAtUtc = Text(q.value, 9);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    // ----------------------------------------------------------------------
    // UXE-08 research records.
    //
    // These methods record what an authorized research operation would have
    // produced. They neither run, authorize nor simulate research, and they
    // never mark a citation verified: `verified` is stored exactly as the
    // caller recorded it from an actual verification observation.
    // ----------------------------------------------------------------------
    namespace
    {
        // Bounded sizes for research records (AGENTS.md §11).
        constexpr std::size_t kMaxResearchIdBytes = 256;
        constexpr std::size_t kMaxResearchQuestionBytes = 8000;
        constexpr std::size_t kMaxResearchClaimBytes = 16000;
        constexpr std::size_t kMaxResearchDigestBytes = 256;
        constexpr std::size_t kMaxResearchStateBytes = 64;
        constexpr std::size_t kMaxResearchCliKeyBytes = 64;
        constexpr std::size_t kMaxResearchSourceTitleBytes = 500;
        constexpr std::size_t kMaxResearchSourceOriginBytes = 200;
        constexpr std::size_t kMaxResearchPathOrUrlBytes = 4096;
        constexpr std::size_t kMaxResearchTimestampBytes = 40;
        constexpr std::size_t kMaxResearchSourcesPerFinding = 64;
        constexpr std::size_t kMaxResearchParticipatingClis = 16;

        void RequireBoundedResearchField(std::string_view value, std::size_t limit, char const* field)
        {
            if (value.size() > limit)
                throw std::runtime_error(std::string(field) + " exceeds the bounded size of " +
                                         std::to_string(limit) + " bytes");
            if (value.find('\0') != std::string_view::npos)
                throw std::runtime_error(std::string(field) + " contains an embedded NUL");
        }

        bool IsLowercaseSha256(std::string_view value)
        {
            if (value.size() != 64) return false;
            for (char c : value)
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
            return true;
        }

        // CLI keys are registered technical identities (letters, digits and
        // hyphens). They are joined with commas in one TEXT cell, so a key that
        // could contain the separator is refused instead of encoded.
        void ValidateResearchCliKey(std::string_view cli)
        {
            if (cli.empty()) throw std::runtime_error("A research participant CLI key is empty");
            RequireBoundedResearchField(cli, kMaxResearchCliKeyBytes, "participating CLI key");
            for (char c : cli)
                if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
                    throw std::runtime_error("A research participant CLI key contains an unsupported character");
        }

        std::string JoinResearchCliKeys(std::vector<std::string> const& clis)
        {
            std::string out;
            for (std::size_t i = 0; i < clis.size(); ++i)
            {
                if (i) out.push_back(',');
                out += clis[i];
            }
            return out;
        }

        std::vector<std::string> SplitResearchCliKeys(std::string const& text)
        {
            std::vector<std::string> out;
            std::size_t start = 0;
            while (start < text.size())
            {
                auto const comma = text.find(',', start);
                auto const end = comma == std::string::npos ? text.size() : comma;
                if (end > start) out.push_back(text.substr(start, end - start));
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            return out;
        }

        void ValidateResearchSession(ResearchSessionStorageRecord const& s)
        {
            if (s.sessionId.empty() || s.projectId.empty() || s.questionId.empty() || s.state.empty())
                throw std::runtime_error(
                    "Invalid ResearchSessionStorageRecord: sessionId, projectId, questionId and state are required");
            RequireBoundedResearchField(s.sessionId, kMaxResearchIdBytes, "sessionId");
            RequireBoundedResearchField(s.projectId, kMaxResearchIdBytes, "projectId");
            RequireBoundedResearchField(s.questionId, kMaxResearchIdBytes, "questionId");
            RequireBoundedResearchField(s.questionEn, kMaxResearchQuestionBytes, "questionEn");
            RequireBoundedResearchField(s.authorizedScopeDigest, kMaxResearchDigestBytes, "authorizedScopeDigest");
            RequireBoundedResearchField(s.contextDigest, kMaxResearchDigestBytes, "contextDigest");
            RequireBoundedResearchField(s.state, kMaxResearchStateBytes, "state");
            RequireBoundedResearchField(s.createdAtUtc, kMaxResearchTimestampBytes, "createdAtUtc");
            RequireBoundedResearchField(s.updatedAtUtc, kMaxResearchTimestampBytes, "updatedAtUtc");
            if (s.participatingClis.size() > kMaxResearchParticipatingClis)
                throw std::runtime_error("A research session records more participating CLIs than the bounded maximum");
            for (auto const& cli : s.participatingClis) ValidateResearchCliKey(cli);
        }

        void ValidateResearchFinding(ResearchFindingStorageRecord const& f)
        {
            if (f.findingId.empty() || f.sessionId.empty() || f.projectId.empty() || f.producingCli.empty() ||
                f.claimEn.empty() || f.verificationState.empty())
                throw std::runtime_error(
                    "Invalid ResearchFindingStorageRecord: findingId, sessionId, projectId, producingCli, "
                    "claimEn and verificationState are required");
            RequireBoundedResearchField(f.findingId, kMaxResearchIdBytes, "findingId");
            RequireBoundedResearchField(f.sessionId, kMaxResearchIdBytes, "sessionId");
            RequireBoundedResearchField(f.projectId, kMaxResearchIdBytes, "projectId");
            ValidateResearchCliKey(f.producingCli);
            RequireBoundedResearchField(f.claimEn, kMaxResearchClaimBytes, "claimEn");
            RequireBoundedResearchField(f.freshnessUtc, kMaxResearchTimestampBytes, "freshnessUtc");
            RequireBoundedResearchField(f.verificationState, kMaxResearchStateBytes, "verificationState");
            RequireBoundedResearchField(f.contradictionFindingId, kMaxResearchIdBytes, "contradictionFindingId");
            if (f.contradictionFindingId == f.findingId)
                throw std::runtime_error("A research finding cannot record itself as its own contradiction");
            if (f.sources.size() > kMaxResearchSourcesPerFinding)
                throw std::runtime_error("A research finding records more source citations than the bounded maximum");
            for (auto const& source : f.sources)
            {
                RequireBoundedResearchField(source.title, kMaxResearchSourceTitleBytes, "source title");
                RequireBoundedResearchField(source.origin, kMaxResearchSourceOriginBytes, "source origin");
                RequireBoundedResearchField(source.pathOrUrl, kMaxResearchPathOrUrlBytes, "source path or URL identity");
                RequireBoundedResearchField(source.accessedAtUtc, kMaxResearchTimestampBytes, "source accessedAtUtc");
                if (!source.sha256.empty() && !IsLowercaseSha256(source.sha256))
                    throw std::runtime_error("A source citation sha256 is not 64 lowercase hexadecimal characters");
                if (source.startLine == 0 && source.endLine != 0)
                    throw std::runtime_error("A source citation records an end line without a start line");
                if (source.startLine != 0 && source.endLine < source.startLine)
                    throw std::runtime_error("A source citation line range ends before it starts");
            }
        }

        // The four states a research assignment may record. This is a field on
        // the assignment record, not a separate authoritative state machine.
        void ValidateResearchAssignmentState(std::string const& state)
        {
            if (state == "AUTHORIZED" || state == "CONSUMED" || state == "REVOKED" || state == "STALE") return;
            throw std::runtime_error(
                "Research assignment state '" + state +
                "' is not one of AUTHORIZED, CONSUMED, REVOKED or STALE; nothing was recorded");
        }

        void ValidateResearchAssignment(ResearchAssignmentStorageRecord const& a)
        {
            if (a.assignmentId.empty() || a.projectId.empty() || a.questionId.empty() || a.state.empty())
                throw std::runtime_error(
                    "Invalid ResearchAssignmentStorageRecord: assignmentId, projectId, questionId and state are required");
            RequireBoundedResearchField(a.assignmentId, kMaxResearchIdBytes, "assignmentId");
            RequireBoundedResearchField(a.projectId, kMaxResearchIdBytes, "projectId");
            RequireBoundedResearchField(a.questionId, kMaxResearchIdBytes, "questionId");
            RequireBoundedResearchField(a.questionEn, kMaxResearchQuestionBytes, "questionEn");
            RequireBoundedResearchField(a.contextDigest, kMaxResearchDigestBytes, "contextDigest");
            RequireBoundedResearchField(a.authorizedScopeDigest, kMaxResearchDigestBytes, "authorizedScopeDigest");
            RequireBoundedResearchField(a.researchScope, kMaxResearchClaimBytes, "researchScope");
            RequireBoundedResearchField(a.evidenceRequirements, kMaxResearchClaimBytes, "evidenceRequirements");
            RequireBoundedResearchField(a.budgetRequirements, kMaxResearchClaimBytes, "budgetRequirements");
            RequireBoundedResearchField(a.authorizationCommandId, kMaxResearchIdBytes, "authorizationCommandId");
            RequireBoundedResearchField(a.policyRuleId, kMaxResearchIdBytes, "policyRuleId");
            RequireBoundedResearchField(a.createdAtUtc, kMaxResearchTimestampBytes, "createdAtUtc");
            RequireBoundedResearchField(a.updatedAtUtc, kMaxResearchTimestampBytes, "updatedAtUtc");
            ValidateResearchAssignmentState(a.state);
        }
    }

    void Storage::SaveResearchSession(ResearchSessionStorageRecord const& s)
    {
        ValidateResearchSession(s);
        std::lock_guard lock(mutex_);
        // Admission before any statement is prepared (AGENTS.md §11).
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            {
                Statement existing(db_,
                    "SELECT project_id, question_id, question_en, authorized_scope_digest, approved_epoch, "
                    "context_digest FROM research_sessions WHERE session_id=?1;");
                Bind(existing.value, 1, s.sessionId);
                int const rc = sqlite3_step(existing.value);
                if (rc == SQLITE_ROW)
                {
                    bool const sameIdentity =
                        Text(existing.value, 0) == s.projectId &&
                        Text(existing.value, 1) == s.questionId &&
                        Text(existing.value, 2) == s.questionEn &&
                        Text(existing.value, 3) == s.authorizedScopeDigest &&
                        static_cast<std::uint64_t>(sqlite3_column_int64(existing.value, 4)) == s.approvedEpoch &&
                        Text(existing.value, 5) == s.contextDigest;
                    if (!sameIdentity)
                        throw std::runtime_error(
                            "A research session with id '" + s.sessionId +
                            "' already exists with a different project, question or authorization identity; "
                            "nothing was recorded.");
                }
                else Check(rc, db_);
            }
            Statement q(db_,
                "INSERT INTO research_sessions(session_id, project_id, question_id, question_en, "
                "authorized_scope_digest, approved_epoch, context_digest, participating_clis, state, "
                "created_at_utc, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,"
                "CASE WHEN ?10='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?10 END,"
                "CASE WHEN ?11='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?11 END) "
                "ON CONFLICT(session_id) DO UPDATE SET "
                "participating_clis=excluded.participating_clis, state=excluded.state, "
                "updated_at_utc=excluded.updated_at_utc;");
            Bind(q.value, 1, s.sessionId);
            Bind(q.value, 2, s.projectId);
            Bind(q.value, 3, s.questionId);
            Bind(q.value, 4, s.questionEn);
            Bind(q.value, 5, s.authorizedScopeDigest);
            sqlite3_bind_int64(q.value, 6, static_cast<sqlite3_int64>(s.approvedEpoch));
            Bind(q.value, 7, s.contextDigest);
            Bind(q.value, 8, JoinResearchCliKeys(s.participatingClis));
            Bind(q.value, 9, s.state);
            Bind(q.value, 10, s.createdAtUtc);
            Bind(q.value, 11, s.updatedAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::optional<ResearchSessionStorageRecord> Storage::GetResearchSession(std::string const& projectId,
                                                                            std::string const& sessionId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT session_id, project_id, question_id, question_en, authorized_scope_digest, approved_epoch, "
            "context_digest, participating_clis, state, created_at_utc, updated_at_utc "
            "FROM research_sessions WHERE project_id=?1 AND session_id=?2;");
        Bind(q.value, 1, projectId);
        Bind(q.value, 2, sessionId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        ResearchSessionStorageRecord r;
        r.sessionId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.questionId = Text(q.value, 2);
        r.questionEn = Text(q.value, 3);
        r.authorizedScopeDigest = Text(q.value, 4);
        r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 5));
        r.contextDigest = Text(q.value, 6);
        r.participatingClis = SplitResearchCliKeys(Text(q.value, 7));
        r.state = Text(q.value, 8);
        r.createdAtUtc = Text(q.value, 9);
        r.updatedAtUtc = Text(q.value, 10);
        return r;
    }

    std::vector<ResearchSessionStorageRecord> Storage::LoadResearchSessions(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<ResearchSessionStorageRecord> out;
        Statement q(db_,
            "SELECT session_id, project_id, question_id, question_en, authorized_scope_digest, approved_epoch, "
            "context_digest, participating_clis, state, created_at_utc, updated_at_utc "
            "FROM research_sessions WHERE project_id=?1 ORDER BY created_at_utc ASC, session_id ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            ResearchSessionStorageRecord r;
            r.sessionId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.questionId = Text(q.value, 2);
            r.questionEn = Text(q.value, 3);
            r.authorizedScopeDigest = Text(q.value, 4);
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 5));
            r.contextDigest = Text(q.value, 6);
            r.participatingClis = SplitResearchCliKeys(Text(q.value, 7));
            r.state = Text(q.value, 8);
            r.createdAtUtc = Text(q.value, 9);
            r.updatedAtUtc = Text(q.value, 10);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::SaveResearchFinding(ResearchFindingStorageRecord const& f)
    {
        ValidateResearchFinding(f);
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            {
                Statement existing(db_,
                    "SELECT project_id, session_id, producing_cli, claim_en "
                    "FROM research_findings WHERE finding_id=?1;");
                Bind(existing.value, 1, f.findingId);
                int const rc = sqlite3_step(existing.value);
                if (rc == SQLITE_ROW)
                {
                    bool const sameIdentity =
                        Text(existing.value, 0) == f.projectId &&
                        Text(existing.value, 1) == f.sessionId &&
                        Text(existing.value, 2) == f.producingCli &&
                        Text(existing.value, 3) == f.claimEn;
                    if (!sameIdentity)
                        throw std::runtime_error(
                            "A research finding with id '" + f.findingId +
                            "' already exists with a different project, session, producer or claim; "
                            "nothing was recorded.");
                }
                else Check(rc, db_);
            }
            {
                Statement q(db_,
                    "INSERT INTO research_findings(finding_id, session_id, project_id, producing_cli, claim_en, "
                    "freshness_utc, verification_state, contradiction_finding_id, created_at_utc, updated_at_utc) "
                    "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,"
                    "CASE WHEN ?9='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?9 END,"
                    "CASE WHEN ?10='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?10 END) "
                    "ON CONFLICT(finding_id) DO UPDATE SET "
                    "freshness_utc=excluded.freshness_utc, verification_state=excluded.verification_state, "
                    "contradiction_finding_id=excluded.contradiction_finding_id, updated_at_utc=excluded.updated_at_utc;");
                Bind(q.value, 1, f.findingId);
                Bind(q.value, 2, f.sessionId);
                Bind(q.value, 3, f.projectId);
                Bind(q.value, 4, f.producingCli);
                Bind(q.value, 5, f.claimEn);
                Bind(q.value, 6, f.freshnessUtc);
                Bind(q.value, 7, f.verificationState);
                Bind(q.value, 8, f.contradictionFindingId);
                Bind(q.value, 9, f.createdAtUtc);
                Bind(q.value, 10, f.updatedAtUtc);
                Check(sqlite3_step(q.value), db_);
            }
            {
                Statement del(db_, "DELETE FROM research_finding_sources WHERE finding_id=?1;");
                Bind(del.value, 1, f.findingId);
                Check(sqlite3_step(del.value), db_);
            }
            for (std::size_t i = 0; i < f.sources.size(); ++i)
            {
                auto const& source = f.sources[i];
                Statement q(db_,
                    "INSERT INTO research_finding_sources(finding_id, ordinal, project_id, title, origin, "
                    "path_or_url, start_line, end_line, sha256, verified, accessed_at_utc) "
                    "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11);");
                Bind(q.value, 1, f.findingId);
                sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(i));
                Bind(q.value, 3, f.projectId);
                Bind(q.value, 4, source.title);
                Bind(q.value, 5, source.origin);
                Bind(q.value, 6, source.pathOrUrl);
                sqlite3_bind_int64(q.value, 7, static_cast<sqlite3_int64>(source.startLine));
                sqlite3_bind_int64(q.value, 8, static_cast<sqlite3_int64>(source.endLine));
                Bind(q.value, 9, source.sha256);
                sqlite3_bind_int(q.value, 10, source.verified ? 1 : 0);
                Bind(q.value, 11, source.accessedAtUtc);
                Check(sqlite3_step(q.value), db_);
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::AttachResearchSources_locked(std::vector<ResearchFindingStorageRecord>& findings,
                                               std::string const& projectId)
    {
        if (findings.empty()) return;
        std::unordered_map<std::string, std::size_t> index;
        for (std::size_t i = 0; i < findings.size(); ++i) index.emplace(findings[i].findingId, i);
        Statement q(db_,
            "SELECT finding_id, title, origin, path_or_url, start_line, end_line, sha256, verified, accessed_at_utc "
            "FROM research_finding_sources WHERE project_id=?1 ORDER BY finding_id ASC, ordinal ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            auto const it = index.find(Text(q.value, 0));
            if (it == index.end()) continue;
            ResearchSourceCitation source;
            source.title = Text(q.value, 1);
            source.origin = Text(q.value, 2);
            source.pathOrUrl = Text(q.value, 3);
            source.startLine = static_cast<std::size_t>(sqlite3_column_int64(q.value, 4));
            source.endLine = static_cast<std::size_t>(sqlite3_column_int64(q.value, 5));
            source.sha256 = Text(q.value, 6);
            source.verified = sqlite3_column_int(q.value, 7) != 0;
            source.accessedAtUtc = Text(q.value, 8);
            findings[it->second].sources.push_back(std::move(source));
        }
        Check(rc, db_);
    }

    std::optional<ResearchFindingStorageRecord> Storage::GetResearchFinding(std::string const& projectId,
                                                                            std::string const& findingId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT finding_id, session_id, project_id, producing_cli, claim_en, freshness_utc, "
            "verification_state, contradiction_finding_id, created_at_utc, updated_at_utc "
            "FROM research_findings WHERE project_id=?1 AND finding_id=?2;");
        Bind(q.value, 1, projectId);
        Bind(q.value, 2, findingId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        ResearchFindingStorageRecord r;
        r.findingId = Text(q.value, 0);
        r.sessionId = Text(q.value, 1);
        r.projectId = Text(q.value, 2);
        r.producingCli = Text(q.value, 3);
        r.claimEn = Text(q.value, 4);
        r.freshnessUtc = Text(q.value, 5);
        r.verificationState = Text(q.value, 6);
        r.contradictionFindingId = Text(q.value, 7);
        r.createdAtUtc = Text(q.value, 8);
        r.updatedAtUtc = Text(q.value, 9);
        std::vector<ResearchFindingStorageRecord> single;
        single.push_back(std::move(r));
        AttachResearchSources_locked(single, projectId);
        return single.front();
    }

    std::vector<ResearchFindingStorageRecord> Storage::LoadResearchFindings(std::string const& projectId,
                                                                            std::string const& sessionId)
    {
        std::lock_guard lock(mutex_);
        std::vector<ResearchFindingStorageRecord> out;
        Statement q(db_, sessionId.empty()
            ? "SELECT finding_id, session_id, project_id, producing_cli, claim_en, freshness_utc, "
              "verification_state, contradiction_finding_id, created_at_utc, updated_at_utc "
              "FROM research_findings WHERE project_id=?1 ORDER BY created_at_utc ASC, finding_id ASC;"
            : "SELECT finding_id, session_id, project_id, producing_cli, claim_en, freshness_utc, "
              "verification_state, contradiction_finding_id, created_at_utc, updated_at_utc "
              "FROM research_findings WHERE project_id=?1 AND session_id=?2 "
              "ORDER BY created_at_utc ASC, finding_id ASC;");
        Bind(q.value, 1, projectId);
        if (!sessionId.empty()) Bind(q.value, 2, sessionId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            ResearchFindingStorageRecord r;
            r.findingId = Text(q.value, 0);
            r.sessionId = Text(q.value, 1);
            r.projectId = Text(q.value, 2);
            r.producingCli = Text(q.value, 3);
            r.claimEn = Text(q.value, 4);
            r.freshnessUtc = Text(q.value, 5);
            r.verificationState = Text(q.value, 6);
            r.contradictionFindingId = Text(q.value, 7);
            r.createdAtUtc = Text(q.value, 8);
            r.updatedAtUtc = Text(q.value, 9);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        AttachResearchSources_locked(out, projectId);
        return out;
    }

    // ----------------------------------------------------------------------
    // Schema v8: research assignment owner record
    // ----------------------------------------------------------------------

    namespace
    {
        ResearchAssignmentStorageRecord ReadResearchAssignmentRow(sqlite3_stmt* s)
        {
            auto col = [&](int idx) -> std::string {
                auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(s, idx));
                int const len = sqlite3_column_bytes(s, idx);
                return (!ptr || len <= 0) ? std::string{} : std::string(ptr, static_cast<std::size_t>(len));
            };
            ResearchAssignmentStorageRecord r;
            r.assignmentId = col(0);
            r.projectId = col(1);
            r.questionId = col(2);
            r.questionEn = col(3);
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 4));
            r.contextDigest = col(5);
            r.authorizedScopeDigest = col(6);
            r.researchScope = col(7);
            r.evidenceRequirements = col(8);
            r.budgetRequirements = col(9);
            r.state = col(10);
            r.authorizationCommandId = col(11);
            r.policyRuleId = col(12);
            r.createdAtUtc = col(13);
            r.updatedAtUtc = col(14);
            return r;
        }

        char const* const kResearchAssignmentColumns =
            "assignment_id, project_id, question_id, question_en, approved_epoch, context_digest, "
            "authorized_scope_digest, research_scope, evidence_requirements, budget_requirements, state, "
            "authorization_command_id, policy_rule_id, created_at_utc, updated_at_utc";
    }

    void Storage::SaveResearchAssignment(ResearchAssignmentStorageRecord const& record)
    {
        ValidateResearchAssignment(record);
        std::lock_guard lock(mutex_);
        // Admission before any statement is prepared (AGENTS.md §11).
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            // Identity is immutable once recorded: a re-save may update the
            // state and descriptive fields, never the authorization identity.
            {
                Statement existing(db_,
                    "SELECT project_id, question_id, question_en, approved_epoch, context_digest, "
                    "authorized_scope_digest, research_scope FROM research_assignments WHERE assignment_id=?1;");
                Bind(existing.value, 1, record.assignmentId);
                int const rc = sqlite3_step(existing.value);
                if (rc == SQLITE_ROW)
                {
                    bool const sameIdentity =
                        Text(existing.value, 0) == record.projectId &&
                        Text(existing.value, 1) == record.questionId &&
                        Text(existing.value, 2) == record.questionEn &&
                        static_cast<std::uint64_t>(sqlite3_column_int64(existing.value, 3)) == record.approvedEpoch &&
                        Text(existing.value, 4) == record.contextDigest &&
                        Text(existing.value, 5) == record.authorizedScopeDigest &&
                        Text(existing.value, 6) == record.researchScope;
                    if (!sameIdentity)
                        throw std::runtime_error(
                            "A research assignment with id '" + record.assignmentId +
                            "' already exists with a different project, question, epoch, digest or scope identity; "
                            "nothing was recorded.");
                }
                else Check(rc, db_);
            }
            Statement q(db_,
                "INSERT INTO research_assignments(assignment_id, project_id, question_id, question_en, "
                "approved_epoch, context_digest, authorized_scope_digest, research_scope, evidence_requirements, "
                "budget_requirements, state, authorization_command_id, policy_rule_id, created_at_utc, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,"
                "CASE WHEN ?14='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?14 END,"
                "CASE WHEN ?15='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?15 END) "
                "ON CONFLICT(assignment_id) DO UPDATE SET "
                "evidence_requirements=excluded.evidence_requirements, "
                "budget_requirements=excluded.budget_requirements, state=excluded.state, "
                "authorization_command_id=excluded.authorization_command_id, "
                "policy_rule_id=excluded.policy_rule_id, updated_at_utc=excluded.updated_at_utc;");
            Bind(q.value, 1, record.assignmentId);
            Bind(q.value, 2, record.projectId);
            Bind(q.value, 3, record.questionId);
            Bind(q.value, 4, record.questionEn);
            sqlite3_bind_int64(q.value, 5, static_cast<sqlite3_int64>(record.approvedEpoch));
            Bind(q.value, 6, record.contextDigest);
            Bind(q.value, 7, record.authorizedScopeDigest);
            Bind(q.value, 8, record.researchScope);
            Bind(q.value, 9, record.evidenceRequirements);
            Bind(q.value, 10, record.budgetRequirements);
            Bind(q.value, 11, record.state);
            Bind(q.value, 12, record.authorizationCommandId);
            Bind(q.value, 13, record.policyRuleId);
            Bind(q.value, 14, record.createdAtUtc);
            Bind(q.value, 15, record.updatedAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::optional<ResearchAssignmentStorageRecord> Storage::GetResearchAssignment(std::string const& assignmentId)
    {
        std::lock_guard lock(mutex_);
        std::string const sql = std::string("SELECT ") + kResearchAssignmentColumns +
                                " FROM research_assignments WHERE assignment_id=?1;";
        Statement q(db_, sql.c_str());
        Bind(q.value, 1, assignmentId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadResearchAssignmentRow(q.value);
    }

    std::vector<ResearchAssignmentStorageRecord> Storage::ListResearchAssignments(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<ResearchAssignmentStorageRecord> out;
        std::string const sql = std::string("SELECT ") + kResearchAssignmentColumns +
                                " FROM research_assignments WHERE project_id=?1 "
                                "ORDER BY created_at_utc ASC, assignment_id ASC;";
        Statement q(db_, sql.c_str());
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadResearchAssignmentRow(q.value));
        Check(rc, db_);
        return out;
    }

    bool Storage::SetResearchAssignmentState(std::string const& assignmentId, std::string const& state,
                                             std::string const& updatedAtUtc)
    {
        // Validate the state before any store work: an unknown value is refused.
        ValidateResearchAssignmentState(state);
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "UPDATE research_assignments SET state=?1, "
                "updated_at_utc=CASE WHEN ?2='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?2 END "
                "WHERE assignment_id=?3;");
            Bind(q.value, 1, state);
            Bind(q.value, 2, updatedAtUtc);
            Bind(q.value, 3, assignmentId);
            Check(sqlite3_step(q.value), db_);
            bool const found = sqlite3_changes(db_) > 0;
            Exec("COMMIT;");
            return found;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    // ----------------------------------------------------------------------
    // Schema v7: Council, Requirements/Decisions/WorkRequests & PlanSync
    // ----------------------------------------------------------------------

    std::uint64_t Storage::AllocateCouncilPointOrdinal(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::uint64_t current = 0;
            {
                Statement q(db_, "SELECT next_ordinal FROM council_point_counters WHERE project_id=?1;");
                Bind(q.value, 1, projectId);
                if (sqlite3_step(q.value) == SQLITE_ROW)
                    current = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
            }
            {
                Statement up(db_,
                    "INSERT INTO council_point_counters(project_id, next_ordinal) VALUES(?1,?2) "
                    "ON CONFLICT(project_id) DO UPDATE SET next_ordinal=excluded.next_ordinal;");
                Bind(up.value, 1, projectId);
                sqlite3_bind_int64(up.value, 2, static_cast<sqlite3_int64>(current + 1));
                Check(sqlite3_step(up.value), db_);
            }
            Exec("COMMIT;");
            return current;
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    void Storage::SaveCouncilDecisionPoint(CouncilDecisionPointStorageRecord const& p)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO council_decision_points("
                "decision_point_id, project_id, project_point_ordinal, trigger_key, trigger_class, "
                "normalized_subject, question_en, approved_epoch, context_digest, "
                "affected_authority_ids_json, baseline_contract_digest, predecessor_decision_id, "
                "terminal, terminal_outcome, current_round_number, round_ids_json, created_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17) "
                "ON CONFLICT(decision_point_id) DO UPDATE SET "
                "terminal=excluded.terminal, terminal_outcome=excluded.terminal_outcome, "
                "current_round_number=excluded.current_round_number, round_ids_json=excluded.round_ids_json;");
            Bind(q.value, 1, p.decisionPointId);
            Bind(q.value, 2, p.projectId);
            sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(p.projectPointOrdinal));
            Bind(q.value, 4, p.triggerKey);
            sqlite3_bind_int(q.value, 5, p.triggerClass);
            Bind(q.value, 6, p.normalizedSubject);
            Bind(q.value, 7, p.questionEn);
            sqlite3_bind_int64(q.value, 8, static_cast<sqlite3_int64>(p.approvedEpoch));
            Bind(q.value, 9, p.contextDigest);
            Bind(q.value, 10, p.affectedAuthorityIdsJson);
            Bind(q.value, 11, p.baselineContractDigest);
            Bind(q.value, 12, p.predecessorDecisionId);
            sqlite3_bind_int(q.value, 13, p.terminal ? 1 : 0);
            sqlite3_bind_int(q.value, 14, p.terminalOutcome);
            sqlite3_bind_int(q.value, 15, static_cast<int>(p.currentRoundNumber));
            Bind(q.value, 16, p.roundIdsJson);
            Bind(q.value, 17, p.createdAtUtc);
            Check(sqlite3_step(q.value), db_);

            if (!p.triggerKey.empty())
            {
                Statement td(db_,
                    "INSERT INTO council_trigger_dedups(trigger_key, decision_point_id, project_id, terminal, updated_at_utc) "
                    "VALUES(?1,?2,?3,?4,strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                    "ON CONFLICT(trigger_key) DO UPDATE SET "
                    "decision_point_id=excluded.decision_point_id, project_id=excluded.project_id, "
                    "terminal=excluded.terminal, updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
                Bind(td.value, 1, p.triggerKey);
                Bind(td.value, 2, p.decisionPointId);
                Bind(td.value, 3, p.projectId);
                sqlite3_bind_int(td.value, 4, p.terminal ? 1 : 0);
                Check(sqlite3_step(td.value), db_);
            }
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    namespace
    {
        CouncilDecisionPointStorageRecord ReadCouncilPointRow(sqlite3_stmt* s)
        {
            auto col = [&](int idx) -> std::string {
                auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(s, idx));
                int const len = sqlite3_column_bytes(s, idx);
                return (!ptr || len <= 0) ? std::string{} : std::string(ptr, static_cast<std::size_t>(len));
            };
            CouncilDecisionPointStorageRecord p;
            p.decisionPointId = col(0);
            p.projectId = col(1);
            p.projectPointOrdinal = static_cast<std::uint64_t>(sqlite3_column_int64(s, 2));
            p.triggerKey = col(3);
            p.triggerClass = sqlite3_column_int(s, 4);
            p.normalizedSubject = col(5);
            p.questionEn = col(6);
            p.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 7));
            p.contextDigest = col(8);
            p.affectedAuthorityIdsJson = col(9);
            p.baselineContractDigest = col(10);
            p.predecessorDecisionId = col(11);
            p.terminal = sqlite3_column_int(s, 12) != 0;
            p.terminalOutcome = sqlite3_column_int(s, 13);
            p.currentRoundNumber = static_cast<std::uint32_t>(sqlite3_column_int(s, 14));
            p.roundIdsJson = col(15);
            p.createdAtUtc = col(16);
            return p;
        }
    }

    std::optional<CouncilDecisionPointStorageRecord> Storage::GetCouncilDecisionPoint(std::string const& decisionPointId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT decision_point_id, project_id, project_point_ordinal, trigger_key, trigger_class, "
            "normalized_subject, question_en, approved_epoch, context_digest, affected_authority_ids_json, "
            "baseline_contract_digest, predecessor_decision_id, terminal, terminal_outcome, current_round_number, "
            "round_ids_json, created_at_utc FROM council_decision_points WHERE decision_point_id=?1;");
        Bind(q.value, 1, decisionPointId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadCouncilPointRow(q.value);
    }

    std::optional<CouncilDecisionPointStorageRecord> Storage::FindNonterminalCouncilDecisionPointByTriggerKey(std::string const& triggerKey)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT decision_point_id, project_id, project_point_ordinal, trigger_key, trigger_class, "
            "normalized_subject, question_en, approved_epoch, context_digest, affected_authority_ids_json, "
            "baseline_contract_digest, predecessor_decision_id, terminal, terminal_outcome, current_round_number, "
            "round_ids_json, created_at_utc FROM council_decision_points WHERE trigger_key=?1 AND terminal=0 LIMIT 1;");
        Bind(q.value, 1, triggerKey);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadCouncilPointRow(q.value);
    }

    std::vector<CouncilDecisionPointStorageRecord> Storage::ListCouncilDecisionPoints(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<CouncilDecisionPointStorageRecord> out;
        Statement q(db_,
            "SELECT decision_point_id, project_id, project_point_ordinal, trigger_key, trigger_class, "
            "normalized_subject, question_en, approved_epoch, context_digest, affected_authority_ids_json, "
            "baseline_contract_digest, predecessor_decision_id, terminal, terminal_outcome, current_round_number, "
            "round_ids_json, created_at_utc FROM council_decision_points WHERE project_id=?1 ORDER BY project_point_ordinal ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadCouncilPointRow(q.value));
        Check(rc, db_);
        return out;
    }

    void Storage::SaveCouncilRound(CouncilRoundStorageRecord const& r)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO council_rounds(round_id, decision_point_id, project_id, round_number, phase, "
                "external_outcome, payload_json, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                "ON CONFLICT(round_id) DO UPDATE SET "
                "phase=excluded.phase, external_outcome=excluded.external_outcome, "
                "payload_json=excluded.payload_json, updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(q.value, 1, r.roundId);
            Bind(q.value, 2, r.decisionPointId);
            Bind(q.value, 3, r.projectId);
            sqlite3_bind_int(q.value, 4, static_cast<int>(r.roundNumber));
            sqlite3_bind_int(q.value, 5, r.phase);
            sqlite3_bind_int(q.value, 6, r.externalOutcome);
            Bind(q.value, 7, r.payloadJson);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<CouncilRoundStorageRecord> Storage::GetCouncilRound(std::string const& roundId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT round_id, decision_point_id, project_id, round_number, phase, external_outcome, payload_json, updated_at_utc "
            "FROM council_rounds WHERE round_id=?1;");
        Bind(q.value, 1, roundId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        CouncilRoundStorageRecord r;
        r.roundId = Text(q.value, 0);
        r.decisionPointId = Text(q.value, 1);
        r.projectId = Text(q.value, 2);
        r.roundNumber = static_cast<std::uint32_t>(sqlite3_column_int(q.value, 3));
        r.phase = sqlite3_column_int(q.value, 4);
        r.externalOutcome = sqlite3_column_int(q.value, 5);
        r.payloadJson = Text(q.value, 6);
        r.updatedAtUtc = Text(q.value, 7);
        return r;
    }

    std::vector<CouncilRoundStorageRecord> Storage::ListCouncilRoundsForPoint(std::string const& decisionPointId)
    {
        std::lock_guard lock(mutex_);
        std::vector<CouncilRoundStorageRecord> out;
        Statement q(db_,
            "SELECT round_id, decision_point_id, project_id, round_number, phase, external_outcome, payload_json, updated_at_utc "
            "FROM council_rounds WHERE decision_point_id=?1 ORDER BY round_number ASC;");
        Bind(q.value, 1, decisionPointId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            CouncilRoundStorageRecord r;
            r.roundId = Text(q.value, 0);
            r.decisionPointId = Text(q.value, 1);
            r.projectId = Text(q.value, 2);
            r.roundNumber = static_cast<std::uint32_t>(sqlite3_column_int(q.value, 3));
            r.phase = sqlite3_column_int(q.value, 4);
            r.externalOutcome = sqlite3_column_int(q.value, 5);
            r.payloadJson = Text(q.value, 6);
            r.updatedAtUtc = Text(q.value, 7);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::SaveRequirement(RequirementStorageRecord const& r)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO requirements("
                "requirement_id, project_id, version, approved_epoch, context_digest, "
                "source_contribution_id, source_work_request_id, title, statement, "
                "acceptance_criteria_json, linked_decision_ids_json, status, "
                "predecessor_requirement_id, approval_id, record_digest, created_at_utc, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17) "
                "ON CONFLICT(requirement_id) DO UPDATE SET "
                "version=excluded.version, status=excluded.status, approval_id=excluded.approval_id, "
                "linked_decision_ids_json=excluded.linked_decision_ids_json, "
                "record_digest=excluded.record_digest, updated_at_utc=excluded.updated_at_utc;");
            Bind(q.value, 1, r.requirementId);
            Bind(q.value, 2, r.projectId);
            sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(r.version));
            sqlite3_bind_int64(q.value, 4, static_cast<sqlite3_int64>(r.approvedEpoch));
            Bind(q.value, 5, r.contextDigest);
            Bind(q.value, 6, r.sourceContributionId);
            Bind(q.value, 7, r.sourceWorkRequestId);
            Bind(q.value, 8, r.title);
            Bind(q.value, 9, r.statement);
            Bind(q.value, 10, r.acceptanceCriteriaJson);
            Bind(q.value, 11, r.linkedDecisionIdsJson);
            Bind(q.value, 12, r.status);
            Bind(q.value, 13, r.predecessorRequirementId);
            Bind(q.value, 14, r.approvalId);
            Bind(q.value, 15, r.recordDigest);
            Bind(q.value, 16, r.createdAtUtc);
            Bind(q.value, 17, r.updatedAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    namespace
    {
        RequirementStorageRecord ReadRequirementRow(sqlite3_stmt* s)
        {
            auto col = [&](int idx) -> std::string {
                auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(s, idx));
                int const len = sqlite3_column_bytes(s, idx);
                return (!ptr || len <= 0) ? std::string{} : std::string(ptr, static_cast<std::size_t>(len));
            };
            RequirementStorageRecord r;
            r.requirementId = col(0);
            r.projectId = col(1);
            r.version = static_cast<std::uint64_t>(sqlite3_column_int64(s, 2));
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 3));
            r.contextDigest = col(4);
            r.sourceContributionId = col(5);
            r.sourceWorkRequestId = col(6);
            r.title = col(7);
            r.statement = col(8);
            r.acceptanceCriteriaJson = col(9);
            r.linkedDecisionIdsJson = col(10);
            r.status = col(11);
            r.predecessorRequirementId = col(12);
            r.approvalId = col(13);
            r.recordDigest = col(14);
            r.createdAtUtc = col(15);
            r.updatedAtUtc = col(16);
            return r;
        }

        DecisionStorageRecord ReadDecisionStorageRow(sqlite3_stmt* s)
        {
            auto col = [&](int idx) -> std::string {
                auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(s, idx));
                int const len = sqlite3_column_bytes(s, idx);
                return (!ptr || len <= 0) ? std::string{} : std::string(ptr, static_cast<std::size_t>(len));
            };
            DecisionStorageRecord d;
            d.decisionId = col(0);
            d.projectId = col(1);
            d.decisionPointId = col(2);
            d.sourceRoundId = col(3);
            d.sourceOutcome = col(4);
            d.version = static_cast<std::uint64_t>(sqlite3_column_int64(s, 5));
            d.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 6));
            d.contextDigest = col(7);
            d.question = col(8);
            d.resolution = col(9);
            d.rationale = col(10);
            d.alternativesJson = col(11);
            d.rejectedAlternativesJson = col(12);
            d.residualRisksJson = col(13);
            d.claimIdsJson = col(14);
            d.positionIdsJson = col(15);
            d.evidenceIdsJson = col(16);
            d.synthesisId = col(17);
            d.synthesisDigest = col(18);
            d.evaluationMatrixDigest = col(19);
            d.authorityCommandId = col(20);
            d.userApprovalId = col(21);
            d.disposition = col(22);
            d.affectedRequirementIdsJson = col(23);
            d.affectedContractIdsJson = col(24);
            d.affectedTaskIdsJson = col(25);
            d.predecessorDecisionId = col(26);
            d.quarantined = sqlite3_column_int(s, 27) != 0;
            d.quarantineReasonEn = col(28);
            d.schemaVersion = col(29);
            d.recordDigest = col(30);
            d.createdAtUtc = col(31);
            return d;
        }

        WorkRequestStorageRecord ReadWorkRequestStorageRow(sqlite3_stmt* s)
        {
            auto col = [&](int idx) -> std::string {
                auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(s, idx));
                int const len = sqlite3_column_bytes(s, idx);
                return (!ptr || len <= 0) ? std::string{} : std::string(ptr, static_cast<std::size_t>(len));
            };
            WorkRequestStorageRecord w;
            w.workRequestId = col(0);
            w.projectId = col(1);
            w.contributionId = col(2);
            w.operationId = col(3);
            w.idempotencyKey = col(4);
            w.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 5));
            w.contextDigest = col(6);
            w.normalizedScope = col(7);
            w.requirementIdsJson = col(8);
            w.decisionIdsJson = col(9);
            w.status = col(10);
            w.authorizationCommandId = col(11);
            w.policyRuleId = col(12);
            w.blockReasonEn = col(13);
            w.recordDigest = col(14);
            w.createdAtUtc = col(15);
            w.updatedAtUtc = col(16);
            return w;
        }
    }

    std::optional<RequirementStorageRecord> Storage::GetRequirement(std::string const& requirementId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT requirement_id, project_id, version, approved_epoch, context_digest, "
            "source_contribution_id, source_work_request_id, title, statement, "
            "acceptance_criteria_json, linked_decision_ids_json, status, "
            "predecessor_requirement_id, approval_id, record_digest, created_at_utc, updated_at_utc "
            "FROM requirements WHERE requirement_id=?1;");
        Bind(q.value, 1, requirementId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadRequirementRow(q.value);
    }

    std::vector<RequirementStorageRecord> Storage::ListRequirements(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<RequirementStorageRecord> out;
        Statement q(db_,
            "SELECT requirement_id, project_id, version, approved_epoch, context_digest, "
            "source_contribution_id, source_work_request_id, title, statement, "
            "acceptance_criteria_json, linked_decision_ids_json, status, "
            "predecessor_requirement_id, approval_id, record_digest, created_at_utc, updated_at_utc "
            "FROM requirements WHERE project_id=?1 ORDER BY requirement_id ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadRequirementRow(q.value));
        Check(rc, db_);
        return out;
    }

    void Storage::SaveDecision(DecisionStorageRecord const& d)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO decisions("
                "decision_id, project_id, decision_point_id, source_round_id, source_outcome, "
                "version, approved_epoch, context_digest, question, resolution, rationale, "
                "alternatives_json, rejected_alternatives_json, residual_risks_json, "
                "claim_ids_json, position_ids_json, evidence_ids_json, "
                "synthesis_id, synthesis_digest, evaluation_matrix_digest, "
                "authority_command_id, user_approval_id, disposition, "
                "affected_requirement_ids_json, affected_contract_ids_json, affected_task_ids_json, "
                "predecessor_decision_id, quarantined, quarantine_reason_en, schema_version, "
                "record_digest, created_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,?24,?25,?26,?27,?28,?29,?30,?31,?32);");
            Bind(q.value, 1, d.decisionId);
            Bind(q.value, 2, d.projectId);
            Bind(q.value, 3, d.decisionPointId);
            Bind(q.value, 4, d.sourceRoundId);
            Bind(q.value, 5, d.sourceOutcome);
            sqlite3_bind_int64(q.value, 6, static_cast<sqlite3_int64>(d.version));
            sqlite3_bind_int64(q.value, 7, static_cast<sqlite3_int64>(d.approvedEpoch));
            Bind(q.value, 8, d.contextDigest);
            Bind(q.value, 9, d.question);
            Bind(q.value, 10, d.resolution);
            Bind(q.value, 11, d.rationale);
            Bind(q.value, 12, d.alternativesJson);
            Bind(q.value, 13, d.rejectedAlternativesJson);
            Bind(q.value, 14, d.residualRisksJson);
            Bind(q.value, 15, d.claimIdsJson);
            Bind(q.value, 16, d.positionIdsJson);
            Bind(q.value, 17, d.evidenceIdsJson);
            Bind(q.value, 18, d.synthesisId);
            Bind(q.value, 19, d.synthesisDigest);
            Bind(q.value, 20, d.evaluationMatrixDigest);
            Bind(q.value, 21, d.authorityCommandId);
            Bind(q.value, 22, d.userApprovalId);
            Bind(q.value, 23, d.disposition);
            Bind(q.value, 24, d.affectedRequirementIdsJson);
            Bind(q.value, 25, d.affectedContractIdsJson);
            Bind(q.value, 26, d.affectedTaskIdsJson);
            Bind(q.value, 27, d.predecessorDecisionId);
            sqlite3_bind_int(q.value, 28, d.quarantined ? 1 : 0);
            Bind(q.value, 29, d.quarantineReasonEn);
            Bind(q.value, 30, d.schemaVersion);
            Bind(q.value, 31, d.recordDigest);
            Bind(q.value, 32, d.createdAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<DecisionStorageRecord> Storage::GetDecision(std::string const& decisionId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT decision_id, project_id, decision_point_id, source_round_id, source_outcome, "
            "version, approved_epoch, context_digest, question, resolution, rationale, "
            "alternatives_json, rejected_alternatives_json, residual_risks_json, "
            "claim_ids_json, position_ids_json, evidence_ids_json, "
            "synthesis_id, synthesis_digest, evaluation_matrix_digest, "
            "authority_command_id, user_approval_id, disposition, "
            "affected_requirement_ids_json, affected_contract_ids_json, affected_task_ids_json, "
            "predecessor_decision_id, quarantined, quarantine_reason_en, schema_version, "
            "record_digest, created_at_utc FROM decisions WHERE decision_id=?1;");
        Bind(q.value, 1, decisionId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadDecisionStorageRow(q.value);
    }

    std::vector<DecisionStorageRecord> Storage::ListDecisions(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<DecisionStorageRecord> out;
        Statement q(db_,
            "SELECT decision_id, project_id, decision_point_id, source_round_id, source_outcome, "
            "version, approved_epoch, context_digest, question, resolution, rationale, "
            "alternatives_json, rejected_alternatives_json, residual_risks_json, "
            "claim_ids_json, position_ids_json, evidence_ids_json, "
            "synthesis_id, synthesis_digest, evaluation_matrix_digest, "
            "authority_command_id, user_approval_id, disposition, "
            "affected_requirement_ids_json, affected_contract_ids_json, affected_task_ids_json, "
            "predecessor_decision_id, quarantined, quarantine_reason_en, schema_version, "
            "record_digest, created_at_utc FROM decisions WHERE project_id=?1 ORDER BY created_at_utc ASC, decision_id ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadDecisionStorageRow(q.value));
        Check(rc, db_);
        return out;
    }

    bool Storage::SetDecisionQuarantine(std::string const& decisionId, bool quarantined, std::string const& reasonEn)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "UPDATE decisions SET quarantined=?1, quarantine_reason_en=?2 WHERE decision_id=?3;");
            sqlite3_bind_int(q.value, 1, quarantined ? 1 : 0);
            Bind(q.value, 2, reasonEn);
            Bind(q.value, 3, decisionId);
            Check(sqlite3_step(q.value), db_);
            bool const found = sqlite3_changes(db_) > 0;
            Exec("COMMIT;");
            return found;
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    void Storage::SaveDecisionValidityAssessment(DecisionValidityStorageRecord const& a)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO decision_validity_assessments("
                "assessment_id, project_id, decision_id, evaluated_epoch, valid, "
                "stale_evidence, requirement_conflict, quarantined, "
                "invalidated_evidence_ids_json, affected_task_ids_json, summary_en, assessed_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12);");
            Bind(q.value, 1, a.assessmentId);
            Bind(q.value, 2, a.projectId);
            Bind(q.value, 3, a.decisionId);
            sqlite3_bind_int64(q.value, 4, static_cast<sqlite3_int64>(a.evaluatedEpoch));
            sqlite3_bind_int(q.value, 5, a.valid ? 1 : 0);
            sqlite3_bind_int(q.value, 6, a.staleEvidence ? 1 : 0);
            sqlite3_bind_int(q.value, 7, a.requirementConflict ? 1 : 0);
            sqlite3_bind_int(q.value, 8, a.quarantined ? 1 : 0);
            Bind(q.value, 9, a.invalidatedEvidenceIdsJson);
            Bind(q.value, 10, a.affectedTaskIdsJson);
            Bind(q.value, 11, a.summaryEn);
            Bind(q.value, 12, a.assessedAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::vector<DecisionValidityStorageRecord> Storage::ListDecisionValidityAssessments(std::string const& decisionId)
    {
        std::lock_guard lock(mutex_);
        std::vector<DecisionValidityStorageRecord> out;
        Statement q(db_,
            "SELECT assessment_id, project_id, decision_id, evaluated_epoch, valid, "
            "stale_evidence, requirement_conflict, quarantined, invalidated_evidence_ids_json, "
            "affected_task_ids_json, summary_en, assessed_at_utc "
            "FROM decision_validity_assessments WHERE decision_id=?1 ORDER BY assessed_at_utc ASC;");
        Bind(q.value, 1, decisionId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            DecisionValidityStorageRecord a;
            a.assessmentId = Text(q.value, 0);
            a.projectId = Text(q.value, 1);
            a.decisionId = Text(q.value, 2);
            a.evaluatedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 3));
            a.valid = sqlite3_column_int(q.value, 4) != 0;
            a.staleEvidence = sqlite3_column_int(q.value, 5) != 0;
            a.requirementConflict = sqlite3_column_int(q.value, 6) != 0;
            a.quarantined = sqlite3_column_int(q.value, 7) != 0;
            a.invalidatedEvidenceIdsJson = Text(q.value, 8);
            a.affectedTaskIdsJson = Text(q.value, 9);
            a.summaryEn = Text(q.value, 10);
            a.assessedAtUtc = Text(q.value, 11);
            out.push_back(std::move(a));
        }
        Check(rc, db_);
        return out;
    }

    void Storage::SaveWorkRequest(WorkRequestStorageRecord const& w)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO work_requests("
                "work_request_id, project_id, contribution_id, operation_id, idempotency_key, "
                "approved_epoch, context_digest, normalized_scope, requirement_ids_json, "
                "decision_ids_json, status, authorization_command_id, policy_rule_id, "
                "block_reason_en, record_digest, created_at_utc, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17) "
                "ON CONFLICT(work_request_id) DO UPDATE SET "
                "status=excluded.status, authorization_command_id=excluded.authorization_command_id, "
                "policy_rule_id=excluded.policy_rule_id, block_reason_en=excluded.block_reason_en, "
                "record_digest=excluded.record_digest, updated_at_utc=excluded.updated_at_utc;");
            Bind(q.value, 1, w.workRequestId);
            Bind(q.value, 2, w.projectId);
            Bind(q.value, 3, w.contributionId);
            Bind(q.value, 4, w.operationId);
            Bind(q.value, 5, w.idempotencyKey);
            sqlite3_bind_int64(q.value, 6, static_cast<sqlite3_int64>(w.approvedEpoch));
            Bind(q.value, 7, w.contextDigest);
            Bind(q.value, 8, w.normalizedScope);
            Bind(q.value, 9, w.requirementIdsJson);
            Bind(q.value, 10, w.decisionIdsJson);
            Bind(q.value, 11, w.status);
            Bind(q.value, 12, w.authorizationCommandId);
            Bind(q.value, 13, w.policyRuleId);
            Bind(q.value, 14, w.blockReasonEn);
            Bind(q.value, 15, w.recordDigest);
            Bind(q.value, 16, w.createdAtUtc);
            Bind(q.value, 17, w.updatedAtUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<WorkRequestStorageRecord> Storage::GetWorkRequest(std::string const& workRequestId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT work_request_id, project_id, contribution_id, operation_id, idempotency_key, "
            "approved_epoch, context_digest, normalized_scope, requirement_ids_json, "
            "decision_ids_json, status, authorization_command_id, policy_rule_id, "
            "block_reason_en, record_digest, created_at_utc, updated_at_utc "
            "FROM work_requests WHERE work_request_id=?1;");
        Bind(q.value, 1, workRequestId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadWorkRequestStorageRow(q.value);
    }

    std::vector<WorkRequestStorageRecord> Storage::ListWorkRequests(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<WorkRequestStorageRecord> out;
        Statement q(db_,
            "SELECT work_request_id, project_id, contribution_id, operation_id, idempotency_key, "
            "approved_epoch, context_digest, normalized_scope, requirement_ids_json, "
            "decision_ids_json, status, authorization_command_id, policy_rule_id, "
            "block_reason_en, record_digest, created_at_utc, updated_at_utc "
            "FROM work_requests WHERE project_id=?1 ORDER BY created_at_utc ASC;");
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadWorkRequestStorageRow(q.value));
        Check(rc, db_);
        return out;
    }

    std::optional<std::pair<std::string, std::string>> Storage::FindRequirementDecisionIdempotency(std::string const& key)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT payload_digest, result_record_id FROM rd_idempotency WHERE idem_key=?1;");
        Bind(q.value, 1, key);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return std::make_pair(Text(q.value, 0), Text(q.value, 1));
    }

    void Storage::SaveRequirementDecisionIdempotency(
        std::string const& key, std::string const& payloadDigest, std::string const& resultRecordId)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "INSERT OR IGNORE INTO rd_idempotency(idem_key, payload_digest, result_record_id) VALUES(?1,?2,?3);");
            Bind(q.value, 1, key);
            Bind(q.value, 2, payloadDigest);
            Bind(q.value, 3, resultRecordId);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    void Storage::SaveEngineeringRequest(EngineeringRequestStorageRecord const& req)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO engineering_requests(request_id, project_id, idempotency_key, current_step, payload_json, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                "ON CONFLICT(request_id) DO UPDATE SET "
                "current_step=excluded.current_step, payload_json=excluded.payload_json, "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(q.value, 1, req.requestId);
            Bind(q.value, 2, req.projectId);
            Bind(q.value, 3, req.idempotencyKey);
            sqlite3_bind_int(q.value, 4, req.currentStep);
            Bind(q.value, 5, req.payloadJson);
            Check(sqlite3_step(q.value), db_);

            if (req.requestContext.has_value() && !req.requestContext->snapshotId.empty())
            {
                auto const& rc = *req.requestContext;
                Statement s(db_,
                    "INSERT INTO request_context_snapshots(snapshot_id, request_id, project_id, approved_epoch, "
                    "request_text, attachment_digests_json, context_digest, created_at_utc) "
                    "VALUES(?1,?2,?3,?4,?5,?6,?7,?8) "
                    "ON CONFLICT(snapshot_id) DO NOTHING;");
                Bind(s.value, 1, rc.snapshotId);
                Bind(s.value, 2, rc.requestId);
                Bind(s.value, 3, rc.projectId);
                sqlite3_bind_int64(s.value, 4, static_cast<sqlite3_int64>(rc.approvedEpoch));
                Bind(s.value, 5, rc.requestText);
                Bind(s.value, 6, rc.attachmentDigestsJson);
                Bind(s.value, 7, rc.contextDigest);
                Bind(s.value, 8, rc.createdAtUtc);
                Check(sqlite3_step(s.value), db_);
            }

            for (auto const& itk : req.intakes)
            {
                Statement s(db_,
                    "INSERT INTO cli_intakes(intake_id, request_id, project_id, cli_key, session_id, "
                    "snapshot_id, context_digest, intake_digest, payload_json, submitted_at_utc) "
                    "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10) "
                    "ON CONFLICT(request_id, cli_key) DO UPDATE SET "
                    "intake_id=excluded.intake_id, session_id=excluded.session_id, snapshot_id=excluded.snapshot_id, "
                    "context_digest=excluded.context_digest, intake_digest=excluded.intake_digest, "
                    "payload_json=excluded.payload_json, submitted_at_utc=excluded.submitted_at_utc;");
                Bind(s.value, 1, itk.intakeId);
                Bind(s.value, 2, itk.requestId);
                Bind(s.value, 3, itk.projectId);
                Bind(s.value, 4, itk.cliKey);
                Bind(s.value, 5, itk.sessionId);
                Bind(s.value, 6, itk.snapshotId);
                Bind(s.value, 7, itk.contextDigest);
                Bind(s.value, 8, itk.intakeDigest);
                Bind(s.value, 9, itk.payloadJson);
                Bind(s.value, 10, itk.submittedAtUtc);
                Check(sqlite3_step(s.value), db_);
            }

            for (auto const& mq : req.questions)
            {
                Statement s(db_,
                    "INSERT INTO material_questions(question_id, request_id, project_id, question_text_en, "
                    "raised_by_clis_json, resolved, timed_out, answer_contribution_id, answer_text, resolved_at_utc) "
                    "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10) "
                    "ON CONFLICT(question_id) DO UPDATE SET "
                    "raised_by_clis_json=excluded.raised_by_clis_json, resolved=excluded.resolved, "
                    "timed_out=excluded.timed_out, answer_contribution_id=excluded.answer_contribution_id, "
                    "answer_text=excluded.answer_text, resolved_at_utc=excluded.resolved_at_utc;");
                Bind(s.value, 1, mq.questionId);
                Bind(s.value, 2, mq.requestId);
                Bind(s.value, 3, mq.projectId);
                Bind(s.value, 4, mq.questionTextEn);
                Bind(s.value, 5, mq.raisedByClisJson);
                sqlite3_bind_int(s.value, 6, mq.resolved ? 1 : 0);
                sqlite3_bind_int(s.value, 7, mq.timedOut ? 1 : 0);
                Bind(s.value, 8, mq.answerContributionId);
                Bind(s.value, 9, mq.answerText);
                Bind(s.value, 10, mq.resolvedAtUtc);
                Check(sqlite3_step(s.value), db_);
            }

            if (req.graphRevision.has_value() && !req.graphRevision->graphId.empty())
            {
                auto const& gr = *req.graphRevision;
                Statement sg(db_,
                    "INSERT INTO plan_graph_revisions(graph_id, project_id, request_id, approved_epoch, "
                    "graph_revision, planning_snapshot_digest, graph_digest, created_at_utc) "
                    "VALUES(?1,?2,?3,?4,?5,?6,?7,?8) "
                    "ON CONFLICT(graph_id) DO UPDATE SET "
                    "graph_revision=excluded.graph_revision, graph_digest=excluded.graph_digest;");
                Bind(sg.value, 1, gr.graphId);
                Bind(sg.value, 2, gr.projectId);
                Bind(sg.value, 3, gr.requestId);
                sqlite3_bind_int64(sg.value, 4, static_cast<sqlite3_int64>(gr.approvedEpoch));
                sqlite3_bind_int64(sg.value, 5, static_cast<sqlite3_int64>(gr.graphRevision));
                Bind(sg.value, 6, gr.planningSnapshotDigest);
                Bind(sg.value, 7, gr.graphDigest);
                Bind(sg.value, 8, gr.createdAtUtc);
                Check(sqlite3_step(sg.value), db_);

                for (auto const& tc : gr.taskContracts)
                {
                    Statement st(db_,
                        "INSERT INTO task_contract_drafts(task_id, graph_id, project_id, request_id, approved_epoch, "
                        "graph_revision, planning_snapshot_digest, title_en, scope_en, assigned_cli, contract_digest, payload_json) "
                        "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12) "
                        "ON CONFLICT(task_id) DO UPDATE SET "
                        "graph_id=excluded.graph_id, graph_revision=excluded.graph_revision, "
                        "contract_digest=excluded.contract_digest, payload_json=excluded.payload_json;");
                    Bind(st.value, 1, tc.taskId);
                    Bind(st.value, 2, tc.graphId);
                    Bind(st.value, 3, tc.projectId);
                    Bind(st.value, 4, tc.requestId);
                    sqlite3_bind_int64(st.value, 5, static_cast<sqlite3_int64>(tc.approvedEpoch));
                    sqlite3_bind_int64(st.value, 6, static_cast<sqlite3_int64>(tc.graphRevision));
                    Bind(st.value, 7, tc.planningSnapshotDigest);
                    Bind(st.value, 8, tc.titleEn);
                    Bind(st.value, 9, tc.scopeEn);
                    Bind(st.value, 10, tc.assignedCli);
                    Bind(st.value, 11, tc.contractDigest);
                    Bind(st.value, 12, tc.payloadJson);
                    Check(sqlite3_step(st.value), db_);
                }
            }

            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<EngineeringRequestStorageRecord> Storage::GetEngineeringRequest(std::string const& requestId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT request_id, project_id, idempotency_key, current_step, payload_json "
                         "FROM engineering_requests WHERE request_id=?1;");
        Bind(q.value, 1, requestId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        EngineeringRequestStorageRecord r;
        r.requestId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.idempotencyKey = Text(q.value, 2);
        r.currentStep = sqlite3_column_int(q.value, 3);
        r.payloadJson = Text(q.value, 4);
        return r;
    }

    std::optional<EngineeringRequestStorageRecord> Storage::FindEngineeringRequestByIdempotency(std::string const& key)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT request_id, project_id, idempotency_key, current_step, payload_json "
                         "FROM engineering_requests WHERE idempotency_key=?1 LIMIT 1;");
        Bind(q.value, 1, key);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        EngineeringRequestStorageRecord r;
        r.requestId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.idempotencyKey = Text(q.value, 2);
        r.currentStep = sqlite3_column_int(q.value, 3);
        r.payloadJson = Text(q.value, 4);
        return r;
    }

    void Storage::SaveSynchronizationBarrier(SynchronizationBarrierStorageRecord const& b)
    {
        std::lock_guard lock(mutex_);
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO synchronization_barriers(barrier_id, project_id, request_id, state, payload_json, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                "ON CONFLICT(barrier_id) DO UPDATE SET "
                "state=excluded.state, payload_json=excluded.payload_json, "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Bind(q.value, 1, b.barrierId);
            Bind(q.value, 2, b.projectId);
            Bind(q.value, 3, b.requestId);
            sqlite3_bind_int(q.value, 4, b.state);
            Bind(q.value, 5, b.payloadJson);
            Check(sqlite3_step(q.value), db_);

            for (auto const& app : b.applications)
            {
                Statement sa(db_,
                    "INSERT INTO cli_plan_applications(barrier_id, cli_key, project_id, request_id, session_id, "
                    "approved_epoch, graph_revision, context_digest, receipt_id, verified, failure_reason_en, applied_at_utc) "
                    "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12) "
                    "ON CONFLICT(barrier_id, cli_key) DO UPDATE SET "
                    "session_id=excluded.session_id, approved_epoch=excluded.approved_epoch, "
                    "graph_revision=excluded.graph_revision, context_digest=excluded.context_digest, "
                    "receipt_id=excluded.receipt_id, verified=excluded.verified, "
                    "failure_reason_en=excluded.failure_reason_en, applied_at_utc=excluded.applied_at_utc;");
                Bind(sa.value, 1, app.barrierId);
                Bind(sa.value, 2, app.cliKey);
                Bind(sa.value, 3, app.projectId);
                Bind(sa.value, 4, app.requestId);
                Bind(sa.value, 5, app.sessionId);
                sqlite3_bind_int64(sa.value, 6, static_cast<sqlite3_int64>(app.approvedEpoch));
                sqlite3_bind_int64(sa.value, 7, static_cast<sqlite3_int64>(app.graphRevision));
                Bind(sa.value, 8, app.contextDigest);
                Bind(sa.value, 9, app.receiptId);
                sqlite3_bind_int(sa.value, 10, app.verified ? 1 : 0);
                Bind(sa.value, 11, app.failureReasonEn);
                Bind(sa.value, 12, app.appliedAtUtc);
                Check(sqlite3_step(sa.value), db_);
            }
            Exec("COMMIT;");
        }
        catch (...) { RollbackAfterFailure_locked(); throw; }
    }

    std::optional<SynchronizationBarrierStorageRecord> Storage::GetSynchronizationBarrier(std::string const& barrierId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_,
            "SELECT barrier_id, project_id, request_id, state, payload_json "
            "FROM synchronization_barriers WHERE barrier_id=?1;");
        Bind(q.value, 1, barrierId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        SynchronizationBarrierStorageRecord r;
        r.barrierId = Text(q.value, 0);
        r.projectId = Text(q.value, 1);
        r.requestId = Text(q.value, 2);
        r.state = sqlite3_column_int(q.value, 3);
        r.payloadJson = Text(q.value, 4);
        return r;
    }

    // ------------------------------------------------------------------
    // Schema v6: Context Synchronizer persistence & barrier queries
    //
    // These are the storage-owned records of the Context Synchronizer: an
    // immutable snapshot identity (payload, digest, project, epoch, version)
    // with a mutable lifecycle state, and one application row per
    // (snapshot, CLI, session). Free row readers use the SQLite C API
    // directly because the Storage member helpers are not reachable from a
    // free function (see AGENTS.md §17.11).
    // ------------------------------------------------------------------
    namespace
    {
        std::string ContextColumnText(sqlite3_stmt* s, int idx)
        {
            auto const* ptr = reinterpret_cast<char const*>(sqlite3_column_text(s, idx));
            int const len = sqlite3_column_bytes(s, idx);
            return (!ptr || len <= 0) ? std::string{} : std::string(ptr, static_cast<std::size_t>(len));
        }

        ContextSnapshotRecord ReadContextSnapshotRow(sqlite3_stmt* s)
        {
            ContextSnapshotRecord r;
            r.snapshotId = ContextColumnText(s, 0);
            r.projectId = ContextColumnText(s, 1);
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 2));
            r.contextVersion = static_cast<std::uint64_t>(sqlite3_column_int64(s, 3));
            r.graphRevision = static_cast<std::uint64_t>(sqlite3_column_int64(s, 4));
            r.purpose = ContextColumnText(s, 5);
            r.coverageResult = ContextColumnText(s, 6);
            r.state = ContextColumnText(s, 7);
            r.canonicalPayload = ContextColumnText(s, 8);
            r.contextDigest = ContextColumnText(s, 9);
            r.sourceManifestJson = ContextColumnText(s, 10);
            r.omittedDependenciesJson = ContextColumnText(s, 11);
            r.errorMessage = ContextColumnText(s, 12);
            r.createdAtUtc = ContextColumnText(s, 13);
            r.updatedAtUtc = ContextColumnText(s, 14);
            return r;
        }

        ContextApplicationRecord ReadContextApplicationRow(sqlite3_stmt* s)
        {
            ContextApplicationRecord r;
            r.applicationId = ContextColumnText(s, 0);
            r.snapshotId = ContextColumnText(s, 1);
            r.projectId = ContextColumnText(s, 2);
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 3));
            r.contextDigest = ContextColumnText(s, 4);
            r.cliKey = ContextColumnText(s, 5);
            r.sessionId = ContextColumnText(s, 6);
            r.state = ContextColumnText(s, 7);
            r.envelopeId = ContextColumnText(s, 8);
            r.observationMethod = ContextColumnText(s, 9);
            r.errorMessage = ContextColumnText(s, 10);
            r.appliedAtUtc = ContextColumnText(s, 11);
            r.updatedAtUtc = ContextColumnText(s, 12);
            return r;
        }

        constexpr char const* kContextSnapshotColumns =
            "snapshot_id, project_id, approved_epoch, context_version, graph_revision, purpose, "
            "coverage_result, state, canonical_payload, context_digest, source_manifest_json, "
            "omitted_dependencies_json, error_message, created_at_utc, updated_at_utc";

        constexpr char const* kContextApplicationColumns =
            "application_id, snapshot_id, project_id, approved_epoch, context_digest, cli_key, "
            "session_id, state, envelope_id, observation_method, error_message, applied_at_utc, updated_at_utc";

        PlanApplicationNonceRecord ReadApplicationNonceRow(sqlite3_stmt* s)
        {
            PlanApplicationNonceRecord r;
            r.nonce = ContextColumnText(s, 0);
            r.barrierId = ContextColumnText(s, 1);
            r.projectId = ContextColumnText(s, 2);
            r.requestId = ContextColumnText(s, 3);
            r.cliKey = ContextColumnText(s, 4);
            r.sessionId = ContextColumnText(s, 5);
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 6));
            r.graphRevision = static_cast<std::uint64_t>(sqlite3_column_int64(s, 7));
            r.planDigest = ContextColumnText(s, 8);
            r.contextDigest = ContextColumnText(s, 9);
            r.snapshotDigest = ContextColumnText(s, 10);
            r.state = ContextColumnText(s, 11);
            r.consumedReceiptId = ContextColumnText(s, 12);
            r.issuedAtUtc = ContextColumnText(s, 13);
            r.consumedAtUtc = ContextColumnText(s, 14);
            return r;
        }

        PlanApplicationReceiptRecord ReadApplicationReceiptRow(sqlite3_stmt* s)
        {
            PlanApplicationReceiptRecord r;
            r.receiptId = ContextColumnText(s, 0);
            r.barrierId = ContextColumnText(s, 1);
            r.projectId = ContextColumnText(s, 2);
            r.requestId = ContextColumnText(s, 3);
            r.cliKey = ContextColumnText(s, 4);
            r.sessionId = ContextColumnText(s, 5);
            r.approvedEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(s, 6));
            r.graphRevision = static_cast<std::uint64_t>(sqlite3_column_int64(s, 7));
            r.planDigest = ContextColumnText(s, 8);
            r.contextDigest = ContextColumnText(s, 9);
            r.snapshotDigest = ContextColumnText(s, 10);
            r.nonce = ContextColumnText(s, 11);
            r.receiptState = ContextColumnText(s, 12);
            r.observationMethod = ContextColumnText(s, 13);
            r.evidenceDigest = ContextColumnText(s, 14);
            r.failureReasonEn = ContextColumnText(s, 15);
            r.appliedAtUtc = ContextColumnText(s, 16);
            r.createdAtUtc = ContextColumnText(s, 17);
            return r;
        }

        constexpr char const* kApplicationNonceColumns =
            "nonce, barrier_id, project_id, request_id, cli_key, session_id, approved_epoch, "
            "graph_revision, plan_digest, context_digest, snapshot_digest, state, consumed_receipt_id, "
            "issued_at_utc, consumed_at_utc";

        constexpr char const* kApplicationReceiptColumns =
            "receipt_id, barrier_id, project_id, request_id, cli_key, session_id, approved_epoch, "
            "graph_revision, plan_digest, context_digest, snapshot_digest, nonce, receipt_state, "
            "observation_method, evidence_digest, failure_reason_en, applied_at_utc, created_at_utc";

        // The pinned winsqlite3 shim does not declare SQLITE_CONSTRAINT or the extended
        // result-code API, so the base result code is used and the conflicting identity is
        // established by querying the rows that could conflict.
        constexpr int kSqliteConstraint = 19;
    }

    ContextSnapshotRecord Storage::CreateContextSnapshot(ContextSnapshotRecord const& snapshot)
    {
        if (snapshot.snapshotId.empty() || snapshot.projectId.empty() ||
            snapshot.contextDigest.empty() || snapshot.state.empty())
            throw std::runtime_error(
                "Invalid ContextSnapshotRecord: snapshotId, projectId, contextDigest and state are required");

        std::lock_guard lock(mutex_);
        // Admission before any statement is prepared (AGENTS.md §11).
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "INSERT INTO context_snapshots(snapshot_id, project_id, approved_epoch, context_version, "
                "graph_revision, purpose, coverage_result, state, canonical_payload, context_digest, "
                "source_manifest_json, omitted_dependencies_json, error_message, created_at_utc, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,"
                "CASE WHEN ?14='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?14 END,"
                "CASE WHEN ?15='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?15 END);");
            Bind(q.value, 1, snapshot.snapshotId);
            Bind(q.value, 2, snapshot.projectId);
            sqlite3_bind_int64(q.value, 3, static_cast<sqlite3_int64>(snapshot.approvedEpoch));
            sqlite3_bind_int64(q.value, 4, static_cast<sqlite3_int64>(snapshot.contextVersion));
            sqlite3_bind_int64(q.value, 5, static_cast<sqlite3_int64>(snapshot.graphRevision));
            Bind(q.value, 6, snapshot.purpose);
            Bind(q.value, 7, snapshot.coverageResult);
            Bind(q.value, 8, snapshot.state);
            Bind(q.value, 9, snapshot.canonicalPayload);
            Bind(q.value, 10, snapshot.contextDigest);
            Bind(q.value, 11, snapshot.sourceManifestJson);
            Bind(q.value, 12, snapshot.omittedDependenciesJson);
            Bind(q.value, 13, snapshot.errorMessage);
            Bind(q.value, 14, snapshot.createdAtUtc);
            Bind(q.value, 15, snapshot.updatedAtUtc);

            int const rc = sqlite3_step(q.value);
            if (rc == kSqliteConstraint)
            {
                // Name the identity that actually conflicted. A foreign-key failure is a
                // missing project, not a duplicate snapshot, and must not be reported as one.
                bool idExists = false;
                {
                    Statement probe(db_, "SELECT 1 FROM context_snapshots WHERE snapshot_id=?1;");
                    Bind(probe.value, 1, snapshot.snapshotId);
                    idExists = sqlite3_step(probe.value) == SQLITE_ROW;
                }
                if (idExists)
                    throw std::runtime_error(
                        "A context snapshot with id '" + snapshot.snapshotId +
                        "' already exists; nothing was recorded.");
                bool projectExists = false;
                {
                    Statement probe(db_, "SELECT 1 FROM projects WHERE id=?1;");
                    Bind(probe.value, 1, snapshot.projectId);
                    projectExists = sqlite3_step(probe.value) == SQLITE_ROW;
                }
                if (!projectExists)
                    throw std::runtime_error(
                        "Context snapshot project '" + snapshot.projectId +
                        "' does not exist, so the snapshot was not recorded.");
                throw std::runtime_error(
                    "A context snapshot already exists for project '" + snapshot.projectId +
                    "', approved epoch " + std::to_string(snapshot.approvedEpoch) +
                    " and context version " + std::to_string(snapshot.contextVersion) +
                    "; nothing was recorded.");
            }
            Check(rc, db_);

            Statement read(db_, (std::string("SELECT ") + kContextSnapshotColumns +
                                 " FROM context_snapshots WHERE snapshot_id=?1;").c_str());
            Bind(read.value, 1, snapshot.snapshotId);
            if (sqlite3_step(read.value) != SQLITE_ROW)
                throw std::runtime_error(
                    "The context snapshot could not be read back after it was recorded.");
            ContextSnapshotRecord const stored = ReadContextSnapshotRow(read.value);
            Exec("COMMIT;");
            return stored;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::UpdateContextSnapshotState(std::string const& snapshotId, std::string const& newState,
                                             std::string const& errorMessage)
    {
        if (snapshotId.empty())
            throw std::runtime_error("A context snapshot id is required; nothing was changed.");
        if (newState.empty())
            throw std::runtime_error("A context snapshot state cannot be blank; nothing was changed.");

        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_,
                "UPDATE context_snapshots SET state=?2, error_message=?3, "
                "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE snapshot_id=?1;");
            Bind(q.value, 1, snapshotId);
            Bind(q.value, 2, newState);
            Bind(q.value, 3, errorMessage);
            Check(sqlite3_step(q.value), db_);
            if (sqlite3_changes(db_) == 0)
                throw std::runtime_error(
                    "No context snapshot with id '" + snapshotId + "' exists; nothing was changed.");
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::optional<ContextSnapshotRecord> Storage::LoadContextSnapshot(std::string const& snapshotId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, (std::string("SELECT ") + kContextSnapshotColumns +
                          " FROM context_snapshots WHERE snapshot_id=?1;").c_str());
        Bind(q.value, 1, snapshotId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadContextSnapshotRow(q.value);
    }

    std::optional<ContextSnapshotRecord> Storage::LoadContextSnapshotByDigest(
        std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, (std::string("SELECT ") + kContextSnapshotColumns +
                          " FROM context_snapshots WHERE project_id=?1 AND approved_epoch=?2 "
                          "AND context_digest=?3 ORDER BY context_version DESC LIMIT 1;").c_str());
        Bind(q.value, 1, projectId);
        sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(approvedEpoch));
        Bind(q.value, 3, contextDigest);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadContextSnapshotRow(q.value);
    }

    std::vector<ContextSnapshotRecord> Storage::LoadContextSnapshots(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<ContextSnapshotRecord> out;
        Statement q(db_, (std::string("SELECT ") + kContextSnapshotColumns +
                          " FROM context_snapshots WHERE project_id=?1 "
                          "ORDER BY context_version ASC, snapshot_id ASC;").c_str());
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadContextSnapshotRow(q.value));
        Check(rc, db_);
        return out;
    }

    ContextApplicationRecord Storage::UpsertContextApplication(ContextApplicationRecord const& application)
    {
        if (application.snapshotId.empty() || application.cliKey.empty() || application.sessionId.empty())
            throw std::runtime_error(
                "Invalid ContextApplicationRecord: snapshotId, cliKey and sessionId are required");
        if (application.state.empty())
            throw std::runtime_error("Invalid ContextApplicationRecord: state is required");

        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::string const applicationId =
                application.applicationId.empty() ? NewUuid() : application.applicationId;
            Statement q(db_,
                "INSERT INTO context_applications(application_id, snapshot_id, project_id, approved_epoch, "
                "context_digest, cli_key, session_id, state, envelope_id, observation_method, error_message, "
                "applied_at_utc, updated_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,"
                "CASE WHEN ?13='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?13 END) "
                "ON CONFLICT(snapshot_id, cli_key, session_id) DO UPDATE SET "
                "state=excluded.state, envelope_id=excluded.envelope_id, "
                "observation_method=excluded.observation_method, error_message=excluded.error_message, "
                "applied_at_utc=excluded.applied_at_utc, updated_at_utc=excluded.updated_at_utc;");
            Bind(q.value, 1, applicationId);
            Bind(q.value, 2, application.snapshotId);
            Bind(q.value, 3, application.projectId);
            sqlite3_bind_int64(q.value, 4, static_cast<sqlite3_int64>(application.approvedEpoch));
            Bind(q.value, 5, application.contextDigest);
            Bind(q.value, 6, application.cliKey);
            Bind(q.value, 7, application.sessionId);
            Bind(q.value, 8, application.state);
            Bind(q.value, 9, application.envelopeId);
            Bind(q.value, 10, application.observationMethod);
            Bind(q.value, 11, application.errorMessage);
            Bind(q.value, 12, application.appliedAtUtc);
            Bind(q.value, 13, application.updatedAtUtc);

            int const rc = sqlite3_step(q.value);
            if (rc == kSqliteConstraint)
            {
                // A composite-identity conflict is handled by DO UPDATE, so a constraint
                // failure here is either the application id colliding with a different
                // identity or a missing snapshot/project reference.
                bool idTakenByOtherIdentity = false;
                {
                    Statement probe(db_,
                        "SELECT 1 FROM context_applications WHERE application_id=?1 "
                        "AND NOT (snapshot_id=?2 AND cli_key=?3 AND session_id=?4);");
                    Bind(probe.value, 1, applicationId);
                    Bind(probe.value, 2, application.snapshotId);
                    Bind(probe.value, 3, application.cliKey);
                    Bind(probe.value, 4, application.sessionId);
                    idTakenByOtherIdentity = sqlite3_step(probe.value) == SQLITE_ROW;
                }
                if (idTakenByOtherIdentity)
                    throw std::runtime_error(
                        "A context application with id '" + applicationId +
                        "' already exists for a different (snapshot, CLI, session) identity; nothing was changed.");
            }
            Check(rc, db_);

            Statement read(db_, (std::string("SELECT ") + kContextApplicationColumns +
                                 " FROM context_applications WHERE snapshot_id=?1 AND cli_key=?2 "
                                 "AND session_id=?3;").c_str());
            Bind(read.value, 1, application.snapshotId);
            Bind(read.value, 2, application.cliKey);
            Bind(read.value, 3, application.sessionId);
            if (sqlite3_step(read.value) != SQLITE_ROW)
                throw std::runtime_error(
                    "The context application could not be read back after it was recorded.");
            ContextApplicationRecord const stored = ReadContextApplicationRow(read.value);
            Exec("COMMIT;");
            return stored;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::optional<ContextApplicationRecord> Storage::LoadContextApplication(
        std::string const& snapshotId, std::string const& cliKey, std::string const& sessionId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, (std::string("SELECT ") + kContextApplicationColumns +
                          " FROM context_applications WHERE snapshot_id=?1 AND cli_key=?2 "
                          "AND session_id=?3;").c_str());
        Bind(q.value, 1, snapshotId);
        Bind(q.value, 2, cliKey);
        Bind(q.value, 3, sessionId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadContextApplicationRow(q.value);
    }

    std::vector<ContextApplicationRecord> Storage::LoadContextApplicationsForSnapshot(
        std::string const& snapshotId)
    {
        std::lock_guard lock(mutex_);
        std::vector<ContextApplicationRecord> out;
        Statement q(db_, (std::string("SELECT ") + kContextApplicationColumns +
                          " FROM context_applications WHERE snapshot_id=?1 "
                          "ORDER BY cli_key ASC, session_id ASC;").c_str());
        Bind(q.value, 1, snapshotId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadContextApplicationRow(q.value));
        Check(rc, db_);
        return out;
    }

    std::size_t Storage::InvalidateProjectContexts(std::string const& projectId,
                                                   std::optional<std::uint64_t> approvedEpoch,
                                                   std::string const& reason)
    {
        if (projectId.empty())
            throw std::runtime_error("A project id is required; nothing was invalidated.");

        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            std::size_t snapshotCount = 0;
            {
                Statement q(db_, approvedEpoch.has_value()
                    ? "UPDATE context_snapshots SET state='STALE', error_message=?3, "
                      "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                      "WHERE project_id=?1 AND approved_epoch=?2 AND state NOT IN ('STALE','FAILED');"
                    : "UPDATE context_snapshots SET state='STALE', error_message=?2, "
                      "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                      "WHERE project_id=?1 AND state NOT IN ('STALE','FAILED');");
                Bind(q.value, 1, projectId);
                if (approvedEpoch.has_value())
                {
                    sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(*approvedEpoch));
                    Bind(q.value, 3, reason);
                }
                else
                {
                    Bind(q.value, 2, reason);
                }
                Check(sqlite3_step(q.value), db_);
                snapshotCount = static_cast<std::size_t>(sqlite3_changes(db_));
            }
            {
                Statement q(db_, approvedEpoch.has_value()
                    ? "UPDATE context_applications SET state='STALE', error_message=?3, "
                      "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                      "WHERE project_id=?1 AND approved_epoch=?2 AND state NOT IN ('STALE','FAILED');"
                    : "UPDATE context_applications SET state='STALE', error_message=?2, "
                      "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                      "WHERE project_id=?1 AND state NOT IN ('STALE','FAILED');");
                Bind(q.value, 1, projectId);
                if (approvedEpoch.has_value())
                {
                    sqlite3_bind_int64(q.value, 2, static_cast<sqlite3_int64>(*approvedEpoch));
                    Bind(q.value, 3, reason);
                }
                else
                {
                    Bind(q.value, 2, reason);
                }
                Check(sqlite3_step(q.value), db_);
            }
            Exec("COMMIT;");
            return snapshotCount;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    SynchronizationBarrierStatus Storage::QueryContextBarrier(
        std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest)
    {
        return QueryContextBarrier(projectId, approvedEpoch, contextDigest, ContextSessionExpectation{});
    }

    SynchronizationBarrierStatus Storage::QueryContextBarrier(
        std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest,
        ContextSessionExpectation const& expectedSessions)
    {
        // Composes the individually locked reads below; taking mutex_ here and then
        // calling them would deadlock a non-recursive mutex. Each read is atomic, and
        // a concurrent invalidation between them can only make the barrier fail closed.
        SynchronizationBarrierStatus status;
        status.projectId = projectId;
        status.approvedEpoch = approvedEpoch;
        status.contextDigest = contextDigest;

        auto const snapshot = LoadContextSnapshotByDigest(projectId, approvedEpoch, contextDigest);
        if (!snapshot.has_value())
        {
            status.snapshotFound = false;
            status.allApplied = false;
            status.reasonEn = "No context snapshot exists for project '" + projectId +
                              "' at approved epoch " + std::to_string(approvedEpoch) +
                              " with context digest '" + contextDigest + "'.";
            return status;
        }

        status.snapshotFound = true;
        status.snapshotId = snapshot->snapshotId;
        status.snapshotValid =
            snapshot->state == "FROZEN" || snapshot->state == "DELIVERED" || snapshot->state == "APPLIED";
        // The stored label, repeated. Re-deriving it here would require this
        // lowest layer to depend on the Context Synchronizer (layer 6) that owns
        // the rule, which AGENTS.md §4.1 forbids; the validated projection is
        // ContextSynchronizer::EvaluateBarrier, and SqlitePlanSyncRepository
        // applies the same rule for callers that bypass it. Do not treat this
        // field as proof.
        status.completeCoverage = snapshot->coverageResult == "COMPLETE";
        status.applications = LoadContextApplicationsForSnapshot(snapshot->snapshotId);

        auto expectedSessionFor = [&expectedSessions](std::string const& cliKey) -> std::string const& {
            if (cliKey == "hermes") return expectedSessions.hermesSessionId;
            if (cliKey == "kilo-code") return expectedSessions.kiloCodeSessionId;
            return expectedSessions.claudeCodeSessionId;
        };

        static char const* const kRequiredClis[] = {"hermes", "kilo-code", "claude-code"};
        for (char const* cliKey : kRequiredClis)
        {
            std::string const& expectedSession = expectedSessionFor(cliKey);
            bool applied = false;
            for (auto const& application : status.applications)
            {
                if (application.cliKey == cliKey &&
                    application.projectId == snapshot->projectId &&
                    application.approvedEpoch == snapshot->approvedEpoch &&
                    application.contextDigest == snapshot->contextDigest &&
                    application.state == "APPLIED" &&
                    (expectedSession.empty() || application.sessionId == expectedSession))
                {
                    applied = true;
                    break;
                }
            }
            if (!applied) status.missingOrStaleClis.push_back(cliKey);
        }

        status.allApplied = status.snapshotFound && status.snapshotValid &&
                            status.completeCoverage && status.missingOrStaleClis.empty();

        if (status.allApplied)
        {
            status.reasonEn = "All three CLIs applied context snapshot '" + snapshot->snapshotId + "'.";
        }
        else
        {
            std::string reason = "Synchronization barrier not satisfied for context snapshot '" +
                                 snapshot->snapshotId + "'";
            bool first = true;
            auto append = [&](std::string const& detail) {
                reason += first ? ": " : "; ";
                reason += detail;
                first = false;
            };
            if (!status.snapshotValid)
                append("snapshot state '" + snapshot->state +
                       "' is not one of FROZEN, DELIVERED or APPLIED");
            if (!status.completeCoverage)
                append("coverage is '" + snapshot->coverageResult + "', not COMPLETE");
            if (!status.missingOrStaleClis.empty())
            {
                std::string keys;
                for (auto const& key : status.missingOrStaleClis)
                {
                    std::string const& expected = expectedSessionFor(key);
                    keys += (keys.empty() ? "" : ", ") + key;
                    if (!expected.empty()) keys += " (expected session " + expected + ")";
                }
                append("no APPLIED application for: " + keys);
            }
            status.reasonEn = reason + ".";
        }
        return status;
    }

    bool Storage::AllThreeContextApplied(
        std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest)
    {
        return AllThreeContextApplied(
            projectId, approvedEpoch, contextDigest, ContextSessionExpectation{});
    }

    bool Storage::AllThreeContextApplied(
        std::string const& projectId, std::uint64_t approvedEpoch, std::string const& contextDigest,
        ContextSessionExpectation const& expectedSessions)
    {
        return QueryContextBarrier(projectId, approvedEpoch, contextDigest, expectedSessions).allApplied;
    }

    // ------------------------------------------------------------------
    // Nonce-bound plan application evidence
    // ------------------------------------------------------------------

    PlanApplicationNonceRecord Storage::CreateApplicationNonce(
        PlanApplicationNonceRecord const& nonce)
    {
        if (nonce.nonce.empty() || nonce.barrierId.empty() || nonce.projectId.empty() ||
            nonce.cliKey.empty() || nonce.sessionId.empty() || nonce.state.empty())
            throw std::runtime_error(
                "Invalid PlanApplicationNonceRecord: nonce, barrier, project, CLI, session and state are required");

        std::lock_guard lock(mutex_);
        // Admission before any statement is prepared (AGENTS.md §11).
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            // Only the newest challenge for one (barrier, CLI, session) stays usable.
            {
                Statement expire(db_,
                    "UPDATE plan_application_nonces SET state='EXPIRED', "
                    "consumed_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                    "WHERE barrier_id=?1 AND cli_key=?2 AND session_id=?3 AND state='ISSUED';");
                Bind(expire.value, 1, nonce.barrierId);
                Bind(expire.value, 2, nonce.cliKey);
                Bind(expire.value, 3, nonce.sessionId);
                Check(sqlite3_step(expire.value), db_);
            }

            Statement q(db_,
                "INSERT INTO plan_application_nonces(nonce, barrier_id, project_id, request_id, cli_key, "
                "session_id, approved_epoch, graph_revision, plan_digest, context_digest, snapshot_digest, "
                "state, consumed_receipt_id, issued_at_utc, consumed_at_utc) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,"
                "CASE WHEN ?14='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?14 END,?15);");
            Bind(q.value, 1, nonce.nonce);
            Bind(q.value, 2, nonce.barrierId);
            Bind(q.value, 3, nonce.projectId);
            Bind(q.value, 4, nonce.requestId);
            Bind(q.value, 5, nonce.cliKey);
            Bind(q.value, 6, nonce.sessionId);
            sqlite3_bind_int64(q.value, 7, static_cast<sqlite3_int64>(nonce.approvedEpoch));
            sqlite3_bind_int64(q.value, 8, static_cast<sqlite3_int64>(nonce.graphRevision));
            Bind(q.value, 9, nonce.planDigest);
            Bind(q.value, 10, nonce.contextDigest);
            Bind(q.value, 11, nonce.snapshotDigest);
            Bind(q.value, 12, nonce.state);
            Bind(q.value, 13, nonce.consumedReceiptId);
            Bind(q.value, 14, nonce.issuedAtUtc);
            Bind(q.value, 15, nonce.consumedAtUtc);

            int const rc = sqlite3_step(q.value);
            if (rc == kSqliteConstraint)
            {
                bool nonceExists = false;
                {
                    Statement probe(db_, "SELECT 1 FROM plan_application_nonces WHERE nonce=?1;");
                    Bind(probe.value, 1, nonce.nonce);
                    nonceExists = sqlite3_step(probe.value) == SQLITE_ROW;
                }
                if (nonceExists)
                    throw std::runtime_error(
                        "An application nonce with value '" + nonce.nonce + "' already exists; nothing was recorded.");
                bool projectExists = false;
                {
                    Statement probe(db_, "SELECT 1 FROM projects WHERE id=?1;");
                    Bind(probe.value, 1, nonce.projectId);
                    projectExists = sqlite3_step(probe.value) == SQLITE_ROW;
                }
                if (!projectExists)
                    throw std::runtime_error(
                        "Application nonce project '" + nonce.projectId +
                        "' does not exist, so the nonce was not recorded.");
                throw std::runtime_error(
                    "The application nonce conflicted with an existing record; nothing was recorded.");
            }
            Check(rc, db_);

            Statement read(db_, (std::string("SELECT ") + kApplicationNonceColumns +
                                 " FROM plan_application_nonces WHERE nonce=?1;").c_str());
            Bind(read.value, 1, nonce.nonce);
            if (sqlite3_step(read.value) != SQLITE_ROW)
                throw std::runtime_error("The application nonce could not be read back after it was recorded.");
            PlanApplicationNonceRecord const stored = ReadApplicationNonceRow(read.value);
            Exec("COMMIT;");
            return stored;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::optional<PlanApplicationNonceRecord> Storage::LoadApplicationNonce(
        std::string const& nonce)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, (std::string("SELECT ") + kApplicationNonceColumns +
                          " FROM plan_application_nonces WHERE nonce=?1;").c_str());
        Bind(q.value, 1, nonce);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadApplicationNonceRow(q.value);
    }

    PlanApplicationEvidenceResult Storage::RecordPlanApplicationEvidence(
        PlanApplicationNonceRecord const& expected,
        PlanApplicationReceiptRecord const& receipt)
    {
        if (expected.nonce.empty() || receipt.receiptId.empty() ||
            receipt.receiptState.empty() || receipt.evidenceDigest.empty())
            throw std::runtime_error(
                "Invalid plan application evidence: nonce, receipt id, state and evidence digest are required");

        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            PlanApplicationEvidenceResult out;

            PlanApplicationNonceRecord nonce;
            {
                Statement q(db_, (std::string("SELECT ") + kApplicationNonceColumns +
                                  " FROM plan_application_nonces WHERE nonce=?1;").c_str());
                Bind(q.value, 1, expected.nonce);
                if (sqlite3_step(q.value) != SQLITE_ROW)
                {
                    Exec("COMMIT;");
                    out.errorCode = "NONCE_UNKNOWN";
                    out.reasonEn = "No application nonce with this value exists; the evidence is not accepted.";
                    return out;
                }
                nonce = ReadApplicationNonceRow(q.value);
            }
            out.nonce = nonce;

            if (nonce.state == "EXPIRED")
            {
                Exec("COMMIT;");
                out.errorCode = "NONCE_EXPIRED";
                out.reasonEn = "The application nonce has expired; the evidence is not accepted.";
                return out;
            }
            if (nonce.state == "CONSUMED")
            {
                out.ok = true;
                out.replayed = true;
                if (!nonce.consumedReceiptId.empty())
                {
                    Statement q(db_, (std::string("SELECT ") + kApplicationReceiptColumns +
                                      " FROM plan_application_receipts WHERE receipt_id=?1;").c_str());
                    Bind(q.value, 1, nonce.consumedReceiptId);
                    if (sqlite3_step(q.value) == SQLITE_ROW)
                        out.receipt = ReadApplicationReceiptRow(q.value);
                }
                out.reasonEn = "The application nonce was already consumed; the original receipt is linked.";
                Exec("COMMIT;");
                return out;
            }

            // ISSUED: every bound field must match the barrier baseline the
            // caller holds. A mismatch is recorded and burns the nonce so it
            // cannot be retried across fields.
            std::string mismatch;
            if (nonce.barrierId != expected.barrierId) mismatch = "barrierId";
            else if (nonce.projectId != expected.projectId) mismatch = "projectId";
            else if (nonce.requestId != expected.requestId) mismatch = "requestId";
            else if (nonce.cliKey != expected.cliKey) mismatch = "cliKey";
            else if (nonce.sessionId != expected.sessionId) mismatch = "sessionId";
            else if (nonce.approvedEpoch != expected.approvedEpoch) mismatch = "approvedEpoch";
            else if (nonce.graphRevision != expected.graphRevision) mismatch = "graphRevision";
            else if (nonce.planDigest != expected.planDigest) mismatch = "planDigest";
            else if (nonce.contextDigest != expected.contextDigest) mismatch = "contextDigest";
            else if (nonce.snapshotDigest != expected.snapshotDigest) mismatch = "snapshotDigest";

            auto insertReceipt = [&](PlanApplicationReceiptRecord const& r) {
                Statement q(db_,
                    "INSERT INTO plan_application_receipts(receipt_id, barrier_id, project_id, request_id, "
                    "cli_key, session_id, approved_epoch, graph_revision, plan_digest, context_digest, "
                    "snapshot_digest, nonce, receipt_state, observation_method, evidence_digest, "
                    "failure_reason_en, applied_at_utc, created_at_utc) "
                    "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,"
                    "CASE WHEN ?18='' THEN strftime('%Y-%m-%dT%H:%M:%fZ','now') ELSE ?18 END);");
                Bind(q.value, 1, r.receiptId);
                Bind(q.value, 2, r.barrierId);
                Bind(q.value, 3, r.projectId);
                Bind(q.value, 4, r.requestId);
                Bind(q.value, 5, r.cliKey);
                Bind(q.value, 6, r.sessionId);
                sqlite3_bind_int64(q.value, 7, static_cast<sqlite3_int64>(r.approvedEpoch));
                sqlite3_bind_int64(q.value, 8, static_cast<sqlite3_int64>(r.graphRevision));
                Bind(q.value, 9, r.planDigest);
                Bind(q.value, 10, r.contextDigest);
                Bind(q.value, 11, r.snapshotDigest);
                Bind(q.value, 12, r.nonce);
                Bind(q.value, 13, r.receiptState);
                Bind(q.value, 14, r.observationMethod);
                Bind(q.value, 15, r.evidenceDigest);
                Bind(q.value, 16, r.failureReasonEn);
                Bind(q.value, 17, r.appliedAtUtc);
                Bind(q.value, 18, r.createdAtUtc);
                Check(sqlite3_step(q.value), db_);
            };

            auto consumeNonce = [&](std::string const& receiptId) {
                Statement q(db_,
                    "UPDATE plan_application_nonces SET state='CONSUMED', consumed_receipt_id=?2, "
                    "consumed_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                    "WHERE nonce=?1 AND state='ISSUED';");
                Bind(q.value, 1, nonce.nonce);
                Bind(q.value, 2, receiptId);
                Check(sqlite3_step(q.value), db_);
                if (sqlite3_changes(db_) != 1)
                    throw std::runtime_error(
                        "The application nonce was not consumed exactly once; the transaction is refused.");
            };

            if (!mismatch.empty())
            {
                // The receipt is an owning record of the nonce's real identity.
                // The mismatched presentation is described in the failure
                // reason; it does not get to define the recorded identity.
                PlanApplicationReceiptRecord blocked;
                blocked.receiptId = receipt.receiptId;
                blocked.barrierId = nonce.barrierId;
                blocked.projectId = nonce.projectId;
                blocked.requestId = nonce.requestId;
                blocked.cliKey = nonce.cliKey;
                blocked.sessionId = nonce.sessionId;
                blocked.approvedEpoch = nonce.approvedEpoch;
                blocked.graphRevision = nonce.graphRevision;
                blocked.planDigest = nonce.planDigest;
                blocked.contextDigest = nonce.contextDigest;
                blocked.snapshotDigest = nonce.snapshotDigest;
                blocked.nonce = nonce.nonce;
                blocked.observationMethod = receipt.observationMethod;
                blocked.evidenceDigest = receipt.evidenceDigest;
                blocked.appliedAtUtc = receipt.appliedAtUtc;
                blocked.createdAtUtc = receipt.createdAtUtc;
                blocked.receiptState = "BLOCKED";
                blocked.failureReasonEn =
                    "The application nonce does not match the barrier baseline field '" + mismatch + "'.";
                insertReceipt(blocked);
                consumeNonce(blocked.receiptId);
                out.errorCode = "NONCE_MISMATCH";
                out.reasonEn = blocked.failureReasonEn;
                out.receipt = blocked;
                Exec("COMMIT;");
                return out;
            }

            // A receipt may not name a different object than the nonce it answers:
            // that is the cross-project / cross-session write this path refuses.
            if (receipt.barrierId != nonce.barrierId || receipt.projectId != nonce.projectId ||
                receipt.cliKey != nonce.cliKey || receipt.sessionId != nonce.sessionId)
                throw std::runtime_error(
                    "Plan application receipt identity does not match its nonce; nothing was recorded.");

            // Idempotency: an APPLIED receipt is unique per (barrier, CLI, session);
            // other states are idempotent only for identical evidence.
            std::optional<PlanApplicationReceiptRecord> existing;
            {
                Statement q(db_, (std::string("SELECT ") + kApplicationReceiptColumns +
                    " FROM plan_application_receipts WHERE barrier_id=?1 AND cli_key=?2 AND session_id=?3 "
                    "AND receipt_state=?4 AND (?4='APPLIED' OR evidence_digest=?5) "
                    "ORDER BY created_at_utc ASC, receipt_id ASC LIMIT 1;").c_str());
                Bind(q.value, 1, receipt.barrierId);
                Bind(q.value, 2, receipt.cliKey);
                Bind(q.value, 3, receipt.sessionId);
                Bind(q.value, 4, receipt.receiptState);
                Bind(q.value, 5, receipt.evidenceDigest);
                if (sqlite3_step(q.value) == SQLITE_ROW)
                    existing = ReadApplicationReceiptRow(q.value);
            }
            if (existing)
            {
                consumeNonce(existing->receiptId);
                out.ok = true;
                out.duplicate = true;
                out.nonceAccepted = true;
                out.receipt = existing;
                Exec("COMMIT;");
                return out;
            }

            insertReceipt(receipt);
            consumeNonce(receipt.receiptId);
            out.ok = true;
            out.nonceAccepted = true;
            out.receipt = receipt;
            Exec("COMMIT;");
            return out;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::vector<PlanApplicationReceiptRecord> Storage::LoadPlanApplicationReceipts(
        std::string const& barrierId)
    {
        std::lock_guard lock(mutex_);
        std::vector<PlanApplicationReceiptRecord> out;
        Statement q(db_, (std::string("SELECT ") + kApplicationReceiptColumns +
                          " FROM plan_application_receipts WHERE barrier_id=?1 "
                          "ORDER BY created_at_utc ASC, receipt_id ASC;").c_str());
        Bind(q.value, 1, barrierId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            out.push_back(ReadApplicationReceiptRow(q.value));
        Check(rc, db_);
        return out;
    }

    // ----------------------------------------------------------------------
    // UXE-03 durable diff-content metadata and references.
    //
    // These entry points follow AGENTS.md section 11: every mutation admits
    // through AdmitWrite_locked before preparing a statement, owns one
    // BEGIN IMMEDIATE, and establishes the physical transaction state after a
    // failure with RollbackAfterFailure_locked instead of assuming a rollback.
    // ----------------------------------------------------------------------
    namespace
    {
        std::string DiffColumnText(sqlite3_stmt* statement, int column)
        {
            auto const* ptr = sqlite3_column_text(statement, column);
            int const length = sqlite3_column_bytes(statement, column);
            if (!ptr || length <= 0) return {};
            return { reinterpret_cast<char const*>(ptr), static_cast<std::size_t>(length) };
        }

        char const* const kDiffBlobColumns =
            "project_id,content_hash,stored_path,plaintext_size,stored_size,compression,encryption,"
            "created_at_utc,last_verified_at_utc";

        Storage::DiffContentBlobRecord ReadDiffBlobRow(sqlite3_stmt* s)
        {
            Storage::DiffContentBlobRecord r;
            r.projectId = DiffColumnText(s, 0);
            r.contentHash = DiffColumnText(s, 1);
            r.storedPath = DiffColumnText(s, 2);
            r.plaintextSize = static_cast<std::uint64_t>(sqlite3_column_int64(s, 3));
            r.storedSize = static_cast<std::uint64_t>(sqlite3_column_int64(s, 4));
            r.compression = DiffColumnText(s, 5);
            r.encryption = DiffColumnText(s, 6);
            r.createdAtUtc = DiffColumnText(s, 7);
            r.lastVerifiedAtUtc = DiffColumnText(s, 8);
            return r;
        }

        char const* const kDiffReferenceColumns =
            "ref_id,publication_id,project_id,task_id,attempt_id,cli_id,relative_path,file_identity,"
            "revision,role,content_hash,content_size,retention_class,state,limitation_en,expires_at_utc,"
            "protected,created_at_utc,updated_at_utc";

        Storage::DiffContentReferenceRecord ReadDiffReferenceRow(sqlite3_stmt* s)
        {
            Storage::DiffContentReferenceRecord r;
            r.refId = DiffColumnText(s, 0);
            r.publicationId = DiffColumnText(s, 1);
            r.projectId = DiffColumnText(s, 2);
            r.taskId = DiffColumnText(s, 3);
            r.attemptId = DiffColumnText(s, 4);
            r.cliId = DiffColumnText(s, 5);
            r.relativePath = DiffColumnText(s, 6);
            r.fileIdentity = DiffColumnText(s, 7);
            r.revision = DiffColumnText(s, 8);
            r.role = DiffColumnText(s, 9);
            r.contentHash = DiffColumnText(s, 10);
            r.contentSize = static_cast<std::uint64_t>(sqlite3_column_int64(s, 11));
            r.retentionClass = DiffColumnText(s, 12);
            r.state = DiffColumnText(s, 13);
            r.limitationEn = DiffColumnText(s, 14);
            r.expiresAtUtc = DiffColumnText(s, 15);
            r.protectedContent = sqlite3_column_int(s, 16) != 0;
            r.createdAtUtc = DiffColumnText(s, 17);
            r.updatedAtUtc = DiffColumnText(s, 18);
            return r;
        }

        char const* const kDiffCaptureColumns =
            "operation_id,publication_id,project_id,state,reason_en,created_at_utc,updated_at_utc";

        Storage::DiffContentCaptureRecord ReadDiffCaptureRow(sqlite3_stmt* s)
        {
            Storage::DiffContentCaptureRecord r;
            r.operationId = DiffColumnText(s, 0);
            r.publicationId = DiffColumnText(s, 1);
            r.projectId = DiffColumnText(s, 2);
            r.state = DiffColumnText(s, 3);
            r.reasonEn = DiffColumnText(s, 4);
            r.createdAtUtc = DiffColumnText(s, 5);
            r.updatedAtUtc = DiffColumnText(s, 6);
            return r;
        }
    }

    void Storage::RecoverDiffContentCaptures()
    {
        std::lock_guard lock(mutex_);
        BeginRecoveryTransaction_locked();
        try
        {
            // A PENDING capture at open cannot still be running: the process that
            // owned it is gone. It is marked UNKNOWN rather than COMMITTED because
            // the commit transaction is the only proof that all references exist,
            // and it never ran. A retry with the same operation identity is safe
            // because blobs are content-addressed and references are immutable.
            Statement q(db_, "UPDATE diff_content_capture_ops SET state='UNKNOWN',"
                             "reason_en='The process ended before this capture committed; content may be partially stored. "
                             "Retry the capture with the same operation identity to reuse verified bytes.',"
                             "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE state='PENDING';");
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::SetDiffContentPolicy(std::string const& projectId, std::string const& policy)
    {
        if (projectId.empty())
            throw std::runtime_error("A project identity is required to store a diff-content policy.");
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "INSERT INTO diff_content_policies(project_id,policy,updated_at_utc) VALUES(?1,?2,"
                             "strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                             "ON CONFLICT(project_id) DO UPDATE SET policy=excluded.policy,updated_at_utc=excluded.updated_at_utc;");
            Bind(q.value, 1, projectId);
            Bind(q.value, 2, policy);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::string Storage::DiffContentPolicy(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT policy FROM diff_content_policies WHERE project_id=?1;");
        Bind(q.value, 1, projectId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return {};
        Check(rc, db_);
        return Text(q.value, 0);
    }

    Storage::DiffContentCaptureRecord Storage::BeginDiffContentCapture(
        std::string const& operationId,
        std::string const& publicationId,
        std::string const& projectId)
    {
        if (operationId.empty() || publicationId.empty() || projectId.empty())
            throw std::runtime_error(
                "A diff-content capture needs an operation identity, a publication identity and a project identity.");
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            {
                Statement q(db_, "INSERT INTO diff_content_capture_ops(operation_id,publication_id,project_id,state) "
                                 "VALUES(?1,?2,?3,'PENDING') ON CONFLICT(operation_id) DO NOTHING;");
                Bind(q.value, 1, operationId);
                Bind(q.value, 2, publicationId);
                Bind(q.value, 3, projectId);
                Check(sqlite3_step(q.value), db_);
            }
            DiffContentCaptureRecord record;
            {
                Statement q(db_, (std::string("SELECT ") + kDiffCaptureColumns +
                                  " FROM diff_content_capture_ops WHERE operation_id=?1;").c_str());
                Bind(q.value, 1, operationId);
                int const rc = sqlite3_step(q.value);
                Check(rc, db_);
                record = ReadDiffCaptureRow(q.value);
            }
            if (record.publicationId != publicationId || record.projectId != projectId)
                throw DiffContentConflict(
                    "That operation identity is already bound to a different publication or project, so it cannot "
                    "be reused. Nothing was changed.");
            Exec("COMMIT;");
            return record;
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::CommitDiffContentCapture(
        std::string const& operationId,
        std::vector<DiffContentBlobRecord> const& blobs,
        std::vector<DiffContentReferenceRecord> const& references)
    {
        if (operationId.empty())
            throw std::runtime_error("A capture commit needs an operation identity.");
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            bool alreadyCommitted = false;
            std::string failedReason;
            {
                Statement q(db_, "SELECT state,reason_en FROM diff_content_capture_ops WHERE operation_id=?1;");
                Bind(q.value, 1, operationId);
                int const rc = sqlite3_step(q.value);
                if (rc == SQLITE_DONE)
                    throw std::runtime_error(
                        "No capture intent was recorded for this operation, so references cannot be committed.");
                Check(rc, db_);
                std::string const state = Text(q.value, 0);
                alreadyCommitted = state == "COMMITTED";
                if (state == "FAILED") failedReason = Text(q.value, 1);
            }
            if (!failedReason.empty())
            {
                throw DiffContentConflict(failedReason);
            }
            if (alreadyCommitted)
            {
                // Idempotent replay: the references are already durable. The read
                // statement above is finalized before the COMMIT, which would
                // otherwise be refused while a statement is still in progress.
                Exec("COMMIT;");
                return;
            }

            for (auto const& blob : blobs)
            {
                if (blob.projectId.empty() || blob.contentHash.empty() || blob.storedPath.empty())
                    throw std::runtime_error("A diff-content blob record is incomplete.");
                Statement q(db_, "INSERT INTO diff_content_blobs(project_id,content_hash,stored_path,plaintext_size,"
                                 "stored_size,compression,encryption,last_verified_at_utc) VALUES(?1,?2,?3,?4,?5,?6,?7,?8) "
                                 "ON CONFLICT(project_id,content_hash) DO UPDATE SET stored_path=excluded.stored_path,"
                                 "plaintext_size=excluded.plaintext_size,stored_size=excluded.stored_size,"
                                 "compression=excluded.compression,encryption=excluded.encryption,"
                                 "last_verified_at_utc=excluded.last_verified_at_utc;");
                Bind(q.value, 1, blob.projectId);
                Bind(q.value, 2, blob.contentHash);
                Bind(q.value, 3, blob.storedPath);
                sqlite3_bind_int64(q.value, 4, static_cast<sqlite3_int64>(blob.plaintextSize));
                sqlite3_bind_int64(q.value, 5, static_cast<sqlite3_int64>(blob.storedSize));
                Bind(q.value, 6, blob.compression);
                Bind(q.value, 7, blob.encryption);
                Bind(q.value, 8, blob.lastVerifiedAtUtc);
                Check(sqlite3_step(q.value), db_);
            }

            for (auto const& ref : references)
            {
                if (ref.refId.empty() || ref.publicationId.empty() || ref.projectId.empty() ||
                    ref.role.empty() || ref.retentionClass.empty() || ref.state.empty())
                    throw std::runtime_error("A diff-content reference record is incomplete.");

                // Immutability: an existing identity must describe exactly the same
                // content. A different project owner or a different hash is a conflict,
                // not an update, so the whole commit is refused.
                {
                    Statement q(db_, "SELECT project_id,content_hash FROM diff_content_refs "
                                     "WHERE publication_id=?1 AND relative_path=?2 AND role=?3;");
                    Bind(q.value, 1, ref.publicationId);
                    Bind(q.value, 2, ref.relativePath);
                    Bind(q.value, 3, ref.role);
                    int const rc = sqlite3_step(q.value);
                    if (rc == SQLITE_ROW)
                    {
                        std::string const owner = Text(q.value, 0);
                        std::string const hash = Text(q.value, 1);
                        if (owner != ref.projectId || hash != ref.contentHash)
                            throw DiffContentConflict(
                                "A reference for this publication, path and role already exists with different "
                                "content or a different project owner. Diff-content references are immutable; "
                                "nothing was changed.");
                        continue;
                    }
                    Check(rc, db_);
                }

                Statement q(db_, "INSERT INTO diff_content_refs(ref_id,publication_id,project_id,task_id,attempt_id,"
                                 "cli_id,relative_path,file_identity,revision,role,content_hash,content_size,"
                                 "retention_class,state,limitation_en,expires_at_utc,protected,created_at_utc,updated_at_utc) "
                                 "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,"
                                 "strftime('%Y-%m-%dT%H:%M:%fZ','now'),strftime('%Y-%m-%dT%H:%M:%fZ','now'));");
                Bind(q.value, 1, ref.refId);
                Bind(q.value, 2, ref.publicationId);
                Bind(q.value, 3, ref.projectId);
                Bind(q.value, 4, ref.taskId);
                Bind(q.value, 5, ref.attemptId);
                Bind(q.value, 6, ref.cliId);
                Bind(q.value, 7, ref.relativePath);
                Bind(q.value, 8, ref.fileIdentity);
                Bind(q.value, 9, ref.revision);
                Bind(q.value, 10, ref.role);
                Bind(q.value, 11, ref.contentHash);
                sqlite3_bind_int64(q.value, 12, static_cast<sqlite3_int64>(ref.contentSize));
                Bind(q.value, 13, ref.retentionClass);
                Bind(q.value, 14, ref.state);
                Bind(q.value, 15, ref.limitationEn);
                Bind(q.value, 16, ref.expiresAtUtc);
                sqlite3_bind_int(q.value, 17, ref.protectedContent ? 1 : 0);
                Check(sqlite3_step(q.value), db_);
            }

            {
                Statement q(db_, "UPDATE diff_content_capture_ops SET state='COMMITTED',reason_en='',"
                                 "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE operation_id=?1;");
                Bind(q.value, 1, operationId);
                Check(sqlite3_step(q.value), db_);
            }
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::FailDiffContentCapture(std::string const& operationId, std::string const& reasonEn)
    {
        if (operationId.empty()) return;
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "UPDATE diff_content_capture_ops SET state='FAILED',reason_en=?2,"
                             "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') "
                             "WHERE operation_id=?1 AND state!='COMMITTED';");
            Bind(q.value, 1, operationId);
            Bind(q.value, 2, reasonEn);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::optional<Storage::DiffContentCaptureRecord> Storage::GetDiffContentCapture(
        std::string const& operationId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, (std::string("SELECT ") + kDiffCaptureColumns +
                          " FROM diff_content_capture_ops WHERE operation_id=?1;").c_str());
        Bind(q.value, 1, operationId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadDiffCaptureRow(q.value);
    }

    std::optional<Storage::DiffContentBlobRecord> Storage::GetDiffContentBlob(
        std::string const& projectId, std::string const& contentHash)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, (std::string("SELECT ") + kDiffBlobColumns +
                          " FROM diff_content_blobs WHERE project_id=?1 AND content_hash=?2;").c_str());
        Bind(q.value, 1, projectId);
        Bind(q.value, 2, contentHash);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadDiffBlobRow(q.value);
    }

    std::vector<Storage::DiffContentBlobRecord> Storage::LoadDiffContentBlobs(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        std::vector<DiffContentBlobRecord> out;
        Statement q(db_, (std::string("SELECT ") + kDiffBlobColumns +
                          " FROM diff_content_blobs WHERE project_id=?1 ORDER BY created_at_utc,content_hash;").c_str());
        Bind(q.value, 1, projectId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW) out.push_back(ReadDiffBlobRow(q.value));
        Check(rc, db_);
        return out;
    }

    std::optional<Storage::DiffContentReferenceRecord> Storage::GetDiffContentReference(
        std::string const& refId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, (std::string("SELECT ") + kDiffReferenceColumns +
                          " FROM diff_content_refs WHERE ref_id=?1;").c_str());
        Bind(q.value, 1, refId);
        int const rc = sqlite3_step(q.value);
        if (rc == SQLITE_DONE) return std::nullopt;
        Check(rc, db_);
        return ReadDiffReferenceRow(q.value);
    }

    std::vector<Storage::DiffContentReferenceRecord> Storage::LoadDiffContentReferences(
        std::string const& projectId, std::string const& publicationId)
    {
        std::lock_guard lock(mutex_);
        std::vector<DiffContentReferenceRecord> out;
        Statement q(db_, publicationId.empty()
            ? (std::string("SELECT ") + kDiffReferenceColumns +
               " FROM diff_content_refs WHERE project_id=?1 ORDER BY created_at_utc,publication_id,relative_path,role;").c_str()
            : (std::string("SELECT ") + kDiffReferenceColumns +
               " FROM diff_content_refs WHERE project_id=?1 AND publication_id=?2 "
               "ORDER BY created_at_utc,relative_path,role;").c_str());
        Bind(q.value, 1, projectId);
        if (!publicationId.empty()) Bind(q.value, 2, publicationId);
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW) out.push_back(ReadDiffReferenceRow(q.value));
        Check(rc, db_);
        return out;
    }

    void Storage::UpdateDiffContentReferenceState(std::string const& refId, std::string const& state,
                                                  std::string const& limitationEn)
    {
        if (refId.empty()) return;
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "UPDATE diff_content_refs SET state=?2,limitation_en=?3,"
                             "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE ref_id=?1;");
            Bind(q.value, 1, refId);
            Bind(q.value, 2, state);
            Bind(q.value, 3, limitationEn);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::SetDiffContentReferenceProtection(std::string const& refId, bool protectedContent)
    {
        if (refId.empty()) return;
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "UPDATE diff_content_refs SET protected=?2,"
                             "updated_at_utc=strftime('%Y-%m-%dT%H:%M:%fZ','now') WHERE ref_id=?1;");
            Bind(q.value, 1, refId);
            sqlite3_bind_int(q.value, 2, protectedContent ? 1 : 0);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    void Storage::MarkDiffContentBlobVerified(std::string const& projectId, std::string const& contentHash,
                                              std::string const& atUtc)
    {
        if (projectId.empty() || contentHash.empty()) return;
        std::lock_guard lock(mutex_);
        AdmitWrite_locked();
        Exec("BEGIN IMMEDIATE;");
        try
        {
            Statement q(db_, "UPDATE diff_content_blobs SET last_verified_at_utc=?3 "
                             "WHERE project_id=?1 AND content_hash=?2;");
            Bind(q.value, 1, projectId);
            Bind(q.value, 2, contentHash);
            Bind(q.value, 3, atUtc);
            Check(sqlite3_step(q.value), db_);
            Exec("COMMIT;");
        }
        catch (...)
        {
            RollbackAfterFailure_locked();
            throw;
        }
    }

    std::uint64_t Storage::DiffContentProjectBytes(std::string const& projectId)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT COALESCE(SUM(plaintext_size),0) FROM diff_content_blobs WHERE project_id=?1;");
        Bind(q.value, 1, projectId);
        Check(sqlite3_step(q.value), db_);
        return static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
    }

    std::uint64_t Storage::DiffContentGlobalBytes()
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT COALESCE(SUM(plaintext_size),0) FROM diff_content_blobs;");
        Check(sqlite3_step(q.value), db_);
        return static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 0));
    }

    int Storage::DiffContentBlobReferenceCount(std::string const& projectId, std::string const& contentHash)
    {
        std::lock_guard lock(mutex_);
        Statement q(db_, "SELECT COUNT(*) FROM diff_content_refs WHERE project_id=?1 AND content_hash=?2;");
        Bind(q.value, 1, projectId);
        Bind(q.value, 2, contentHash);
        Check(sqlite3_step(q.value), db_);
        return sqlite3_column_int(q.value, 0);
    }

    Storage::DiffContentReclaimOutcome Storage::ReclaimDiffContent(std::string const& projectId, bool dryRun)
    {
        std::lock_guard lock(mutex_);
        DiffContentReclaimOutcome outcome;
        outcome.dryRun = dryRun;

        std::string nowUtc;
        {
            Statement q(db_, "SELECT strftime('%Y-%m-%dT%H:%M:%fZ','now');");
            Check(sqlite3_step(q.value), db_);
            nowUtc = Text(q.value, 0);
        }

        // Eligibility is one rule, used identically by the listing and by the
        // per-object re-check that precedes a durable removal intent:
        //   - no reference is protected, unexpired, or attached to a publication
        //     whose journal is not terminal (active publication / unresolved recovery);
        //   - the blob has references that all became reclaimable, or it has no
        //     reference at all AND a durable scan recorded THIS OBJECT unreferenced at
        //     least seven days ago, so a capture that is still writing cannot be
        //     mistaken for garbage. Creation time is deliberately not usable here: an
        //     old unreferenced blob may be exactly the result of an interrupted capture.
        //
        // The grace test is deliberately not in this SQL. unreferenced_blob_grace is
        // keyed by path_key and holds one object's clock, while CommitDiffContent can
        // update stored_path for an unchanged (project, content_hash); matching the
        // clock by owner would let the previous path's observation authorize removal
        // of a different object. Grace is therefore tested against the blob's own path
        // by GraceElapsedForBlob below, for the listing and the recheck alike.
        char const* const kNoLiveReference =
            " NOT EXISTS (SELECT 1 FROM diff_content_refs r WHERE r.project_id=b.project_id AND r.content_hash=b.content_hash AND ("
            "  r.protected=1 OR r.expires_at_utc='' OR r.expires_at_utc > ?3 OR EXISTS("
            "   SELECT 1 FROM publication_journals p WHERE p.publication_id=r.publication_id "
            "   AND p.state NOT IN ('PUBLISHED','ROLLED_BACK','CONFLICT_DETECTED'))))";

        // Whether the durable unreferenced clock for exactly this path has elapsed.
        // An unreadable or absent clock is not elapsed: unknown never authorizes removal.
        auto GraceElapsedForBlob = [this](std::string const& storedPath) -> bool
        {
            auto const key = CleanupPathKey(storedPath);
            if (key.empty()) return false;
            Statement g(db_, "SELECT (julianday('now') - julianday(first_unreferenced_at)) >= 7, "
                             "volume_serial, file_index FROM unreferenced_blob_grace WHERE path_key=?1;");
            Bind(g.value, 1, key);
            int const rc = sqlite3_step(g.value);
            if (rc != SQLITE_ROW)
            {
                Check(rc, db_);
                return false;
            }
            if (sqlite3_column_int(g.value, 0) == 0) return false;
            StagedObjectIdentity recorded;
            recorded.volumeSerial = static_cast<unsigned long>(sqlite3_column_int64(g.value, 1));
            recorded.fileIndex = static_cast<unsigned long long>(sqlite3_column_int64(g.value, 2));
            recorded.valid = recorded.volumeSerial != 0 || recorded.fileIndex != 0;

            // The clock authorizes removal only of the object it observed. If the
            // path is now absent, only dangling metadata is left to retire. If bytes
            // are present, their identity must match the recorded one: a grace row
            // written while the path was absent has no identity, and a path that now
            // names a different object is not the one a scan found unreferenced.
            std::string presenceReason;
            auto const presence = ObserveStagedPresence(storedPath, &presenceReason);
            if (presence == StagedPresence::Absent) return true;
            if (presence != StagedPresence::Present) return false;
            if (!recorded.valid) return false;
            auto const current = CaptureStagedObjectIdentity(storedPath);
            return current.valid && !(current != recorded);
        };

        struct Candidate
        {
            std::string projectId;
            std::string contentHash;
            std::string storedPath;
            std::uint64_t storedSize{0};
        };
        std::vector<Candidate> candidates;
        {
            std::string sql = std::string("SELECT b.project_id,b.content_hash,b.stored_path,b.stored_size,"
                                          " EXISTS (SELECT 1 FROM diff_content_refs any_ref "
                                          "WHERE any_ref.project_id=b.project_id AND any_ref.content_hash=b.content_hash) "
                                          "FROM diff_content_blobs b WHERE (?1='' OR b.project_id=?1) AND") + kNoLiveReference +
                              " ORDER BY b.created_at_utc,b.project_id,b.content_hash;";
            Statement q(db_, sql.c_str());
            Bind(q.value, 1, projectId);
            Bind(q.value, 3, nowUtc);
            int rc{};
            while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
            {
                Candidate c;
                c.projectId = Text(q.value, 0);
                c.contentHash = Text(q.value, 1);
                c.storedPath = Text(q.value, 2);
                c.storedSize = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 3));
                bool const hasAnyReference = sqlite3_column_int(q.value, 4) != 0;
                // No reference at all: the object needs its own elapsed durable clock.
                if (!hasAnyReference && !GraceElapsedForBlob(c.storedPath))
                {
                    continue;
                }
                // The SQL predicate can see diff-content references, but not the
                // filesystem-equivalent spellings in attachment/draft rows. A path
                // that any protected owner still names is retained, never listed.
                if (CountOtherProtectedReferences_locked(c.storedPath, std::string{}, std::string{}) != 0)
                {
                    continue;
                }
                candidates.push_back(std::move(c));
            }
            Check(rc, db_);
        }
        outcome.examinedBlobs = candidates.size();

        if (dryRun)
        {
            outcome.removedBlobs = candidates.size();
            for (auto const& c : candidates) outcome.removedBytes += c.storedSize;
            outcome.complete = true;
            outcome.reasonEn = "Dry run: no bytes were removed.";
            return outcome;
        }
        if (candidates.empty())
        {
            outcome.complete = true;
            outcome.reasonEn = "No diff-content blob was eligible for reclamation.";
            return outcome;
        }

        for (auto const& cand : candidates)
        {
            bool absent = false;
            bool present = false;
            StagedObjectIdentity identity;

            // PHASE 1 - eligibility and durable intent with NO physical effect.
            BeginRecoveryTransaction_locked();
            try
            {
                bool eligible = false;
                {
                    // The same rule as the listing, re-read now. The path is selected
                    // too: if it moved since the listing, this intent no longer names
                    // the object whose eligibility was established.
                    std::string sql = std::string("SELECT b.stored_path,"
                                                  " EXISTS (SELECT 1 FROM diff_content_refs any_ref "
                                                  "WHERE any_ref.project_id=b.project_id AND any_ref.content_hash=b.content_hash) "
                                                  "FROM diff_content_blobs b WHERE b.project_id=?1 AND b.content_hash=?2 AND")
                                      + kNoLiveReference + ";";
                    Statement q(db_, sql.c_str());
                    Bind(q.value, 1, cand.projectId);
                    Bind(q.value, 2, cand.contentHash);
                    Bind(q.value, 3, nowUtc);
                    int const rc = sqlite3_step(q.value);
                    Check(rc, db_);
                    if (rc == SQLITE_ROW)
                    {
                        bool const hasAnyReference = sqlite3_column_int(q.value, 1) != 0;
                        eligible = Text(q.value, 0) == cand.storedPath &&
                            (hasAnyReference || GraceElapsedForBlob(cand.storedPath));
                    }
                }
                // Immediate pre-effect reference recheck: eligibility read earlier is
                // not authorization, and the SQL predicate cannot compare paths the
                // way the reference owner does.
                if (eligible &&
                    CountOtherProtectedReferences_locked(cand.storedPath, std::string{}, std::string{}) != 0)
                {
                    eligible = false;
                }
                if (eligible)
                {
                    std::string observeReason;
                    StagedPresence const presence = ObserveStagedPresence(cand.storedPath, &observeReason);
                    if (presence == StagedPresence::Absent)
                    {
                        // Confirmed gone: retire the row without a physical effect, so no
                        // removal intent is required for a deletion that does not happen.
                        Statement d(db_, "DELETE FROM diff_content_blobs WHERE project_id=?1 AND content_hash=?2;");
                        Bind(d.value, 1, cand.projectId);
                        Bind(d.value, 2, cand.contentHash);
                        Check(sqlite3_step(d.value), db_);
                        // The grace row describes an object this store no longer owns.
                        Statement gd(db_, "DELETE FROM unreferenced_blob_grace WHERE project_id=?1 AND content_hash=?2;");
                        Bind(gd.value, 1, cand.projectId);
                        Bind(gd.value, 2, cand.contentHash);
                        Check(sqlite3_step(gd.value), db_);
                        absent = true;
                    }
                    else if (presence == StagedPresence::Present)
                    {
                        identity = CaptureStagedObjectIdentity(cand.storedPath);
                        RecordCleanupIntent_locked(cand.projectId, cand.storedPath, "PENDING",
                            "Bounded diff-content retention reclamation.");
                        present = true;
                    }
                    // Unknown: the row and the bytes stay; a later pass can settle it.
                }
                Exec("COMMIT;");
            }
            catch (...)
            {
                RollbackAfterFailure_locked();
                throw;
            }

            if (absent)
            {
                ++outcome.removedBlobs;
                continue;
            }
            if (!present)
            {
                ++outcome.retainedBlobs;
                continue;
            }

            // PHASE 2 - the irreversible step, identity-checked against the object
            // whose eligibility was established.
            std::uint64_t const actualSize = CaptureStagedFileSize(cand.storedPath);
            std::string removeReason;
            bool const removed = RemoveVerifiedManagedFile_locked(cand.storedPath, identity, &removeReason);
            if (!removed)
            {
                ResolveCleanup(cand.projectId, cand.storedPath, "UNCERTAIN",
                    "Diff-content reclamation could not remove the object: " + removeReason);
                ++outcome.retainedBlobs;
                continue;
            }

            AccountManagedRemoval_locked(actualSize, CleanupStorageClass::StagedAttachment);

            // PHASE 3 - record the observed outcome and retire the row.
            BeginRecoveryTransaction_locked();
            try
            {
                {
                    // The statement is finalized before COMMIT: a statement still
                    // alive at COMMIT can make SQLite refuse the commit.
                    Statement d(db_, "DELETE FROM diff_content_blobs WHERE project_id=?1 AND content_hash=?2;");
                    Bind(d.value, 1, cand.projectId);
                    Bind(d.value, 2, cand.contentHash);
                    Check(sqlite3_step(d.value), db_);
                    Statement gd(db_, "DELETE FROM unreferenced_blob_grace WHERE project_id=?1 AND content_hash=?2;");
                    Bind(gd.value, 1, cand.projectId);
                    Bind(gd.value, 2, cand.contentHash);
                    Check(sqlite3_step(gd.value), db_);
                }
                ResolveCleanupIntent_locked(cand.projectId, cand.storedPath, "DELETED",
                    "The diff-content blob was removed after every reference became reclaimable.");
                Exec("COMMIT;");
            }
            catch (...)
            {
                RollbackAfterFailure_locked();
                throw;
            }
            ++outcome.removedBlobs;
            outcome.removedBytes += actualSize;
        }

        outcome.complete = true;
        outcome.reasonEn = "Reclaimed " + std::to_string(outcome.removedBlobs) +
                           " diff-content blob(s); protected and unexpired content was retained.";
        return outcome;
    }

    std::vector<PublicationJournalStorageRecord> Storage::LoadAllPublicationJournals()
    {
        std::lock_guard lock(mutex_);
        std::vector<PublicationJournalStorageRecord> out;
        Statement q(db_,
            "SELECT publication_id, project_id, task_id, attempt_id, fencing_version, state, "
            "journal_directory, payload_json, created_at_utc, updated_at_utc "
            "FROM publication_journals ORDER BY created_at_utc ASC, publication_id ASC;");
        int rc{};
        while ((rc = sqlite3_step(q.value)) == SQLITE_ROW)
        {
            PublicationJournalStorageRecord r;
            r.publicationId = Text(q.value, 0);
            r.projectId = Text(q.value, 1);
            r.taskId = Text(q.value, 2);
            r.attemptId = Text(q.value, 3);
            r.fencingVersion = static_cast<std::uint64_t>(sqlite3_column_int64(q.value, 4));
            r.state = Text(q.value, 5);
            r.journalDirectory = Text(q.value, 6);
            r.payloadJson = Text(q.value, 7);
            r.createdAtUtc = Text(q.value, 8);
            r.updatedAtUtc = Text(q.value, 9);
            out.push_back(std::move(r));
        }
        Check(rc, db_);
        return out;
    }

    // =======================================================================
    // B2 backup and restore.
    //
    // The database snapshot is taken with the SQLite online backup API from
    // this store's owning connection, under the store mutex so no write of
    // this process can interleave with it. The managed-byte reference set is
    // read from that same snapshot moment, and each referenced immutable byte
    // is copied after the mutex is released, content-addressed by its digest.
    //
    // The manifest is the authority for what a backup contains. It carries a
    // trailing checksum over its own body, so a truncated or edited manifest
    // is refused instead of being interpreted as a smaller backup. The store
    // identity binds the schema version, the database digest and every entry,
    // so a manifest cannot be silently recombined with another database.
    // =======================================================================
    namespace
    {
        constexpr char const* kBackupManifestMagic = "MAYASABA-BACKUP-MANIFEST 1";
        constexpr wchar_t const* kBackupManifestSuffix = L".manifest";
        constexpr wchar_t const* kBackupManagedSuffix = L".managed";
        constexpr wchar_t const* kBackupIncompleteSuffix = L".incomplete";

        std::string BackupHexEncode(std::string const& bytes)
        {
            static constexpr char digits[] = "0123456789abcdef";
            std::string out;
            out.reserve(bytes.size() * 2);
            for (unsigned char c : bytes)
            {
                out.push_back(digits[c >> 4]);
                out.push_back(digits[c & 0x0F]);
            }
            return out;
        }

        bool BackupHexDecode(std::string const& hex, std::string* out)
        {
            if (hex.size() % 2 != 0) return false;
            auto nibble = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            out->clear();
            out->reserve(hex.size() / 2);
            for (std::size_t i = 0; i < hex.size(); i += 2)
            {
                int const hi = nibble(hex[i]);
                int const lo = nibble(hex[i + 1]);
                if (hi < 0 || lo < 0) return false;
                out->push_back(static_cast<char>((hi << 4) | lo));
            }
            return true;
        }

        bool IsLowerHexSha256(std::string const& s)
        {
            if (s.size() != 64) return false;
            for (char c : s)
            {
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
            }
            return true;
        }

        std::string BackupColumnText(sqlite3_stmt* statement, int column)
        {
            auto const* text = sqlite3_column_text(statement, column);
            return text ? std::string(reinterpret_cast<char const*>(text)) : std::string();
        }

        bool ReadWholeFile(std::filesystem::path const& path, std::string* out)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in.is_open()) return false;
            std::ostringstream buffer;
            buffer << in.rdbuf();
            if (in.bad()) return false;
            *out = buffer.str();
            return true;
        }

        // Replaces `to` with `from` in one filesystem step. A caller that sees
        // failure still owns `from` and may clean it up; it never leaves a
        // half-written `to`.
        bool ReplacePathAtomically(std::filesystem::path const& from, std::filesystem::path const& to)
        {
#ifdef _WIN32
            return MoveFileExW(from.c_str(), to.c_str(),
                               MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
            std::error_code ec;
            std::filesystem::rename(from, to, ec);
            return !ec;
#endif
        }

        bool WriteFileAtomically(std::filesystem::path const& target, std::string const& bytes, std::string* reason)
        {
            auto const temp = std::filesystem::path(target.wstring() + L".tmp." + Utf8ToWide(NewUuid()));
            {
                std::ofstream out(temp, std::ios::binary | std::ios::trunc);
                if (!out.is_open())
                {
                    *reason = "A temporary file for " + WideToUtf8(target.filename().wstring()) + " could not be created.";
                    return false;
                }
                out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                out.flush();
                if (!out)
                {
                    out.close();
                    std::error_code ignored;
                    std::filesystem::remove(temp, ignored);
                    *reason = "A temporary file for " + WideToUtf8(target.filename().wstring()) + " could not be written completely.";
                    return false;
                }
            }
            if (!ReplacePathAtomically(temp, target))
            {
                std::error_code ignored;
                std::filesystem::remove(temp, ignored);
                *reason = "The verified temporary file could not be moved into place at " + WideToUtf8(target.wstring()) + ".";
                return false;
            }
            return true;
        }

        // A managed relative path is one path component sequence inside the
        // store's attachments root. Anything that could escape it - an absolute
        // path, a root name, a parent segment - is refused at both backup and
        // restore rather than resolved.
        bool IsSafeManagedRelativePath(std::filesystem::path const& path)
        {
            if (path.empty() || path.is_absolute() || path.has_root_name() || path.has_root_directory()) return false;
            for (auto const& part : path)
            {
                if (part == L"." || part == L"..") return false;
            }
            return true;
        }

        void RemoveTempSiblingsWithPrefix(std::filesystem::path const& base, std::wstring const& suffix)
        {
            std::error_code ec;
            auto const directory = base.has_parent_path() ? base.parent_path() : std::filesystem::path(L".");
            auto const prefix = base.filename().wstring() + suffix;
            std::filesystem::directory_iterator it(directory, ec);
            std::filesystem::directory_iterator const end;
            if (ec) return;
            for (; it != end; it.increment(ec))
            {
                if (ec) return;
                auto const name = it->path().filename().wstring();
                if (name.rfind(prefix, 0) == 0)
                {
                    std::error_code ignored;
                    std::filesystem::remove(it->path(), ignored);
                }
            }
        }

        void RemoveBackupTempSiblings(std::filesystem::path const& base)
        {
            RemoveTempSiblingsWithPrefix(base, L".tmp.");
        }

        // An attempt that did not finish left the incomplete marker behind. Its
        // temporary siblings are incomplete by construction, so they are
        // removed before a new attempt starts; a complete destination and
        // manifest are left alone and are refused by verification if they
        // disagree with each other.
        void RecoverInterruptedBackupArtifacts(std::filesystem::path const& destination)
        {
            auto const marker = std::filesystem::path(destination.wstring() + kBackupIncompleteSuffix);
            std::error_code ec;
            if (!std::filesystem::exists(marker, ec) || ec) return;
            RemoveBackupTempSiblings(destination);
            RemoveBackupTempSiblings(std::filesystem::path(destination.wstring() + kBackupManifestSuffix));
            std::filesystem::remove(marker, ec);
        }

        std::string BackupNowUtc()
        {
            std::time_t const now = std::time(nullptr);
            std::tm utc{};
            gmtime_s(&utc, &now);
            char buffer[32]{};
            std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
            return buffer;
        }

        struct BackupManifestEntry
        {
            std::string storageClass;   // ATTACHMENT, DRAFT_ATTACHMENT, DIFF_CONTENT
            bool digestAuthoritative{false}; // true when SQLite records the SHA-256
            std::string sha256;         // lowercase hex of the managed bytes
            std::uint64_t size{0};
            std::string relativePath;   // UTF-8, relative to the managed attachment root
        };

        struct BackupManifest
        {
            int schemaVersion{0};
            std::string dbSha256;
            std::uint64_t dbBytes{0};
            std::string storeIdentity;
            std::string createdUtc;
            std::vector<BackupManifestEntry> entries;
            std::vector<std::pair<std::string, std::string>> uncovered; // class, English reason
        };

        std::optional<std::string> BackupStoreIdentity(BackupManifest const& manifest)
        {
            std::string body = "mayasaba-backup-identity-1\n";
            body += std::to_string(manifest.schemaVersion) + "\n";
            body += manifest.dbSha256 + "\n";
            body += std::to_string(manifest.dbBytes) + "\n";
            auto entries = manifest.entries;
            std::sort(entries.begin(), entries.end(), [](auto const& a, auto const& b) {
                if (a.storageClass != b.storageClass) return a.storageClass < b.storageClass;
                if (a.relativePath != b.relativePath) return a.relativePath < b.relativePath;
                if (a.sha256 != b.sha256) return a.sha256 < b.sha256;
                return a.size < b.size;
            });
            for (auto const& entry : entries)
            {
                body += entry.storageClass + " " + (entry.digestAuthoritative ? "A" : "O") + " " +
                        entry.sha256 + " " + std::to_string(entry.size) + " " + entry.relativePath + "\n";
            }
            return Sha256Hex(body);
        }

        std::string BackupManifestBody(BackupManifest const& manifest)
        {
            std::string body;
            body += std::string(kBackupManifestMagic) + "\n";
            body += "created_utc " + BackupHexEncode(manifest.createdUtc) + "\n";
            body += "schema_version " + std::to_string(manifest.schemaVersion) + "\n";
            body += "db_sha256 " + manifest.dbSha256 + "\n";
            body += "db_bytes " + std::to_string(manifest.dbBytes) + "\n";
            body += "store_identity " + manifest.storeIdentity + "\n";
            for (auto const& entry : manifest.entries)
            {
                body += "entry " + entry.storageClass + " " + (entry.digestAuthoritative ? "A" : "O") + " " +
                        entry.sha256 + " " + std::to_string(entry.size) + " " +
                        BackupHexEncode(entry.relativePath) + "\n";
            }
            for (auto const& item : manifest.uncovered)
            {
                body += "uncovered " + item.first + " " + BackupHexEncode(item.second) + "\n";
            }
            return body;
        }

        std::string BackupManifestText(BackupManifest const& manifest)
        {
            std::string const body = BackupManifestBody(manifest);
            auto const digest = Sha256Hex(body);
            return body + "checksum " + (digest ? *digest : std::string()) + "\n";
        }

        std::vector<std::string> BackupSplitFields(std::string const& line)
        {
            std::vector<std::string> fields;
            std::size_t start = 0;
            while (true)
            {
                auto const position = line.find(' ', start);
                if (position == std::string::npos)
                {
                    fields.push_back(line.substr(start));
                    break;
                }
                fields.push_back(line.substr(start, position - start));
                start = position + 1;
            }
            return fields;
        }

        bool ParseBackupSize(std::string const& text, std::uint64_t* out)
        {
            if (text.empty()) return false;
            for (char c : text)
            {
                if (c < '0' || c > '9') return false;
            }
            try
            {
                std::size_t used = 0;
                auto const value = std::stoull(text, &used, 10);
                if (used != text.size()) return false;
                *out = static_cast<std::uint64_t>(value);
                return true;
            }
            catch (...)
            {
                return false;
            }
        }

        bool ParseBackupManifest(std::string const& text, BackupManifest* out, std::string* reason)
        {
            if (text.empty() || text.back() != '\n')
            {
                *reason = "The backup manifest is empty or truncated.";
                return false;
            }

            std::vector<std::string> lines;
            std::size_t start = 0;
            while (start < text.size())
            {
                auto const position = text.find('\n', start);
                if (position == std::string::npos) break;
                lines.push_back(text.substr(start, position - start));
                start = position + 1;
            }
            if (lines.size() < 6)
            {
                *reason = "The backup manifest is incomplete.";
                return false;
            }

            std::string const checksumPrefix = "checksum ";
            auto const& last = lines.back();
            if (last.rfind(checksumPrefix, 0) != 0)
            {
                *reason = "The backup manifest has no trailing checksum.";
                return false;
            }
            std::string const recordedChecksum = last.substr(checksumPrefix.size());
            std::string const body = text.substr(0, text.size() - last.size() - 1);
            auto const computed = Sha256Hex(body);
            if (!computed || *computed != recordedChecksum)
            {
                *reason = "The backup manifest checksum does not match its contents.";
                return false;
            }

            BackupManifest manifest;
            bool sawCreated = false;
            bool sawSchema = false;
            bool sawDbSha = false;
            bool sawDbBytes = false;
            bool sawIdentity = false;
            for (std::size_t i = 0; i + 1 < lines.size(); ++i)
            {
                auto const& line = lines[i];
                if (i == 0)
                {
                    if (line != kBackupManifestMagic)
                    {
                        *reason = "The backup manifest has an unsupported format version.";
                        return false;
                    }
                    continue;
                }
                auto const fields = BackupSplitFields(line);
                if (fields.empty() || fields[0].empty())
                {
                    *reason = "The backup manifest contains an empty record.";
                    return false;
                }
                auto const& kind = fields[0];
                if (kind == "created_utc")
                {
                    if (fields.size() != 2 || !BackupHexDecode(fields[1], &manifest.createdUtc))
                    {
                        *reason = "The backup manifest has a malformed creation record.";
                        return false;
                    }
                    sawCreated = true;
                }
                else if (kind == "schema_version")
                {
                    std::uint64_t value = 0;
                    if (fields.size() != 2 || !ParseBackupSize(fields[1], &value) || value > 1000000)
                    {
                        *reason = "The backup manifest has a malformed schema version.";
                        return false;
                    }
                    manifest.schemaVersion = static_cast<int>(value);
                    sawSchema = true;
                }
                else if (kind == "db_sha256")
                {
                    if (fields.size() != 2 || !IsLowerHexSha256(fields[1]))
                    {
                        *reason = "The backup manifest has a malformed database digest.";
                        return false;
                    }
                    manifest.dbSha256 = fields[1];
                    sawDbSha = true;
                }
                else if (kind == "db_bytes")
                {
                    if (fields.size() != 2 || !ParseBackupSize(fields[1], &manifest.dbBytes))
                    {
                        *reason = "The backup manifest has a malformed database size.";
                        return false;
                    }
                    sawDbBytes = true;
                }
                else if (kind == "store_identity")
                {
                    if (fields.size() != 2 || !IsLowerHexSha256(fields[1]))
                    {
                        *reason = "The backup manifest has a malformed store identity.";
                        return false;
                    }
                    manifest.storeIdentity = fields[1];
                    sawIdentity = true;
                }
                else if (kind == "entry")
                {
                    if (fields.size() != 6)
                    {
                        *reason = "The backup manifest has a malformed managed-byte entry.";
                        return false;
                    }
                    BackupManifestEntry entry;
                    entry.storageClass = fields[1];
                    if (entry.storageClass != "ATTACHMENT" && entry.storageClass != "DRAFT_ATTACHMENT" &&
                        entry.storageClass != "DIFF_CONTENT")
                    {
                        *reason = "The backup manifest names an unknown managed-byte class.";
                        return false;
                    }
                    if (fields[2] == "A") entry.digestAuthoritative = true;
                    else if (fields[2] == "O") entry.digestAuthoritative = false;
                    else
                    {
                        *reason = "The backup manifest has an unknown digest kind.";
                        return false;
                    }
                    if (!IsLowerHexSha256(fields[3]))
                    {
                        *reason = "The backup manifest has a malformed managed-byte digest.";
                        return false;
                    }
                    entry.sha256 = fields[3];
                    if (!ParseBackupSize(fields[4], &entry.size))
                    {
                        *reason = "The backup manifest has a malformed managed-byte size.";
                        return false;
                    }
                    if (!BackupHexDecode(fields[5], &entry.relativePath) ||
                        !IsSafeManagedRelativePath(std::filesystem::path(Utf8ToWide(entry.relativePath))))
                    {
                        *reason = "The backup manifest names an unsafe managed-byte path.";
                        return false;
                    }
                    manifest.entries.push_back(std::move(entry));
                }
                else if (kind == "uncovered")
                {
                    if (fields.size() != 3)
                    {
                        *reason = "The backup manifest has a malformed uncovered-class record.";
                        return false;
                    }
                    std::string explanation;
                    if (!BackupHexDecode(fields[2], &explanation))
                    {
                        *reason = "The backup manifest has a malformed uncovered-class explanation.";
                        return false;
                    }
                    manifest.uncovered.emplace_back(fields[1], std::move(explanation));
                }
                else
                {
                    *reason = "The backup manifest contains an unknown record '" + kind + "'.";
                    return false;
                }
            }

            if (!sawCreated || !sawSchema || !sawDbSha || !sawDbBytes || !sawIdentity)
            {
                *reason = "The backup manifest is missing a required field.";
                return false;
            }
            auto const identity = BackupStoreIdentity(manifest);
            if (!identity || *identity != manifest.storeIdentity)
            {
                *reason = "The backup manifest's store identity does not match its recorded contents.";
                return false;
            }
            *out = std::move(manifest);
            return true;
        }

        struct BackupTableCount
        {
            std::string name;
            sqlite3_int64 rows{0};
        };

        bool SameBackupTableCounts(std::vector<BackupTableCount> const& a, std::vector<BackupTableCount> const& b)
        {
            if (a.size() != b.size()) return false;
            for (std::size_t i = 0; i < a.size(); ++i)
            {
                if (a[i].name != b[i].name || a[i].rows != b[i].rows) return false;
            }
            return true;
        }

        bool CollectBackupTableCounts(sqlite3* db, std::vector<BackupTableCount>* out, std::string* reason)
        {
            out->clear();
            sqlite3_stmt* names = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%' ORDER BY name;",
                                  -1, &names, nullptr) != SQLITE_OK)
            {
                *reason = std::string("The store's table list could not be read: ") + sqlite3_errmsg(db);
                return false;
            }
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(names)) == SQLITE_ROW)
            {
                std::string const name = BackupColumnText(names, 0);
                std::string const sql = "SELECT count(*) FROM \"" + name + "\";";
                sqlite3_stmt* count = nullptr;
                if (sqlite3_prepare_v2(db, sql.c_str(), -1, &count, nullptr) != SQLITE_OK)
                {
                    sqlite3_finalize(names);
                    *reason = "A store table could not be counted: " + name;
                    return false;
                }
                int const countRc = sqlite3_step(count);
                if (countRc != SQLITE_ROW)
                {
                    sqlite3_finalize(count);
                    sqlite3_finalize(names);
                    *reason = "A store table could not be counted: " + name;
                    return false;
                }
                out->push_back(BackupTableCount{name, sqlite3_column_int64(count, 0)});
                sqlite3_finalize(count);
            }
            if (rc != SQLITE_DONE)
            {
                sqlite3_finalize(names);
                *reason = std::string("The store's table list could not be read completely: ") + sqlite3_errmsg(db);
                return false;
            }
            sqlite3_finalize(names);
            return true;
        }

        bool RunBackupIntegrityCheck(sqlite3* db, std::string* reason)
        {
            sqlite3_stmt* statement = nullptr;
            if (sqlite3_prepare_v2(db, "PRAGMA integrity_check;", -1, &statement, nullptr) != SQLITE_OK)
            {
                *reason = std::string("The SQLite integrity check could not run: ") + sqlite3_errmsg(db);
                return false;
            }
            int rows = 0;
            bool ok = true;
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(statement)) == SQLITE_ROW)
            {
                ++rows;
                std::string const value = BackupColumnText(statement, 0);
                if (value != "ok")
                {
                    ok = false;
                    if (reason->empty()) *reason = "The SQLite integrity check reported: " + value;
                }
            }
            sqlite3_finalize(statement);
            if (rc != SQLITE_DONE)
            {
                *reason = std::string("The SQLite integrity check did not finish: ") + sqlite3_errmsg(db);
                return false;
            }
            if (rows != 1 || !ok)
            {
                if (reason->empty()) *reason = "The SQLite integrity check did not return a single ok row.";
                return false;
            }
            return true;
        }

        int ReadBackupUserVersion(sqlite3* db)
        {
            sqlite3_stmt* statement = nullptr;
            if (sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &statement, nullptr) != SQLITE_OK) return -1;
            int version = -1;
            if (sqlite3_step(statement) == SQLITE_ROW) version = sqlite3_column_int(statement, 0);
            sqlite3_finalize(statement);
            return version;
        }

        bool ForEachManagedRow(sqlite3* db, char const* sql, char const* storageClass, bool authoritative,
                               std::vector<BackupManifestEntry>* entries, std::filesystem::path const& managedRoot,
                               std::string* reason)
        {
            sqlite3_stmt* statement = nullptr;
            if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK)
            {
                *reason = std::string("The ") + storageClass + " reference set could not be read: " + sqlite3_errmsg(db);
                return false;
            }
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(statement)) == SQLITE_ROW)
            {
                std::string const path = BackupColumnText(statement, 0);
                BackupManifestEntry entry;
                entry.storageClass = storageClass;
                entry.digestAuthoritative = authoritative;
                if (authoritative)
                {
                    entry.sha256 = BackupColumnText(statement, 1);
                    entry.size = static_cast<std::uint64_t>(sqlite3_column_int64(statement, 2));
                    if (!IsLowerHexSha256(entry.sha256))
                    {
                        sqlite3_finalize(statement);
                        *reason = std::string("A ") + storageClass +
                                  " record has no verified lowercase SHA-256 yet; finish or remove the pending item before backing up.";
                        return false;
                    }
                }
                else
                {
                    // This class records no digest of its stored bytes, so the
                    // digest is observed while copying and recorded then.
                    entry.size = static_cast<std::uint64_t>(sqlite3_column_int64(statement, 1));
                }
                if (path.empty())
                {
                    sqlite3_finalize(statement);
                    *reason = std::string("A ") + storageClass + " record names no managed path.";
                    return false;
                }
                std::error_code ec;
                auto const relative = std::filesystem::relative(std::filesystem::path(Utf8ToWide(path)), managedRoot, ec);
                if (ec || !IsSafeManagedRelativePath(relative))
                {
                    sqlite3_finalize(statement);
                    *reason = std::string("A ") + storageClass + " record names a file outside the store's managed attachment root.";
                    return false;
                }
                entry.relativePath = WideToUtf8(relative.wstring());
                entries->push_back(std::move(entry));
            }
            if (rc != SQLITE_DONE)
            {
                sqlite3_finalize(statement);
                *reason = std::string("The ") + storageClass + " reference set could not be read completely: " + sqlite3_errmsg(db);
                return false;
            }
            sqlite3_finalize(statement);
            return true;
        }

        bool CollectManagedEntries(sqlite3* db, std::filesystem::path const& managedRoot,
                                   std::vector<BackupManifestEntry>* entries,
                                   std::vector<std::pair<std::string, std::string>>* uncovered,
                                   std::string* reason)
        {
            if (!ForEachManagedRow(db, "SELECT storage_path, sha256, file_size FROM attachments ORDER BY rowid;",
                                   "ATTACHMENT", true, entries, managedRoot, reason)) return false;
            if (!ForEachManagedRow(db, "SELECT staged_path, sha256, file_size FROM draft_attachments ORDER BY rowid;",
                                   "DRAFT_ATTACHMENT", true, entries, managedRoot, reason)) return false;
            if (!ForEachManagedRow(db, "SELECT stored_path, stored_size FROM diff_content_blobs ORDER BY rowid;",
                                   "DIFF_CONTENT", false, entries, managedRoot, reason)) return false;

            // Named rather than omitted: a manifest that is silent about a class
            // reads as if the class did not exist.
            uncovered->emplace_back("EVIDENCE",
                "Evidence manifests record workspace artifact digests inside payload JSON. Workspace artifacts are not "
                "Mayasaba-managed bytes, so this backup does not copy them.");
            uncovered->emplace_back("STAGING",
                "Staging and cleanup-journal copies are reclaimable temporary data under the retention policy, not "
                "authoritative references, so they are not backed up.");
            uncovered->emplace_back("MIGRATION_BACKUP",
                "Pre-migration database backups are retained separately by the cleanup policy and are not part of a "
                "project backup.");
            return true;
        }

        bool CopyManagedBytesToBackup(BackupManifest* manifest, std::filesystem::path const& managedRoot,
                                      std::filesystem::path const& backupManagedDir,
                                      std::uint64_t* verifiedCount, std::string* reason)
        {
            std::error_code ec;
            std::filesystem::create_directories(backupManagedDir, ec);
            if (ec)
            {
                *reason = "The backup managed-byte folder could not be created.";
                return false;
            }
            // Leftover temporary copies from an interrupted attempt are not
            // content-addressed, so they can never be mistaken for a complete
            // managed byte. They are removed before a new attempt copies.
            {
                std::filesystem::directory_iterator it(backupManagedDir, ec);
                std::filesystem::directory_iterator const end;
                if (!ec)
                {
                    for (; it != end; it.increment(ec))
                    {
                        if (ec) break;
                        if (!IsLowerHexSha256(WideToUtf8(it->path().filename().wstring())))
                        {
                            std::error_code ignored;
                            std::filesystem::remove(it->path(), ignored);
                        }
                    }
                }
                ec.clear();
            }

            std::unordered_map<std::string, bool> verifiedDigests;
            std::uint64_t verified = 0;
            for (auto& entry : manifest->entries)
            {
                auto const source = managedRoot / Utf8ToWide(entry.relativePath);
                auto const size = std::filesystem::file_size(source, ec);
                if (ec)
                {
                    *reason = "A managed file recorded by SQLite is missing: " + entry.relativePath;
                    return false;
                }
                if (static_cast<std::uint64_t>(size) != entry.size)
                {
                    *reason = "A managed file's size does not match its SQLite record: " + entry.relativePath;
                    return false;
                }
                auto const digest = Sha256HexFile(source);
                if (!digest)
                {
                    *reason = "A managed file could not be hashed: " + entry.relativePath;
                    return false;
                }
                if (entry.digestAuthoritative)
                {
                    if (*digest != entry.sha256)
                    {
                        *reason = "A managed file's bytes do not match the SHA-256 recorded in SQLite: " + entry.relativePath;
                        return false;
                    }
                }
                else
                {
                    entry.sha256 = *digest;
                }

                if (!verifiedDigests.count(entry.sha256))
                {
                    auto const target = backupManagedDir / Utf8ToWide(entry.sha256);
                    bool exists = false;
                    if (std::filesystem::exists(target, ec))
                    {
                        if (ec)
                        {
                            *reason = "An existing backup managed file could not be inspected.";
                            return false;
                        }
                        exists = true;
                    }
                    else if (ec)
                    {
                        *reason = "An existing backup managed file could not be inspected.";
                        return false;
                    }

                    if (exists)
                    {
                        auto const existing = Sha256HexFile(target);
                        if (!existing || *existing != entry.sha256)
                        {
                            *reason = "An existing backup managed file does not match its content address.";
                            return false;
                        }
                    }
                    else
                    {
                        auto const temp = std::filesystem::path(target.wstring() + L".tmp." + Utf8ToWide(NewUuid()));
                        {
                            std::ifstream in(source, std::ios::binary);
                            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
                            if (!in.is_open() || !out.is_open())
                            {
                                *reason = "A managed file could not be copied into the backup.";
                                return false;
                            }
                            out << in.rdbuf();
                            out.flush();
                            if (in.bad() || !out)
                            {
                                out.close();
                                std::error_code ignored;
                                std::filesystem::remove(temp, ignored);
                                *reason = "A managed file could not be copied into the backup completely.";
                                return false;
                            }
                        }
                        auto const copied = Sha256HexFile(temp);
                        if (!copied || *copied != entry.sha256 || !ReplacePathAtomically(temp, target))
                        {
                            std::error_code ignored;
                            std::filesystem::remove(temp, ignored);
                            *reason = "A copied managed file did not verify inside the backup.";
                            return false;
                        }
                    }
                    verifiedDigests[entry.sha256] = true;
                }
                ++verified;
            }
            *verifiedCount = verified;
            return true;
        }

        bool VerifyIsolatedRestore(std::filesystem::path const& sourceDb, std::filesystem::path const& verifyDir,
                                   std::vector<BackupTableCount> const& expectedCounts, std::string* reason)
        {
            auto const isolated = verifyDir / (L"isolated-restore-" + Utf8ToWide(NewUuid()) + L".db");
            std::error_code ec;
            std::filesystem::copy_file(sourceDb, isolated, std::filesystem::copy_options::overwrite_existing, ec);
            if (ec)
            {
                *reason = "The backup could not be copied to the isolated verification location.";
                return false;
            }
            struct Cleaner
            {
                std::filesystem::path path;
                ~Cleaner()
                {
                    std::error_code ignored;
                    std::filesystem::remove(path, ignored);
                }
            } cleaner{isolated};

            sqlite3* db = nullptr;
            // winsqlite3 does not expose sqlite3_open_v2; query_only keeps this
            // inspection connection unable to write to the isolated copy.
            if (sqlite3_open16(isolated.wstring().c_str(), &db) != SQLITE_OK || !db)
            {
                if (db) sqlite3_close(db);
                *reason = "The isolated backup copy could not be opened.";
                return false;
            }
            sqlite3_exec(db, "PRAGMA query_only=ON;", nullptr, nullptr, nullptr);
            struct Closer
            {
                sqlite3* db;
                ~Closer() { if (db) sqlite3_close(db); }
            } closer{db};

            if (!RunBackupIntegrityCheck(db, reason)) return false;
            if (ReadBackupUserVersion(db) != Storage::SchemaVersion())
            {
                *reason = "The isolated backup copy has the wrong schema version.";
                return false;
            }
            std::vector<BackupTableCount> counts;
            if (!CollectBackupTableCounts(db, &counts, reason)) return false;
            if (!SameBackupTableCounts(expectedCounts, counts))
            {
                *reason = "The isolated backup copy does not reproduce the source row counts.";
                return false;
            }
            return true;
        }

        bool VerifyBackupManagedBytes(BackupManifest const& manifest, std::filesystem::path const& backupManagedDir,
                                      std::string* reason)
        {
            std::unordered_map<std::string, bool> verified;
            for (auto const& entry : manifest.entries)
            {
                if (verified.count(entry.sha256)) continue;
                auto const path = backupManagedDir / Utf8ToWide(entry.sha256);
                std::error_code ec;
                auto const size = std::filesystem::file_size(path, ec);
                if (ec || static_cast<std::uint64_t>(size) != entry.size)
                {
                    *reason = "A managed file in the backup is missing or has the wrong size.";
                    return false;
                }
                auto const digest = Sha256HexFile(path);
                if (!digest || *digest != entry.sha256)
                {
                    *reason = "A managed file in the backup does not match its recorded SHA-256.";
                    return false;
                }
                verified[entry.sha256] = true;
            }
            return true;
        }

        bool PrepareTargetManagedBytes(BackupManifest const& manifest, std::filesystem::path const& backupManagedDir,
                                       std::filesystem::path const& targetManagedRoot, std::string* reason)
        {
            for (auto const& entry : manifest.entries)
            {
                auto const source = backupManagedDir / Utf8ToWide(entry.sha256);
                auto const destination = targetManagedRoot / Utf8ToWide(entry.relativePath);
                std::error_code ec;
                bool exists = false;
                if (std::filesystem::exists(destination, ec))
                {
                    if (ec)
                    {
                        *reason = "A restored managed file's destination could not be inspected.";
                        return false;
                    }
                    exists = true;
                }
                else if (ec)
                {
                    *reason = "A restored managed file's destination could not be inspected.";
                    return false;
                }

                if (exists)
                {
                    auto const existing = Sha256HexFile(destination);
                    if (existing && *existing == entry.sha256) continue;
                    *reason = "A different managed file already exists at the restore target and was not overwritten: " +
                              entry.relativePath;
                    return false;
                }

                std::filesystem::create_directories(destination.parent_path(), ec);
                if (ec)
                {
                    *reason = "A restored managed file's folder could not be created.";
                    return false;
                }
                // An interrupted copy left only a temporary sibling, which is
                // never a complete managed byte.
                RemoveTempSiblingsWithPrefix(destination, L".tmp.");
                auto const temp = std::filesystem::path(destination.wstring() + L".tmp." + Utf8ToWide(NewUuid()));
                std::filesystem::copy_file(source, temp, std::filesystem::copy_options::overwrite_existing, ec);
                if (ec)
                {
                    *reason = "A managed file could not be copied to the restore target.";
                    return false;
                }
                auto const copied = Sha256HexFile(temp);
                if (!copied || *copied != entry.sha256 || !ReplacePathAtomically(temp, destination))
                {
                    std::error_code ignored;
                    std::filesystem::remove(temp, ignored);
                    *reason = "A copied managed file did not verify at the restore target.";
                    return false;
                }
            }
            return true;
        }

        // The backup database records absolute managed paths from the store
        // that produced it. A restore never rewrites those authoritative path
        // strings, and it cannot reconstruct their relative layout without the
        // source root, so manifest completeness is compared per class by digest
        // and size multiset instead.
        bool BackupManifestMatchesDatabase(sqlite3* db, BackupManifest const& manifest, std::string* reason)
        {
            auto compareClass = [&](char const* sql, char const* storageClass, bool authoritative) -> bool {
                std::vector<std::string> dbValues;
                sqlite3_stmt* statement = nullptr;
                if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK)
                {
                    *reason = std::string("The ") + storageClass + " reference set in the backup could not be read.";
                    return false;
                }
                int rc = SQLITE_OK;
                while ((rc = sqlite3_step(statement)) == SQLITE_ROW)
                {
                    if (authoritative)
                    {
                        dbValues.push_back(BackupColumnText(statement, 0) + ":" +
                                           std::to_string(sqlite3_column_int64(statement, 1)));
                    }
                    else
                    {
                        dbValues.push_back(std::to_string(sqlite3_column_int64(statement, 0)));
                    }
                }
                if (rc != SQLITE_DONE)
                {
                    sqlite3_finalize(statement);
                    *reason = std::string("The ") + storageClass + " reference set in the backup could not be read completely.";
                    return false;
                }
                sqlite3_finalize(statement);

                std::vector<std::string> manifestValues;
                for (auto const& entry : manifest.entries)
                {
                    if (entry.storageClass != storageClass) continue;
                    manifestValues.push_back(authoritative
                        ? entry.sha256 + ":" + std::to_string(entry.size)
                        : std::to_string(entry.size));
                }
                std::sort(dbValues.begin(), dbValues.end());
                std::sort(manifestValues.begin(), manifestValues.end());
                if (dbValues != manifestValues)
                {
                    *reason = std::string("The backup manifest does not list every ") + storageClass +
                              " byte the backup database references.";
                    return false;
                }
                return true;
            };

            return compareClass("SELECT sha256, file_size FROM attachments;", "ATTACHMENT", true) &&
                   compareClass("SELECT sha256, file_size FROM draft_attachments;", "DRAFT_ATTACHMENT", true) &&
                   compareClass("SELECT stored_size FROM diff_content_blobs;", "DIFF_CONTENT", false);
        }
    }

    BackupVerificationResult Storage::CreateAndVerifyBackup(std::filesystem::path const& destDbPath,
                                                            std::filesystem::path const& verifyTempDir)
    {
        BackupVerificationResult result;
        result.backupPath = WideToUtf8(destDbPath.wstring());

        auto const manifestPath = std::filesystem::path(destDbPath.wstring() + kBackupManifestSuffix);
        auto const managedDir = std::filesystem::path(destDbPath.wstring() + kBackupManagedSuffix);
        auto const markerPath = std::filesystem::path(destDbPath.wstring() + kBackupIncompleteSuffix);
        auto const dbTemp = std::filesystem::path(destDbPath.wstring() + L".tmp." + Utf8ToWide(NewUuid()));
        std::vector<BackupTableCount> sourceCounts;

        auto cleanup = [&] {
            std::error_code ignored;
            std::filesystem::remove(dbTemp, ignored);
            std::filesystem::remove(markerPath, ignored);
            RemoveBackupTempSiblings(manifestPath);
        };

        try
        {
            std::error_code ec;
            auto const parent = destDbPath.has_parent_path() ? destDbPath.parent_path() : std::filesystem::path(L".");
            if (destDbPath.filename().empty() || !std::filesystem::is_directory(parent, ec) || ec)
            {
                result.reasonEn = "The backup destination folder does not exist.";
                return result;
            }
            if (!std::filesystem::is_directory(verifyTempDir, ec) || ec)
            {
                result.reasonEn = "The backup verification folder does not exist.";
                return result;
            }

            RecoverInterruptedBackupArtifacts(destDbPath);
            {
                std::ofstream marker(markerPath, std::ios::binary | std::ios::trunc);
                if (!marker.is_open())
                {
                    result.reasonEn = "The backup could not record its incomplete marker.";
                    return result;
                }
                marker << "incomplete\n";
            }

            BackupManifest manifest;
            manifest.schemaVersion = SchemaVersion();
            manifest.createdUtc = BackupNowUtc();

            {
                std::lock_guard lock(mutex_);

                // 1. One consistent snapshot from the owning connection. The
                // mutex is held so no write of this process can interleave.
                sqlite3* destination = nullptr;
                struct DestinationCloser
                {
                    sqlite3* db{nullptr};
                    ~DestinationCloser() { if (db) sqlite3_close(db); }
                } destinationCloser;
                if (sqlite3_open16(dbTemp.wstring().c_str(), &destination) != SQLITE_OK || !destination)
                {
                    if (destination) sqlite3_close(destination);
                    throw std::runtime_error("The temporary backup database could not be created.");
                }
                destinationCloser.db = destination;

                sqlite3_backup* backup = sqlite3_backup_init(destination, "main", db_, "main");
                if (!backup)
                {
                    throw std::runtime_error(std::string("The online backup could not start: ") + sqlite3_errmsg(destination));
                }
                int const stepRc = sqlite3_backup_step(backup, -1);
                int const finishRc = sqlite3_backup_finish(backup);
                if (stepRc != SQLITE_DONE || finishRc != SQLITE_OK)
                {
                    throw std::runtime_error(std::string("The online backup did not complete: ") +
                                             sqlite3_errmsg(destination));
                }

                std::string reason;
                if (!RunBackupIntegrityCheck(destination, &reason))
                {
                    throw std::runtime_error(reason);
                }
                result.integrityOk = true;

                int const backupVersion = ReadBackupUserVersion(destination);
                int const sourceVersion = ReadBackupUserVersion(db_);
                result.backupSchemaVersion = backupVersion;
                if (backupVersion != SchemaVersion() || sourceVersion != backupVersion)
                {
                    result.schemaCompatible = false;
                    throw std::runtime_error("The backup's schema version does not match the current store schema.");
                }
                result.schemaCompatible = true;

                if (!CollectBackupTableCounts(db_, &sourceCounts, &reason))
                {
                    throw std::runtime_error(reason);
                }
                std::vector<BackupTableCount> backupCounts;
                if (!CollectBackupTableCounts(destination, &backupCounts, &reason))
                {
                    throw std::runtime_error(reason);
                }
                if (!SameBackupTableCounts(sourceCounts, backupCounts))
                {
                    throw std::runtime_error("The backup's table row counts differ from the source store.");
                }

                if (!CollectManagedEntries(db_, ManagedAttachmentRoot(), &manifest.entries,
                                           &manifest.uncovered, &reason))
                {
                    throw std::runtime_error(reason);
                }
            }

            // 2. Hash the finished snapshot, then copy every referenced managed
            // byte outside the store mutex. Referenced bytes are immutable, and
            // the digest is re-checked against SQLite's record on every entry.
            auto const dbDigest = Sha256HexFile(dbTemp);
            if (!dbDigest)
            {
                throw std::runtime_error("The backup database could not be hashed.");
            }
            manifest.dbSha256 = *dbDigest;
            manifest.dbBytes = static_cast<std::uint64_t>(std::filesystem::file_size(dbTemp, ec));
            if (ec)
            {
                throw std::runtime_error("The backup database size could not be read.");
            }

            std::uint64_t verifiedManaged = 0;
            std::string reason;
            if (!CopyManagedBytesToBackup(&manifest, ManagedAttachmentRoot(), managedDir, &verifiedManaged, &reason))
            {
                throw std::runtime_error(reason);
            }
            result.verifiedAttachments = static_cast<std::size_t>(verifiedManaged);
            result.byteDigestsVerified = true;
            result.backupSha256 = manifest.dbSha256;
            result.backupBytes = manifest.dbBytes;
            result.backupSchemaVersion = manifest.schemaVersion;

            auto const identity = BackupStoreIdentity(manifest);
            if (!identity)
            {
                throw std::runtime_error("The backup identity could not be computed.");
            }
            manifest.storeIdentity = *identity;

            // 3. B2 requires a clean restore of the finished snapshot to an
            // isolated location before it may be called verified.
            if (!VerifyIsolatedRestore(dbTemp, verifyTempDir, sourceCounts, &reason))
            {
                throw std::runtime_error(reason);
            }

            // 4. The database and the manifest become visible only now. The
            // database is renamed first: a crash between the two leaves a
            // mismatched pair that verification refuses, never a pair that
            // looks complete.
            if (!ReplacePathAtomically(dbTemp, destDbPath))
            {
                throw std::runtime_error("The verified backup database could not be moved into place.");
            }
            if (!WriteFileAtomically(manifestPath, BackupManifestText(manifest), &reason))
            {
                throw std::runtime_error(reason);
            }
            result.manifestComplete = true;

            std::filesystem::remove(markerPath, ec);
            result.ok = true;
            return result;
        }
        catch (std::exception const& error)
        {
            cleanup();
            result.ok = false;
            result.reasonEn = std::string("The backup was not created: ") + error.what();
            return result;
        }
    }

    BackupVerificationResult Storage::VerifyAndRestoreBackup(std::filesystem::path const& backupDbPath,
                                                             std::filesystem::path const& restoreTargetPath)
    {
        BackupVerificationResult result;
        result.backupPath = WideToUtf8(backupDbPath.wstring());

        auto const manifestPath = std::filesystem::path(backupDbPath.wstring() + kBackupManifestSuffix);
        auto const managedDir = std::filesystem::path(backupDbPath.wstring() + kBackupManagedSuffix);
        auto const targetTemp = std::filesystem::path(restoreTargetPath.wstring() + L".restore-tmp." + Utf8ToWide(NewUuid()));
        auto cleanup = [&] {
            std::error_code ignored;
            std::filesystem::remove(targetTemp, ignored);
        };

        try
        {
            // A previous attempt that did not finish left only a temporary
            // sibling. It is removed before verification so an interrupted
            // restore can never be mistaken for a restored database.
            RemoveTempSiblingsWithPrefix(restoreTargetPath, L".restore-tmp.");

            std::string manifestText;
            if (!ReadWholeFile(manifestPath, &manifestText))
            {
                result.reasonEn = "The backup manifest is missing; the backup was not restored.";
                return result;
            }
            BackupManifest manifest;
            std::string reason;
            if (!ParseBackupManifest(manifestText, &manifest, &reason))
            {
                result.reasonEn = reason + " The backup was not restored.";
                return result;
            }
            result.manifestComplete = true;
            result.backupSchemaVersion = manifest.schemaVersion;
            result.backupSha256 = manifest.dbSha256;
            result.backupBytes = manifest.dbBytes;

            sqlite3* db = nullptr;
            // winsqlite3 does not expose sqlite3_open_v2; query_only keeps this
            // verification connection unable to write to the backup.
            if (sqlite3_open16(backupDbPath.wstring().c_str(), &db) != SQLITE_OK || !db)
            {
                if (db) sqlite3_close(db);
                result.reasonEn = "The backup database could not be opened; the backup was not restored.";
                return result;
            }
            sqlite3_exec(db, "PRAGMA query_only=ON;", nullptr, nullptr, nullptr);
            struct DatabaseCloser
            {
                sqlite3* db{nullptr};
                ~DatabaseCloser() { if (db) sqlite3_close(db); }
            } databaseCloser{db};

            if (!RunBackupIntegrityCheck(db, &reason))
            {
                result.reasonEn = reason + " The backup was not restored.";
                return result;
            }
            result.integrityOk = true;

            if (ReadBackupUserVersion(db) != manifest.schemaVersion || manifest.schemaVersion != SchemaVersion())
            {
                result.schemaCompatible = false;
                result.reasonEn = "The backup's schema version (" + std::to_string(manifest.schemaVersion) +
                                  ") does not match the supported schema version (" +
                                  std::to_string(SchemaVersion()) + "); the backup was not restored.";
                return result;
            }
            result.schemaCompatible = true;

            // The database's size and digest are checked after the cheap
            // integrity and schema reads, but before anything can be restored
            // from it.
            std::error_code ec;
            auto const backupSize = std::filesystem::file_size(backupDbPath, ec);
            if (ec)
            {
                result.reasonEn = "The backup database file is missing; the backup was not restored.";
                return result;
            }
            if (static_cast<std::uint64_t>(backupSize) != manifest.dbBytes)
            {
                result.reasonEn = "The backup database size does not match its manifest; the backup was not restored.";
                return result;
            }
            auto const backupDigest = Sha256HexFile(backupDbPath);
            if (!backupDigest || *backupDigest != manifest.dbSha256)
            {
                result.reasonEn = "The backup database digest does not match its manifest; the backup was not restored.";
                return result;
            }

            auto const identity = BackupStoreIdentity(manifest);
            if (!identity || *identity != manifest.storeIdentity)
            {
                result.reasonEn = "The backup manifest's store identity is not consistent with its contents; the backup was not restored.";
                return result;
            }

            if (!BackupManifestMatchesDatabase(db, manifest, &reason))
            {
                result.manifestComplete = false;
                result.reasonEn = reason + " The backup was not restored.";
                return result;
            }

            if (!VerifyBackupManagedBytes(manifest, managedDir, &reason))
            {
                result.byteDigestsVerified = false;
                result.reasonEn = reason + " The backup was not restored.";
                return result;
            }
            result.byteDigestsVerified = true;
            result.verifiedAttachments = manifest.entries.size();

            // Target checks: never overwrite a newer user file, and never
            // replace a database whose write-ahead log still holds newer data.
            bool targetExists = false;
            if (std::filesystem::exists(restoreTargetPath, ec))
            {
                if (ec)
                {
                    result.reasonEn = "The restore target could not be inspected; the backup was not restored.";
                    return result;
                }
                targetExists = true;
            }
            else if (ec)
            {
                result.reasonEn = "The restore target could not be inspected; the backup was not restored.";
                return result;
            }
            if (targetExists)
            {
                if (!std::filesystem::is_regular_file(restoreTargetPath, ec) || ec)
                {
                    result.reasonEn = "The restore target exists but is not a regular file; it was not overwritten.";
                    return result;
                }
                auto const targetTime = std::filesystem::last_write_time(restoreTargetPath, ec);
                if (ec)
                {
                    result.reasonEn = "The restore target's timestamp could not be read; the backup was not restored.";
                    return result;
                }
                auto const backupTime = std::filesystem::last_write_time(backupDbPath, ec);
                if (ec)
                {
                    result.reasonEn = "The backup's timestamp could not be read; the backup was not restored.";
                    return result;
                }
                if (targetTime > backupTime)
                {
                    result.reasonEn = "The restore target is newer than the backup; it was not overwritten.";
                    return result;
                }
                auto const walSize = std::filesystem::file_size(
                    std::filesystem::path(restoreTargetPath.wstring() + L"-wal"), ec);
                if (!ec && walSize > 0)
                {
                    result.reasonEn = "The restore target has a non-empty write-ahead log; close the application using it before restoring.";
                    return result;
                }
                ec.clear();
            }

            auto const targetManagedRoot = restoreTargetPath.parent_path() / L"attachments";
            if (!PrepareTargetManagedBytes(manifest, managedDir, targetManagedRoot, &reason))
            {
                result.reasonEn = reason + " The backup was not restored.";
                return result;
            }

            // The database is restored last, through a verified temporary
            // sibling, so a failure anywhere above leaves the target untouched.
            std::filesystem::copy_file(backupDbPath, targetTemp, std::filesystem::copy_options::overwrite_existing, ec);
            if (ec)
            {
                result.reasonEn = "The backup database could not be copied to a temporary restore file; the target was not changed.";
                return result;
            }
            auto const tempDigest = Sha256HexFile(targetTemp);
            if (!tempDigest || *tempDigest != manifest.dbSha256)
            {
                result.reasonEn = "The temporary restore copy did not match the verified backup digest; the target was not changed.";
                return result;
            }
            if (!ReplacePathAtomically(targetTemp, restoreTargetPath))
            {
                result.reasonEn = "The verified restore copy could not be moved into place; the target was not changed.";
                return result;
            }

            // The replaced database's sidecars describe a database that no
            // longer exists. The non-empty WAL case was refused above.
            std::error_code ignored;
            std::filesystem::remove(std::filesystem::path(restoreTargetPath.wstring() + L"-shm"), ignored);
            std::filesystem::remove(std::filesystem::path(restoreTargetPath.wstring() + L"-wal"), ignored);

            result.ok = true;
            return result;
        }
        catch (std::exception const& error)
        {
            cleanup();
            result.ok = false;
            result.reasonEn = std::string("The backup was not restored: ") + error.what();
            return result;
        }
    }
}
