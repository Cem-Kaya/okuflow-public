#include "uct_text_internal.hpp"

namespace okuflow::uct {

// --- Overlay model -----------------------------------------------------------

OverlayModel::OverlayModel(ModelTuning tuning)
    : tuning_(tuning)
{
}

void OverlayModel::Reset()
{
    lines_.clear();
    pending_.clear();
    pendingEvidenceStamp_ = {};
    pendingEvidenceDigest_.clear();
    pendingEvidenceAuthority_ = 0;
    immutableConflictRects_.clear();
    immutableConflictSaturated_ = false;
    immutable_ = false;
    immutableFullPreparing_ = false;
    immutableAdmission_ = ImmutableAdmission::Corroborated;
    liveCamera_ = false;
}

bool OverlayModel::ResumeImmutableMedia(const SourceStamp& selected)
{
    if (!immutable_ || lines_.isEmpty() ||
        std::any_of(lines_.begin(), lines_.end(), [&](const auto& line) {
            return !line.provenance.SameScene(selected) || line.provenance.frameSeq != selected.frameSeq ||
                line.provenance.timestampMs != selected.timestampMs;
        })) return false;
    immutable_ = false;
    immutableFullPreparing_ = false;
    liveCamera_ = false;
    pending_.clear(); // selected-only OCR is never a second advancing observation
    pendingEvidenceStamp_ = {};
    pendingEvidenceDigest_.clear();
    pendingEvidenceAuthority_ = 0;
    return true;
}

AdmitVerdict OverlayModel::Admit(const RecognitionResult& result, const SourceStamp& current,
                                 const ProbeFrame* latestProbe, std::int64_t nowMs, const RegionalPreflight& preflight)
{
    return AdmitImpl(result, current, latestProbe, nowMs, false, nullptr, false, false, preflight);
}

AdmitVerdict OverlayModel::AdmitLiveCamera(const RecognitionResult& result, const SourceStamp& current,
                                           const ProbeFrame* latestProbe, std::int64_t nowMs, const RegionalPreflight& preflight)
{
    return AdmitImpl(result, current, latestProbe, nowMs, false, nullptr, false, true, preflight);
}

AdmitVerdict OverlayModel::AdmitImmutable(const RecognitionResult& result,
                                          const SourceStamp& selectedFrame, std::int64_t nowMs,
                                          const RecognitionResult* corroboration,
                                          ImmutableAdmission admission)
{
    if (!result.output.ok || result.output.cancelled) return AdmitVerdict::kFailed;
    if (result.stamp.frameSeq != selectedFrame.frameSeq ||
        (admission == ImmutableAdmission::Standalone &&
            (result.stamp.timestampMs != selectedFrame.timestampMs ||
             result.reference.stamp.timestampMs != result.stamp.timestampMs)) ||
        result.stamp.immutableCorroboration != selectedFrame.immutableCorroboration ||
        result.reference.stamp.immutableCorroboration != result.stamp.immutableCorroboration ||
        !result.stamp.immutableCorroboration.MatchesSelected(result.stamp.frameSeq, result.stamp.timestampMs) ||
        !result.reference.stamp.SameScene(result.stamp) ||
        result.reference.stamp.frameSeq != result.stamp.frameSeq) return AdmitVerdict::kStaleScene;
    const auto& before = pendingEvidenceStamp_;
    const auto& after = result.stamp;
    const auto& a = before.viewTransform;
    const auto& b = after.viewTransform;
    const bool sameInput = immutable_ && immutableAdmission_ == admission && before.SameScene(after) &&
        before.frameSeq == after.frameSeq && before.timestampMs == after.timestampMs &&
        before.immutableCorroboration == after.immutableCorroboration &&
        before.viewportWidth == after.viewportWidth && before.viewportHeight == after.viewportHeight &&
        a.valid == b.valid && a.sourceX == b.sourceX && a.sourceY == b.sourceY &&
        a.sourceWidth == b.sourceWidth && a.sourceHeight == b.sourceHeight &&
        a.destinationX == b.destinationX && a.destinationY == b.destinationY &&
        a.destinationWidth == b.destinationWidth && a.destinationHeight == b.destinationHeight &&
        before.temporallySmoothed == after.temporallySmoothed &&
        before.historyEpoch == after.historyEpoch && before.seedFrameSeq == after.seedFrameSeq &&
        before.blendFrameCount == after.blendFrameCount && before.temporalAlpha == after.temporalAlpha &&
        before.holdDisplay == after.holdDisplay && before.holdAcquisition == after.holdAcquisition &&
        pendingEvidenceAuthority_ == result.authority &&
        pendingDigestKind_ == result.sourcePixelDigestKind &&
        pendingEvidenceDigest_.size() == 32 && result.sourcePixelDigest.size() == 32 &&
        pendingEvidenceDigest_ == result.sourcePixelDigest;
    // A visible-detail result examined one region of the same pixels. It is
    // never a standalone observation: without the exact retained input it
    // would erase everything outside its region, so it is refused.
    const QRect jobRect(0, 0, static_cast<int>(after.viewportWidth), static_cast<int>(after.viewportHeight));
    const bool regional = !result.output.detailRegionPx.isEmpty() &&
                          result.output.detailRegionPx.intersected(jobRect) != jobRect;
    if (regional && !sameInput) return AdmitVerdict::kStaleScene;
    if (sameInput && !regional && admission == ImmutableAdmission::Standalone &&
        immutableFullPreparing_ && !result.output.backendPreparing) {
        // The startup fallback is provisional, not an independent witness
        // against the preferred engine's full read of these exact pixels.
        // Build a fresh candidate so spelling/case differences do not create
        // permanent conflict masks. Keep the prior artifact on failed/empty
        // preparation; no source reference or geometry is transferred.
        OverlayModel preferred = *this;
        preferred.Reset(); // preserves monotonic line IDs
        const auto verdict = preferred.AdmitImmutable(result, selectedFrame, nowMs, nullptr, admission);
        if (verdict == AdmitVerdict::kAccepted) *this = std::move(preferred);
        return verdict;
    }
    QVector<AcceptedLine> previous;
    if (sameInput) {
        // A region also keeps earlier reading-only lines; the merge promotes
        // a token in place only when this pair independently proves it.
        for (const auto& line : lines_)
            if (line.provenance.SameScene(after) && line.provenance.frameSeq == after.frameSeq &&
                line.provenance.timestampMs == after.timestampMs &&
                ((line.words.isEmpty() && line.readingTokens.isEmpty() && !line.protectedSceneRects.isEmpty()) ||
                 (regional ? IsReadable(line, nowMs, after.frameSeq) : IsShown(line, nowMs, after.frameSeq))))
                previous.push_back(line);
    }
    const auto nextId = nextLineId_;
    const auto verdict = AdmitImpl(result, selectedFrame, nullptr, nowMs, true, corroboration,
                                  false, false, {}, admission);
    if (verdict == AdmitVerdict::kFailed || verdict == AdmitVerdict::kStaleScene) return verdict;
    if (!regional) immutableFullPreparing_ = result.output.backendPreparing;
    if (!sameInput) {
        immutableConflictRects_.clear();
        immutableConflictSaturated_ = false;
    }
    const bool blocked = ApplyImmutableConflictBlocks(lines_);
    if (previous.isEmpty()) {
        if (blocked || immutableConflictSaturated_) {
            return std::any_of(lines_.begin(), lines_.end(), [&](const auto& line) {
                return IsShown(line, nowMs, after.frameSeq);
            }) ? AdmitVerdict::kAccepted : AdmitVerdict::kContentMoved;
        }
        return verdict;
    }
    // AdmitImpl's incoming IDs are provisional for an exact-input merge.
    // Allocate them only inside successful candidate transactions below.
    nextLineId_ = nextId;
    return MergeImmutableCoverage(previous, verdict, nowMs, after.frameSeq);
}

bool OverlayModel::ApplyImmutableConflictBlocks(QVector<AcceptedLine>& lines) const
{
    if (immutableConflictSaturated_) { lines.clear(); return true; }
    if (immutableConflictRects_.isEmpty()) return false;
    // At most 8192 exact-input blocks. Typical words inspect only their own
    // vertical neighborhood rather than every conflict elsewhere on the page.
    std::array<QVector<int>, 64> rows;
    const auto range = [](const QRectF& rect) {
        return std::pair{static_cast<int>(std::clamp(std::floor(rect.top() * 64), 0., 63.)),
                         static_cast<int>(std::clamp(std::floor(rect.bottom() * 64), 0., 63.))};
    };
    for (int i = 0; i < immutableConflictRects_.size(); ++i) {
        const auto [first, last] = range(immutableConflictRects_[i]);
        for (int row = first; row <= last; ++row) rows[row].push_back(i);
    }
    bool changed = false;
    QVector<AcceptedLine> retained;
    for (auto& line : lines) {
        auto indexes = line.readingWordIndices;
        if (indexes.isEmpty()) {
            int word = 0;
            for (const auto& token : line.readingTokens) indexes.push_back(token.isEmpty() ? -1 : word++);
        }
        bool lineChanged = false;
        for (qsizetype t = 0; t < indexes.size(); ++t) {
            const int index = indexes[t];
            if (index < 0 || index >= line.words.size()) continue;
            auto& word = line.words[index];
            const QRectF rect = word.sceneRect.translated(line.sceneOffset);
            const auto [first, last] = range(rect);
            bool conflict = false;
            for (int row = first; !conflict && row <= last; ++row)
                for (const auto block : rows[row])
                    if (immutableConflictRects_[block].intersects(rect)) { conflict = true; break; }
            if (!conflict) continue;
            word.glyphEligible = false;
            indexes[t] = -1;
            line.readingTokens[t].clear();
            ++line.omittedWords;
            lineChanged = changed = true;
        }
        if (lineChanged) line.readingWordIndices = std::move(indexes);
        if (!line.protectedSceneRects.isEmpty() ||
            std::any_of(line.readingTokens.begin(), line.readingTokens.end(),
                [](const QString& token) { return !token.isEmpty(); })) retained.push_back(std::move(line));
    }
    lines = std::move(retained);
    return changed;
}

AdmitVerdict OverlayModel::MergeImmutableCoverage(const QVector<AcceptedLine>& previous,
                                                 AdmitVerdict verdict, std::int64_t nowMs,
                                                 std::uint64_t selectedFrameSeq)
{
    // A finite union of ONE selected source, never a history of frames. Count
    // retired reading-only slots too: repeated refinement cannot grow indexes,
    // tokens or protected rectangles without bound.
    constexpr qsizetype maximumLines = 1024, maximumWords = 8192;
    constexpr qsizetype maximumTokens = maximumWords * 4, maximumProtected = maximumWords * 4;
    QVector<AcceptedLine> incoming = std::move(lines_);
    QVector<AcceptedLine> retained;
    qsizetype wordCount = 0, tokenCount = 0, protectedCount = 0;
    for (const auto& line : previous) {
        if (retained.size() >= maximumLines || wordCount + line.words.size() > maximumWords ||
            tokenCount + line.readingTokens.size() > maximumTokens ||
            protectedCount + line.protectedSceneRects.size() > maximumProtected) break;
        retained.push_back(line);
        wordCount += line.words.size();
        tokenCount += line.readingTokens.size();
        protectedCount += line.protectedSceneRects.size();
    }
    const auto absolute = [](const AcceptedLine& line, const AcceptedWord& word) {
        return word.sceneRect.translated(line.sceneOffset);
    };
    // Tilted words compare their oriented shapes: bounding boxes of two
    // neighbouring rotated words overlap even when their ink does not.
    const auto shape = [](const AcceptedLine& line, const AcceptedWord& word) {
        return word.sceneQuad.valid ? word.sceneQuad.Translated(line.sceneOffset)
                                    : TextQuad::FromRect(word.sceneRect.translated(line.sceneOffset));
    };
    const auto strongOverlap = [](const TextQuad& left, const TextQuad& right) {
        const double smaller = std::min(QuadArea(left), QuadArea(right));
        return smaller > 0 && QuadIntersectionArea(left, right) >= smaller * .5;
    };
    // Immutable pages can be dense. A fixed vertical index keeps ordinary
    // row-local refinement from comparing every word with every old line.
    std::array<QVector<qsizetype>, 64> rows;
    const auto rowRange = [](const QRectF& rect) {
        return std::pair{static_cast<int>(std::clamp(std::floor(rect.top() * 64), 0., 63.)),
                         static_cast<int>(std::clamp(std::floor(rect.bottom() * 64), 0., 63.))};
    };
    const auto indexLine = [&](qsizetype index) {
        const auto& line = retained[index];
        QRectF bounds = line.sceneRect;
        // Loose uncertainty can reach another row even when the accepted
        // glyphs and the reading line do not. Index that protection too.
        for (const auto& rect : line.protectedSceneRects) bounds = bounds.united(rect);
        const auto [first, last] = rowRange(bounds.translated(line.sceneOffset));
        for (int row = first; row <= last; ++row) rows[row].push_back(index);
    };
    const auto nearby = [&](const QRectF& rect) {
        const auto [first, last] = rowRange(rect);
        // One row is already unique and in increasing line order (indexLine
        // only ever appends larger indexes), so the common small-word case
        // needs neither the hash set nor the sort below. This runs once per
        // incoming word on the admission path, where a dense page would
        // otherwise allocate a QSet for every word.
        if (first == last) return rows[first];
        QVector<qsizetype> indexes;
        QSet<qsizetype> seen;
        for (int row = first; row <= last; ++row)
            for (const auto index : rows[row])
                if (!seen.contains(index)) { seen.insert(index); indexes.push_back(index); }
        std::sort(indexes.begin(), indexes.end());
        return indexes;
    };
    for (qsizetype i = 0; i < retained.size(); ++i) indexLine(i);
    bool conflict = false;
    const auto block = [&](const QRectF& rect) {
        if (std::find(immutableConflictRects_.begin(), immutableConflictRects_.end(), rect) != immutableConflictRects_.end()) return;
        if (immutableConflictRects_.size() >= maximumWords) { immutableConflictSaturated_ = true; return; }
        immutableConflictRects_.push_back(rect);
    };
    for (qsizetype n = 0; n < incoming.size(); ++n) {
        if (!IsShown(incoming[n], nowMs, selectedFrameSeq)) continue;
        for (const auto o : nearby(incoming[n].sceneRect.translated(incoming[n].sceneOffset))) {
            if (!incoming[n].sceneRect.translated(incoming[n].sceneOffset).intersects(
                    retained[o].sceneRect.translated(retained[o].sceneOffset))) continue;
            for (const auto& oldWord : retained[o].words) {
                if (!oldWord.glyphEligible) continue;
                for (const auto& newWord : incoming[n].words) {
                    if (newWord.glyphEligible && oldWord.text != newWord.text &&
                        strongOverlap(shape(retained[o], oldWord), shape(incoming[n], newWord))) {
                        conflict = true;
                        block(absolute(retained[o], oldWord));
                        block(absolute(incoming[n], newWord));
                    }
                }
            }
        }
    }
    // A disagreement names only its old/new word regions. Safe sibling words
    // retain their complete objects and indexes; no punctuation/case/letter
    // equivalence is invented. Persisting these blocks prevents a later
    // preferred pair from silently resurrecting the same disputed word.
    if (conflict) {
        ApplyImmutableConflictBlocks(retained);
        ApplyImmutableConflictBlocks(incoming);
        for (auto& row : rows) row.clear();
        for (qsizetype i = 0; i < retained.size(); ++i) indexLine(i);
    }

    const auto tokenIndexes = [](const AcceptedLine& line) {
        if (!line.readingWordIndices.isEmpty()) return line.readingWordIndices;
        QVector<int> indexes;
        indexes.reserve(line.readingTokens.size());
        int word = 0;
        for (const auto& token : line.readingTokens) indexes.push_back(token.isEmpty() ? -1 : word++);
        return indexes;
    };
    // Subtract only independently proved glyph bounds. Uncovered source ink
    // (including punctuation at the edge of an earlier uncertainty box) stays
    // protected. Four rectangles per cut and a shared finite cap bound work.
    const auto unprotect = [&](AcceptedLine& line, const TextQuad& proved) {
        const QRectF provedBounds = proved.Bounds();
        for (const auto& risk : line.nonCarvableSceneRects)
            if (QuadIntersectionArea(proved,TextQuad::FromRect(risk.translated(line.sceneOffset))) > 0) return false;
        QVector<QRectF> next;
        const auto carved = MaskKeys(line.carvedSceneRects);
        std::set<ProtectionKey> nextCarved, originals;
        const auto preserve = [&](const QRectF& relative) {
            next.push_back(relative);
            (carved.contains(MaskKey(relative)) ? nextCarved : originals).insert(MaskKey(relative));
        };
        for (const auto& relative : line.protectedSceneRects) {
            const QRectF rect = relative.translated(line.sceneOffset), cut = rect.intersected(provedBounds);
            if (cut.isEmpty()) { preserve(relative); continue; }
            const double area = cut.width()*cut.height();
            const double provedArea = QuadIntersectionArea(proved,TextQuad::FromRect(cut));
            if (provedArea <= 0) { preserve(relative); continue; }
            // A quad's bounding box is not proof of its outer corners. Keep
            // ambiguous protection whole rather than approximate a diagonal
            // cut with rectangles that uncover unproved punctuation.
            if (provedArea < area*(1.0-1e-6)) return false;
            const auto add = [&](const QRectF& r) {
                if (!r.isEmpty()) {
                    const auto remainder = r.translated(-line.sceneOffset);
                    next.push_back(remainder);
                    nextCarved.insert(MaskKey(remainder));
                }
            };
            add(QRectF(rect.left(), rect.top(), rect.width(), cut.top() - rect.top()));
            add(QRectF(rect.left(), cut.bottom(), rect.width(), rect.bottom() - cut.bottom()));
            add(QRectF(rect.left(), cut.top(), cut.left() - rect.left(), cut.height()));
            add(QRectF(cut.right(), cut.top(), rect.right() - cut.right(), cut.height()));
            if (next.size() > maximumProtected) return false;
        }
        const auto count = protectedCount - line.protectedSceneRects.size() + next.size();
        if (count > maximumProtected) return false;
        // A residual can exactly coincide with an untouched original mask.
        // Classification is per geometry: never downgrade the original ink.
        for (const auto& key : originals) nextCarved.erase(key);
        protectedCount = count;
        line.protectedSceneRects = std::move(next);
        line.carvedSceneRects = MaskRects(nextCarved);
        return true;
    };
    const auto trimProvedOmissions = [](AcceptedLine& line) {
        if (!line.protectedSceneRects.isEmpty() || line.omittedWords != 0 ||
            !std::all_of(line.readingWordIndices.begin(), line.readingWordIndices.end(),
                [&](int index) { return index < 0 || line.words[index].glyphEligible; })) return;
        for (qsizetype t = line.readingWordIndices.size(); t-- > 0;)
            if (line.readingWordIndices[t] < 0) {
                line.readingWordIndices.removeAt(t);
                line.readingTokens.removeAt(t);
            }
    };
    const auto retireReadingOnly = [&](AcceptedLine& line, const TextQuad& proved) {
        auto indexes = tokenIndexes(line);
        std::optional<qsizetype> first;
        for (qsizetype t = 0; t < indexes.size(); ++t) {
            const int index = indexes[t];
            if (index >= 0 && index < line.words.size() && !line.words[index].glyphEligible &&
                strongOverlap(shape(line, line.words[index]), proved)) {
                indexes[t] = -1; line.readingTokens[t].clear();
                if (!first) first = t;
            }
        }
        if (first) line.readingWordIndices = std::move(indexes);
        return first;
    };
    QVector<TextQuad> provedFootprints;
    std::optional<qsizetype> protectionCarrier;
    for (qsizetype i=0;i<retained.size();++i)
        if (retained[i].words.isEmpty() && retained[i].readingTokens.isEmpty()&&retained[i].inkOutlines.isEmpty()) { protectionCarrier=i; break; }
    for (qsizetype n = 0; n < incoming.size(); ++n) {
        auto& candidate = incoming[n];
        const auto before = retained; // one bounded COW snapshot per candidate, never per word
        const auto beforeWords = wordCount, beforeTokens = tokenCount, beforeProtection = protectedCount;
        const auto beforeFootprints = provedFootprints.size();
        const auto beforeCarrier = protectionCarrier;
        const auto beforeId = nextLineId_;
        bool committed = false;
        const auto rollback = qScopeGuard([&] {
            if (committed) return;
            retained = before;
            wordCount = beforeWords; tokenCount = beforeTokens; protectedCount = beforeProtection;
            provedFootprints.resize(beforeFootprints); protectionCarrier = beforeCarrier; nextLineId_ = beforeId;
            for (auto& row : rows) row.clear();
            for (qsizetype i = 0; i < retained.size(); ++i) indexLine(i);
        });
        candidate.id = nextLineId_++;
        // A refusal at any late mask/carve/storage decision rolls back every
        // append, retirement, color, index, carrier and classification effect.
        const auto mergeCandidate = [&]() -> bool {
        // Reserve mask storage before admitting any of this candidate's words.
        // A new plate cannot be accepted if its uncertainty would be lost at
        // the cap. Word consumption below is independent of mask ownership.
        if (!candidate.protectedSceneRects.isEmpty() &&
            (protectedCount+candidate.protectedSceneRects.size()>maximumProtected ||
             (!protectionCarrier && retained.size()>=maximumLines))) return false;
        const auto candidateIndexes = tokenIndexes(candidate);
        QVector<bool> keep(candidate.words.size(), false);
        for (const auto index : candidateIndexes)
            if (index >= 0 && index < keep.size()) keep[index] = true;
        for (qsizetype w = 0; w < candidate.words.size(); ++w) {
            if (!keep[w]) continue;
            const auto& word = candidate.words[w];
            const QRectF rect = absolute(candidate, word);
            const TextQuad wordShape = shape(candidate, word);
            const auto neighbors = nearby(rect);
            bool duplicate = false;
            for (const auto o : neighbors) {
                auto& old = retained[o];
                if (!old.sceneRect.translated(old.sceneOffset).intersects(rect)) continue;
                for (auto& existing : old.words)
                    if (existing.glyphEligible && strongOverlap(shape(old, existing), wordShape)) {
                        duplicate = true;
                        // Only matching incoming words with their OWN completed
                        // proof may improve color on this exact selected source.
                        // Retain the old ID/index, geometry, reference and clocks;
                        // a color correction is never a new observation/proof.
                        if (word.glyphEligible && IsShown(candidate, nowMs, selectedFrameSeq) &&
                            word.text == existing.text) {
                            // The old independently proved geometry is what
                            // will be painted. Incoming detector jitter must
                            // neither uncover more ink nor protect that word
                            // against its own retained footprint.
                            provedFootprints.push_back(shape(old, existing));
                            if (word.colors) existing.colors = StableLineColors(*word.colors,
                                existing.colors ? &*existing.colors : &old.colors);
                        }
                    }
            }
            if (duplicate) {
                keep[w] = false;
                continue;
            }
            AcceptedLine* target = nullptr;
            for (const auto o : neighbors)
                if (!retained[o].words.isEmpty() &&
                    retained[o].sceneRect.translated(retained[o].sceneOffset).contains(rect)) {
                    target = &retained[o]; break;
                }
            if (!target) {
                for (const auto o : neighbors) {
                    auto replacement = retained[o];
                    if (!retireReadingOnly(replacement, wordShape)) continue;
                    if (!word.glyphEligible || !IsShown(candidate, nowMs, selectedFrameSeq)) {
                        keep[w] = false; // no duplicate reading-only refresh or self-promotion
                        continue;
                    }
                    // Boundary jitter may extend beyond the old line. Retire
                    // only its unproved duplicate; the new glyph keeps its own
                    // incoming line identity/reference below, never the old
                    // reference or geometry of neighboring proved words.
                    if (!unprotect(replacement, wordShape)) return false;
                    trimProvedOmissions(replacement);
                    tokenCount += replacement.readingTokens.size() - retained[o].readingTokens.size();
                    retained[o] = std::move(replacement);
                }
                continue;
            }
            keep[w] = false; // old reading-only text must not be duplicated either
            if (!word.glyphEligible || !IsShown(candidate, nowMs, selectedFrameSeq)) continue;
            if (wordCount >= maximumWords || tokenCount >= maximumTokens) return false;
            // This eligibility came from the incoming word's OWN completed
            // neighbor proof in AdmitImpl. The old reference grants no new
            // agreement; retain old references/geometry/clocks and indexes.
            auto replacement = *target;
            const auto retiredPosition = retireReadingOnly(replacement, wordShape);
            auto indexes = tokenIndexes(replacement);
            AcceptedWord appended = word;
            if (!appended.layoutGroupId) appended.layoutGroupId = candidate.id;
            appended.sceneRect = rect.translated(-replacement.sceneOffset);
            if (appended.sceneQuad.valid)
                appended.sceneQuad = word.sceneQuad.Translated(candidate.sceneOffset - replacement.sceneOffset);
            const int appendedIndex = static_cast<int>(replacement.words.size());
            replacement.words.push_back(std::move(appended));
            qsizetype position = retiredPosition.value_or(indexes.size());
            for (qsizetype t = 0; !retiredPosition && t < indexes.size(); ++t) {
                const int index = indexes[t];
                if (index >= 0 && index < replacement.words.size() &&
                    absolute(replacement, replacement.words[index]).center().x() > rect.center().x()) {
                    position = t;
                    break;
                }
            }
            indexes.insert(position, appendedIndex);
            replacement.readingTokens.insert(position, word.text);
            replacement.readingWordIndices = std::move(indexes);
            if (!unprotect(replacement, wordShape)) return false;
            // A leading uncertainty marker is unnecessary once every still
            // named token has its own proof and no protected omission remains.
            trimProvedOmissions(replacement);
            tokenCount += replacement.readingTokens.size() - target->readingTokens.size();
            ++wordCount;
            *target = std::move(replacement);
            provedFootprints.push_back(wordShape);
        }
        if (std::none_of(keep.begin(), keep.end(), [](bool value) { return value; })) {
            // Consumed words do not consume their newly observed protection.
            // Retained proof takes precedence, as for incoming fragments:
            // carve ordinary uncertainty with the geometry actually kept;
            // refuse an incompatible semantic-risk artifact whole.
            AcceptedLine masks = candidate;
            masks.words.clear(); masks.readingTokens.clear(); masks.readingWordIndices.clear();
            masks.reference = {}; masks.valid = false;
            protectedCount += masks.protectedSceneRects.size();
            bool fits = true;
            for (const auto o : nearby(candidate.sceneRect.translated(candidate.sceneOffset)))
                for (const auto& word : retained[o].words)
                    if (word.glyphEligible && !masks.protectedSceneRects.isEmpty())
                        fits = unprotect(masks, shape(retained[o], word)) && fits;
            protectedCount -= masks.protectedSceneRects.size();
            if (!fits) return false;
            if (masks.protectedSceneRects.isEmpty()) return true;
            // Optional ink is not mask metadata: retain its own exact-input
            // reference and lifetime, never borrow a containing reading owner's.
            // Empty reading tokens preserve the mask-only branch's semantics.
            if (!candidate.inkOutlines.isEmpty() && candidate.reference.valid &&
                HasCurrentPixels(candidate, nowMs, selectedFrameSeq))
            {
                std::optional<qsizetype> owner;
                for (const auto o : nearby(candidate.sceneRect.translated(candidate.sceneOffset)))
                    if (retained[o].words.isEmpty() && retained[o].readingTokens.isEmpty() &&
                        !retained[o].inkOutlines.isEmpty() && retained[o].sceneRect == masks.sceneRect &&
                        retained[o].sceneOffset == masks.sceneOffset &&
                        MaskKeys(retained[o].protectedSceneRects) == MaskKeys(masks.protectedSceneRects))
                    {
                        owner = o;
                        break;
                    }
                int regions = 0, vertices = 0;
                for (qsizetype o = 0; o < retained.size(); ++o)
                    if (!owner || o != *owner)
                        for (const auto &outline : retained[o].inkOutlines)
                            if (outline.geometry)
                            {
                                ++regions;
                                vertices += outline.vertices;
                            }
                for (const auto &outline : masks.inkOutlines)
                    if (outline.geometry)
                    {
                        ++regions;
                        vertices += outline.vertices;
                    }
                if (regions <= ink::MaximumRegions && vertices <= ink::MaximumVertices &&
                    (owner || retained.size() < maximumLines))
                {
                    masks.reference = candidate.reference;
                    masks.valid = candidate.valid;
                    if (owner)
                    {
                        const auto &old = retained[*owner];
                        for (const auto &risk : old.nonCarvableSceneRects)
                            if (!masks.nonCarvableSceneRects.contains(risk))
                                masks.nonCarvableSceneRects.push_back(risk);
                        auto carved = MaskKeys(masks.carvedSceneRects);
                        const auto priorCarved = MaskKeys(old.carvedSceneRects);
                        for (auto it = carved.begin(); it != carved.end();)
                            if (!priorCarved.contains(*it))
                                it = carved.erase(it);
                            else
                                ++it;
                        masks.carvedSceneRects = MaskRects(carved);
                        masks.id = old.id;
                        protectedCount -= old.protectedSceneRects.size();
                        retained[*owner] = std::move(masks);
                        protectedCount += retained[*owner].protectedSceneRects.size();
                    }
                    else
                    {
                        protectedCount += masks.protectedSceneRects.size();
                        retained.push_back(std::move(masks));
                    }
                    for (auto &row : rows)
                        row.clear();
                    for (qsizetype i = 0; i < retained.size(); ++i)
                        indexLine(i);
                    return true;
                }
            }
            masks.inkOutlines.clear(); // storage refusal keeps ordinary protection intact
            // Reuse a containing reading owner without altering its words,
            // typography, reference or clocks. A mask-only carrier is needed
            // only when there is no such owner.
            auto maskOwner = protectionCarrier;
            for (const auto o : nearby(candidate.sceneRect.translated(candidate.sceneOffset)))
                if (!retained[o].words.isEmpty() &&
                    retained[o]
                        .sceneRect.translated(retained[o].sceneOffset)
                        .contains(candidate.sceneRect.translated(candidate.sceneOffset)))
                {
                    maskOwner = o;
                    break;
                }
            if (!maskOwner)
            {
                protectionCarrier = retained.size();
                protectedCount += masks.protectedSceneRects.size();
                retained.push_back(std::move(masks));
            }
            else
            {
                auto& carrier = retained[*maskOwner];
                auto carrierMasks = MaskKeys(carrier.protectedSceneRects);
                auto carrierCarved = MaskKeys(carrier.carvedSceneRects);
                const auto incomingCarved = MaskKeys(masks.carvedSceneRects);
                for (const auto& mask : masks.protectedSceneRects) {
                    const auto relative = mask.translated(masks.sceneOffset - carrier.sceneOffset);
                    const auto key = MaskKey(relative);
                    if (carrierMasks.insert(key).second) {
                        carrier.protectedSceneRects.push_back(relative); ++protectedCount;
                        if (incomingCarved.contains(MaskKey(mask))) carrierCarved.insert(key);
                    }
                    if (!incomingCarved.contains(MaskKey(mask))) carrierCarved.erase(key);
                    if (masks.nonCarvableSceneRects.contains(mask) && !carrier.nonCarvableSceneRects.contains(relative))
                        carrier.nonCarvableSceneRects.push_back(relative);
                    if (carrier.words.isEmpty()) carrier.sceneRect = carrier.sceneRect.united(relative);
                }
                carrier.carvedSceneRects = MaskRects(carrierCarved);
            }
            for (auto& row : rows) row.clear();
            for (qsizetype i = 0; i < retained.size(); ++i) indexLine(i);
            return true;
        }
        AcceptedLine fragment = candidate;
        fragment.words.clear(); fragment.readingTokens.clear(); fragment.readingWordIndices.clear();
        QRectF bounds;
        for (qsizetype t = 0; t < candidateIndexes.size(); ++t) {
            const int index = candidateIndexes[t];
            if (index < 0) { fragment.readingTokens.push_back({}); continue; }
            if (index >= candidate.words.size() || !keep[index]) continue;
            fragment.words.push_back(candidate.words[index]);
            fragment.readingTokens.push_back(candidate.words[index].text);
            bounds = bounds.united(candidate.words[index].sceneRect);
        }
        if (fragment.words.isEmpty() || retained.size() >= maximumLines ||
            wordCount + fragment.words.size() > maximumWords ||
            tokenCount + fragment.readingTokens.size() > maximumTokens ||
            protectedCount + fragment.protectedSceneRects.size() > maximumProtected) return false;
        fragment.sceneRect = bounds;
        // Incoming uncertainty cannot clip the old independently proved ink.
        bool fits = true;
        protectedCount += fragment.protectedSceneRects.size();
        for (const auto o : nearby(candidate.sceneRect.translated(candidate.sceneOffset))) {
            const auto& old = retained[o];
            for (const auto& word : old.words)
                if (word.glyphEligible && !fragment.protectedSceneRects.isEmpty())
                    fits = unprotect(fragment, shape(old, word)) && fits;
        }
        if (!fits) return false;
        if (IsShown(fragment, nowMs, selectedFrameSeq))
            for (const auto& word : fragment.words)
                if (word.glyphEligible) provedFootprints.push_back(shape(fragment, word));
        wordCount += fragment.words.size(); tokenCount += fragment.readingTokens.size();
        retained.push_back(std::move(fragment));
        indexLine(retained.size() - 1);
        return true;
        };
        committed = mergeCandidate();
        // Complete cross-owner subtraction in the same transaction. Storage
        // gained by carving must fit alongside this candidate's words/masks.
        for (qsizetype f = beforeFootprints; committed && f < provedFootprints.size(); ++f)
            for (const auto index : nearby(provedFootprints[f].Bounds()))
                if (!retained[index].protectedSceneRects.isEmpty() &&
                    !unprotect(retained[index], provedFootprints[f])) { committed = false; break; }
    }
    lines_ = std::move(retained);
    int outlineRegions = 0, outlineVertices = 0;
    for (auto &line : lines_)
    {
        QVector<ink::Outline> bounded;
        for (auto &outline : line.inkOutlines)
            if (outline.geometry && outlineRegions < ink::MaximumRegions &&
                outlineVertices + outline.vertices <= ink::MaximumVertices)
            {
                ++outlineRegions;
                outlineVertices += outline.vertices;
                bounded.push_back(std::move(outline));
            }
        line.inkOutlines = std::move(bounded);
    }
    if (std::any_of(lines_.begin(), lines_.end(),
                    [&](const auto &line) { return IsShown(line, nowMs, selectedFrameSeq); }))
        return AdmitVerdict::kAccepted;
    return conflict ? AdmitVerdict::kContentMoved : verdict;
}

AdmitVerdict OverlayModel::AdmitAdvancingMedia(const RecognitionResult& result,
                                              const SourceStamp& current,
                                              const ProbeFrame* latestProbe,
                                              std::int64_t mediaNowMs, const RegionalPreflight& preflight)
{
    return AdmitImpl(result, current, latestProbe, mediaNowMs, false, nullptr, true, false, preflight);
}

AdmitVerdict OverlayModel::AdmitImpl(const RecognitionResult& result, const SourceStamp& current,
                                    const ProbeFrame* latestProbe, std::int64_t nowMs, bool immutable,
                                    const RecognitionResult* corroboration, bool advancingMedia, bool liveCamera,
                                    const RegionalPreflight& preflight, ImmutableAdmission admission)
{
    if (!result.output.ok || result.output.cancelled) {
        return AdmitVerdict::kFailed;
    }
    // Composite (Extra Stable crossfade) or unresolved pixels never become
    // recognition evidence, whatever their frame sequence says.
    const std::optional<std::uint64_t> acquisition = EvidenceAcquisition(result.stamp);
    if (!acquisition) {
        return AdmitVerdict::kFailed;
    }
    if (!result.stamp.SameScene(current)) {
        return AdmitVerdict::kStaleScene;
    }
    if (!immutable && !advancingMedia && nowMs - result.stamp.timestampMs > tuning_.maxResultAgeMs) {
        return AdmitVerdict::kTooOld;
    }
    if (!result.reference.IsValid() ||
        (result.reference.resident && result.prepared.size() != result.output.lines.size())) {
        // A resident job must arrive fully prepared by its worker. A malformed
        // completion must not turn fixture fallback preparation into UI CUDA.
        return AdmitVerdict::kFailed;
    }
    if (immutable_ != immutable || liveCamera_ != liveCamera ||
        (immutable && immutableAdmission_ != admission)) Reset();
    immutable_ = immutable;
    immutableAdmission_ = admission;
    liveCamera_ = liveCamera;
    const SourceStamp& stamp = result.stamp;
    if (!immutable && latestProbe && latestProbe->IsValid() &&
        latestProbe->stamp.SameScene(current) &&
        latestProbe->stamp.frameSeq >= stamp.frameSeq &&
        !EvidenceAcquisition(latestProbe->stamp)) {
        return AdmitVerdict::kContentMoved; // an older OCR completion cannot revive crossfade text
    }
    const double jobWidth = stamp.viewportWidth;
    const double jobHeight = stamp.viewportHeight;
    const bool regional = !immutable && !result.output.detailRegionPx.isEmpty();
    const QRectF coverage = ViewRectToScene(stamp.viewTransform, jobWidth, jobHeight,
        regional ? QRectF(result.output.detailRegionPx) : QRectF(0.0, 0.0, jobWidth, jobHeight));
    // A crop cannot own a partially observed sentence. Reject clipped lines
    // before they can supply agreement, pending words or observations.
    QRectF ownedCoverage = coverage;
    QSet<std::uint64_t> regionalKeptIds;
    QVector<QRectF> regionalKeptRects;
    if (regional) {
        const QRectF pixels(result.output.detailRegionPx);
        if (!QRectF(0,0,jobWidth,jobHeight).contains(pixels)) return AdmitVerdict::kFailed;
        // The backend maps boxes back before its eight-source-pixel edge
        // rejection. Keep another two source pixels for detector jitter;
        // tighter fitted ink is not evidence that the full word was observed.
        constexpr double margin = kDetailCropEdgeMarginPx + 2.0;
        const QRectF interior = pixels.adjusted(pixels.left() > 0 ? margin : 0,
            pixels.top() > 0 ? margin : 0, pixels.right() < jobWidth ? -margin : 0,
            pixels.bottom() < jobHeight ? -margin : 0);
        ownedCoverage = ViewRectToScene(stamp.viewTransform,jobWidth,jobHeight,interior);
    }
    const auto regionContains = [&](const QRectF& rect) {
        return !rect.isEmpty() && std::isfinite(rect.x()) && std::isfinite(rect.y()) &&
            std::isfinite(rect.width()) && std::isfinite(rect.height()) && ownedCoverage.contains(rect);
    };
    if (regional) for (const auto& line : lines_) {
        if (!line.provenance.SameScene(current)) continue;
        const bool owned = regionContains(line.sceneRect.translated(line.sceneOffset)) &&
            (!line.words.isEmpty() || !line.protectedSceneRects.isEmpty()) &&
            std::all_of(line.words.begin(),line.words.end(),[&](const auto& word) {
                return regionContains(word.sceneRect.translated(line.sceneOffset));
            }) && std::all_of(line.protectedSceneRects.begin(),line.protectedSceneRects.end(),[&](const auto& rect) {
                return regionContains(rect.translated(line.sceneOffset));
            });
        if (!owned) {
            regionalKeptIds.insert(line.id);
            regionalKeptRects.push_back(line.sceneRect.translated(line.sceneOffset));
        }
    }
    // A composite (crossfade/unknown) probe names no acquisition, so it can
    // never be the newer independent check that validates or moves new text.
    const bool newerProbe = latestProbe && latestProbe->IsValid() &&
                            latestProbe->stamp.SameScene(current) &&
                            EvidenceAcquisition(latestProbe->stamp).has_value() &&
                            latestProbe->stamp.timestampMs > stamp.timestampMs;
    // The scheduler prepares lines on its worker; hand-built results are
    // prepared here.
    const QVector<PreparedLine> prepared =
        result.prepared.size() == result.output.lines.size()
            ? result.prepared
            : PrepareLines(result, tuning_.minimumWordHeightPx);
    const auto regionalCandidateComplete = [&](const PreparedLine& line) {
        return regionContains(line.sceneRect) &&
            std::all_of(line.words.begin(),line.words.end(),[&](const auto& word) {
                return regionContains(word.sceneRect) &&
                    (word.protectedSceneRect.isEmpty() || regionContains(word.protectedSceneRect));
            }) && std::none_of(regionalKeptRects.begin(),regionalKeptRects.end(),[&](const auto& rect) {
                return rect.intersects(line.sceneRect);
            });
    };
    if (regional) for (const auto& observation : prepared) {
        if (observation.words.isEmpty() || regionalCandidateComplete(observation)) continue;
        if (std::any_of(lines_.begin(),lines_.end(),[&](const auto& old) {
                return old.provenance.SameScene(current) && !regionalKeptIds.contains(old.id) &&
                    old.sceneRect.translated(old.sceneOffset).intersects(observation.sceneRect);
            })) {
            // An ignored fragment is no observation of a line it could erase.
            // Leave the entire optional update unapplied, before any pending
            // tickets, identities or proof clocks change. Full/probe authority
            // remains unchanged; no iterative ownership closure is needed.
            return AdmitVerdict::kEmpty;
        }
    }
    const bool workerRegistration = corroboration &&
        corroboration->prepared.size() == corroboration->output.lines.size() &&
        result.jobId != 0 && corroboration->corroboratedJobId == result.jobId &&
        corroboration->corroborationMatches.size() == prepared.size() &&
        corroboration->corroborationTuning.minimumScore == tuning_.match.minimumScore &&
        corroboration->corroborationTuning.minimumVisibleFraction == tuning_.match.minimumVisibleFraction &&
        corroboration->corroborationTuning.searchRadiusPx == tuning_.match.searchRadiusPx;
    const bool workerWordRegistration = workerRegistration &&
        corroboration->corroborationWordMatches.size() == prepared.size() &&
        [&] {
            for (int i = 0; i < prepared.size(); ++i)
                if (corroboration->corroborationWordMatches[i].size() != prepared[i].words.size()) return false;
            return true;
        }();
    const bool standalone = immutable && admission == ImmutableAdmission::Standalone;
    const bool independentNeighbor = immutable && !standalone && corroboration && corroboration->output.ok &&
        ImmutableNeighbourAllowed(stamp, corroboration->stamp) &&
        corroboration->reference.stamp.immutableCorroboration == corroboration->stamp.immutableCorroboration &&
        !corroboration->output.cancelled && corroboration->authority == result.authority &&
        corroboration->stamp.SameScene(stamp) && corroboration->stamp.frameSeq != stamp.frameSeq &&
        corroboration->sourcePixelDigestKind == result.sourcePixelDigestKind &&
        corroboration->sourcePixelDigest.size() == 32 && result.sourcePixelDigest.size() == 32 &&
        corroboration->sourcePixelDigest != result.sourcePixelDigest && corroboration->reference.IsValid() &&
        corroboration->reference.stamp.SameScene(corroboration->stamp) &&
        corroboration->reference.stamp.frameSeq == corroboration->stamp.frameSeq &&
        (workerRegistration || (!corroboration->reference.resident &&
            corroboration->corroboratedJobId == 0 && corroboration->corroborationMatches.isEmpty() &&
            corroboration->corroborationWordMatches.isEmpty()));
    QHash<QString, QVector<QRectF>> neighborWords;
    if (independentNeighbor) {
        const auto neighbor = corroboration->prepared.size() == corroboration->output.lines.size()
            ? corroboration->prepared : PrepareLines(*corroboration, tuning_.minimumWordHeightPx);
        for (qsizetype i = 0; i < neighbor.size(); ++i) {
            if (corroboration->stamp.temporallySmoothed &&
                (corroboration->currentInputMatches.size() != neighbor.size() ||
                 !corroboration->currentInputMatches[i])) continue;
            const auto& line = neighbor[i];
            for (const PreparedWord& word : line.words)
                if (word.disposition == TokenDisposition::kCandidate)
                    neighborWords[word.text].push_back(word.sceneRect);
        }
    }

    struct Candidate {
        AcceptedLine line;
        const PreparedLine* source{};
        bool matchDeferred{};
    };
    QVector<Candidate> candidates;
    QVector<QRectF> failedRegistrationRects;
    int movedLines = 0;
    QElapsedTimer matchTimer;
    matchTimer.start();
    for (int i = 0; i < prepared.size(); ++i) {
        const PreparedLine& line = prepared[i];
        if (line.words.isEmpty()) {
            continue;
        }
        if (regional && !regionalCandidateComplete(line)) continue;
        const bool currentInputMatches = !stamp.temporallySmoothed ||
            (result.currentInputMatches.size() == prepared.size() && result.currentInputMatches[i]);
        if (!currentInputMatches)
        {
            // No new evidence: do not transfer recognition or its clock. A
            // separately current-validated old line may survive below.
            failedRegistrationRects.push_back(line.sceneRect);
            continue;
        }
        Candidate candidate;
        candidate.source = &line;
        candidate.line.sceneRect = line.sceneRect;
        candidate.line.ribbonReadingBand = line.ribbonReadingBand;
        candidate.line.reference = line.reference;
        candidate.line.inkOutlines = line.inkOutlines;
        candidate.line.colors = StableLineColors(i < result.lineColors.size() ? result.lineColors[i] : LineColors{});
        candidate.line.provenance = stamp;
        candidate.line.valid = !newerProbe || line.reference.valid;
        candidate.line.validatedAtMs = stamp.timestampMs;
        candidate.line.validatedFrameSeq = stamp.frameSeq;
        if (stamp.temporallySmoothed && !immutable) {
            // Smoothed OCR pixels are never their own proof: the line stays
            // hidden until a single-frame probe at or after this frame
            // matches its current-frame reference (inline below, or a later
            // off-thread ApplyChecks). Two agreeing smoothed reads therefore
            // confirm words into pending/accepted state but draw nothing.
            candidate.line.valid = false;
            candidate.matchDeferred = true;
        }
        if (newerProbe && candidate.line.reference.valid) {
            if (latestProbe->resident || matchTimer.nsecsElapsed() / 1e6 >= tuning_.admitMatchBudgetMs ||
                (stamp.temporallySmoothed && latestProbe->stamp.frameSeq < stamp.frameSeq)) {
                // Budget spent on the UI thread: admit unverified. The line
                // stays hidden until an off-thread probe validates it.
                candidate.line.valid = false;
                candidate.matchDeferred = true;
            } else {
                const PatchMatch m = MatchPatch(candidate.line.reference, *latestProbe, tuning_.match);
                if (m.visible && !m.matched) {
                    ++movedLines;
                    continue;
                }
                if (m.matched) {
                    candidate.line.valid = true;
                    candidate.matchDeferred = false;
                    candidate.line.sceneOffset = m.sceneOffset;
                    candidate.line.validatedAtMs = latestProbe->stamp.timestampMs;
                    candidate.line.validatedFrameSeq = latestProbe->stamp.frameSeq;
                } else {
                    candidate.line.valid = false; // out of the newer view: unverified
                }
            }
        }
        candidates.push_back(std::move(candidate));
    }
    // Temporal agreement: a word is shown only after two independent
    // recognitions of the same scene agree on its text and position. Earlier
    // words are indexed by text so dense pages stay linear, not quadratic.
    QHash<QString, QVector<QRectF>> earlier;
    for (const AcceptedLine& line : lines_) {
        if (!line.provenance.SameScene(current)) {
            continue;
        }
        for (const AcceptedWord& word : line.words) {
            // A reading-only word is one unconfirmed observation; it can be
            // confirmed through the pending ticket below, never by itself.
            if (!word.glyphEligible) continue;
            earlier[word.text].push_back(word.sceneRect.translated(line.sceneOffset));
        }
    }
    // Evidence is the acquisition the pixels show. An Extra Stable held image
    // repeats its earlier held frame however many presentations later it is
    // copied, so it can never corroborate an observation of that same frame.
    const auto independentPending = [&](const PendingWord& word) {
        if (immutable || !word.evidence) return false;
        const auto& previous = *word.evidence;
        const auto previousAcquisition = EvidenceAcquisition(previous.stamp);
        return previous.stamp.SameScene(stamp) && previous.authority == result.authority &&
            previous.stamp.frameSeq != stamp.frameSeq && previousAcquisition &&
            *previousAcquisition != *acquisition &&
            (liveCamera ? previous.stamp.liveCameraCapture && stamp.liveCameraCapture &&
                *acquisition > *previousAcquisition
                : previous.digestKind == result.sourcePixelDigestKind && previous.digest.size() == 32 &&
                  result.sourcePixelDigest.size() == 32 && previous.digest != result.sourcePixelDigest);
    };
    // While a hold lasts no second acquisition can arrive. A single held
    // observation is offered as reading text only: the original ink stays and
    // no glyph, screen-reader word or proof of agreement is claimed for it.
    const bool heldReadingOnly = !immutable && stamp.holdDisplay == HoldDisplay::Held;
    // Existing accepted words already have independent confirmation. Keep
    // them above, including during a duplicate refresh. Only NEW words need
    // a distinct prior observation. Live capture supplies a new acquisition
    // sequence even on a byte-identical steady/virtual scene. Saved/unknown
    // inputs still require different complete pixel hashes. Changing only a
    // job ID/timestamp or repainting one capture never supplies evidence.
    {
        for (const PendingWord& word : pending_) {
            if (word.sourceEpoch == current.sourceEpoch &&
                word.geometryGeneration == current.geometryGeneration && independentPending(word)) {
                earlier[word.text].push_back(word.sceneRect);
            }
        }
    }
    const auto confirmedBefore = [&](const QString& text, const QRectF& currentRect) {
        if (immutable) return true; // selectable result, separate from glyph eligibility
        const auto it = earlier.constFind(text);
        if (it == earlier.constEnd()) {
            return false;
        }
        for (const QRectF& rect : it.value()) {
            if (Iou(rect, currentRect) >= tuning_.agreementIou) {
                return true;
            }
        }
        return false;
    };

    QVector<AcceptedLine> admitted;
    auto regionalNextLineId = nextLineId_; // optional transactions allocate only on commit
    QSet<std::uint64_t> retainedIds;
    const auto independentlyCurrent = [&](const AcceptedLine& line) {
        return !immutable && latestProbe && latestProbe->IsValid() &&
            EvidenceAcquisition(latestProbe->stamp) && latestProbe->stamp.SameScene(current) &&
            latestProbe->stamp.frameSeq >= stamp.frameSeq &&
            line.validatedAtMs >= stamp.timestampMs && line.validatedFrameSeq >= stamp.frameSeq &&
            IsShown(line, nowMs, latestProbe->stamp.frameSeq);
    };
    QVector<PendingWord> nextPending;
    const auto pendingTicket = std::make_shared<const PendingEvidence>(PendingEvidence{
        stamp, result.sourcePixelDigest.size() == 32 ? result.sourcePixelDigest : QByteArray{},
        result.sourcePixelDigestKind, result.authority});
    for (Candidate& candidate : candidates) {
        // A registration failure never promotes a candidate into a glyph.
        // Preserve the confirmed reading text, with visible uncertainty, only
        // on the sample's own freshness clock.
        bool neighborRegistered = false;
        const auto index = static_cast<qsizetype>(candidate.source - prepared.constData());
        if (independentNeighbor && candidate.line.reference.valid)
        {
            if (workerRegistration) neighborRegistered = corroboration->corroborationMatches[index];
            else if (matchTimer.nsecsElapsed() / 1e6 < tuning_.admitMatchBudgetMs)
                neighborRegistered = MatchPatch(candidate.line.reference, corroboration->reference, tuning_.match).matched;
        }
        if (!candidate.line.reference.valid) candidate.line.readingTokens.push_back({});
        for (const PreparedWord& word : candidate.source->words) {
            const QRectF currentRect = word.sceneRect.translated(candidate.line.sceneOffset);
            if (word.disposition != TokenDisposition::kCandidate || IsHighRiskToken(word.text)) {
                ++candidate.line.omittedWords;
                candidate.line.readingTokens.push_back({});
                if (!word.protectedSceneRect.isEmpty()) {
                    candidate.line.protectedSceneRects.push_back(word.protectedSceneRect);
                    const auto parts = word.text.simplified().split(QChar(' '), Qt::SkipEmptyParts);
                    const bool ordinaryGrouping = parts.size() > 1 &&
                        std::all_of(parts.begin(), parts.end(), [](const QString& part) {
                            return !IsHighRiskToken(part);
                        });
                    if (immutable && (word.disposition == TokenDisposition::kInvalidGeometry ||
                        (!ordinaryGrouping && (word.disposition == TokenDisposition::kHighRisk ||
                                                IsHighRiskToken(word.text)))))
                        candidate.line.nonCarvableSceneRects.push_back(word.protectedSceneRect);
                }
                continue;
            }
            if (confirmedBefore(word.text, currentRect)) {
                const auto evidence = neighborWords.constFind(word.text);
                const auto wordIndex = static_cast<qsizetype>(&word - candidate.source->words.constData());
                const bool registeredWord = independentNeighbor && candidate.line.reference.valid &&
                    workerWordRegistration && evidence != neighborWords.constEnd() &&
                    corroboration->corroborationWordMatches[index][wordIndex];
                const bool glyphEligible = !immutable || (standalone && candidate.line.reference.valid) ||
                    registeredWord || (neighborRegistered && evidence != neighborWords.constEnd() &&
                    std::any_of(evidence->begin(), evidence->end(), [&](const QRectF& r) {
                        return Iou(word.sceneRect, r) >= tuning_.agreementIou;
                    }));
                candidate.line.words.push_back({word.text, word.sceneRect, glyphEligible,
                    word.colors ? std::optional<LineColors>(StableLineColors(*word.colors)) : std::nullopt,
                    word.sceneQuad, 0, immutable && glyphEligible ? word.cover : nullptr});
                candidate.line.readingTokens.push_back(word.text);
                if (!glyphEligible) candidate.line.protectedSceneRects.push_back(
                    word.protectedSceneRect.isEmpty() ? word.sceneRect : word.protectedSceneRect);
            } else if (heldReadingOnly) {
                candidate.line.words.push_back({word.text, word.sceneRect, false, std::nullopt, word.sceneQuad});
                candidate.line.readingTokens.push_back(word.text);
                candidate.line.protectedSceneRects.push_back(
                    word.protectedSceneRect.isEmpty() ? word.sceneRect : word.protectedSceneRect);
                nextPending.push_back({word.text, currentRect, current.sourceEpoch,
                                       current.geometryGeneration, pendingTicket});
            } else {
                ++candidate.line.omittedWords;
                candidate.line.readingTokens.push_back({});
                candidate.line.protectedSceneRects.push_back(
                    word.protectedSceneRect.isEmpty() ? word.sceneRect : word.protectedSceneRect);
                nextPending.push_back({word.text, currentRect, current.sourceEpoch,
                                       current.geometryGeneration, pendingTicket});
            }
        }
        if ((immutable || heldReadingOnly) && candidate.line.reference.valid &&
            std::any_of(candidate.line.words.begin(), candidate.line.words.end(),
                [](const AcceptedWord& word) { return !word.glyphEligible; }))
            candidate.line.readingTokens.prepend(QString());
        if (!candidate.line.readingTokens.isEmpty()) {
            bool retained = false;
            bool duplicate = false;
            if (latestProbe) {
                // Keep the already validated object when re-recognition only
                // jitters its boxes/reference. Do NOT transfer proof to the new
                // pixels or coordinates: retain the old reference, geometry,
                // line identity and validation clock together. The next probe
                // still checks that object and real content changes remove it.
                const auto stableProtection = [&](const AcceptedLine& old, bool currentProof) {
                    if (old.protectedSceneRects.size() != candidate.line.protectedSceneRects.size()) return false;
                    const auto oldCarved = MaskKeys(old.carvedSceneRects);
                    const auto newCarved = MaskKeys(candidate.line.carvedSceneRects);
                    for (int i = 0; i < old.protectedSceneRects.size(); ++i) {
                        if (oldCarved.contains(MaskKey(old.protectedSceneRects[i])) !=
                            newCarved.contains(MaskKey(candidate.line.protectedSceneRects[i]))) return false;
                        const QRectF a = old.protectedSceneRects[i].translated(old.sceneOffset);
                        const QRectF b = candidate.line.protectedSceneRects[i].translated(candidate.line.sceneOffset);
                        const auto finite = [](const QRectF& r) {
                            return std::isfinite(r.left()) && std::isfinite(r.right()) &&
                                   std::isfinite(r.top()) && std::isfinite(r.bottom());
                        };
                        const double tolerance = .1 * std::min(a.height(), b.height());
                        if (!finite(a) || !finite(b) || a.isEmpty() || b.isEmpty() ||
                            !std::isfinite(tolerance) || tolerance <= 0 ||
                            (currentProof ? Iou(a, b) < tuning_.agreementIou :
                            (std::abs(a.left() - b.left()) > tolerance ||
                            std::abs(a.right() - b.right()) > tolerance ||
                            std::abs(a.top() - b.top()) > tolerance ||
                            std::abs(a.bottom() - b.bottom()) > tolerance))) return false;
                    }
                    return true;
                };
                for (const AcceptedLine& old : lines_) {
                    const bool currentProof = independentlyCurrent(old);
                    if (!old.valid || !old.provenance.SameScene(current) ||
                        old.words.size() != candidate.line.words.size() ||
                        old.readingTokens != candidate.line.readingTokens ||
                        !stableProtection(old, currentProof) ||
                        old.reference.valid != candidate.line.reference.valid) {
                        continue;
                    }
                    bool sameWords = true;
                    for (int i = 0; i < old.words.size(); ++i) {
                        const QRectF a = old.words[i].sceneRect.translated(old.sceneOffset);
                        const QRectF b = candidate.line.words[i].sceneRect.translated(candidate.line.sceneOffset);
                        const double tolerance = std::min(a.height(), b.height()) * 0.1;
                        // A current independent check proves the OLD pixels and
                        // geometry, so detector jitter need not replace them with
                        // an unchecked reference. Keep the same spatial agreement
                        // bound as temporal word confirmation; never copy proof
                        // onto the new boxes. Without that check retain the narrow
                        // historical near-identical-draft allowance.
                        if (old.words[i].text != candidate.line.words[i].text ||
                            Iou(a,b) < (currentProof ? tuning_.agreementIou : 0.8) ||
                            (!currentProof && (std::abs(a.left()-b.left()) > tolerance ||
                            std::abs(a.top()-b.top()) > tolerance ||
                            std::abs(a.width()-b.width()) > tolerance ||
                            std::abs(a.height()-b.height()) > tolerance))) {
                            sameWords = false;
                            break;
                        }
                    }
                    if (sameWords) {
                        candidate.line.colors = StableLineColors(candidate.line.colors, &old.colors);
                        for (int i = 0; i < old.words.size(); ++i)
                            if (candidate.line.words[i].colors && old.words[i].colors)
                                candidate.line.words[i].colors = StableLineColors(
                                    *candidate.line.words[i].colors, &*old.words[i].colors);
                        if (!IsShown(old, nowMs, latestProbe->stamp.frameSeq) ||
                            (candidate.line.valid &&
                             (candidate.line.validatedAtMs > old.validatedAtMs ||
                              candidate.line.validatedFrameSeq > old.validatedFrameSeq))) break;
                        if (retainedIds.contains(old.id)) {
                            duplicate = true;
                            break;
                        }
                        const LineColors colors = candidate.line.colors;
                        auto measuredWords = std::move(candidate.line.words);
                        const auto measuredProtection = candidate.line.protectedSceneRects;
                        const auto measuredCarved = MaskKeys(candidate.line.carvedSceneRects);
                        std::set<ProtectionKey> retainedCarved, retainedOriginals;
                        const auto protectionOffset = candidate.line.sceneOffset - old.sceneOffset;
                        candidate.line = old;
                        candidate.line.colors = colors;
                        for (int i = 0; i < measuredProtection.size(); ++i) {
                            candidate.line.protectedSceneRects[i] = old.protectedSceneRects[i].united(
                                measuredProtection[i].translated(protectionOffset));
                            (measuredCarved.contains(MaskKey(measuredProtection[i])) ? retainedCarved : retainedOriginals)
                                .insert(MaskKey(candidate.line.protectedSceneRects[i]));
                        }
                        for (const auto& key : retainedOriginals) retainedCarved.erase(key);
                        candidate.line.carvedSceneRects = MaskRects(retainedCarved);
                        for (int i = 0; i < candidate.line.words.size(); ++i)
                            candidate.line.words[i].colors = measuredWords[i].colors;
                        retained = true;
                        retainedIds.insert(old.id);
                        break;
                    }
                }
            }
            if (duplicate) continue;
            if (!retained) candidate.line.id = regional ? regionalNextLineId++ : nextLineId_++;
            admitted.push_back(std::move(candidate.line));
        }
    }

    // Recognition supersedes observed ink, not independently proved detector
    // omissions. The latest probe must have checked the old object against
    // pixels at/after this job; keeping it never renews its reference or clock.
    QVector<AcceptedLine> kept;
    for (const AcceptedLine& line : lines_) {
        if (!line.provenance.SameScene(current)) {
            continue;
        }
        if (retainedIds.contains(line.id)) continue; // already present in admitted, with its exact proof
        if (regional && regionalKeptIds.contains(line.id)) {
            // No regional evidence here: keep sentence order, masks, identity
            // and clocks. Independent probes and freshness still revoke it.
            kept.push_back(line);
            continue;
        }
        const QRectF oldRect = line.sceneRect.translated(line.sceneOffset);
        const bool currentProof = independentlyCurrent(line);
        if (currentProof &&
            (std::any_of(failedRegistrationRects.begin(), failedRegistrationRects.end(),
                [&](const QRectF& r) { return r.intersects(oldRect); }) ||
             std::none_of(prepared.begin(), prepared.end(), [&](const PreparedLine& observation) {
                 // Even rejected/uncertain ink is an observation. A conflicting
                 // spelling or protected span must not fall back to old text.
                 return observation.sceneRect.intersects(oldRect);
             })) &&
            std::none_of(admitted.begin(), admitted.end(), [&](const AcceptedLine& replacement) {
                return replacement.sceneRect.translated(replacement.sceneOffset).intersects(oldRect);
            })) {
            kept.push_back(line); // exact old identity/reference/proof, never refreshed by OCR omission
            continue;
        }
        if (regional) {
            // Wholly owned lines only: crossing/outside lines were kept
            // above. Never split tokens or discard a mask-only remainder.
            continue;
        }
        if (!coverage.contains(line.sceneRect.translated(line.sceneOffset).center())) {
            // A cropped OCR line can replace words of a wider cached line
            // whose centre is outside coverage. Retaining both would revive
            // duplicate words when a later full-view probe validates them.
            // Retire the whole old line conservatively, without inventing
            // reading tokens for its unrecognized/offscreen remainder.
            // The new result can contain only rejected spans or no spans.
            // Neither permits falling back to old accepted words in its view.
            const bool replaced = std::any_of(line.words.begin(), line.words.end(),
                [&](const AcceptedWord& word) {
                    return coverage.intersects(word.sceneRect.translated(line.sceneOffset));
                }) || std::any_of(line.protectedSceneRects.begin(), line.protectedSceneRects.end(),
                [&](const QRectF& r) { return coverage.intersects(r.translated(line.sceneOffset)); });
            if (!replaced) kept.push_back(line);
        }
    }
    if (regional) {
        qsizetype words = 0, tokens = 0, protection = 0;
        for (const auto& line : kept) {
            words += line.words.size(); tokens += line.readingTokens.size(); protection += line.protectedSceneRects.size();
        }
        for (const auto& line : admitted) {
            if (kept.size() >= 1024 || words + line.words.size() > 8192 ||
                tokens + line.readingTokens.size() > 32768 || protection + line.protectedSceneRects.size() > 32768) continue;
            words += line.words.size(); tokens += line.readingTokens.size(); protection += line.protectedSceneRects.size();
            kept.push_back(line);
        }
    } else kept += admitted;
    if (regional) {
        // Check the complete, capped proposal before committing anything. A
        // supplemental read may add evidence, but cannot withdraw an owned
        // word because its crop omitted, misspelled or protected that word.
        // Full reads and independent probes remain the correction authority.
        struct WordSlot { const AcceptedLine* line; const AcceptedWord* word; int index; };
        const auto activeWords = [&](const QVector<AcceptedLine>& lines, bool ownedOnly) {
            QVector<const AcceptedLine*> order;
            for (const auto& line : lines)
                if (line.provenance.SameScene(current) && (!ownedOnly || !regionalKeptIds.contains(line.id)))
                    order.push_back(&line);
            QVector<WordSlot> words;
            for (const auto* line : OrderLinesForReading(std::move(order))) {
                QSet<int> named;
                int sequential = 0;
                for (int t = 0; t < line->readingTokens.size(); ++t) {
                    if (line->readingTokens[t].isEmpty()) continue;
                    const int index = line->readingWordIndices.isEmpty() ? sequential++ :
                        (t < line->readingWordIndices.size() ? line->readingWordIndices[t] : -1);
                    if (index >= 0 && index < line->words.size() &&
                        line->words[index].text == line->readingTokens[t]) named.insert(index);
                }
                for (int w = 0; w < line->words.size(); ++w)
                    if (line->words[w].glyphEligible || named.contains(w)) words.push_back({line,&line->words[w],w});
            }
            return words;
        };
        const auto oldWords = activeWords(lines_, true);
        const auto proposedWords = activeWords(kept, false);
        std::set<ProtectionKey> oldProtection, oldOriginalProtection;
        for (const auto& line : lines_) {
            const auto carved = MaskKeys(line.carvedSceneRects);
            for (const auto& mask : line.protectedSceneRects) {
                const auto key = MaskKey(mask.translated(line.sceneOffset));
                if (!std::all_of(key.begin(),key.end(),[](double v) { return std::isfinite(v); })) continue;
                oldProtection.insert(key);
                if (!carved.contains(MaskKey(mask))) oldOriginalProtection.insert(key);
            }
        }
        QVector<std::pair<QRectF, bool>> proposedProtection;
        bool needsRasterPreflight = false;
        for (const auto& line : kept) {
            const auto carved = MaskKeys(line.carvedSceneRects);
            for (const auto& mask : line.protectedSceneRects) {
                proposedProtection.push_back({mask.translated(line.sceneOffset), carved.contains(MaskKey(mask))});
                const auto& entry = proposedProtection.back();
                if (!(entry.second ? oldProtection : oldOriginalProtection).contains(MaskKey(entry.first)))
                    needsRasterPreflight = true;
            }
        }
        const auto newProtectionAt = [&](const QRectF& oldRect, const QRectF& proposedRect) {
            return std::any_of(proposedProtection.begin(),proposedProtection.end(),[&](const auto& mask) {
                // Replacing a carved strip with original ink can strengthen
                // pixel coverage even at identical geometry. That is new
                // protection for the no-withdrawal transaction too.
                const auto& previousProtection = mask.second ? oldProtection : oldOriginalProtection;
                return mask.first.intersects(proposedRect) &&
                    (oldRect != proposedRect || !previousProtection.contains(MaskKey(mask.first)));
            });
        };
        QVector<RegionalWordMatch> matches;
        // Outside/crossing lines survive verbatim but new raster protection
        // is global. Their actually drawn glyphs need the same check too.
        for (const auto& line : lines_) if (regionalKeptIds.contains(line.id))
            for (int w = 0; w < line.words.size(); ++w) if (line.words[w].glyphEligible)
                matches.push_back({line.id,line.id,w,w});
        qsizetype next = 0;
        for (const auto& old : oldWords) {
            const auto rect = old.word->sceneRect.translated(old.line->sceneOffset);
            bool found = false;
            for (; next < proposedWords.size(); ++next) {
                const auto& proposed = proposedWords[next];
                const auto proposedRect = proposed.word->sceneRect.translated(proposed.line->sceneOffset);
                if (old.word->text != proposed.word->text || Iou(rect,proposedRect) < tuning_.agreementIou ||
                    (old.word->glyphEligible && !proposed.word->glyphEligible) ||
                    (old.line->valid && !proposed.line->valid)) continue;
                if (old.word->glyphEligible && newProtectionAt(rect,proposedRect)) continue;
                if (old.word->glyphEligible) {
                    matches.push_back({old.line->id,proposed.line->id,old.index,proposed.index});
                    if (!proposedProtection.isEmpty() &&
                        (rect != proposedRect || old.word->sceneQuad != proposed.word->sceneQuad))
                        needsRasterPreflight = true;
                }
                found = true;
                ++next; // one-to-one, in reading order, including repeated words
                break;
            }
            if (!found) return AdmitVerdict::kEmpty; // exact no-op: tickets, ids, proof and visibility survive
        }
        if (needsRasterPreflight && !matches.isEmpty()) {
            const double remainingMs = tuning_.admitMatchBudgetMs - matchTimer.nsecsElapsed() / 1e6;
            if (!preflight || remainingMs <= 0) return AdmitVerdict::kEmpty;
            OverlayModel proposal = *this; // bounded COW metadata, no image copy/publication
            proposal.lines_ = kept;
            try {
                if (!preflight(proposal,matches,remainingMs) ||
                    matchTimer.nsecsElapsed() / 1e6 > tuning_.admitMatchBudgetMs) return AdmitVerdict::kEmpty;
            } catch (...) { return AdmitVerdict::kEmpty; } // optional work always fails closed
        }
        nextLineId_ = regionalNextLineId;
    }
    if (!immutable && !regional) {
        // A new full read replaces the resumed immutable conflict inventory.
        // Until then probes must retain its exact conservative masks.
        immutableConflictRects_.clear();
        immutableConflictSaturated_ = false;
    }
    lines_ = std::move(kept);
    if (regional) {
        QVector<PendingWord> retained;
        for (const auto& word : pending_)
            if (retained.size() < 8192 && word.evidence && word.evidence->stamp.SameScene(stamp) &&
                word.evidence->authority == result.authority &&
                (!regionContains(word.sceneRect) ||
                 std::any_of(regionalKeptRects.begin(),regionalKeptRects.end(),[&](const auto& rect) {
                     return rect.intersects(word.sceneRect);
                 })))
                retained.push_back(word); // exact original source ticket; ROI supplies no proof for it
        for (const auto& word : nextPending)
            if (retained.size() < 8192) retained.push_back(word);
        pending_ = std::move(retained);
    } else pending_ = std::move(nextPending);
    pendingEvidenceStamp_ = stamp;
    pendingEvidenceDigest_ = result.sourcePixelDigest.size() == 32 ? result.sourcePixelDigest : QByteArray{};
    pendingDigestKind_ = result.sourcePixelDigestKind;
    pendingEvidenceAuthority_ = result.authority;
    const auto glyphWord = [](const AcceptedWord& word) { return word.glyphEligible; };
    if (std::any_of(admitted.begin(), admitted.end(), [&](const AcceptedLine& line) {
        return !immutable ? std::any_of(line.words.begin(), line.words.end(), glyphWord)
                          : line.reference.valid && std::any_of(line.words.begin(), line.words.end(), glyphWord);
    })) {
        return AdmitVerdict::kAccepted;
    }
    if ((immutable || heldReadingOnly) && !admitted.isEmpty()) return AdmitVerdict::kPending;
    return pending_.isEmpty() ? (movedLines > 0 ? AdmitVerdict::kContentMoved : AdmitVerdict::kEmpty)
                              : AdmitVerdict::kPending;
}

QVector<LineReference> OverlayModel::LineReferences(const SourceStamp& scene) const
{
    QVector<const AcceptedLine*> ordered;
    for (const AcceptedLine& line : lines_) {
        if (line.provenance.SameScene(scene) && line.reference.valid) ordered.push_back(&line);
    }
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) {
        if (a->valid != b->valid) return !a->valid;
        return a->validatedAtMs < b->validatedAtMs;
    });
    QVector<LineReference> references;
    references.reserve(ordered.size());
    for (const auto* line : ordered) {
        references.push_back({line->id, line->reference, line->sceneOffset});
    }
    return references;
}

