#include "uct_text_internal.hpp"
#include "uct_letter_cover_image.hpp"

namespace okuflow::uct {

// --- Scheduler ---------------------------------------------------------------

struct RecognitionScheduler::State {
    struct Job {
        std::uint64_t id{};
        std::uint64_t authority{};
        SourceStamp stamp;
        QImage pixels;
        SharedDeviceImage device;
        CorroborationRequest corroboration;
        std::optional<QRectF> shadowFocus;
        std::optional<DetailFocus> detail;
        std::optional<RegionalOcrRequest> regional;
        FormulaWork formula;
        std::shared_ptr<std::atomic<bool>> formulaStop;
    };

    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable exitedSignal;
    std::mutex callbackMutex;
    bool callbacksEnabled{true};
    std::unique_ptr<Recognizer> recognizer;
    Completion completion;
    StatusChanged statusChanged;
    int referenceDecimation{2};
    bool probeOnly{};
    bool shadowRequested{}; // immutable after starting the worker
    bool regionalRequested{};
    std::shared_ptr<const RegionShadowPlan> latestFullPlan; // guarded by mutex
    std::uint64_t usedRegionalPlan{};
    std::unique_ptr<RegionShadowPlanner> shadowPlanner;
    std::optional<QRectF> shadowFocus;
    std::uint64_t shadowAuthority{}; // worker-only
    std::atomic<bool> shadowFault{};
    double minimumWordHeightPx{kDefaultMinimumWordHeightPx};
    std::optional<Job> pending;
    std::function<void()> beforeDequeueForTest;
    std::function<void()> beforeCompletionForTest;
    bool inFlight{};
    std::atomic<bool> cancelInFlight{false};
    std::shared_ptr<std::atomic<bool>> formulaInFlightStop;
    std::uint64_t authority{1};
    std::uint64_t nextJobId{1};
    bool shutdown{};
    bool exited{};
    BackendStatus status;
    SchedulerStats stats;
    std::thread thread;
    const std::uint64_t timingProducer{timing::NewProducerId()};
    timing::Key activeTiming;

    timing::Channel TimingChannel() const { return probeOnly ? timing::Channel::DeviceValidation : timing::Channel::Recognition; }
    // Called only under the existing scheduler mutex; tracing uses try-lock
    // and cannot block/cancel/reorder the worker's actual jobs.
    void TraceCancellation(std::uint32_t flags) {
        if (!timing::Enabled()) return;
        if (pending) TraceTiming(timing::Event::Cancel, timingProducer, TimingChannel(),
            pending->stamp, pending->id, pending->authority, {0, 0, flags | timing::Cancelled});
        if (activeTiming.jobId) timing::RecordEvent(timing::Event::Cancel, activeTiming,
            {0, 0, flags | timing::Cancelled});
    }

    void Publish(const BackendStatus& value)
    {
        {
            std::lock_guard lock(mutex);
            status = value;
            if (timing::Enabled()) {
                auto key = activeTiming;
                key.producer = timingProducer;
                key.channel = TimingChannel();
                timing::RecordEvent(timing::Event::BackendState, key,
                    {static_cast<std::uint32_t>(value.state), 0,
                        (value.state != BackendState::kNotStarted ? timing::BackendKnown : 0u) |
                        (value.usesGpu ? timing::GpuBackend : 0u)});
            }
        }
        std::lock_guard callbackLock(callbackMutex);
        if (callbacksEnabled && statusChanged) {
            statusChanged(value);
        }
    }

    std::uint64_t Enqueue(const SourceStamp& stamp, QImage owned, SharedDeviceImage device = {},
                          CorroborationRequest corroboration = {},
                          std::optional<DetailFocus> detail = std::nullopt,
                          std::optional<RegionalOcrRequest> regional = std::nullopt,
                          FormulaWork formula = {},std::shared_ptr<std::atomic<bool>> formulaStop = {})
    {
        std::lock_guard lock(mutex);
        if (shutdown || (!formula && (status.state == BackendState::kUnavailable ||
            status.state == BackendState::kFailed))) {
            return 0;
        }
        // Disabled and validation-only schedulers never accept active work.
        if (regional && (!regionalRequested || probeOnly)) return 0;
        if(formula && (probeOnly || pending))return 0; // optional Math never replaces queued OCR
        if (regional && pending && !pending->regional) {
            ++stats.regionalPriorityRefusals;
            return 0; // one slot: a region can never overwrite a queued full
        }
        if (pending) {
            TraceTiming(timing::Event::Cancel, timingProducer, TimingChannel(), pending->stamp,
                pending->id, pending->authority, {0, 0, timing::Cancelled | timing::Coalesced});
            ++stats.coalesced;
        }
        Job job;
        job.id = nextJobId++;
        job.authority = authority;
        job.stamp = stamp;
        job.pixels = std::move(owned);
        job.device = std::move(device);
        job.corroboration = std::move(corroboration);
        job.regional = std::move(regional);
        job.formula=std::move(formula);job.formulaStop=std::move(formulaStop);
        if (detail && !probeOnly) job.detail = detail;
        if (shadowRequested) job.shadowFocus = shadowFocus;
        if (!job.regional && !job.formula) latestFullPlan.reset(); // baseline request outranks the old plan
        const std::uint64_t id = job.id;
        TraceTiming(timing::Event::Submit, timingProducer, TimingChannel(), stamp, id, authority,
            {0, 0, (job.device ? timing::DeviceInput : 0u) |
                (job.corroboration.selectedJobId ? timing::Corroboration : 0u), job.corroboration.selectedJobId});
        pending = std::move(job);
        ++stats.submitted;
        wake.notify_one();
        return id;
    }

