// omwocc-launcher.exe
// Starts openmw.exe (same folder as this exe) suspended, queues an APC that
// loads omwocc.dll on the main thread, then resumes it. The APC runs inside
// process initialisation, after openmw.exe's static imports (osg.dll,
// osgUtil.dll) are loaded and before openmw's main() runs.
// All command-line arguments are passed through to openmw.exe unchanged.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string>

static std::wstring exeDir()
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : p.substr(0, slash);
}

// Returns everything after argv[0] in the raw command line.
static std::wstring passthroughArgs()
{
    const wchar_t* cl = GetCommandLineW();
    bool quoted = false;
    if (*cl == L'"')
    {
        quoted = true;
        ++cl;
    }
    while (*cl && (quoted ? *cl != L'"' : (*cl != L' ' && *cl != L'\t')))
        ++cl;
    if (quoted && *cl == L'"')
        ++cl;
    while (*cl == L' ' || *cl == L'\t')
        ++cl;
    return cl;
}

static int fail(const wchar_t* what)
{
    wchar_t msg[512];
    wsprintfW(msg, L"%s failed (error %lu).", what, GetLastError());
    MessageBoxW(nullptr, msg, L"OpenMW Occlusion launcher", MB_ICONERROR);
    return 1;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    const std::wstring dir = exeDir();
    const std::wstring exe = dir + L"\\openmw.exe";
    const std::wstring dll = dir + L"\\omwocc.dll";

    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES)
        return fail(L"Finding openmw.exe next to the launcher");
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES)
        return fail(L"Finding omwocc.dll next to the launcher");

    std::wstring cmd = L"\"" + exe + L"\"";
    const std::wstring args = passthroughArgs();
    if (!args.empty())
        cmd += L" " + args;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr,
            &si, &pi))
        return fail(L"CreateProcess(openmw.exe)");

    const SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(pi.hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote || !WriteProcessMemory(pi.hProcess, remote, dll.c_str(), bytes, nullptr))
    {
        TerminateProcess(pi.hProcess, 1);
        return fail(L"Writing the DLL path into openmw.exe");
    }

    // kernel32 is mapped at the same base in every process for this boot session.
    auto loadLib = (PAPCFUNC)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    if (!QueueUserAPC(loadLib, pi.hThread, (ULONG_PTR)remote))
    {
        TerminateProcess(pi.hProcess, 1);
        return fail(L"QueueUserAPC(LoadLibraryW)");
    }

    ResumeThread(pi.hThread);

    // Stay alive until the game exits so MO2 keeps its "running" state.
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}
