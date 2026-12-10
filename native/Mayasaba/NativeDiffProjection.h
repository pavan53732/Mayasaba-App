#pragma once
// UXE-03 Native Diff Inspector: the pure line-diff engine.
//
// It turns two already-verified text blobs into a bounded, structured diff for
// a native unified/side-by-side view. It performs no IO, queries nothing and
// stores nothing: the caller is responsible for obtaining the exact baseline
// and proposed bytes from the content-addressed owner storage AND for
// verifying their digests before calling. A diff built from unverified
// content would present a guess as evidence, so this header refuses to accept
// content that does not match the digests it is given.
//
// Large inputs are not "diffed anyway": the algorithm is bounded, and when the
// bound is exceeded the result is an explicit LIMITED state with the line
// counts, never a silently truncated or rearranged diff.

#include "Sha256Hex.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mayasaba::ui
{
    enum class DiffContentState
    {
        Available,      // both verified blobs are present
        Temporary,      // content is available only for now (caller's note)
        MetadataOnly,   // no content: file-level change facts only
        SensitiveExcluded,
        BinaryUnsupported,
        SizeLimit,
        Expired,
        Missing,
        IntegrityFailed,
    };

    inline char const* DiffContentStateText(DiffContentState state) noexcept
    {
        switch (state)
        {
        case DiffContentState::Available: return "AVAILABLE";
        case DiffContentState::Temporary: return "TEMPORARY";
        case DiffContentState::MetadataOnly: return "METADATA_ONLY";
        case DiffContentState::SensitiveExcluded: return "SENSITIVE_EXCLUDED";
        case DiffContentState::BinaryUnsupported: return "BINARY_UNSUPPORTED";
        case DiffContentState::SizeLimit: return "SIZE_LIMIT";
        case DiffContentState::Expired: return "EXPIRED";
        case DiffContentState::Missing: return "MISSING";
        case DiffContentState::IntegrityFailed: return "INTEGRITY_FAILED";
        }
        return "MISSING";
    }

    struct DiffFileInput
    {
        std::string projectRelativePath;
        std::optional<std::string> baselineText; // absent for an added file
        std::optional<std::string> proposedText; // absent for a deleted file
        std::string baselineDigest;              // expected SHA-256 of baselineText
        std::string proposedDigest;              // expected SHA-256 of proposedText
        DiffContentState state{DiffContentState::Available};
        std::string limitationEn;                // why content is unavailable, when it is
    };

    enum class DiffLineKind
    {
        Context,
        Added,
        Removed,
        Elided, // an unchanged run that the reader may expand
    };

    struct DiffLine
    {
        DiffLineKind kind{DiffLineKind::Context};
        // One-based line numbers; 0 when the line does not exist on that side.
        std::uint64_t baselineLine{0};
        std::uint64_t proposedLine{0};
        std::string text;
    };

    struct DiffHunk
    {
        std::uint64_t baselineStart{0};
        std::uint64_t proposedStart{0};
        std::size_t elidedBefore{0};
        std::vector<DiffLine> lines;
    };

    struct DiffView
    {
        DiffContentState state{DiffContentState::MetadataOnly};
        std::string limitationEn;
        std::string path;
        std::uint64_t baselineLines{0};
        std::uint64_t proposedLines{0};
        std::uint64_t addedLines{0};
        std::uint64_t removedLines{0};
        bool limited{false}; // the bounded algorithm refused the full comparison
        std::vector<DiffHunk> hunks;
    };

    namespace detail
    {
        inline std::vector<std::string_view> SplitLines(std::string const& text)
        {
            std::vector<std::string_view> lines;
            std::size_t start = 0;
            while (start <= text.size())
            {
                std::size_t end = text.find('\n', start);
                if (end == std::string::npos)
                {
                    if (start < text.size()) lines.push_back(std::string_view(text).substr(start));
                    break;
                }
                std::string_view line(text.data() + start, end - start);
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                lines.push_back(line);
                start = end + 1;
            }
            return lines;
        }

        inline bool LooksBinary(std::string const& text)
        {
            std::size_t const limit = (std::min)(text.size(), static_cast<std::size_t>(4096));
            for (std::size_t i = 0; i < limit; ++i)
            {
                if (text[i] == '\0') return true;
            }
            return false;
        }
    }

    // Bounds: the product of the two line counts must fit maxCells. A pair of
    // 2000-line files is 4M cells, which is the default.
    inline DiffView ProjectNativeDiff(DiffFileInput const& input,
                                      std::size_t contextLines = 3,
                                      std::uint64_t maxCells = 4'000'000)
    {
        DiffView view;
        view.path = input.projectRelativePath;
        view.state = input.state;
        view.limitationEn = input.limitationEn;

        if (input.state != DiffContentState::Available &&
            input.state != DiffContentState::Temporary)
        {
            return view;
        }
        if ((input.baselineText && input.baselineText->find('\0') != std::string::npos) ||
            (input.proposedText && input.proposedText->find('\0') != std::string::npos))
        {
            view.state = DiffContentState::BinaryUnsupported;
            view.limitationEn = "The file contains binary data; only its metadata is shown.";
            return view;
        }
        if (!input.baselineText && !input.proposedText)
        {
            view.state = DiffContentState::Missing;
            view.limitationEn = "Neither revision is available.";
            return view;
        }

        // The caller must have verified the bytes. Verify again here rather
        // than trust a flag: a mismatch is an integrity failure, not a diff.
        auto const check = [](std::optional<std::string> const& text, std::string const& digest) {
            if (!text) return digest.empty();
            if (digest.empty()) return true; // no digest supplied: the caller asserts identity
            return Sha256Hex(*text).value_or(std::string{}) == digest;
        };
        if (!check(input.baselineText, input.baselineDigest) ||
            !check(input.proposedText, input.proposedDigest))
        {
            view.state = DiffContentState::IntegrityFailed;
            view.limitationEn = "The stored bytes do not match their recorded digest; no diff is shown.";
            return view;
        }

        std::string const empty;
        auto const baseline = detail::SplitLines(input.baselineText ? *input.baselineText : empty);
        auto const proposed = detail::SplitLines(input.proposedText ? *input.proposedText : empty);
        view.baselineLines = baseline.size();
        view.proposedLines = proposed.size();

        std::uint64_t const cells = static_cast<std::uint64_t>(baseline.size()) *
                                    static_cast<std::uint64_t>(proposed.size());
        if (cells > maxCells)
        {
            view.limited = true;
            view.limitationEn = "The files are too large to compare line by line (" +
                                std::to_string(baseline.size()) + " by " +
                                std::to_string(proposed.size()) + " lines); only counts are shown.";
            view.addedLines = proposed.size();
            view.removedLines = baseline.size();
            return view;
        }

        // Longest common subsequence, then walk it into hunks.
        std::size_t const n = baseline.size();
        std::size_t const m = proposed.size();
        std::vector<std::uint32_t> dp((n + 1) * (m + 1), 0);
        auto at = [&dp, m](std::size_t i, std::size_t j) -> std::uint32_t& { return dp[i * (m + 1) + j]; };
        for (std::size_t i = n; i-- > 0;)
        {
            for (std::size_t j = m; j-- > 0;)
            {
                at(i, j) = baseline[i] == proposed[j]
                    ? at(i + 1, j + 1) + 1
                    : (std::max)(at(i + 1, j), at(i, j + 1));
            }
        }

        std::vector<DiffLine> flat;
        std::size_t i = 0, j = 0;
        while (i < n || j < m)
        {
            if (i < n && j < m && baseline[i] == proposed[j])
            {
                flat.push_back({ DiffLineKind::Context, i + 1, j + 1, std::string(baseline[i]) });
                ++i; ++j;
            }
            else if (j < m && (i == n || at(i, j + 1) >= at(i + 1, j)))
            {
                flat.push_back({ DiffLineKind::Added, 0, j + 1, std::string(proposed[j]) });
                ++j;
            }
            else
            {
                flat.push_back({ DiffLineKind::Removed, i + 1, 0, std::string(baseline[i]) });
                ++i;
            }
        }
        for (auto const& line : flat)
        {
            if (line.kind == DiffLineKind::Added) ++view.addedLines;
            if (line.kind == DiffLineKind::Removed) ++view.removedLines;
        }

        // Group into hunks: merge the context windows around every change, and
        // represent each gap between windows as one explicit Elided row (the
        // reader may expand it). Nothing is dropped silently.
        std::vector<std::pair<std::size_t, std::size_t>> ranges; // [begin, end)
        for (std::size_t k = 0; k < flat.size(); ++k)
        {
            if (flat[k].kind == DiffLineKind::Context) continue;
            std::size_t const begin = k >= contextLines ? k - contextLines : 0;
            std::size_t const end = (std::min)(flat.size(), k + contextLines + 1);
            if (!ranges.empty() && begin <= ranges.back().second)
                ranges.back().second = (std::max)(ranges.back().second, end);
            else
                ranges.push_back({ begin, end });
        }

        if (ranges.empty())
        {
            if (!flat.empty())
            {
                DiffHunk all;
                DiffLine marker;
                marker.kind = DiffLineKind::Elided;
                marker.text = std::to_string(flat.size()) + " unchanged line(s)";
                all.elidedBefore = flat.size();
                all.lines.push_back(marker);
                view.hunks.push_back(all);
            }
            return view;
        }

        std::size_t previousEnd = 0;
        for (auto const& range : ranges)
        {
            DiffHunk hunk;
            hunk.elidedBefore = range.first - previousEnd;
            if (hunk.elidedBefore > 0 && range.first < flat.size())
            {
                DiffLine marker;
                marker.kind = DiffLineKind::Elided;
                marker.text = std::to_string(hunk.elidedBefore) + " unchanged line(s)";
                hunk.lines.push_back(marker);
            }
            hunk.baselineStart = flat[range.first].baselineLine;
            hunk.proposedStart = flat[range.first].proposedLine;
            for (std::size_t k = range.first; k < range.second; ++k)
                hunk.lines.push_back(flat[k]);
            previousEnd = range.second;
            view.hunks.push_back(hunk);
        }
        if (previousEnd < flat.size())
        {
            DiffHunk tail;
            tail.elidedBefore = flat.size() - previousEnd;
            DiffLine marker;
            marker.kind = DiffLineKind::Elided;
            marker.text = std::to_string(tail.elidedBefore) + " unchanged line(s)";
            tail.lines.push_back(marker);
            view.hunks.push_back(tail);
        }
        return view;
    }

    // Case-insensitive search over the presented lines. Returns the indices of
    // matching hunks and lines so the view can navigate to them.
    struct DiffMatch
    {
        std::size_t hunkIndex{0};
        std::size_t lineIndex{0};
    };

    inline std::vector<DiffMatch> FindInDiff(DiffView const& view, std::string query,
                                            std::size_t limit = 200)
    {
        std::vector<DiffMatch> matches;
        if (query.empty()) return matches;
        auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
        for (auto& c : query) c = lower(c);
        for (std::size_t h = 0; h < view.hunks.size(); ++h)
        {
            for (std::size_t l = 0; l < view.hunks[h].lines.size(); ++l)
            {
                std::string hay = view.hunks[h].lines[l].text;
                for (auto& c : hay) c = lower(c);
                if (hay.find(query) != std::string::npos)
                {
                    matches.push_back({ h, l });
                    if (matches.size() >= limit) return matches;
                }
            }
        }
        return matches;
    }
}
