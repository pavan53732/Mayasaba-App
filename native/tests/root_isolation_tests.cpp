// Adversarial native tests for the project-root boundary (ProjectRoot.h).
//
// The project root is the sole canonical project root and final publication
// destination, so its validation is a security boundary rather than a
// convenience check. These tests exercise the refusal cases that a
// happy-path UI test cannot: relative and UNC spellings, non-directories,
// dot-segment traversal, reparse-point roots and ancestors, alias identity
// agreement, and the lifetime of the observation handles that keep the
// validated path from being replaced before the owner commits.
//
// Every case asserts a specific postcondition. Nothing here launches a CLI,
// opens a store or writes outside a private temporary directory.

#include "ProjectRoot.h"
#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    int g_failures = 0;
    int g_checks = 0;
    // Security cases that could not run in this session. A skipped case is
    // neither a pass nor a failure: the summary reports it and the exit code is
    // distinct from a clean pass so it cannot be mistaken for coverage.
    std::vector<std::string> g_skipped;

    void Skip(std::string const& id, std::string const& why)
    {
        g_skipped.push_back(id);
        std::cout << "  skip [" << id << "]: " << why << "\n";
    }

    void Check(bool condition, std::string const& what)
    {
        ++g_checks;
        if (!condition)
        {
            ++g_failures;
            std::cout << "FAIL: " << what << "\n";
        }
        else
        {
            std::cout << "  ok: " << what << "\n";
        }
    }

    template <typename Fn>
    void ExpectThrows(Fn&& fn, std::string const& what)
    {
        bool threw = false;
        std::string message;
        try
        {
            fn();
        }
        catch (std::exception const& e)
        {
            threw = true;
            message = e.what();
        }
        ++g_checks;
        if (!threw)
        {
            ++g_failures;
            std::cout << "FAIL: " << what << " (expected a refusal, none was raised)\n";
        }
        else
        {
            std::cout << "  ok: " << what << " -> \"" << message << "\"\n";
        }
    }

    // Creates a directory junction without requiring elevation. Junctions are
    // reparse points, which is exactly what the root validator must refuse.
    bool CreateJunction(fs::path const& link, fs::path const& target)
    {
        std::wstring command = L"cmd.exe /c mklink /J \"" + link.wstring() + L"\" \"" + target.wstring() + L"\"";
        std::vector<wchar_t> buffer(command.begin(), command.end());
        buffer.push_back(L'\0');
        int const rc = _wsystem(buffer.data());
        std::error_code ec;
        return rc == 0 && fs::exists(link, ec) &&
               (GetFileAttributesW(link.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    }

    struct TempTree
    {
        fs::path root;
        TempTree()
        {
            wchar_t base[MAX_PATH]{};
            GetTempPathW(MAX_PATH, base);
            wchar_t unique[64]{};
            swprintf_s(unique, L"mayasaba-root-%u-%u", GetCurrentProcessId(), GetTickCount());
            root = fs::path(base) / unique;
            fs::create_directories(root);
        }
        ~TempTree()
        {
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    };
}

int main()
{
    TempTree tmp;
    fs::path const real = tmp.root / L"real";
    fs::create_directories(real);

    // 1. Refusals for spellings that cannot denote one local directory.
    ExpectThrows([&] { mayasaba::ValidateProjectRoot(L"relative\\folder"); }, "relative path is refused");
    ExpectThrows([&] { mayasaba::ValidateProjectRoot(L"\\\\server\\share\\folder"); }, "UNC path is refused");
    ExpectThrows([&] { mayasaba::ValidateProjectRoot(tmp.root.wstring() + L"\\missing"); }, "missing directory is refused");
    ExpectThrows([&] { mayasaba::ValidateProjectRoot(L""); }, "empty selection is refused");

    fs::path const file = tmp.root / L"a-file.txt";
    { std::ofstream(file) << "x"; }
    ExpectThrows([&] { mayasaba::ValidateProjectRoot(file.wstring()); }, "a regular file is refused as a root");

    // Dot-segment traversal: the same directory spelled through '..' must not
    // be admitted, because the locked-component walk cannot vouch for it.
    fs::path const child = real / L"child";
    fs::create_directories(child);
    ExpectThrows([&] { mayasaba::ValidateProjectRoot((child / L".." / L".." / L"real" / L"child").wstring()); },
                 "dot-segment traversal is refused");

    // 2. A valid local directory is admitted with a stable identity.
    auto root = mayasaba::ValidateProjectRoot(real.wstring());
    Check(!root.canonicalPath.empty(), "canonical path is reported");
    Check(root.stableIdentity.find(L':') != std::wstring::npos, "stable identity is volume:fileid");
    Check(root.displayName == L"real", "display name is the final component");
    Check(root.observation != nullptr, "observation handles are held after validation");

    // 3. Alias agreement: an 8.3 short spelling must resolve to the same
    //    identity. Identity is the object, not the text that names it.
    {
        wchar_t shortPath[MAX_PATH]{};
        DWORD const len = GetShortPathNameW(real.wstring().c_str(), shortPath, MAX_PATH);
        if (len > 0 && len < MAX_PATH && std::wstring(shortPath) != real.wstring())
        {
            auto alias = mayasaba::ValidateProjectRoot(shortPath);
            Check(alias.stableIdentity == root.stableIdentity, "short-name alias yields the same file identity");
            Check(alias.canonicalPath == root.canonicalPath, "short-name alias canonicalizes to the same path");
        }
        else
        {
            Skip("short-name-alias-identity",
                 "no 8.3 short-name alias is available for this volume; alias identity is unverified");
        }
    }

    // 4. Reparse points are refused both as the selected root and as an
    //    ancestor of it.
    {
        fs::path const junction = tmp.root / L"junction-root";
        if (CreateJunction(junction, real))
        {
            ExpectThrows([&] { mayasaba::ValidateProjectRoot(junction.wstring()); },
                         "a junction as the selected root is refused");
            ExpectThrows([&] { mayasaba::ValidateProjectRoot((junction / L"child").wstring()); },
                         "a junction as an ancestor is refused");
            ExpectThrows([&] { mayasaba::CreateProjectFolder(junction.wstring(), L"escape"); },
                         "creating a project under a junction parent is refused");

            // Locate must also refuse through the junction, even though the
            // target identity would match: the path is not the object.
            ExpectThrows([&] { mayasaba::LocateProject(root.stableIdentity, junction.wstring()); },
                         "Locate through a junction is refused despite matching identity");
        }
        else
        {
            Skip("junction-reparse-refusals",
                 "junction creation is not available in this session; reparse-point refusals are unverified");
        }
    }

    // 5. Identity mismatch: a different directory with the same basename must
    //    never be accepted as the original project.
    {
        fs::path const other = tmp.root / L"real-copy";
        fs::create_directories(other);
        ExpectThrows([&] { mayasaba::LocateProject(root.stableIdentity, other.wstring()); },
                     "Locate refuses a different directory identity");
        auto located = mayasaba::LocateProject(root.stableIdentity, real.wstring());
        Check(located.stableIdentity == root.stableIdentity, "Locate accepts the matching identity");
    }

    // 6. Creation: exactly one child, and its reported identity matches a fresh
    //    validation of the created path.
    {
        auto created = mayasaba::CreateProjectFolder(tmp.root.wstring(), L"new-project");
        Check(fs::is_directory(created.canonicalPath), "created folder exists");
        auto fresh = mayasaba::ValidateProjectRoot(created.canonicalPath);
        Check(fresh.stableIdentity == created.stableIdentity, "created identity matches a fresh observation");
        ExpectThrows([&] { mayasaba::CreateProjectFolder(tmp.root.wstring(), L"new-project"); },
                     "creating the same child twice is refused");
    }

    // 7. The observation keeps the validated path from being deleted or
    //    renamed until the owner is done with it, and releases afterwards.
    //    Regression for a measured defect: attributes-only handles blocked
    //    neither operation, so the lock now requests directory listing access.
    {
        fs::path const held = tmp.root / L"held";
        fs::create_directories(held);
        {
            auto observation = mayasaba::ValidateProjectRoot(held.wstring());
            BOOL const removed = RemoveDirectoryW(held.c_str());
            DWORD const removeError = GetLastError();
            Check(!removed && removeError == ERROR_SHARING_VIOLATION,
                  "the directory cannot be removed while the observation is held (ERROR_SHARING_VIOLATION)");

            fs::path const renamed = held.wstring() + L"-renamed";
            BOOL const moved = MoveFileW(held.c_str(), renamed.c_str());
            DWORD const moveError = GetLastError();
            Check(!moved && moveError == ERROR_SHARING_VIOLATION,
                  "the directory cannot be renamed while the observation is held (ERROR_SHARING_VIOLATION)");
            Check(fs::exists(held), "the directory still exists at its path while the observation is held");
        }
        std::error_code ec;
        bool const removedAfter = fs::remove(held, ec);
        Check(removedAfter && !ec, "the directory can be removed after the observation is released");
    }

    if (g_skipped.empty())
    {
        std::cout << "\n" << (g_failures == 0 ? "PASS" : "FAIL") << ": " << g_checks
                  << " root-isolation checks executed, " << g_failures << " failed\n";
    }
    else
    {
        std::cout << "\n" << (g_failures == 0 ? "PASS WITH SKIPS (INCOMPLETE)" : "FAIL") << ": "
                  << g_checks << " root-isolation checks executed, " << g_failures << " failed, "
                  << g_skipped.size() << " security case(s) did not run:";
        for (auto const& id : g_skipped) std::cout << " " << id;
        std::cout << "\n";
    }
    if (g_failures != 0) return 1;
    // 0 = every security case ran; 2 = the suite passed but claimed coverage is
    // incomplete, which must not read as a clean pass to a caller.
    return g_skipped.empty() ? 0 : 2;
}
