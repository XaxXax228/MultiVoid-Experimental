// ui/bug_report_pane.cpp -- see ui/bug_report_pane.h.
//
// Form text and local bundle state belong to the render thread. A GitHub launch moves only the
// prepared URL to a worker because starting the system browser can block the overlay.

#include "ui/bug_report_pane.h"

#include "l10n/l10n.h"

#include "coop/bug_report/report_bundle.h"
#include "coop/bug_report/report_core.h"
#include "coop/input/game_window_proc.h"
#include "coop/session/session_manager.h"
#include "coop/text/utf8_codec.h"
#include "ue_wrap/core/log.h"
#include "ui/scale.h"

#include "imgui.h"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <atomic>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace ui::bug_report_pane {
namespace {

using ui::scale::S;
namespace BR = coop::bug_report;

constexpr int kFieldLines = 6;

// Render thread only.
char g_happened[BR::kFieldMaxBytes + 1] = {};
char g_expected[BR::kFieldMaxBytes + 1] = {};
char g_contact[BR::kContactMaxBytes + 1] = {};
char g_issueTitle[BR::kIssueTitleMaxBytes + 1] = {};
std::vector<BR::Entry> g_entries;   // the bundle's file list, as of the pane's last opening
int g_lastFrame = -1;               // the ImGui frame the pane was last drawn on
const char* g_formError = nullptr;  // ValidateForm's sentence for the last press, else nullptr
const char* g_issueError = nullptr;
bool g_issueCopied = false;

enum class LaunchState { Idle, Opening, Opened, NeedsDescription, Failed };
std::atomic<LaunchState> g_issueLaunch{LaunchState::Idle};

unsigned long long Kb(uint64_t bytes) { return (bytes + 1023) / 1024; }

bool DrawField(const char* label, const char* id, char* buf, size_t size) {
    ImGui::TextUnformatted(label);
    const float h = ImGui::GetTextLineHeight() * kFieldLines + ImGui::GetStyle().FramePadding.y * 2.0f;
    return ImGui::InputTextMultiline(id, buf, size, ImVec2(-FLT_MIN, h));
}

void DrawError(const char* msgid) {
    if (!msgid) return;
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 0.45f, 0.42f, 1.0f));
    ImGui::TextWrapped("%s", l10n::T(msgid));
    ImGui::PopStyleColor();
}

void DrawFiles() {
    ImGui::TextUnformatted(l10n::T("Files that will be included"));
    ImGui::Indent(S(12.0f));
    char line[256];
    for (const BR::Entry& e : g_entries) {
        if (!e.leftOut.empty()) {
            l10n::Fmt(line, sizeof(line), l10n::T("%1$s -- left out: %2$s"), e.name,
                      l10n::T(e.leftOut.c_str()));
            ImGui::TextDisabled("%s", line);
        } else if (e.tailOnly && e.bytesOnDisk > BR::kUe4ssTailBytes) {
            l10n::Fmt(line, sizeof(line), l10n::T("%1$s (last %2$llu KB of %3$llu KB)"), e.name,
                      Kb(BR::kUe4ssTailBytes), Kb(e.bytesOnDisk));
            ImGui::TextUnformatted(line);
        } else {
            l10n::Fmt(line, sizeof(line), l10n::T("%1$s (%2$llu KB)"), e.name, Kb(e.bytesOnDisk));
            ImGui::TextUnformatted(line);
        }
    }
    for (const char* name : BR::kMadeEntries) {
        if (std::strcmp(name, "multivoid.ini") == 0) {
            l10n::Fmt(line, sizeof(line), l10n::T("%s (without passwords)"), name);
            ImGui::TextUnformatted(line);
        } else {
            ImGui::TextUnformatted(name);
        }
    }
    ImGui::Unindent(S(12.0f));
}

void ShowInFolder(const std::wstring& zipPath) {
    const std::wstring args = L"/select,\"" + zipPath + L"\"";
    const INT_PTR r = reinterpret_cast<INT_PTR>(
        ::ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL));
    if (r <= 32) UE_LOGW("bug_report_pane: Show in folder failed (ShellExecuteW %lld)", static_cast<long long>(r));
}

void OnSavePressed() {
    BR::Form form{g_happened, g_expected, g_contact};
    g_formError = BR::ValidateForm(form);
    if (g_formError) return;
    BR::Request(std::move(form));
}

void LaunchDraft(const BR::IssueDraft& draft) {
    if (g_issueLaunch.exchange(LaunchState::Opening) == LaunchState::Opening) return;
    // The core produces ASCII, including the percent-encoded title and description.
    const std::wstring url(draft.url.begin(), draft.url.end());
    try {
        std::thread([url, bodyInUrl = draft.bodyInUrl] {
            const HRESULT com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            const INT_PTR result = reinterpret_cast<INT_PTR>(
                ::ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
            if (SUCCEEDED(com)) ::CoUninitialize();
            if (result > 32) UE_LOGI("bug_report_pane: opened GitHub draft (prefilled=%d)", bodyInUrl ? 1 : 0);
            const LaunchState state = result <= 32 ? LaunchState::Failed :
                                      (bodyInUrl ? LaunchState::Opened : LaunchState::NeedsDescription);
            g_issueLaunch.store(state);
        }).detach();
    } catch (const std::system_error&) {
        g_issueLaunch.store(LaunchState::Failed);
    }
}

bool CopyIssueText(const std::string& text) {
    const auto window = static_cast<HWND>(coop::input::game_window_proc::Hwnd());
    std::wstring wide;
    if (!window || !coop::text::FromUtf8Strict(text.data(), text.size(), &wide)) return false;

    const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    const HGLOBAL buffer = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!buffer) return false;
    bool stored = false;
    if (void* data = ::GlobalLock(buffer)) {
        std::memcpy(data, wide.c_str(), bytes);
        ::GlobalUnlock(buffer);
        if (::OpenClipboard(window)) {
            stored = ::EmptyClipboard() && ::SetClipboardData(CF_UNICODETEXT, buffer) != nullptr;
            ::CloseClipboard();
        }
    }
    if (!stored) ::GlobalFree(buffer);
    return stored;
}