ValidationSummary OverlayModel::ApplyChecks(const QVector<LineCheck>& checks, const SourceStamp& probeStamp,
                                            bool renew)
{
    ValidationSummary summary;
    QHash<std::uint64_t, const LineCheck*> byId;
    byId.reserve(checks.size());
    for (const LineCheck& check : checks) {
        byId.insert(check.lineId, &check);
    }
    QVector<AcceptedLine> kept;
    kept.reserve(lines_.size());
    for (AcceptedLine& line : lines_) {
        if (!line.provenance.SameScene(probeStamp)) {
            ++summary.invalid;
            continue;
        }
        if (!renew && probeStamp.frameSeq >= line.provenance.frameSeq &&
            probeStamp.timestampMs >= line.validatedAtMs) {
            // Composite identity alone revokes display, even if no line check
            // was queued or the worker exhausted its budget. It never alters
            // the last single-frame proof, allowing later live revalidation.
            line.valid = false;
        }
        const LineCheck* check = byId.value(line.id, nullptr);
        // Not part of this probe (admitted after it was taken), or already
        // validated against newer pixels: keep the newer state.
        if (!check || probeStamp.timestampMs < line.validatedAtMs) {
            kept.push_back(line);
            continue;
        }
        if (!line.valid && line.provenance.temporallySmoothed &&
            probeStamp.frameSeq < line.provenance.frameSeq) {
            // An older single-frame probe cannot validate smoothed text
            // recognized from a newer blend; keep it unverified.
            ++summary.unchecked;
            kept.push_back(line);
            continue;
        }
        if (!check->checked) {
            // A missed budget is not evidence that previously verified text
            // changed. Keep its existing proof without renewing it; IsShown's
            // unchanged freshness deadline hides it if checks remain delayed.
            ++summary.unchecked;
            kept.push_back(line);
            continue;
        }
        ++summary.checked;
        if (!check->match.visible) {
            line.valid = false;
            ++summary.notVisible;
            kept.push_back(line);
            continue;
        }
        if (!check->match.matched) {
            ++summary.invalid; // content changed, occluded or moved too far
            continue;
        }
        if (!renew) {
            // A composite agreeing with the line is not proof of either source:
            // revoke its display (glyphs and reading text) until a single-frame
            // probe revalidates it, without touching its proof clocks or offset.
            line.valid = false;
            kept.push_back(line);
            continue;
        }
        line.valid = true;
        line.sceneOffset = check->match.sceneOffset;
        line.validatedAtMs = probeStamp.timestampMs;
        line.validatedFrameSeq = probeStamp.frameSeq;
        ++summary.valid;
        kept.push_back(line);
    }
    lines_ = std::move(kept);
    return summary;
}

