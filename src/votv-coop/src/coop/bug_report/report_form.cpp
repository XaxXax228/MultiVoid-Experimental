// coop/bug_report/report_form.cpp -- see coop/bug_report/report_core.h.

#include "coop/bug_report/report_core.h"

#include "l10n/mark.h"
#include "ue_wrap/core/log.h"

#include <utility>

namespace coop::bug_report {
namespace {

constexpr std::string_view kIssuePage = "https://github.com/XaxXax228/MultiVoid-Experimental/issues/new";
constexpr size_t kIssueUrlMax = 1800;

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

// Code points of a UTF-8 string: every byte that is not a continuation byte (10xxxxxx).
size_t CodePoints(std::string_view s) {
    size_t n = 0;
    for (const char c : s)
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n;
    return n;
}

std::string_view Trimmed(std::string_view s) {
    while (!s.empty() && IsSpace(s.front())) s.remove_prefix(1);
    while (!s.empty() && IsSpace(s.back())) s.remove_suffix(1);
    return s;
}

std::string EncodeQuery(std::string_view value) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string encoded;
    for (const unsigned char c : value) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            encoded += static_cast<char>(c);
        } else {
            encoded += '%';
            encoded += hex[c >> 4];
            encoded += hex[c & 0x0F];
        }
    }
    return encoded;
}

}  // namespace

const char* ValidateForm(const Form& f) {
    if (CodePoints(Trimmed(f.happened)) < kHappenedMinChars)
        return L10N_MARK("Please describe what happened (at least 20 characters).");
    if (f.happened.size() > kFieldMaxBytes || f.expected.size() > kFieldMaxBytes ||
        f.contact.size() > kContactMaxBytes)
        return L10N_MARK("That text is too long.");
    return nullptr;
}

std::string ReportText(const Form& f) {
    return "What happened:\n" + f.happened + "\n\nWhat you expected:\n" + f.expected +
           "\n\nContact: " + f.contact + "\n";
}

const char* ValidateIssueTitle(std::string_view title) {
    if (Trimmed(title).empty()) return L10N_MARK("Enter a short title for the issue.");
    if (title.size() > kIssueTitleMaxBytes) return L10N_MARK("That text is too long.");
    return nullptr;
}

IssueDraft BuildIssueDraft(std::string_view title, const Form& form, std::string_view version) {
    std::string body = "## What happened\n";
    body += Trimmed(form.happened);
    const auto expected = Trimmed(form.expected);
    if (!expected.empty()) {
        body += "\n\n## Expected behavior\n";
        body += expected;
    }
    body += "\n\nBuild: ";
    body += version;

    std::string url(kIssuePage);
    url += "?title=";
    url += EncodeQuery(Trimmed(title));
    const std::string bodyQuery = "&body=" + EncodeQuery(body);
    // Keep an editable title in the browser when the full report exceeds a short launch URL.
    const bool bodyInUrl = url.size() + bodyQuery.size() <= kIssueUrlMax;
    if (bodyInUrl) url += bodyQuery;
    return {std::move(url), std::move(body), bodyInUrl};
}

bool IsReadableLogFormat(std::string_view line2) {
    if (!line2.empty() && line2.back() == '\r') line2.remove_suffix(1);
    return line2 == ue_wrap::log::kLogFormatLine;
}

}  // namespace coop::bug_report
