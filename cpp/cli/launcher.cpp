#ifdef _WIN32
#include <windows.h>

#include <array>
#include <memory>
#include <string_view>

namespace {
struct Close {
    void operator()(HANDLE handle) const { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, Close>;

BOOL WINAPI handle_control(DWORD event) {
    // 同一控制台的 mkt 也会收到事件，启动器继续等待它退出
    return event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT;
}

int fail(const char* message) {
    DWORD written;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), message, lstrlenA(message), &written, nullptr);
    return 1;
}
}

int wmain() {
    static std::array<wchar_t, 32768> path;
    const auto size = GetModuleFileNameW(nullptr, path.data(), path.size());
    if (!size || size >= path.size())
        return fail("mktpack: cannot locate launcher\n");
    const auto dir = std::wstring_view(path.data(), size).find_last_of(L"\\/") + 1;
    constexpr wchar_t target[] = L"mkt.exe";
    if (!dir || dir + std::size(target) > path.size())
        return fail("mktpack: invalid launcher path\n");
    CopyMemory(path.data() + dir, target, sizeof(target));

    Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return fail("mktpack: cannot configure job\n");

    SetConsoleCtrlHandler(handle_control, TRUE);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    GetStartupInfoW(&startup);
    PROCESS_INFORMATION child{};
    // 单独指定程序路径，保留原始命令行及 argv[0]
    static wchar_t command[32768];
    lstrcpyW(command, GetCommandLineW());
    if (!CreateProcessW(path.data(), command, nullptr, nullptr, TRUE, CREATE_SUSPENDED,
                        nullptr, nullptr, &startup, &child))
        return fail("mktpack: cannot start adjacent mkt.exe\n");
    Handle process(child.hProcess), thread(child.hThread);
    if (!AssignProcessToJobObject(job.get(), process.get()) || ResumeThread(thread.get()) == DWORD(-1)) {
        TerminateProcess(process.get(), 1);
        return fail("mktpack: cannot resume mkt.exe\n");
    }
    DWORD code;
    if (WaitForSingleObject(process.get(), INFINITE) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(process.get(), &code))
        return fail("mktpack: cannot obtain exit code\n");
    return static_cast<int>(code);
}
#else
#include <cstdio>
#include <filesystem>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

int main(int, char** argv) {
    namespace fs = std::filesystem;
#ifdef __APPLE__
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    _NSGetExecutablePath(path.data(), &size);
#else
    const char* path = "/proc/self/exe";
#endif
    std::error_code error;
    auto self = fs::canonical(path, error);
    if (error) {
        std::fprintf(stderr, "mktpack: %s\n", error.message().c_str());
        return 1;
    }
    execv(self.replace_filename("mkt").c_str(), argv);
    std::perror("mktpack: execv mkt");
    return 1;
}
#endif