ValidationSummary OverlayModel::Validate(const ProbeFrame& probe, std::int64_t nowMs)
{
    Q_UNUSED(nowMs);
    if (!probe.IsValid() || probe.resident) {
        // Resident validation arrives through worker-computed ApplyChecks.
        return {};
    }
    // Same authority as the worker path: a composite probe may hide or
    // remove text but never renews its proof.
    return ApplyChecks(CheckLines(LineReferences(probe.stamp), probe, tuning_.match, 0.0), probe.stamp,
                       EvidenceAcquisition(probe.stamp).has_value());
}

bool OverlayModel::IsShown(const AcceptedLine& line, std::int64_t nowMs, std::uint64_t currentFrameSeq) const
{
    return line.reference.valid &&
           std::any_of(line.words.begin(), line.words.end(), [](const AcceptedWord& word) { return word.glyphEligible; }) &&
           IsReadable(line, nowMs, currentFrameSeq);
}

bool OverlayModel::HasCurrentPixels(const AcceptedLine &line, std::int64_t nowMs,
                                    std::uint64_t currentFrameSeq) const
{
    return line.valid &&
           (nowMs - line.validatedAtMs <= tuning_.freshnessMs || currentFrameSeq == line.validatedFrameSeq);
}

bool OverlayModel::IsReadable(const AcceptedLine &line, std::int64_t nowMs,
                              std::uint64_t currentFrameSeq) const
{
    return !line.readingTokens.isEmpty() && HasCurrentPixels(line, nowMs, currentFrameSeq);
}

