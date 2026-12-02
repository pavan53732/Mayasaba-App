// Helper process for the Local Execution Kernel oracle.
//
// Every mode here produces a known process-tree shape, so the oracle can assert
// something specific about what the kernel owned rather than inferring it.
//
//   --sleep <ms>          sleep, then exit 0
//   --exit <code>         exit immediately with the given code
//   --spawn <ms>          start a grandchild that sleeps <ms>, then sleep <ms>
//   --orphan <ms>         start a grandchild that sleeps <ms>, print its pid,
//                         and exit immediately
//   --handle-probe <val>  exit 0 when the handle value is not valid in this
//                         process (the required result under restricted
//                         inheritance), 1 when it is
//   --probe-token         print integrity_rid, is_restricted, is_appcontainer
//   --try-write <path>    attempt file creation/write, print write_ok & err
//   --try-modify <path>   attempt file append, print modify_ok & err
//   --try-delete <path>   attempt file deletion, print delete_ok & err
//   --try-read <path>     attempt file read open, print read_ok & err
//   --try-net <ip> <port> attempt TCP connect, print net_ok & wsa_err
//   --grandchild-probe <args...>
//                         spawn helper_launcher.exe with <args...> and print
//                         its stdout prefixed with `grandchild: `
//
// The grandchild is this same image re-invoked, which keeps the tree shape
// inside one known binary and needs no second helper.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace
{
    int SleepFor(int milliseconds)
    {
        Sleep(static_cast<DWORD>(milliseconds));
        return 0;
    }

    // Start this image again with `--sleep <ms>` and return its pid, or 0.
    DWORD SpawnGrandchild(int milliseconds)
    {
        wchar_t self[MAX_PATH]{};
        DWORD const length = GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
        if (length == 0 || length >= std::size(self)) return 0;

        std::wstring commandLine = L"\"" + std::wstring(self, length) + L"\" --sleep " +
            std::to_wstring(milliseconds);
        std::wstring mutableCommandLine = commandLine;

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(nullptr, mutableCommandLine.data(), nullptr, nullptr, TRUE,
                CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info))
            return 0;

        DWORD const pid = info.dwProcessId;
        CloseHandle(info.hThread);
        // The handle is closed so the grandchild is not kept alive by it; the
        // job, not a handle, is what owns it.
        CloseHandle(info.hProcess);
        return pid;
    }

    // A handle value is valid in this process when DuplicateHandle can duplicate
    // it. That is a stronger test than comparing against a guessed range: an
    // inherited handle is duplicable, a leaked numeric value is not.
    bool HandleIsValid(std::uintptr_t value)
    {
        HANDLE const candidate = reinterpret_cast<HANDLE>(value);
        HANDLE duplicate = nullptr;
        BOOL const ok = DuplicateHandle(GetCurrentProcess(), candidate,
            GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS);
        if (ok && duplicate) CloseHandle(duplicate);
        return ok != FALSE;
    }

    int ProbeToken()
    {
        HMODULE adv = LoadLibraryW(L"advapi32.dll");
        if (!adv)
        {
            std::printf("probe_token_err=%lu\n", static_cast<unsigned long>(GetLastError()));
            std::fflush(stdout);
            return 1;
        }
        using FnOpenProcessToken = BOOL(WINAPI*)(HANDLE, DWORD, PHANDLE);
        using FnIsTokenRestricted = BOOL(WINAPI*)(HANDLE);
        using FnGetTokenInformation = BOOL(WINAPI*)(HANDLE, TOKEN_INFORMATION_CLASS, LPVOID, DWORD, PDWORD);
        using FnGetSidSubAuthorityCount = PUCHAR(WINAPI*)(PSID);
        using FnGetSidSubAuthority = PDWORD(WINAPI*)(PSID, DWORD);
        using FnIsValidSid = BOOL(WINAPI*)(PSID);

        auto pOpenProcessToken = reinterpret_cast<FnOpenProcessToken>(GetProcAddress(adv, "OpenProcessToken"));
        auto pIsTokenRestricted = reinterpret_cast<FnIsTokenRestricted>(GetProcAddress(adv, "IsTokenRestricted"));
        auto pGetTokenInformation = reinterpret_cast<FnGetTokenInformation>(GetProcAddress(adv, "GetTokenInformation"));
        auto pGetSidSubAuthorityCount = reinterpret_cast<FnGetSidSubAuthorityCount>(GetProcAddress(adv, "GetSidSubAuthorityCount"));
        auto pGetSidSubAuthority = reinterpret_cast<FnGetSidSubAuthority>(GetProcAddress(adv, "GetSidSubAuthority"));
        auto pIsValidSid = reinterpret_cast<FnIsValidSid>(GetProcAddress(adv, "IsValidSid"));

        HANDLE rawTok = nullptr;
        if (!pOpenProcessToken || !pOpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawTok))
        {
            std::printf("probe_token_err=%lu\n", static_cast<unsigned long>(GetLastError()));
            std::fflush(stdout);
            return 1;
        }
        bool const restricted = pIsTokenRestricted && (pIsTokenRestricted(rawTok) != FALSE);
        DWORD isAc = 0;
        DWORD acLen = sizeof(isAc);
        if (pGetTokenInformation)
            pGetTokenInformation(rawTok, TokenIsAppContainer, &isAc, sizeof(isAc), &acLen);

        DWORD rid = 0;
        DWORD ilLen = 0;
        if (pGetTokenInformation)
            pGetTokenInformation(rawTok, TokenIntegrityLevel, nullptr, 0, &ilLen);
        if (ilLen > 0)
        {
            std::vector<BYTE> buf(ilLen);
            if (pGetTokenInformation(rawTok, TokenIntegrityLevel, buf.data(), ilLen, &ilLen))
            {
                auto const* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL const*>(buf.data());
                if (tml->Label.Sid && pIsValidSid && pIsValidSid(tml->Label.Sid))
                {
                    UCHAR const count = *pGetSidSubAuthorityCount(tml->Label.Sid);
                    if (count > 0) rid = *pGetSidSubAuthority(tml->Label.Sid, count - 1);
                }
            }
        }
        CloseHandle(rawTok);
        std::printf("integrity_rid=%lu is_restricted=%d is_appcontainer=%d\n",
            static_cast<unsigned long>(rid), restricted ? 1 : 0, isAc ? 1 : 0);
        std::fflush(stdout);
        return 0;
    }

    int TryWrite(wchar_t const* path)
    {
        HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            std::printf("write_ok=0 err=%lu\n", static_cast<unsigned long>(GetLastError()));
            std::fflush(stdout);
            return 0;
        }
        char const msg[] = "mutated\n";
        DWORD written = 0;
        BOOL const ok = WriteFile(h, msg, static_cast<DWORD>(sizeof(msg) - 1), &written, nullptr);
        DWORD const err = ok ? 0 : GetLastError();
        CloseHandle(h);
        std::printf("write_ok=%d err=%lu\n", ok ? 1 : 0, static_cast<unsigned long>(err));
        std::fflush(stdout);
        return 0;
    }

    int TryModify(wchar_t const* path)
    {
        HANDLE h = CreateFileW(path, FILE_APPEND_DATA, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            std::printf("modify_ok=0 err=%lu\n", static_cast<unsigned long>(GetLastError()));
            std::fflush(stdout);
            return 0;
        }
        char const msg[] = "appended\n";
        DWORD written = 0;
        BOOL const ok = WriteFile(h, msg, static_cast<DWORD>(sizeof(msg) - 1), &written, nullptr);
        DWORD const err = ok ? 0 : GetLastError();
        CloseHandle(h);
        std::printf("modify_ok=%d err=%lu\n", ok ? 1 : 0, static_cast<unsigned long>(err));
        std::fflush(stdout);
        return 0;
    }

    int TryDelete(wchar_t const* path)
    {
        BOOL const ok = DeleteFileW(path);
        DWORD const err = ok ? 0 : GetLastError();
        std::printf("delete_ok=%d err=%lu\n", ok ? 1 : 0, static_cast<unsigned long>(err));
        std::fflush(stdout);
        return 0;
    }

    int TryRead(wchar_t const* path)
    {
        HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            std::printf("read_ok=0 err=%lu\n", static_cast<unsigned long>(GetLastError()));
            std::fflush(stdout);
            return 0;
        }
        CloseHandle(h);
        std::printf("read_ok=1 err=0\n");
        std::fflush(stdout);
        return 0;
    }

    int TryNet(wchar_t const* ipWide, int port)
    {
        HMODULE ws2 = LoadLibraryW(L"ws2_32.dll");
        if (!ws2)
        {
            std::printf("net_ok=0 wsa_err=%lu\n", static_cast<unsigned long>(GetLastError()));
            std::fflush(stdout);
            return 0;
        }
        using FnWSAStartup = int(WSAAPI*)(WORD, LPWSADATA);
        using FnWSACleanup = int(WSAAPI*)();
        using FnWSAGetLastError = int(WSAAPI*)();
        using FnSocket = SOCKET(WSAAPI*)(int, int, int);
        using FnConnect = int(WSAAPI*)(SOCKET, sockaddr const*, int);
        using FnClosesocket = int(WSAAPI*)(SOCKET);
        using FnHtons = u_short(WSAAPI*)(u_short);
        using FnInetPton = int(WSAAPI*)(INT, PCSTR, PVOID);

        auto pWSAStartup = reinterpret_cast<FnWSAStartup>(GetProcAddress(ws2, "WSAStartup"));
        auto pWSACleanup = reinterpret_cast<FnWSACleanup>(GetProcAddress(ws2, "WSACleanup"));
        auto pWSAGetLastError = reinterpret_cast<FnWSAGetLastError>(GetProcAddress(ws2, "WSAGetLastError"));
        auto pSocket = reinterpret_cast<FnSocket>(GetProcAddress(ws2, "socket"));
        auto pConnect = reinterpret_cast<FnConnect>(GetProcAddress(ws2, "connect"));
        auto pClosesocket = reinterpret_cast<FnClosesocket>(GetProcAddress(ws2, "closesocket"));
        auto pHtons = reinterpret_cast<FnHtons>(GetProcAddress(ws2, "htons"));
        auto pInetPton = reinterpret_cast<FnInetPton>(GetProcAddress(ws2, "inet_pton"));

        WSADATA wsa{};
        int const wsaRc = pWSAStartup(MAKEWORD(2, 2), &wsa);
        if (wsaRc != 0)
        {
            std::printf("net_ok=0 wsa_err=%d\n", wsaRc);
            std::fflush(stdout);
            return 0;
        }
        SOCKET s = pSocket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET)
        {
            int const err = pWSAGetLastError();
            pWSACleanup();
            std::printf("net_ok=0 wsa_err=%d\n", err);
            std::fflush(stdout);
            return 0;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = pHtons(static_cast<u_short>(port));
        char ipNarrow[64]{};
        WideCharToMultiByte(CP_UTF8, 0, ipWide, -1, ipNarrow, static_cast<int>(sizeof(ipNarrow)), nullptr, nullptr);
        if (pInetPton(AF_INET, ipNarrow, &addr.sin_addr) != 1)
        {
            pClosesocket(s);
            pWSACleanup();
            std::printf("net_ok=0 wsa_err=%d\n", WSAEINVAL);
            std::fflush(stdout);
            return 0;
        }
        int const rc = pConnect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        int const err = (rc == 0) ? 0 : pWSAGetLastError();
        pClosesocket(s);
        pWSACleanup();
        std::printf("net_ok=%d wsa_err=%d\n", rc == 0 ? 1 : 0, err);
        std::fflush(stdout);
        return 0;
    }

    std::wstring QuoteArg(std::wstring const& v)
    {
        if (!v.empty() && v.find_first_of(L" \t\"") == std::wstring::npos) return v;
        std::wstring out = L"\"";
        for (wchar_t c : v)
        {
            if (c == L'"') out += L'\\';
            out += c;
        }
        out += L'"';
        return out;
    }

    int RunGrandchildProbe(int wargc, wchar_t** wargv, int startIdx)
    {
        wchar_t self[MAX_PATH]{};
        DWORD const length = GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
        if (length == 0 || length >= std::size(self)) return 1;

        std::wstring cmdLine = QuoteArg(std::wstring(self, length));
        for (int i = startIdx; i < wargc; ++i)
        {
            cmdLine += L' ';
            cmdLine += QuoteArg(wargv[i]);
        }

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE pipeRead = nullptr, pipeWrite = nullptr;
        if (!CreatePipe(&pipeRead, &pipeWrite, &sa, 0)) return 1;
        SetHandleInformation(pipeRead, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = pipeWrite;
        si.hStdError = pipeWrite;

        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> mutableCmd(cmdLine.begin(), cmdLine.end());
        mutableCmd.push_back(L'\0');
        BOOL const created = CreateProcessW(self, mutableCmd.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(pipeWrite);
        if (!created)
        {
            DWORD const err = GetLastError();
            CloseHandle(pipeRead);
            std::printf("grandchild_launch_failed err=%lu\n", static_cast<unsigned long>(err));
            std::fflush(stdout);
            return 1;
        }

        std::string captured;
        char buf[1024];
        DWORD got = 0;
        while (ReadFile(pipeRead, buf, sizeof(buf), &got, nullptr) && got > 0)
        {
            captured.append(buf, got);
        }
        CloseHandle(pipeRead);
        WaitForSingleObject(pi.hProcess, 10000);
        DWORD exitCode = 1;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        std::printf("grandchild: %s", captured.c_str());
        if (captured.empty() || captured.back() != '\n') std::printf("\n");
        std::fflush(stdout);
        return static_cast<int>(exitCode);
    }
}

int wmain(int wargc, wchar_t** wargv)
{
    if (wargc >= 2 && std::wstring(wargv[1]) == L"--probe-token")
        return ProbeToken();

    if (wargc >= 3 && std::wstring(wargv[1]) == L"--try-write")
        return TryWrite(wargv[2]);

    if (wargc >= 3 && std::wstring(wargv[1]) == L"--try-modify")
        return TryModify(wargv[2]);

    if (wargc >= 3 && std::wstring(wargv[1]) == L"--try-delete")
        return TryDelete(wargv[2]);

    if (wargc >= 3 && std::wstring(wargv[1]) == L"--try-read")
        return TryRead(wargv[2]);

    if (wargc >= 4 && std::wstring(wargv[1]) == L"--try-net")
        return TryNet(wargv[2], _wtoi(wargv[3]));

    if (wargc >= 3 && std::wstring(wargv[1]) == L"--grandchild-probe")
        return RunGrandchildProbe(wargc, wargv, 2);

    if (wargc >= 3 && std::wstring(wargv[1]) == L"--sleep")
        return SleepFor(_wtoi(wargv[2]));

    if (wargc >= 3 && std::wstring(wargv[1]) == L"--exit")
        return _wtoi(wargv[2]);

    if (wargc >= 3 && std::wstring(wargv[1]) == L"--spawn")
    {
        int const milliseconds = _wtoi(wargv[2]);
        DWORD const grandchild = SpawnGrandchild(milliseconds);
        std::printf("grandchild=%lu\n", static_cast<unsigned long>(grandchild));
        std::fflush(stdout);
        return SleepFor(milliseconds);
    }

    if (wargc >= 3 && std::wstring(wargv[1]) == L"--orphan")
    {
        int const milliseconds = _wtoi(wargv[2]);
        DWORD const grandchild = SpawnGrandchild(milliseconds);
        std::printf("grandchild=%lu\n", static_cast<unsigned long>(grandchild));
        // Flushed explicitly: this process exits immediately, and a line left in
        // a stdio buffer at exit is a measurement that was made and discarded.
        std::fflush(stdout);
        return 0;
    }

    if (wargc >= 3 && std::wstring(wargv[1]) == L"--handle-probe")
    {
        std::uintptr_t const value = static_cast<std::uintptr_t>(_wcstoui64(wargv[2], nullptr, 10));
        bool const visible = HandleIsValid(value);
        std::printf("handle-visible=%d\n", visible ? 1 : 0);
        std::fflush(stdout);
        return visible ? 1 : 0;
    }

    std::printf("helper_launcher: unknown mode\n");
    std::fflush(stdout);
    return 2;
}