    static void Run(std::shared_ptr<State> self)
    {
        BackendStatus initial;
        if(self->probeOnly)initial.state=BackendState::kReady;
        else if (self->recognizer) {
            try {initial = self->recognizer->Initialize();}
            catch(const std::exception& error){initial.state=BackendState::kFailed;initial.detail=QString::fromUtf8(error.what());}
        } else {
            initial.state = BackendState::kUnavailable;
            initial.detail = QStringLiteral("No recognition backend is available.");
        }
        self->Publish(initial);
        for (;;) {
            Job job;
            {
                std::unique_lock lock(self->mutex);
                self->wake.wait(lock, [&] { return self->shutdown || self->pending.has_value(); });
                if (self->shutdown) {
                    break;
                }
                if (auto barrier = std::exchange(self->beforeDequeueForTest, {})) {
                    lock.unlock();
                    barrier();
                    lock.lock();
                    if (self->shutdown) break;
                    if (!self->pending) continue;
                }
                job = std::move(*self->pending);
                self->pending.reset();
                self->inFlight = true;
                self->cancelInFlight.store(job.authority != self->authority);
                self->formulaInFlightStop=job.formulaStop;
                if(job.formulaStop && self->cancelInFlight.load())job.formulaStop->store(true);
                ++self->stats.started;
                if (timing::Enabled()) self->activeTiming = TimingKey(self->timingProducer,
                    self->TimingChannel(), job.stamp, job.id, job.authority);
            }
            TraceTiming(timing::Event::Dequeue, self->timingProducer, self->TimingChannel(),
                job.stamp, job.id, job.authority, {0, 0, job.device ? timing::DeviceInput : 0u,
                                                job.corroboration.selectedJobId});
            QElapsedTimer timer;
            timer.start();
            RecognitionResult result;
            std::uint32_t timingBackendFlags{};
            result.jobId = job.id;
            result.authority = job.authority;
            result.stamp = job.stamp;
            result.deviceInput = static_cast<bool>(job.device);
            result.regionalRequested = job.regional.has_value();
            result.jobKind = job.detail ? RecognitionJobKind::PausedDetail : RecognitionJobKind::Full;
            if (job.regional) result.jobKind = RecognitionJobKind::Full; // promoted only after worker checks
            QImage pixels=job.pixels;
            QImage validationPixels;
            try {
            // Extra Stable identity comes only from this capture's own device
            // record, read after its copy completes (compact metadata only).
            // Without one, a stamp cannot keep claiming live or held pixels.
            if (job.device && job.device->HasHoldProvenance()) {
                QString holdError;
                ApplyHoldProvenance(job.stamp,
                    job.device->ReadHoldProvenance(self->cancelInFlight, holdError));
            } else if (job.stamp.holdDisplay != HoldDisplay::NotHeld) {
                ApplyHoldProvenance(job.stamp, {HoldDisplay::Unknown, 0, 0.0f});
            }
            result.stamp = job.stamp;
            if(job.formula) {
                result.jobKind=RecognitionJobKind::Formula;
                if(!EvidenceAcquisition(job.stamp) || self->cancelInFlight.load())
                    result.formula=FormulaObservation{false,true,QStringLiteral("Formula acquisition was revoked."),{}};
                else result.formula=job.formula(job.stamp,pixels,job.device,*job.formulaStop);
            } else {
            const BackendState state = [&] {
                std::lock_guard lock(self->mutex);
                if (timing::Enabled()) timingBackendFlags =
                    (self->status.state != BackendState::kNotStarted ? timing::BackendKnown : 0u) |
                    (self->status.usesGpu ? timing::GpuBackend : 0u);
                return self->status.state;
            }();
            if (state != BackendState::kReady) {
                result.output.error = QStringLiteral("Recognition backend is not ready.");
            } else if (!self->probeOnly && !EvidenceAcquisition(job.stamp)) {
                // A recovery crossfade (or unreadable record) is a composite of
                // two acquisitions: no inference, no evidence, and neither a
                // backend nor an input failure. Validation may still probe it.
                result.output.compositeInput = true;
                result.output.error = QStringLiteral("Extra Stable composite pixels are not recognized.");
            } else if(self->probeOnly) {
                result.output.inputFault=true;
                if(job.device && job.device->HasResidentAnalysis()) {
                    result.output.ok=job.device->PrepareResidentAnalysis(result,
                        self->referenceDecimation, true, self->cancelInFlight, result.output.error);
                } else if(job.device)pixels=job.device->ReadProbe(self->cancelInFlight,result.output.error);
                else result.output.error="Device validation requires an owned image.";
                result.output.ok=result.reference.IsValid() || !pixels.isNull();
                result.output.cancelled=self->cancelInFlight.load();
                result.output.inputFault=!result.output.ok;
            } else {
                const bool wantsDevice = job.device && self->recognizer->WantsDeviceInput();
                if(job.device && !wantsDevice) {
                    result.output.inputFault=true;
                    pixels=job.device->Readback(self->cancelInFlight,result.output.error);
                    result.output.inputFault=pixels.isNull();
                }
                if(!job.device || wantsDevice || !pixels.isNull()) {
                    bool yieldToFull = false;
                    if (job.regional) {
                        const auto& request = *job.regional;
                        const double slack = std::chrono::duration<double, std::milli>(
                            request.fullDeadline - std::chrono::steady_clock::now()).count();
                        const bool fits = std::isfinite(request.estimatedMs) && request.estimatedMs >= 750.0 &&
                            slack > request.estimatedMs + 80.0;
                        bool valid;
                        {
                            std::lock_guard lock(self->mutex);
                            yieldToFull = (self->pending && !self->pending->regional) || !fits;
                            valid = !self->cancelInFlight.load() && !self->shutdown &&
                                job.authority == self->authority && request.plan &&
                                request.plan == self->latestFullPlan && request.plan->jobId < job.id &&
                                self->usedRegionalPlan != request.plan->jobId &&
                                RegionalPlanMatches(*request.plan, job.stamp, job.authority) &&
                                self->status.detailFocus && !yieldToFull;
                            if (valid) self->usedRegionalPlan = request.plan->jobId;
                        }
                        job.detail = valid ? RegionalDetailFocus(*request.plan, job.stamp, job.shadowFocus)
                                           : std::nullopt;
                        if (job.detail) result.jobKind = RecognitionJobKind::Regional;
                        else result.regionalFallback = true;
                    }
                    if (yieldToFull) {
                        // Yield to a queued full or its reserved deadline.
                        // Replacing an ROI that no longer fits with a more
                        // expensive full call would consume that reservation.
                        result.output.cancelled = true;
                    } else {
                    if (timing::Enabled()) timingBackendFlags |= timing::InferenceAttempted;
                    // The focus applies to exactly this call; a throwing or
                    // cancelled recognition cannot leak it into the next job.
                    struct DetailScope {
                        Recognizer& recognizer;
                        ~DetailScope() { recognizer.SetDetailFocus(std::nullopt); recognizer.SetCurvedRibbonInput(false); }
                    } detailScope{*self->recognizer};
                    self->recognizer->SetDetailFocus(job.detail);
                    self->recognizer->SetCurvedRibbonInput(PaddleRibbonInputAllowed(job.stamp));
                    {
                        std::lock_guard lock(self->mutex);
                        if (result.jobKind == RecognitionJobKind::Regional) ++self->stats.regionalAttempts;
                        else if (result.jobKind == RecognitionJobKind::PausedDetail) ++self->stats.pausedDetailCalls;
                        else ++self->stats.fullCalls;
                    }
                    result.output = wantsDevice
                        ? self->recognizer->RecognizeDevice(*job.device, self->cancelInFlight)
                        : self->recognizer->Recognize(pixels, self->cancelInFlight);
                    // A backend cannot claim a region it was not asked to use.
                    if (!job.detail) result.output.detailRegionPx = {};
                    // An advertised backend that ignored the request returned
                    // complete OCR. Count it as full, never as regional proof.
                    if (result.jobKind == RecognitionJobKind::Regional && result.output.ok &&
                        result.output.detailRegionPx.isEmpty()) {
                        result.jobKind = RecognitionJobKind::Full;
                        result.regionalFallback = true;
                        std::lock_guard lock(self->mutex);
                        ++self->stats.fullCalls;
                    }
                    else if (result.jobKind == RecognitionJobKind::Regional) {
                        std::lock_guard lock(self->mutex);
                        ++self->stats.regionalCalls;
                    }
                    if (result.jobKind == RecognitionJobKind::Regional && result.output.ok) {
                        const QSize size(static_cast<int>(job.stamp.viewportWidth), static_cast<int>(job.stamp.viewportHeight));
                        const QRect processed = DetailRegion(size, *job.detail);
                        const bool malformed = result.output.detailRegionPx != processed ||
                            std::any_of(result.output.lines.begin(), result.output.lines.end(), [&](const auto& line) {
                                return std::any_of(line.words.begin(), line.words.end(), [&](const auto& word) {
                                    return !QRectF(processed).contains(word.boundsPx);
                                });
                            });
                        if (malformed) {
                            result.output.ok = false;
                            result.output.lines.clear();
                            result.output.error = QStringLiteral("Regional backend returned inconsistent coverage.");
                        }
                    }
                    }
                }
                else {result.output.cancelled=self->cancelInFlight.load();result.output.inputFault=true;}
                const auto currentStatus = self->recognizer->Status();
                if (timing::Enabled() && currentStatus.state != BackendState::kNotStarted) {
                    timingBackendFlags &= ~(timing::BackendKnown | timing::GpuBackend);
                    timingBackendFlags |= timing::BackendKnown | (currentStatus.usesGpu ? timing::GpuBackend : 0u);
                }
                if (currentStatus.state != BackendState::kNotStarted) self->Publish(currentStatus);
            }
            if (result.output.ok && !self->cancelInFlight.load()) {
                // Split before preparing any line-parallel metadata. The
                // backend's words, omissions and source pixels stay intact.
                if (!self->probeOnly) SplitDistantTextRuns(result.output);
                // The owned analysis image chooses provenance preparation,
                // independently of the recognizer. A CPU bridge may need its
                // existing image readback for OCR while the same selected
                // lease still supplies resident references/colors and the
                // canonical GPU-tree fingerprint used by preferred inference.
                const bool resident = job.device && job.device->HasResidentAnalysis();
                const QImage* inkPixels=nullptr;
                if (resident && !self->probeOnly) {
                    result.output.ok=job.device->PrepareResidentAnalysis(result,
                        self->referenceDecimation, false, self->cancelInFlight, result.output.error);
                    result.output.inputFault=!result.output.ok;
                }
                // Only an explicit CPU implementation/fallback downloads pixels.
                // A resident-analysis error never retries via image readback.
                if (!resident) {
                if(pixels.isNull()&&job.device){
                    result.output.inputFault=true;pixels=job.device->Readback(self->cancelInFlight,result.output.error);
                    result.output.inputFault=pixels.isNull();
                }
                if(pixels.isNull()){result.output.ok=false;result.output.inputFault=true;result.output.cancelled=self->cancelInFlight.load();}
                const QImage* referencePixels = &pixels;
                if (!self->probeOnly && job.device && job.device->kind == AnalysisKind::TemporallySmoothed) {
                    validationPixels = job.device->ReadValidation(self->cancelInFlight, result.output.error);
                    if (validationPixels.isNull()) { result.output.ok = false; result.output.inputFault = true; }
                    else referencePixels = &validationPixels;
                }
                inkPixels=referencePixels;
                // Camera acquisition identity already comes from its owner.
                // Validation-only results are never temporal OCR evidence.
                // Hash only saved/unknown recognition inputs, on this worker.
                if (!self->probeOnly && !job.stamp.liveCameraCapture)
                    result.sourcePixelDigest = SourcePixelDigest(*referencePixels);
                result.reference = MakeProbeFrame(referencePixels->constBits(), referencePixels->width(),
                                                  referencePixels->height(),
                                                  static_cast<int>(referencePixels->bytesPerLine()),
                                                  self->referenceDecimation, job.stamp);
                int surfaceAttempts=0;
                for (RecognizedLine& line : result.output.lines) {
                    QRectF bounds;
                    for (const RecognizedWord& word : line.words) {
                        bounds = bounds.isNull() ? word.boundsPx : bounds.united(word.boundsPx);
                    }
                    const LineColors colors = MeasureLineColors(pixels, bounds.toAlignedRect());
                    result.lineColors.push_back(colors);
                    for (RecognizedWord& word : line.words) {
                        word.cover.reset();
                        if (word.protectedBoundsPx.isEmpty()) word.protectedBoundsPx = word.boundsPx;
                        word.colors = MeasureLineColors(pixels, word.boundsPx.toAlignedRect(),
                            (word.fromRibbon || QuadIsRotated(word.quadPx)) ? &word.quadPx : nullptr);
                        if (!word.paddedBounds || word.disposition != TokenDisposition::kCandidate) continue;
                        const bool surface=surfaceAttempts++<surface_geometry::WordLimit;
                        if ((word.fromRibbon || QuadIsRotated(word.quadPx))) {
                            // Rows of a tilted word's bounding box mix ink and
                            // paper: fit in the word's own rotated frame.
                            word.quadPx = FitOrientedWordInk(pixels, word, *word.colors, &word.inkFitted);
                            word.boundsPx = word.quadPx.Bounds();
                        } else {
                            const QRectF detected = word.boundsPx;
                            word.boundsPx = RefineWordInkBounds(pixels, word, *word.colors);
                            word.inkFitted = word.boundsPx != detected;
                            if (word.quadPx.valid) word.quadPx = TextQuad::FromRect(word.boundsPx);
                        }
                        if(surface&&word.inkFitted){
                            const bool upright=!word.fromRibbon && !QuadIsRotated(word.quadPx);
                            bool refined=false;
                            word.quadPx=RefineWordSurface(pixels,word,*word.colors,&refined);
                            word.boundsPx=word.quadPx.Bounds();
                            if (upright && !refined && CanMeasureCover(job.stamp))
                                word.cover=MeasureLetterCover(pixels,word);
                        }
                    }
                }
                }
                if (result.output.ok && !self->cancelInFlight.load()) {
                    FinalizeRecognizedGeometry(result.output);
                    for (auto &line : result.output.lines)
                        line.inkOutlines.clear(); // backend text is not contour authority
                    if (!self->probeOnly)
                    {
                        QElapsedTimer outlineTimer;
                        outlineTimer.start();
                        if (resident)
                        {
                            result.output.ok = job.device->PrepareResidentInkOutlines(
                                result, self->cancelInFlight, result.output.error);
                            if (!result.output.ok)
                            {
                                result.output.cancelled = self->cancelInFlight.load();
                                result.output.inputFault = !result.output.cancelled;
                            }
                        }
                        else if (inkPixels)
                        {
                            int vertices = 0;
                            for (const auto &request : PlanInkOutlines(result))
                            {
                                if (self->cancelInFlight.load())
                                    break;
                                auto outline = ink::Build(*inkPixels, request.region);
                                if (outline.geometry && vertices + outline.vertices > ink::MaximumVertices)
                                {
                                    outline.geometry.reset();
                                    outline.refusal = ink::Refusal::ContourLimit;
                                }
                                if (outline.geometry)
                                    vertices += outline.vertices;
                                result.output.lines[request.line].inkOutlines.push_back(std::move(outline));
                            }
                        }
                        result.inkOutlineMs = outlineTimer.nsecsElapsed() / 1e6;
                    }
                    if (!result.output.ok)
                    {
                        result.output.lines.clear();
                        result.prepared.clear();
                    }
                    result.prepared = PrepareLines(result, self->minimumWordHeightPx);
                    if (!self->probeOnly && job.device &&
                        job.device->kind == AnalysisKind::TemporallySmoothed && !resident)
                    {
                        const auto recognized = MakeProbeFrame(pixels.constBits(), pixels.width(),
                            pixels.height(), static_cast<int>(pixels.bytesPerLine()),
                            self->referenceDecimation, job.stamp);
                        for (const auto& line : result.output.lines) {
                            if (self->cancelInFlight.load()) break;
                            bool matches = true, hasReference = false;
                            for (const auto& word : line.words) {
                                const auto bounds=CurrentInputRegistrationBounds(word);
                                if(bounds.isEmpty())continue;
                                hasReference = true;
                                const auto rect = ViewRectToScene(job.stamp.viewTransform,
                                    pixels.width(), pixels.height(), bounds);
                                const auto patch = BuildReferencePatch(recognized, rect);
                                const auto match = MatchPatch(patch, result.reference, kInputRegistrationTuning);
                                matches &= match.matched && match.sceneOffset.isNull();
                            }
                            result.currentInputMatches.push_back(hasReference && matches);
                        }
                    }
                    // Line and word proof use the identical source-bound
                    // duration policy. An out-of-window pair supplies neither.
                    if (!job.corroboration.selectedJobId ||
                        ImmutableNeighbourAllowed(job.corroboration.selectedReference.stamp, result.stamp)) {
                    result.corroboratedJobId = job.corroboration.selectedJobId;
                    result.corroborationTuning = job.corroboration.tuning;
                    if(result.reference.resident){
                        const auto matches=result.reference.resident->Matches(result.stamp,job.corroboration.references,
                            job.corroboration.tuning,{},&self->cancelInFlight);
                        for(const auto& match:matches)result.corroborationMatches.push_back(match.matched);
                    } else for (const auto& patch : job.corroboration.references) {
                        if (self->cancelInFlight.load()) break;
                        result.corroborationMatches.push_back(MatchPatch(patch,result.reference,job.corroboration.tuning).matched);
                    }
                    if (!job.corroboration.selectedLines.isEmpty()) {
                        bool failed = false;
                        result.corroborationWordMatches = MatchImmutableWords(job.corroboration, result, self->cancelInFlight, failed);
                        if (failed) {
                            result.output.ok = false;
                            result.output.cancelled = self->cancelInFlight.load();
                            result.output.inputFault = !result.output.cancelled;
                            result.output.error = QStringLiteral("Paused word registration unavailable.");
                            result.output.lines.clear();
                            result.prepared.clear();
                            result.corroborationMatches.clear();
                            result.corroborationWordMatches.clear();
                        }
                    }
                    }
                }
            }
            }
            }catch(const std::exception& error){
                if(job.formula){result.jobKind=RecognitionJobKind::Formula;result.formula=FormulaObservation{false,job.formulaStop->load(),QString::fromUtf8(error.what()),{}};}
                else {result.output.ok=false;result.output.lines.clear();result.output.error=QString::fromUtf8(error.what());}
            }
            result.durationMs = timer.nsecsElapsed() / 1e6;
            result.regionalFailed = result.regionalRequested && !result.output.ok && !result.output.cancelled &&
                !result.output.compositeInput;
            result.regionalDeadlineOverrun = result.regionalRequested &&
                !result.output.cancelled &&
                std::chrono::steady_clock::now() > job.regional->fullDeadline;
            bool current = false;
            std::function<void()> completionBarrier;
            {
                std::lock_guard lock(self->mutex);
                self->inFlight = false;
                self->formulaInFlightStop.reset();
                if (result.regionalFallback) ++self->stats.regionalFallbacks;
                if (result.regionalFailed) ++self->stats.regionalFailures;
                if (result.regionalDeadlineOverrun) ++self->stats.regionalDeadlineOverruns;
                if (result.jobKind == RecognitionJobKind::Regional)
                    self->stats.maximumRegionalMs = std::max(self->stats.maximumRegionalMs, result.durationMs);
                else if (result.jobKind == RecognitionJobKind::Full)
                    self->stats.maximumFullMs = std::max(self->stats.maximumFullMs, result.durationMs);
                if (timing::Enabled()) self->activeTiming = {};
                current = job.authority == self->authority && !self->shutdown;
                if (current) {
                    ++self->stats.completed;
                } else {
                    ++self->stats.revoked;
                }
                completionBarrier = std::exchange(self->beforeCompletionForTest, {});
            }
            if (completionBarrier) completionBarrier(); // outside the scheduler mutex
            const auto traceDone = [&] {
                if (!timing::Enabled()) return;
                auto values = TimingOutput(result.output, result.deviceInput, current, job.corroboration.selectedJobId);
                values.flags |= timingBackendFlags;
                TraceTiming(timing::Event::Done, self->timingProducer, self->TimingChannel(),
                    result.stamp, job.id, job.authority, values);
                if (values.flags & (timing::Failed | timing::InputFault))
                    TraceTiming(timing::Event::Fault, self->timingProducer, self->TimingChannel(),
                        result.stamp, job.id, job.authority, values);
            };
            if (current) {
                if (self->shadowPlanner && result.jobKind == RecognitionJobKind::Full &&
                    result.output.detailRegionPx.isEmpty() && result.output.ok && !result.output.cancelled &&
                    !result.output.inputFault && !result.output.backendPreparing && !self->cancelInFlight.load()) {
                    // Observe only complete current jobs. The observer cannot
                    // alter OCR output or any admission decision. A diagnostic
                    // failure disables it without failing the recognition job.
                    QElapsedTimer shadowTimer;
                    shadowTimer.start();
                    try {
                        if (self->shadowFault.exchange(false)) throw std::runtime_error("Injected shadow observer failure.");
                        if (self->shadowAuthority != job.authority) {
                            self->shadowPlanner->Reset(RegionResetReason::kAuthorityChanged);
                            self->shadowAuthority = job.authority;
                        }
                        result.shadowPlan = std::make_shared<const RegionShadowPlan>(
                            self->shadowPlanner->Observe(result, job.shadowFocus));
                        std::lock_guard lock(self->mutex);
                        if (job.authority == self->authority && !self->pending)
                            self->latestFullPlan = result.shadowPlan;
                    } catch (...) {
                        self->shadowPlanner.reset();
                        result.shadowPlannerError = QStringLiteral("Shadow planner unavailable; full OCR retained.");
                    }
                    result.shadowPlannerMs = shadowTimer.nsecsElapsed() / 1e6;
                }
                traceDone();
                std::lock_guard callbackLock(self->callbackMutex);
                if (self->callbacksEnabled && self->completion) {
                    self->completion(std::move(result));
                }
            }
            else traceDone();
            // job.pixels is released only here, after the native call returned.
        }
        std::lock_guard lock(self->mutex);
        self->exited = true;
        self->exitedSignal.notify_all();
    }
};

RecognitionScheduler::RecognitionScheduler(std::unique_ptr<Recognizer> recognizer,
                                           Completion completion,
                                           StatusChanged statusChanged,
                                           int referenceDecimation,
                                           double minimumWordHeightPx, bool probeOnly, bool shadowPlanner,
                                           bool regionalOcr)
    : state_(std::make_shared<State>())
{
    state_->minimumWordHeightPx = minimumWordHeightPx;
    state_->probeOnly=probeOnly;
    state_->regionalRequested = regionalOcr && !probeOnly;
    state_->shadowRequested = (shadowPlanner || regionalOcr) && !probeOnly;
    if (state_->shadowRequested) state_->shadowPlanner = std::make_unique<RegionShadowPlanner>();
    state_->recognizer = std::move(recognizer);
    state_->completion = std::move(completion);
    state_->statusChanged = std::move(statusChanged);
    state_->referenceDecimation = std::max(1, referenceDecimation);
    state_->thread = std::thread(&State::Run, state_);
}

void RecognitionScheduler::SetShadowFocus(std::optional<QRectF> sceneRect)
{
    if (!state_->shadowRequested) return;
    std::lock_guard lock(state_->mutex);
    state_->shadowFocus = std::move(sceneRect);
}

void RecognitionScheduler::FailNextShadowObservationForTest()
{
    state_->shadowFault.store(true);
}

void RecognitionScheduler::SetBeforeDequeueForTest(std::function<void()> barrier)
{
    std::lock_guard lock(state_->mutex);
    state_->beforeDequeueForTest = std::move(barrier);
}

void RecognitionScheduler::SetBeforeCompletionForTest(std::function<void()> barrier)
{
    std::lock_guard lock(state_->mutex);
    state_->beforeCompletionForTest = std::move(barrier);
}

RecognitionScheduler::~RecognitionScheduler()
{
    {
        std::lock_guard lock(state_->mutex);
        state_->TraceCancellation(timing::Shutdown);
        state_->shutdown = true;
        state_->pending.reset();
        ++state_->authority;
        state_->cancelInFlight.store(true);
        if(state_->formulaInFlightStop)state_->formulaInFlightStop->store(true);
    }
    state_->wake.notify_all();
    {
        // Waits for any callback already running, then forbids new ones.
        std::lock_guard callbackLock(state_->callbackMutex);
        state_->callbacksEnabled = false;
    }
    bool exited = false;
    {
        std::unique_lock lock(state_->mutex);
        exited = state_->exitedSignal.wait_for(lock, std::chrono::milliseconds(1500),
                                               [&] { return state_->exited; });
    }
    if (exited) {
        state_->thread.join();
    } else {
        // A held native call keeps its own reference to State and inputs.
        state_->thread.detach();
    }
}

std::uint64_t RecognitionScheduler::Submit(const SourceStamp& stamp, QImage pixels,
                                          CorroborationRequest corroboration,
                                          std::optional<DetailFocus> detail,
                                          std::optional<RegionalOcrRequest> regional)
{
    if (pixels.isNull()) {
        return 0;
    }
    // Force an independently owned ARGB32 buffer: callers may wrap the
    // presenter's reusable readback memory.
    QImage owned = pixels.format() == QImage::Format_ARGB32
                       ? ToOwnedArgb(pixels.constBits(), pixels.width(), pixels.height(),
                                     static_cast<int>(pixels.bytesPerLine()))
                       : pixels.convertToFormat(QImage::Format_ARGB32).copy();
    if (owned.isNull()) {
        return 0;
    }
    return state_->Enqueue(stamp, std::move(owned), {}, std::move(corroboration), detail, std::move(regional));
}

std::uint64_t RecognitionScheduler::Submit(const SourceStamp& stamp, SharedPixels pixels,
                                          CorroborationRequest corroboration,
                                          std::optional<DetailFocus> detail,
                                          std::optional<RegionalOcrRequest> regional)
{
    // Shared pixels are immutable after hand-off, so a read-only view is an
    // owned input: the worker keeps the buffer alive until it is done.
    QImage view = WrapPixels(pixels);
    if (view.isNull()) {
        return 0;
    }
    return state_->Enqueue(stamp, std::move(view), {}, std::move(corroboration), detail, std::move(regional));
}

std::uint64_t RecognitionScheduler::SubmitDevice(const SourceStamp& stamp, SharedDeviceImage device,
                                                  CorroborationRequest corroboration,
                                                  std::optional<DetailFocus> detail,
                                                  std::optional<RegionalOcrRequest> regional)
{
    if(!device||!device->Data()||device->width<=0||device->height<=0||device->width>8192||device->height>8192||
        static_cast<std::size_t>(device->width)*device->height*4>128ull*1024*1024||
        device->pitch<static_cast<std::size_t>(device->width)*4||
        stamp.sourceEpoch!=device->sourceEpoch||stamp.frameSeq!=device->frameSequence||
        stamp.viewportWidth!=device->width||stamp.viewportHeight!=device->height)return 0;
    return state_->Enqueue(stamp, {}, std::move(device), std::move(corroboration), detail, std::move(regional));
}

void RecognitionScheduler::Cancel()
{
    std::lock_guard lock(state_->mutex);
    state_->TraceCancellation(0);
    ++state_->authority;
    state_->latestFullPlan.reset();
    if (state_->pending) {
        state_->pending.reset();
        ++state_->stats.revoked;
    }
    state_->cancelInFlight.store(true);
    if(state_->formulaInFlightStop)state_->formulaInFlightStop->store(true);
}

std::uint64_t RecognitionScheduler::SubmitFormula(const SourceStamp& stamp,SharedPixels pixels,SharedDeviceImage image,
                                                  FormulaWork work,std::shared_ptr<std::atomic<bool>> stop)
{
    if(!work || !stop || stop->load())return 0;
    if(image && (!image->ValidationData() || image->width!=int(stamp.viewportWidth) || image->height!=int(stamp.viewportHeight) ||
        image->sourceEpoch!=stamp.sourceEpoch || image->frameSequence!=stamp.frameSeq))return 0;
    QImage view=image?QImage{}:WrapPixels(pixels);
    if(!image && view.isNull())return 0;
    return state_->Enqueue(stamp,std::move(view),std::move(image),{},std::nullopt,std::nullopt,std::move(work),std::move(stop));
}

std::uint64_t RecognitionScheduler::Authority() const
{
    std::lock_guard lock(state_->mutex);
    return state_->authority;
}

std::uint64_t RecognitionScheduler::TimingProducerId() const noexcept { return state_->timingProducer; }

bool RecognitionScheduler::IsCurrent(const RecognitionResult& result) const
{
    return result.authority == Authority();
}

bool RecognitionScheduler::HasWork() const
{
    std::lock_guard lock(state_->mutex);
    return state_->inFlight || state_->pending.has_value();
}

bool RecognitionScheduler::InFlight() const
{
    std::lock_guard lock(state_->mutex);
    return state_->inFlight;
}

BackendStatus RecognitionScheduler::Status() const
{
    std::lock_guard lock(state_->mutex);
    return state_->status;
}

SchedulerStats RecognitionScheduler::Stats() const
{
    std::lock_guard lock(state_->mutex);
    return state_->stats;
}

// --- Probe worker ------------------------------------------------------------

struct ProbeWorker::State {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable exitedSignal;
    std::mutex callbackMutex;
    bool callbacksEnabled{true};
    Completion completion;
    std::optional<std::pair<std::uint64_t, ProbeRequest>> pending;
    std::uint64_t pendingAuthority{};
    bool inFlight{};
    std::atomic<bool> cancelInFlight{false};
    std::uint64_t authority{1};
    std::uint64_t nextJobId{1};
    bool shutdown{};
    bool exited{};
    ProbeWorkerStats stats;
    std::thread thread;
    const std::uint64_t timingProducer{timing::NewProducerId()};
    timing::Key activeTiming;