std::optional<std::int64_t> OverlayModel::NextReadabilityExpiry(std::int64_t nowMs,
                                                                std::uint64_t currentFrameSeq) const
{
    std::optional<std::int64_t> next;
    for (const auto &line : lines_)
    {
        if (line.validatedFrameSeq == currentFrameSeq ||
            (line.readingTokens.isEmpty() && line.inkOutlines.isEmpty()) ||
            !HasCurrentPixels(line, nowMs, currentFrameSeq))
            continue;
        // Current pixel authority includes the boundary. Wake at its first excluded ms,
        // never repeatedly rearm a zero-ms timer at the inclusive boundary.
        if (line.validatedAtMs >= std::numeric_limits<std::int64_t>::max() - tuning_.freshnessMs)
            continue;
        const auto expiry = line.validatedAtMs + tuning_.freshnessMs + 1;
        if (!next || expiry < *next)
            next = expiry;
    }
    return next;
}

QVector<SceneWord> OverlayModel::SceneWords(std::int64_t nowMs, std::uint64_t currentFrameSeq) const
{
    QVector<SceneWord> words;
    // Conflict ink is shared scene protection even when its entire former
    // line was removed. Adjacent plates must never occlude those originals.
    QVector<QRectF> protectedRects = immutableConflictRects_;
    const bool hasCarved = std::any_of(lines_.begin(), lines_.end(), [](const auto& line) {
        return !line.carvedSceneRects.isEmpty();
    });
    auto originals = hasCarved ? MaskKeys(protectedRects) : std::set<ProtectionKey>{};
    std::set<ProtectionKey> carved;
    for (const AcceptedLine& line : lines_) {
        const auto lineCarved = MaskKeys(line.carvedSceneRects);
        for (const QRectF& r : line.protectedSceneRects) {
            protectedRects.push_back(r.translated(line.sceneOffset));
            if (hasCarved)
                (lineCarved.contains(MaskKey(r)) ? carved : originals).insert(MaskKey(protectedRects.back()));
        }
        if (!IsShown(line, nowMs, currentFrameSeq))
            for (const AcceptedWord& word : line.words)
                // Active reading-only uncertainty already has an explicit
                // mask. A retired slot must not restore its whole old box
                // after independently proved ink was carved from that mask.
                if (word.glyphEligible) {
                    protectedRects.push_back(word.sceneRect.translated(line.sceneOffset));
                    if (hasCarved) originals.insert(MaskKey(protectedRects.back()));
                }
    }
    // Different owners may describe the very same area. An original mask or
    // conflict must keep conservative coverage even if another owner carved it.
    for (const auto& key : originals) carved.erase(key);
    const auto carvedRects = MaskRects(carved);
    for (const AcceptedLine& line : lines_) {
        if (!IsShown(line, nowMs, currentFrameSeq)) {
            continue;
        }
        for (int i = 0; i < line.words.size(); ++i) {
            const AcceptedWord& word = line.words[i];
            if (!word.glyphEligible) continue;
            words.push_back({word.text, word.sceneRect.translated(line.sceneOffset), word.colors.value_or(line.colors), line.id,
                             protectedRects, i,
                             word.sceneQuad.valid ? word.sceneQuad.Translated(line.sceneOffset) : TextQuad{},
                             word.layoutGroupId, carvedRects, immutable_ ? word.cover : nullptr});
        }
    }
    return words;
}

