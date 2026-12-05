#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

#include <string>

namespace {

int report(const wchar_t* message) {
    MessageBoxW(nullptr, message, L"MultiVoid Experimental", MB_OK | MB_ICONERROR);
    return 1;
}

std::wstring quoted(const std::wstring& argument) {
    // Arguments are paths with no embedded quotes and no trailing separator.
    return L"\"" + argument + L"\"";
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int count = 0;
    wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments || count != 5) {
        if (arguments) LocalFree(arguments);
        return report(L"Launch the game using the MultiVoid Experimental shortcut.");
    }

    const std::wstring executable = arguments[1];
    const std::wstring shim = arguments[2];
    const std::wstring local = arguments[3];
    const std::wstring roaming = arguments[4];
    LocalFree(arguments);

    if (!SetEnvironmentVariableW(L"LOCALAPPDATA", local.c_str()) ||
        !SetEnvironmentVariableW(L"APPDATA", roaming.c_str())) {
        return report(L"Could not set the game's private data directories.");
    }

    const std::wstring workingDirectory = executable.substr(0, executable.find_last_of(L"\\/"));
    // Unreal reads the original command line for -UserDir. Its value has its own quotes.
    std::wstring command = quoted(executable) +
        L" --mod-dir " + quoted(shim + L"\\mod") +
        L" --pak-dir " + quoted(shim + L"\\pak") +
        L" --cfg-dir " + quoted(shim + L"\\cfg") +
        L" --overlay-dir " + quoted(shim + L"\\overlay") +
        L" -UserDir=" + quoted(local + L"\\VotV");

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, workingDirectory.c_str(), &startup, &process)) {
        const auto error = L"Could not start Voices of the Void (Win32 error " +
                           std::to_wstring(GetLastError()) + L").";
        return report(error.c_str());
    }
    CloseHandle(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(process.hProcess, &exitCode);
    CloseHandle(process.hProcess);
    return static_cast<int>(exitCode);
}
