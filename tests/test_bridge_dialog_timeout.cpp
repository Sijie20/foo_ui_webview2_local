#include "pch.h"

#include <filesystem>

namespace {

// Execute the shipped JavaScript with fake WebView messages and timers.
void RunBridgeDialogTest(const wchar_t* scenario) {
    const auto script = std::filesystem::absolute(
        std::filesystem::path(__FILE__).parent_path() / "bridge-dialog-timeout.mjs");
    std::wstring command = L"node.exe \"" + script.wstring() + L"\" " + scenario;

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    ASSERT_TRUE(CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0,
                                nullptr, nullptr, &startup, &process))
        << "Could not start Node.js: " << GetLastError();
    CloseHandle(process.hThread);

    const DWORD wait = WaitForSingleObject(process.hProcess, 15000);
    DWORD exitCode = 1;
    if (wait == WAIT_OBJECT_0) {
        EXPECT_TRUE(GetExitCodeProcess(process.hProcess, &exitCode));
    } else {
        TerminateProcess(process.hProcess, 1);
    }
    CloseHandle(process.hProcess);

    ASSERT_EQ(wait, WAIT_OBJECT_0) << "Bridge test did not finish";
    EXPECT_EQ(exitCode, 0u) << "See the Node.js assertion in the test output";
}

}  // namespace

TEST(BridgeDialogTimeout, InjectedTimeoutRejectsWithReasonAndIgnoresLateResponse) {
    RunBridgeDialogTest(L"timeout");
}

TEST(BridgeDialogTimeout, DefaultPickerDeadlineAllowsResponseAfterOneMinute) {
    RunBridgeDialogTest(L"one-minute");
}

TEST(BridgeDialogTimeout, CancelAndFailureKeepDistinctResults) {
    RunBridgeDialogTest(L"outcomes");
}