QVector<ink::SceneOutline> OverlayModel::SceneInkOutlines(std::int64_t nowMs, std::uint64_t frame) const
{
    QVector<ink::SceneOutline> result;
    int vertices = 0;
    for (const auto &line : lines_)
    {
        if (!line.reference.valid || !HasCurrentPixels(line, nowMs, frame))
            continue;
        for (const auto &outline : line.inkOutlines)
        {
            if (!outline.geometry || outline.refusal != ink::Refusal::None || outline.vertices < 3 ||
                vertices + outline.vertices > ink::MaximumVertices)
                continue;
            if (std::none_of(line.protectedSceneRects.begin(), line.protectedSceneRects.end(),
                             [&](const auto &mask) { return mask.contains(outline.bounds); }))
                continue;
            const auto bounds = outline.bounds.translated(line.sceneOffset);
            if (std::any_of(immutableConflictRects_.begin(), immutableConflictRects_.end(),
                            [&](const auto &r) { return r.intersects(bounds); }))
                continue;
            bool collision = false;
            for (const auto &other : lines_)
                if (IsShown(other, nowMs, frame))
                    for (const auto &word : other.words)
                        if (word.glyphEligible &&
                            word.sceneRect.translated(other.sceneOffset).intersects(bounds))
                        {
                            collision = true;
                            break;
                        }
            if (collision || std::any_of(result.begin(), result.end(), [&](const auto &existing) {
                    return existing.outline.bounds.translated(existing.offset).intersects(bounds);
                }))
                continue;
            result.push_back({outline, line.sceneOffset, line.id});
            vertices += outline.vertices;
            if (result.size() == ink::MaximumRegions)
                return result;
        }
    }
    return result;
}