    void TraceCancellation(std::uint32_t flags) {
        if (!timing::Enabled()) return;
        if (pending) TraceTiming(timing::Event::Cancel, timingProducer, timing::Channel::Probe,
            pending->second.stamp, pending->first, pendingAuthority, {0, 0, flags | timing::Cancelled});
        if (activeTiming.jobId) timing::RecordEvent(timing::Event::Cancel, activeTiming,
            {0, 0, flags | timing::Cancelled});
    }

    static void Run(std::shared_ptr<State> self)
    {
        for (;;) {
            std::uint64_t jobId = 0;
            std::uint64_t jobAuthority = 0;
            ProbeRequest request;
            {
                std::unique_lock lock(self->mutex);
                self->wake.wait(lock, [&] { return self->shutdown || self->pending.has_value(); });
                if (self->shutdown) {
                    break;
                }
                jobId = self->pending->first;
                request = std::move(self->pending->second);
                jobAuthority = self->pendingAuthority;
                self->pending.reset();
                self->inFlight = true;
                self->cancelInFlight.store(jobAuthority != self->authority);
                if (timing::Enabled()) self->activeTiming = TimingKey(self->timingProducer,
                    timing::Channel::Probe, request.stamp, jobId, jobAuthority);
            }
            TraceTiming(timing::Event::Dequeue, self->timingProducer, timing::Channel::Probe,
                request.stamp, jobId, jobAuthority);
            ProbeOutcome outcome;
            outcome.jobId = jobId;
            outcome.authority = jobAuthority;
            outcome.stamp = request.stamp;
            QElapsedTimer timer;
            timer.start();
            outcome.probe=request.preparedProbe;
            if (request.pixels && request.pixels->IsValid()) {
                auto probe = std::make_shared<ProbeFrame>(MakeProbeFrame(
                    request.pixels->bytes.data(), request.pixels->width, request.pixels->height,
                    request.pixels->strideBytes, std::max(1, request.decimation), request.stamp));
                if (probe->IsValid()) {
                    outcome.probe = std::move(probe);
                }
            }
            outcome.probeMs = timer.nsecsElapsed() / 1e6;
            timer.restart();
            if (outcome.probe) {
                if (request.previous) {
                    outcome.similarity = SceneSimilarity(*request.previous, *outcome.probe);
                }
                outcome.checks = CheckLines(request.lines, *outcome.probe, request.tuning, request.budgetMs,
                                            &self->cancelInFlight);
                for (const LineCheck& check : outcome.checks) {
                    outcome.uncheckedLines += check.checked ? 0 : 1;
                }
                // Line proof has first use of the budget. These coarse cells
                // only allow fresh OCR to start; they never validate glyphs.
                const double spent = timer.nsecsElapsed()/1e6;
                if (request.previous && outcome.similarity && *outcome.similarity < request.stableSimilarity &&
                    (request.budgetMs <= 0 || spent < request.budgetMs) && !self->cancelInFlight.load()) {
                    QElapsedTimer regionalTimer; regionalTimer.start();
                    outcome.regions = SceneRegionSimilarities(*request.previous,*outcome.probe,&self->cancelInFlight);
                    outcome.regionalMs = regionalTimer.nsecsElapsed()/1e6;
                }
            }
            outcome.checkMs = timer.nsecsElapsed() / 1e6;
            outcome.pixels = std::move(request.pixels);
            bool current = false;
            {
                std::lock_guard lock(self->mutex);
                self->inFlight = false;
                current = jobAuthority == self->authority && !self->shutdown;
                if (timing::Enabled()) self->activeTiming = {};
                ++(current ? self->stats.completed : self->stats.revoked);
                self->stats.maxCheckMs = std::max(self->stats.maxCheckMs, outcome.checkMs);
            }
            if (timing::Enabled()) {
                const timing::Values values{static_cast<std::uint32_t>(outcome.uncheckedLines),
                    static_cast<std::uint32_t>(outcome.checks.size()),
                    (current ? timing::Current : timing::Stale) | (outcome.probe ? 0u : timing::InputFault)};
                TraceTiming(timing::Event::Done, self->timingProducer, timing::Channel::Probe,
                    outcome.stamp, jobId, jobAuthority, values);
                if (!outcome.probe) TraceTiming(timing::Event::Fault, self->timingProducer,
                    timing::Channel::Probe, outcome.stamp, jobId, jobAuthority, values);
            }
            if (current) {
                std::lock_guard callbackLock(self->callbackMutex);
                if (self->callbacksEnabled && self->completion) {
                    self->completion(std::move(outcome));
                }
            }
        }
        std::lock_guard lock(self->mutex);
        self->exited = true;
        self->exitedSignal.notify_all();
    }
};

ProbeWorker::ProbeWorker(Completion completion)
    : state_(std::make_shared<State>())
{
    state_->completion = std::move(completion);
    state_->thread = std::thread(&State::Run, state_);
}

ProbeWorker::~ProbeWorker()
{
    {
        std::lock_guard lock(state_->mutex);
        state_->TraceCancellation(timing::Shutdown);
        state_->shutdown = true;
        state_->pending.reset();
        ++state_->authority;
        state_->cancelInFlight.store(true);
    }
    state_->wake.notify_all();
    {
        std::lock_guard callbackLock(state_->callbackMutex);
        state_->callbacksEnabled = false;
    }
    // A lost GPU can outlive its caller. State and inputs stay worker-owned,
    // callbacks are disabled above, and destruction never joins indefinitely.
    bool exited;
    {
        std::unique_lock lock(state_->mutex);
        exited = state_->exitedSignal.wait_for(lock, std::chrono::milliseconds(1500),
                                               [&] { return state_->exited; });
    }
    if (exited) state_->thread.join();
    else state_->thread.detach();
}

std::uint64_t ProbeWorker::Submit(ProbeRequest request)
{
    std::lock_guard lock(state_->mutex);
    if (state_->shutdown) {
        return 0;
    }
    if (state_->pending) {
        TraceTiming(timing::Event::Cancel, state_->timingProducer, timing::Channel::Probe,
            state_->pending->second.stamp, state_->pending->first, state_->pendingAuthority,
            {0, 0, timing::Cancelled | timing::Coalesced});
        ++state_->stats.coalesced;
    }
    const std::uint64_t id = state_->nextJobId++;
    state_->pending.emplace(id, std::move(request));
    state_->pendingAuthority = state_->authority;
    TraceTiming(timing::Event::Submit, state_->timingProducer, timing::Channel::Probe,
        state_->pending->second.stamp, id, state_->authority);
    ++state_->stats.submitted;
    state_->wake.notify_one();
    return id;
}

void ProbeWorker::Cancel()
{
    std::lock_guard lock(state_->mutex);
    state_->TraceCancellation(0);
    ++state_->authority;
    if (state_->pending) {
        state_->pending.reset();
        ++state_->stats.revoked;
    }
    state_->cancelInFlight.store(true);
}

bool ProbeWorker::IsCurrent(const ProbeOutcome& outcome) const
{
    std::lock_guard lock(state_->mutex);
    return outcome.authority == state_->authority;
}

std::uint64_t ProbeWorker::TimingProducerId() const noexcept { return state_->timingProducer; }

bool ProbeWorker::HasPending() const
{
    std::lock_guard lock(state_->mutex);
    return state_->pending.has_value();
}

bool ProbeWorker::HasWork() const
{
    std::lock_guard lock(state_->mutex);
    return state_->inFlight || state_->pending.has_value();
}

ProbeWorkerStats ProbeWorker::Stats() const
{
    std::lock_guard lock(state_->mutex);
    return state_->stats;
}


} // namespace okuflow::uct
