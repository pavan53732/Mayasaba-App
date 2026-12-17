// Tests for the UXE-03 pure diff engine (NativeDiffProjection.h).

#include "../Mayasaba/NativeDiffProjection.h"

#include <iostream>
#include <string>

namespace
{
    int g_checks = 0;
    int g_failures = 0;

    void Expect(bool condition, std::string const& what)
    {
        ++g_checks;
        if (!condition)
        {
            ++g_failures;
            std::cout << "FAIL: " << what << "\n";
        }
    }

    std::string Digest(std::string const& text)
    {
        return mayasaba::Sha256Hex(text).value_or(std::string{});
    }

    mayasaba::ui::DiffFileInput Input(std::string baseline, std::string proposed)
    {
        mayasaba::ui::DiffFileInput in;
        in.projectRelativePath = "src/example.cpp";
        in.baselineText = baseline;
        in.proposedText = proposed;
        in.baselineDigest = Digest(baseline);
        in.proposedDigest = Digest(proposed);
        return in;
    }

    int CountKind(mayasaba::ui::DiffView const& view, mayasaba::ui::DiffLineKind kind)
    {
        int count = 0;
        for (auto const& hunk : view.hunks)
            for (auto const& line : hunk.lines)
                if (line.kind == kind) ++count;
        return count;
    }

    void AppendNumber(std::string& out, char const* name, auto value)
    {
        out += name;
        out += '=';
        out += std::to_string(value);
        out += ';';
    }

    // Length-prefixed so no text content can forge a field boundary.
    void AppendText(std::string& out, char const* name, std::string const& value)
    {
        out += name;
        out += '=';
        out += std::to_string(value.size());
        out += ':';
        out += value;
        out += ';';
    }

    // Every field the projection produces, so equality here is equality of the
    // whole projected structure rather than of two counters.
    std::string Serialize(mayasaba::ui::DiffView const& view)
    {
        std::string out;
        AppendNumber(out, "state", static_cast<int>(view.state));
        AppendText(out, "limitation", view.limitationEn);
        AppendText(out, "path", view.path);
        AppendNumber(out, "baselineLines", view.baselineLines);
        AppendNumber(out, "proposedLines", view.proposedLines);
        AppendNumber(out, "addedLines", view.addedLines);
        AppendNumber(out, "removedLines", view.removedLines);
        AppendNumber(out, "limited", view.limited ? 1 : 0);
        AppendNumber(out, "hunkCount", view.hunks.size());
        for (auto const& hunk : view.hunks)
        {
            AppendNumber(out, "hunk.baselineStart", hunk.baselineStart);
            AppendNumber(out, "hunk.proposedStart", hunk.proposedStart);
            AppendNumber(out, "hunk.elidedBefore", hunk.elidedBefore);
            AppendNumber(out, "hunk.lineCount", hunk.lines.size());
            for (auto const& line : hunk.lines)
            {
                AppendNumber(out, "line.kind", static_cast<int>(line.kind));
                AppendNumber(out, "line.baselineLine", line.baselineLine);
                AppendNumber(out, "line.proposedLine", line.proposedLine);
                AppendText(out, "line.text", line.text);
            }
        }
        return out;
    }
}