QVector<DisplayWord> OverlayModel::DisplayWords(const ViewTransform &transform, double width, double height,
                                                std::int64_t nowMs, std::uint64_t currentFrameSeq) const
{
    QVector<DisplayWord> words;
    if (!UsableTransform(transform, width, height))
    {
        return words;
    }
    const QRectF surface(0.0, 0.0, width, height);
    for (const SceneWord& word : SceneWords(nowMs, currentFrameSeq)) {
        const QRectF view = SceneRectToView(transform, width, height, word.sceneRect);
        if (view.isEmpty() || !surface.intersects(view)) {
            continue;
        }
        words.push_back({word.text, view, word.colors, word.lineId});
    }
    return words;
}

QVector<const AcceptedLine*> OrderLinesForReading(QVector<const AcceptedLine*> lines)
{
    struct Entry {
        QRectF rect;
        const AcceptedLine* line{};
        int row{};
    };
    QVector<Entry> entries;
    entries.reserve(lines.size());
    for (const AcceptedLine* line : lines) {
        if (line) entries.push_back({line->ribbonReadingBand.value_or(line->sceneRect).translated(line->sceneOffset), line, 0});
    }
    // 1) Strict order by vertical centre (ties: left edge, then id).
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        const double ay = a.rect.center().y();
        const double by = b.rect.center().y();
        if (ay != by) {
            return ay < by;
        }
        if (a.rect.left() != b.rect.left()) {
            return a.rect.left() < b.rect.left();
        }
        return a.line->id < b.line->id;
    });
    // 2) Explicit row clustering: a line joins the current row while its
    //    centre lies inside the row anchor's vertical extent. The anchor is
    //    the row's first line, so membership never depends on pair order.
    int row = -1;
    double anchorBottom = 0.0;
    for (Entry& entry : entries) {
        if (row < 0 || entry.rect.center().y() > anchorBottom) {
            ++row;
            anchorBottom = entry.rect.bottom();
        }
        entry.row = row;
    }
    // 3) Strict order within rows by left edge (ties: id).
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        if (a.row != b.row) {
            return a.row < b.row;
        }
        if (a.rect.left() != b.rect.left()) {
            return a.rect.left() < b.rect.left();
        }
        return a.line->id < b.line->id;
    });
    QVector<const AcceptedLine*> ordered;
    ordered.reserve(entries.size());
    for (const Entry& entry : entries) ordered.push_back(entry.line);
    return ordered;
}