void OnIssuePressed(bool copy) {
    const BR::Form form{g_happened, g_expected, {}};
    g_issueCopied = false;
    g_issueError = BR::ValidateIssueTitle(g_issueTitle);
    if (!g_issueError) g_issueError = BR::ValidateForm(form);
    if (g_issueError) return;

    const auto draft = BR::BuildIssueDraft(g_issueTitle, form, coop::session_manager::DisplayVersion());
    if (copy) {
        g_issueCopied = CopyIssueText(draft.body);
        if (!g_issueCopied)
            g_issueError = L10N_MARK("Clipboard unavailable. Open the draft or copy the descriptions manually.");
    } else {
        LaunchDraft(draft);
    }
}

void DrawIssueActions(bool formChanged) {
    ImGui::TextWrapped("%s", l10n::T("The GitHub draft uses the issue title and descriptions. Review it in your browser before submitting."));
    if (formChanged) {
        g_issueError = nullptr;
        g_issueCopied = false;
        if (g_issueLaunch.load() != LaunchState::Opening) g_issueLaunch.store(LaunchState::Idle);
    }

    const char* openLabel = l10n::T("Open GitHub issue draft");
    const char* copyLabel = l10n::T("Copy issue text");
    const ImGuiStyle& style = ImGui::GetStyle();
    const float buttonsWidth = ImGui::CalcTextSize(openLabel).x + ImGui::CalcTextSize(copyLabel).x +
                               4.0f * style.FramePadding.x + style.ItemSpacing.x;
    const bool sameLine = buttonsWidth <= ImGui::GetContentRegionAvail().x;
    ImGui::BeginDisabled(g_issueLaunch.load() == LaunchState::Opening);
    if (ImGui::Button(l10n::Label(openLabel, "open_github_issue"))) OnIssuePressed(false);
    ImGui::EndDisabled();
    if (sameLine) ImGui::SameLine();
    if (ImGui::Button(l10n::Label(copyLabel, "copy_issue_text"))) OnIssuePressed(true);

    switch (g_issueLaunch.load()) {
        case LaunchState::Idle:
            break;
        case LaunchState::Opening:
            ImGui::TextUnformatted(l10n::T("Opening GitHub..."));
            break;
        case LaunchState::Opened:
            ImGui::TextUnformatted(l10n::T("Opened the GitHub issue draft."));
            break;
        case LaunchState::NeedsDescription:
            ImGui::TextWrapped("%s", l10n::T("The description is too long to prefill. Copy the issue text and paste it into the GitHub draft."));
            break;
        case LaunchState::Failed:
            DrawError(L10N_MARK("Browser launch failed. Copy the issue text and open the repository in your browser."));
            break;
    }
    if (g_issueCopied) ImGui::TextUnformatted(l10n::T("Issue text copied."));
    DrawError(g_issueError);
}

void DrawStatus(const BR::Status& st) {
    switch (st.phase) {
        case BR::Phase::Idle:
            break;
        case BR::Phase::Building:
            ImGui::TextUnformatted(l10n::T("Saving the report..."));
            break;
        case BR::Phase::Done: {
            const std::string name = coop::text::ToUtf8(std::filesystem::path(st.zipPath).filename().wstring());
            char saved[256];
            l10n::Fmt(saved, sizeof(saved), l10n::T("Saved: %1$s (%2$llu KB)"), name.c_str(), Kb(st.zipBytes));
            ImGui::TextWrapped("%s", saved);
            if (ImGui::Button(l10n::Label(l10n::T("Show in folder"), "show_in_folder"))) ShowInFolder(st.zipPath);
            break;
        }
        case BR::Phase::Failed:
            DrawError(st.error.c_str());  // marked where report_bundle defines it
            break;
    }
}

}  // namespace

void Render() {
    const int frame = ImGui::GetFrameCount();
    if (g_lastFrame != frame - 1) g_entries = BR::ListEntries();
    g_lastFrame = frame;

    ImGui::TextUnformatted(l10n::T("Issue title"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool titleChanged = ImGui::InputText("##issue_title", g_issueTitle, sizeof(g_issueTitle));
    const bool happenedChanged = DrawField(l10n::T("What happened"), "##happened", g_happened, sizeof(g_happened));
    const bool expectedChanged = DrawField(l10n::T("What you expected"), "##expected", g_expected, sizeof(g_expected));
    ImGui::Spacing();
    DrawIssueActions(titleChanged || happenedChanged || expectedChanged);

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextWrapped("%s", l10n::T("Saves a report file on this PC. Nothing is sent."));
    ImGui::Spacing();
    ImGui::TextUnformatted(l10n::T("Contact (optional, e.g. a Discord name)"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputText("##contact", g_contact, sizeof(g_contact));
    ImGui::Spacing();
    DrawFiles();
    ImGui::Spacing();

    const BR::Status st = BR::GetStatus();
    ImGui::BeginDisabled(st.phase == BR::Phase::Building);
    if (ImGui::Button(l10n::Label(l10n::T("Save report"), "save_report"))) OnSavePressed();
    ImGui::EndDisabled();
    DrawError(g_formError);
    DrawStatus(st);
}

}  // namespace ui::bug_report_pane