int main()
{
    using namespace mayasaba::ui;

    // 1. Identical content yields no added or removed lines.
    {
        auto const view = ProjectNativeDiff(Input("a\nb\nc\n", "a\nb\nc\n"));
        Expect(view.state == DiffContentState::Available, "identical content is available");
        Expect(view.addedLines == 0 && view.removedLines == 0, "identical content has no changes");
        Expect(CountKind(view, DiffLineKind::Added) == 0, "no added rows");
    }

    // 2. A modification keeps line numbers on each side.
    {
        auto const view = ProjectNativeDiff(Input("one\ntwo\nthree\n", "one\nTWO\nthree\n"));
        Expect(view.addedLines == 1 && view.removedLines == 1, "one line changed");
        bool sawRemoved = false, sawAdded = false;
        for (auto const& hunk : view.hunks)
            for (auto const& line : hunk.lines)
            {
                if (line.kind == DiffLineKind::Removed) { sawRemoved = true; Expect(line.baselineLine == 2 && line.proposedLine == 0, "removed line numbers"); }
                if (line.kind == DiffLineKind::Added) { sawAdded = true; Expect(line.baselineLine == 0 && line.proposedLine == 2, "added line numbers"); }
            }
        Expect(sawRemoved && sawAdded, "both sides of the change are present");
    }

    // 3. An added file has no baseline side.
    {
        DiffFileInput in = Input("", "x\ny\n");
        in.baselineText = std::nullopt;
        in.baselineDigest.clear();
        auto const view = ProjectNativeDiff(in);
        Expect(view.addedLines == 2 && view.removedLines == 0, "an added file is all additions");
        Expect(view.baselineLines == 0, "an added file has no baseline lines");
    }

    // 4. A deleted file has no proposed side.
    {
        DiffFileInput in = Input("x\ny\n", "");
        in.proposedText = std::nullopt;
        in.proposedDigest.clear();
        auto const view = ProjectNativeDiff(in);
        Expect(view.removedLines == 2 && view.addedLines == 0, "a deleted file is all removals");
    }

    // 5. Unverified bytes are refused, never diffed.
    {
        auto in = Input("a\n", "b\n");
        in.proposedDigest = std::string(64, '0');
        auto const view = ProjectNativeDiff(in);
        Expect(view.state == DiffContentState::IntegrityFailed, "a digest mismatch is reported");
        Expect(view.hunks.empty(), "no diff is shown for unverified bytes");
    }

    // 6. Binary content is refused with its state.
    {
        auto in = Input(std::string("a\0b", 3), std::string("a\0c", 3));
        auto const view = ProjectNativeDiff(in);
        Expect(view.state == DiffContentState::BinaryUnsupported, "binary content is refused");
    }

    // 7. Long unchanged runs are elided with an explicit marker.
    {
        std::string baseline, proposed;
        for (int i = 0; i < 60; ++i) baseline += "line " + std::to_string(i) + "\n";
        proposed = baseline;
        proposed.replace(proposed.find("line 30"), 7, "LINE 30");
        auto const view = ProjectNativeDiff(Input(baseline, proposed));
        bool sawElision = CountKind(view, DiffLineKind::Elided) > 0;
        Expect(sawElision, "a long unchanged run is elided, not dropped");
        int changedHunks = 0;
        for (auto const& hunk : view.hunks)
            for (auto const& line : hunk.lines)
                if (line.kind == DiffLineKind::Added || line.kind == DiffLineKind::Removed)
                {
                    ++changedHunks;
                    break;
                }
        Expect(changedHunks == 1, "the change is contained in exactly one hunk");
    }

    // 8. The algorithm is bounded and says so.
    {
        std::string a, b;
        for (int i = 0; i < 3000; ++i) { a += "a" + std::to_string(i) + "\n"; b += "b" + std::to_string(i) + "\n"; }
        auto const view = ProjectNativeDiff(Input(a, b), 3, 1'000'000);
        Expect(view.limited, "an oversized comparison is reported as limited");
        Expect(view.hunks.empty(), "a limited comparison shows no fabricated hunks");
        Expect(!view.limitationEn.empty(), "a limited comparison says why");
    }

    // 9. Search is case-insensitive, bounded and ordered.
    {
        auto const view = ProjectNativeDiff(Input("Alpha\nbeta\nGAMMA\n", "Alpha\nBETA\ngamma\n"));
        auto const matches = FindInDiff(view, "alpha");
        Expect(matches.size() == 1, "a case-insensitive match is found");
        auto const bounded = FindInDiff(view, "a", 2);
        Expect(bounded.size() <= 2, "the search result is bounded");
    }

    // 10. Unavailable content reports metadata only with its reason.
    {
        DiffFileInput in;
        in.projectRelativePath = "big.bin";
        in.state = DiffContentState::SizeLimit;
        in.limitationEn = "The file exceeds the inspection limit.";
        auto const view = ProjectNativeDiff(in);
        Expect(view.hunks.empty(), "no diff for unavailable content");
        Expect(view.state == DiffContentState::SizeLimit, "the state is preserved");
        Expect(view.limitationEn == "The file exceeds the inspection limit.", "the reason is preserved");
    }

    // 11. Determinism: every projected field is identical for identical input.
    {
        auto const a = ProjectNativeDiff(Input("1\n2\n3\n", "1\nx\n3\n"));
        auto const b = ProjectNativeDiff(Input("1\n2\n3\n", "1\nx\n3\n"));
        Expect(!a.hunks.empty() && a.addedLines == 1 && a.removedLines == 1,
               "the determinism check compares a non-trivial diff");
        Expect(Serialize(a) == Serialize(b), "the same input gives the identical projected structure");
        Expect(!Serialize(a).empty(), "the serialized structure records fields");
    }

    std::cout << "\n" << (g_failures == 0 ? "PASS" : "FAIL") << ": " << g_checks
              << " native-diff checks executed, " << g_failures << " failed\n";
    return g_failures == 0 ? 0 : 1;
}