QString OverlayModel::ReadingText(std::int64_t nowMs, std::uint64_t currentFrameSeq) const
{
    // The pane also preserves exact-source recognition when registration is
    // unavailable; its leading omission marks that original ink is retained.
    QVector<const AcceptedLine*> readable;
    for (const AcceptedLine& line : lines_) {
        if (IsReadable(line, nowMs, currentFrameSeq)) {
            readable.push_back(&line);
        }
    }
    QStringList out;
    for (const AcceptedLine* line : OrderLinesForReading(std::move(readable))) {
        QStringList words;
        bool previousOmission = false;
        for (const QString& token : line->readingTokens) {
            if (token.isEmpty()) {
                if (!previousOmission) {
                    words.push_back(QStringLiteral("\u2026"));
                }
                previousOmission = true;
            } else {
                words.push_back(token);
                previousOmission = false;
            }
        }
        out.push_back(words.join(QLatin1Char(' ')));
    }
    return out.join(QLatin1Char('\n'));
}

QVector<ScreenLine> OverlayModel::ScreenLines(std::int64_t nowMs, std::uint64_t currentFrameSeq,
                                              const ScreenTextLimits& limits) const
{
    // Exactly the lines SceneWords() draws. Reading-only immutable evidence
    // and every unconfirmed span stay "\u2026": a screen reader must never
    // hear text that the overlay did not replace on screen.
    QVector<const AcceptedLine*> shown;
    for (const AcceptedLine& line : lines_) {
        if (IsShown(line, nowMs, currentFrameSeq)) shown.push_back(&line);
    }
    const QString ellipsis(QChar(0x2026));
    const int maxLine = std::max(3, limits.maxLineUtf16);
    QVector<ScreenLine> out;
    int total = 0;
    for (const AcceptedLine* line : OrderLinesForReading(std::move(shown))) {
        if (out.size() >= limits.maxLines) break;
        // readingTokens holds one non-empty token per confirmed word, in
        // order; anything else is an inconsistency and fails closed.
        QVector<int> raw;
        raw.reserve(line->readingTokens.size());
        int next = 0;
        bool consistent = true;
        const bool indexed = !line->readingWordIndices.isEmpty();
        if (indexed && line->readingWordIndices.size() != line->readingTokens.size()) continue;
        QSet<int> named;
        for (qsizetype t = 0; t < line->readingTokens.size(); ++t) {
            const QString& token = line->readingTokens[t];
            const int index = indexed ? line->readingWordIndices[t] : next;
            if (token.isEmpty()) {
                if (indexed && index >= 0) { consistent = false; break; }
                raw.push_back(-1);
                continue;
            }
            if (index < 0 || index >= line->words.size() || line->words[index].text != token ||
                named.contains(index)) {
                consistent = false;
                break;
            }
            named.insert(index);
            raw.push_back(line->words[index].glyphEligible ? index : -1);
            ++next;
        }
        if (!consistent || (!indexed && next != line->words.size())) continue;

        ScreenLine screen;
        screen.lineId = line->id;
        screen.sceneRect = line->sceneRect.translated(line->sceneOffset);
        const auto append = [&screen](int wordIndex, const QString& piece) {
            if (!screen.text.isEmpty()) screen.text += QLatin1Char(' ');
            screen.tokens.push_back({wordIndex, static_cast<int>(screen.text.size()),
                                     static_cast<int>(piece.size())});
            screen.text += piece;
        };
        for (int wordIndex : raw) {
            if (wordIndex < 0 && !screen.tokens.isEmpty() && screen.tokens.constLast().wordIndex < 0)
                continue; // consecutive omissions collapse into one run
            const QString& piece = wordIndex < 0 ? ellipsis : line->words[wordIndex].text;
            if (piece.isEmpty()) continue;
            const int separator = screen.text.isEmpty() ? 0 : 1;
            if (screen.text.size() + separator + piece.size() > maxLine) {
                screen.truncated = true;
                break;
            }
            append(wordIndex, piece);
        }
        if (screen.truncated) {
            // Make room for the trailing marker by dropping whole words.
            while (!screen.tokens.isEmpty() && screen.tokens.constLast().wordIndex >= 0 &&
                   screen.text.size() + 2 > maxLine) {
                const int start = screen.tokens.constLast().start;
                screen.tokens.removeLast();
                screen.text.truncate(std::max(0, start - 1));
            }
            if (!screen.tokens.isEmpty() && screen.tokens.constLast().wordIndex >= 0)
                append(-1, ellipsis);
        }
        if (std::none_of(screen.tokens.begin(), screen.tokens.end(),
                         [](const ScreenToken& token) { return token.wordIndex >= 0; }))
            continue;
        if (total + screen.text.size() > limits.maxTotalUtf16) break;
        total += static_cast<int>(screen.text.size());
        out.push_back(std::move(screen));
    }
    return out;
}

int OverlayModel::AcceptedWordCount() const
{
    int count = 0;
    for (const AcceptedLine& line : lines_) {
        if (line.readingWordIndices.isEmpty()) count += line.words.size();
        else {
            QSet<int> named;
            for (const int index : line.readingWordIndices)
                if (index >= 0 && index < line.words.size()) named.insert(index);
            count += named.size();
        }
    }
    return count;
}

bool OverlayModel::HasAcceptedText() const
{
    return AcceptedWordCount() > 0;
}

} // namespace okuflow::uct
