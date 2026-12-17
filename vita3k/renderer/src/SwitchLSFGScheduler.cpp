// SPDX-License-Identifier: GPL-3.0-or-later

#include <renderer/SwitchLSFGScheduler.h>

#include <algorithm>
#include <cmath>

namespace {
// Warmup frames required before synthesizing interpolated output (matches MAKO's
// adaptiveHistoryWarmupFrames = 3 so optical flow & rate estimation settle cleanly).
constexpr uint32_t kWarmupIntervals = 3;

// EMA smoothing factor for source frame intervals: steady enough to ignore single-frame
// presentation jitter while converging smoothly on gradual framerate changes.
constexpr double kIntervalEmaAlpha = 0.12;

// Single-frame jitter/hitch rejection band: one fast or slow frame (e.g. FIFO acquire wait
// followed by a queued frame, or a brief hitch) does not corrupt the smoothed rate
// or wipe optical-flow history. Two consecutive frames outside the band are treated as a
// genuine framerate change (e.g. 30 <-> 60 FPS menu transition).
constexpr double kHitchRejectHighRatio = 1.80;
constexpr double kHitchRejectLowRatio = 0.55;

// True discontinuity threshold: only a genuine multi-frame freeze, pause resume, or loading
// screen (> 5.0x smoothed interval or > 250 ms) tears down optical-flow history.
constexpr double kDiscontinuityRatio = 5.0;
constexpr double kMaxValidIntervalSec = 0.25;  // 4 FPS floor
constexpr double kMinValidIntervalSec = 0.002; // 500 FPS ceiling

// Native-rate passthrough hysteresis (adapted from MAKO adaptiveNearTargetNativeMinimumOutputRatio = 0.95).
constexpr double kEnterPassthroughRatio = 0.95;
constexpr double kExitPassthroughRatio = 0.90;
constexpr uint32_t kPassthroughConfirmFrames = 3;

// Integer-cadence snap band with hysteresis: enter within +/- 5% of an integer multiplier
// (e.g. 28.6..31.6 -> 60 = 2x, 25->50 = 2x, 30->120 = 4x, 60->120 = 2x) and stay locked
// until outside +/- 7.5% (27.9..32.4 FPS at 60 Hz). PAL 25->60 (2.40x) is 20% away so it
// always uses fractional adaptive pacing cleanly.
constexpr double kIntegerSnapEnterTolerance = 0.05;
constexpr double kIntegerSnapExitTolerance = 0.075;

// Minimum spacing away from real frame boundaries in normalized [0,1].
constexpr float kMinTimestamp = 0.05f;
constexpr float kMaxTimestamp = 0.95f;

void FillUniformPlan(SwitchLSFGFramePlan &plan, uint32_t generatedCount) {
    generatedCount = std::min(generatedCount, SwitchLSFGFramePlan::kMaxGeneratedFrames);
    plan.count = generatedCount;
    const float denom = static_cast<float>(generatedCount + 1u);
    for (uint32_t i = 0; i < generatedCount; ++i) {
        const float t = static_cast<float>(i + 1u) / denom;
        plan.timestamps[i] = std::clamp(t, kMinTimestamp, kMaxTimestamp);
    }
}
} // namespace

uint32_t SwitchLSFGScheduler::ClampMultiplier(uint32_t m) {
    return std::clamp(m, kMinMultiplier, kMaxMultiplier);
}

uint32_t SwitchLSFGScheduler::ClampRefreshHz(uint32_t hz) {
    if (hz >= 100u)
        return 120u;
    if (hz >= 45u)
        return hz;
    return 60u;
}

void SwitchLSFGScheduler::Reset() {
    m_wasActive = false;
    ResetTimingOnly();
}

void SwitchLSFGScheduler::ResetTimingOnly() {
    m_haveLastTimestamp = false;
    m_lastRealSec = 0.0;
    m_smoothedIntervalSec = 0.0;
    m_validIntervals = 0;
    m_historyFrames = 0;
    m_consecutiveOutliers = 0;
    m_outlierDirection = 0;
    m_highRateSource = false;
    m_highRateVotes = 0;
    m_lowRateVotes = 0;
    m_snappedMultiplier = 0;
    m_phaseSec = 0.0;
    m_phaseInitialized = false;
}

void SwitchLSFGScheduler::Configure(const SwitchLSFGSchedulerConfig &config) {
    const bool modeChanged = (m_config.mode != config.mode);
    const bool refreshChanged = (ClampRefreshHz(m_config.displayRefreshHz) != ClampRefreshHz(config.displayRefreshHz));
    const bool targetChanged = (m_config.targetFps != config.targetFps);

    m_config.mode = config.mode;
    m_config.multiplier = ClampMultiplier(config.multiplier);
    m_config.displayRefreshHz = ClampRefreshHz(config.displayRefreshHz);
    m_config.targetFps = config.targetFps;

    if (modeChanged) {
        ResetTimingOnly();
    } else if (refreshChanged || targetChanged) {
        // Reset phase accumulator, integer lock & passthrough votes when refresh/target changes (e.g. dock/undock).
        m_snappedMultiplier = 0;
        m_phaseInitialized = false;
        m_phaseSec = 0.0;
        m_highRateVotes = 0;
        m_lowRateVotes = 0;
    }
}

uint32_t SwitchLSFGScheduler::EffectiveTargetHz() const {
    const uint32_t refresh = ClampRefreshHz(m_config.displayRefreshHz);
    if (m_config.mode == SwitchLSFGMode::Adaptive && m_config.targetFps > 0u)
        return std::clamp(m_config.targetFps, 40u, refresh);
    return refresh;
}

uint32_t SwitchLSFGScheduler::RequiredGeneratedCapacity(const SwitchLSFGSchedulerConfig &config) {
    if (config.mode == SwitchLSFGMode::Adaptive) {
        // 60 Hz caps at 2x (1 generated frame): emitting 2 generated frames (3 presents)
        // on a 60 Hz FIFO swapchain blocks for 50 ms (20 FPS), which feeds back into the
        // interval estimator and traps 30 FPS games at 20 FPS.
        // 120 Hz allows up to 4x (3 generated frames, e.g. 30->120 or 60->120).
        return ClampRefreshHz(config.displayRefreshHz) >= 100u ? 3u : 1u;
    }
    return ClampMultiplier(config.multiplier) - 1u;
}

bool SwitchLSFGScheduler::SupportsSourceRate(float sourceFps, const SwitchLSFGSchedulerConfig &config) {
    if (sourceFps < 10.0f)
        return false;

    const uint32_t refresh = ClampRefreshHz(config.displayRefreshHz);
    const uint32_t targetHz = (config.mode == SwitchLSFGMode::Adaptive && config.targetFps > 0u)
        ? std::clamp(config.targetFps, 40u, refresh)
        : refresh;

    // Any source rate meaningfully below targetHz (including PAL 25 FPS, NTSC 30 FPS,
    // PAL 50 FPS at 60/120 Hz, NTSC 60 FPS at 120 Hz, and slow/variable games) can benefit.
    if (config.mode == SwitchLSFGMode::Adaptive)
        return sourceFps <= static_cast<float>(targetHz) * 1.05f;

    // Fixed mode: accept source rates where at least 2x fits within the display refresh (+8% headroom),
    // covering PAL 25 FPS (->50/75/100), NTSC 30 FPS (->60/90/120), PAL 50 FPS (->100 @ 120 Hz),
    // NTSC 60 FPS (->120 @ 120 Hz), and 20 FPS slowdowns (->40/60).
    return (sourceFps * 2.0f) <= static_cast<float>(refresh) * 1.08f;
}

SwitchLSFGFramePlan SwitchLSFGScheduler::Evaluate(
    double nowSec,
    bool active,
    bool newRealFrame,
    uint32_t speedControlState,
    bool resetSession) {
    SwitchLSFGFramePlan plan{};
    plan.effectiveTargetHz = EffectiveTargetHz();

    const bool speedChanged = (speedControlState != m_lastSpeedState);
    m_lastSpeedState = speedControlState;

    if (!active) {
        if (m_wasActive || resetSession || speedChanged) {
            ResetTimingOnly();
            plan.resetHistory = true;
        }
        m_wasActive = false;
        return plan;
    }

    if (!m_wasActive || resetSession || speedChanged) {
        ResetTimingOnly();
        m_wasActive = true;
        plan.resetHistory = true;
        plan.resetReason = resetSession ? "session" : speedChanged ? "speed"
                                                                   : "activate";
    }

    // Duplicate/repeated present without a new game frame: do not disturb cadence or history.
    if (!newRealFrame) {
        plan.highRatePassthrough = m_highRateSource;
        plan.smoothedSourceFps = (m_smoothedIntervalSec > 0.0) ? static_cast<float>(1.0 / m_smoothedIntervalSec) : 0.0f;
        return plan;
    }

    double rawIntervalSec = 0.0;
    bool discontinuity = false;

    if (!m_haveLastTimestamp) {
        m_haveLastTimestamp = true;
        m_lastRealSec = nowSec;
        m_historyFrames = 1;
        plan.updateHistory = true;
        plan.resetHistory = true;
        if (!plan.resetReason)
            plan.resetReason = "initial";
        return plan;
    }

    rawIntervalSec = nowSec - m_lastRealSec;
    m_lastRealSec = nowSec;
    plan.rawIntervalMs = static_cast<float>(rawIntervalSec * 1000.0);

    const char *discontReason = nullptr;
    if (rawIntervalSec < kMinValidIntervalSec) {
        discontinuity = true;
        discontReason = "short_dt";
    } else if (rawIntervalSec > kMaxValidIntervalSec) {
        discontinuity = true;
        discontReason = "long_pause";
    } else if (m_smoothedIntervalSec > 0.0 && rawIntervalSec > m_smoothedIntervalSec * kDiscontinuityRatio) {
        discontinuity = true;
        discontReason = "spike_high";
    }

    if (discontinuity) {
        // Keep lastRealSec = nowSec so the next interval is measured cleanly from here.
        const float prevFps = (m_smoothedIntervalSec > 0.0) ? static_cast<float>(1.0 / m_smoothedIntervalSec) : 0.0f;
        m_smoothedIntervalSec = 0.0;
        m_validIntervals = 0;
        m_historyFrames = 1;
        m_consecutiveOutliers = 0;
        m_outlierDirection = 0;
        m_snappedMultiplier = 0;
        m_phaseInitialized = false;
        m_phaseSec = 0.0;
        m_highRateVotes = 0;
        m_lowRateVotes = 0;
        plan.resetHistory = true;
        plan.resetReason = discontReason;
        plan.smoothedSourceFps = prevFps;
        plan.updateHistory = true;
        return plan;
    }

    // Update outlier-resistant EMA of the real source frame interval.
    if (m_smoothedIntervalSec <= 0.0) {
        m_smoothedIntervalSec = rawIntervalSec;
        m_validIntervals = 1;
        m_consecutiveOutliers = 0;
        m_outlierDirection = 0;
    } else {
        const int8_t dir = (rawIntervalSec > m_smoothedIntervalSec * kHitchRejectHighRatio) ? 1
            : (rawIntervalSec < m_smoothedIntervalSec * kHitchRejectLowRatio)               ? -1
                                                                                            : 0;
        if (dir == 0) {
            m_consecutiveOutliers = 0;
            m_outlierDirection = 0;
            m_smoothedIntervalSec = (1.0 - kIntervalEmaAlpha) * m_smoothedIntervalSec + kIntervalEmaAlpha * rawIntervalSec;
        } else {
            if (dir == m_outlierDirection)
                ++m_consecutiveOutliers;
            else {
                m_outlierDirection = dir;
                m_consecutiveOutliers = 1;
            }
            // Ignore a single isolated jitter/hitch frame; if 2+ consecutive frames move together
            // in the same direction, treat it as a genuine framerate transition (e.g. 30 <-> 60 FPS)
            // and lock directly onto the new cadence without wiping optical-flow history.
            if (m_consecutiveOutliers >= 2u) {
                m_smoothedIntervalSec = rawIntervalSec;
                m_consecutiveOutliers = 0;
                m_outlierDirection = 0;
            }
        }
        ++m_validIntervals;
    }

    ++m_historyFrames;
    plan.updateHistory = true;
    plan.smoothedSourceFps = static_cast<float>(1.0 / m_smoothedIntervalSec);

    // Warmup: ingest at least kWarmupIntervals frames so both history slots and source FPS are reliable.
    if (m_validIntervals < kWarmupIntervals || m_historyFrames < 2u)
        return plan;

    SwitchLSFGFramePlan sub = (m_config.mode == SwitchLSFGMode::Fixed)
        ? EvaluateFixed(nowSec, active, newRealFrame, rawIntervalSec, discontinuity)
        : EvaluateAdaptive(nowSec, active, newRealFrame, rawIntervalSec, discontinuity);
    sub.rawIntervalMs = plan.rawIntervalMs;
    return sub;
}

SwitchLSFGFramePlan SwitchLSFGScheduler::EvaluateFixed(
    double /*nowSec*/,
    bool /*active*/,
    bool /*newRealFrame*/,
    double /*rawIntervalSec*/,
    bool /*discontinuity*/) {
    SwitchLSFGFramePlan plan{};
    const uint32_t refreshHz = ClampRefreshHz(m_config.displayRefreshHz);
    plan.effectiveTargetHz = refreshHz;
    plan.updateHistory = true;

    const double sourceFps = 1.0 / m_smoothedIntervalSec;
    plan.smoothedSourceFps = static_cast<float>(sourceFps);

    // Enter native-rate passthrough if the game already runs near display refresh
    // (e.g. 58-60 FPS at 60 Hz, or 114-120 FPS at 120 Hz).
    const double enterThreshold = static_cast<double>(refreshHz) * kEnterPassthroughRatio;
    const double exitThreshold = static_cast<double>(refreshHz) * kExitPassthroughRatio;

    if (!m_highRateSource) {
        if (sourceFps >= enterThreshold) {
            if (++m_highRateVotes >= kPassthroughConfirmFrames) {
                m_highRateSource = true;
                m_lowRateVotes = 0;
            }
        } else {
            m_highRateVotes = 0;
        }
    } else {
        if (sourceFps <= exitThreshold) {
            if (++m_lowRateVotes >= kPassthroughConfirmFrames) {
                m_highRateSource = false;
                m_highRateVotes = 0;
            }
        } else {
            m_lowRateVotes = 0;
        }
    }

    plan.highRatePassthrough = m_highRateSource;
    if (m_highRateSource) {
        plan.updateHistory = false;
        return plan;
    }

    // Clamp configured fixed multiplier so total output does not exceed display refresh (+8% tolerance),
    // preventing FIFO queue buildup and latency spikes (e.g. 30 FPS on 60 Hz caps at 2x;
    // PAL 25 FPS on 60 Hz runs 2x->50; PAL 25 FPS on 120 Hz supports 2x/3x/4x->50/75/100;
    // PAL 50 FPS on 120 Hz runs 2x->100; NTSC 60 FPS on 120 Hz runs 2x->120).
    const uint32_t maxFitMultiplier = static_cast<uint32_t>(
        std::floor((static_cast<double>(refreshHz) * 1.08) / std::max(sourceFps, 1.0)));

    if (maxFitMultiplier < 2u) {
        // Source is between ~55% and ~95% of refresh (e.g. PAL 50 FPS on 60 Hz display):
        // fixed 2x (100 FPS) would overflow 60 Hz FIFO; stay native unless user selects Adaptive mode.
        plan.highRatePassthrough = true;
        plan.updateHistory = false;
        return plan;
    }

    const uint32_t effectiveMultiplier = std::min(ClampMultiplier(m_config.multiplier), maxFitMultiplier);
    FillUniformPlan(plan, effectiveMultiplier - 1u);
    return plan;
}

SwitchLSFGFramePlan SwitchLSFGScheduler::EvaluateAdaptive(
    double /*nowSec*/,
    bool /*active*/,
    bool /*newRealFrame*/,
    double rawIntervalSec,
    bool /*discontinuity*/) {
    SwitchLSFGFramePlan plan{};
    const uint32_t targetHz = EffectiveTargetHz();
    plan.effectiveTargetHz = targetHz;
    plan.updateHistory = true;

    const double sourceFps = 1.0 / m_smoothedIntervalSec;
    plan.smoothedSourceFps = static_cast<float>(sourceFps);

    // Near-target native preference with hysteresis (adapted from MAKO adaptive_scheduler.cpp).
    const double enterThreshold = static_cast<double>(targetHz) * kEnterPassthroughRatio;
    const double exitThreshold = static_cast<double>(targetHz) * kExitPassthroughRatio;

    if (!m_highRateSource) {
        if (sourceFps >= enterThreshold) {
            if (++m_highRateVotes >= kPassthroughConfirmFrames) {
                m_highRateSource = true;
                m_lowRateVotes = 0;
                m_snappedMultiplier = 0;
                m_phaseInitialized = false;
                m_phaseSec = 0.0;
            }
        } else {
            m_highRateVotes = 0;
        }
    } else {
        if (sourceFps <= exitThreshold) {
            if (++m_lowRateVotes >= kPassthroughConfirmFrames) {
                m_highRateSource = false;
                m_highRateVotes = 0;
                m_snappedMultiplier = 0;
                m_phaseInitialized = false;
                m_phaseSec = 0.0;
            }
        } else {
            m_lowRateVotes = 0;
        }
    }

    plan.highRatePassthrough = m_highRateSource;
    if (m_highRateSource) {
        plan.updateHistory = false;
        return plan;
    }

    const uint32_t maxGenerated = RequiredGeneratedCapacity(m_config);
    const double desiredRatio = static_cast<double>(targetHz) / std::max(sourceFps, 1.0);

    // Smooth-cadence integer snap with hysteresis (e.g. 30->60 = 2x, 25->50 = 2x, 30->90 = 3x,
    // 30->120 = 4x, 25->100 = 4x, 50->100 = 2x, 60->120 = 2x): emit exact uniform timestamps
    // with zero phase drift, and avoid dropping/bursting frames on minor EMA wobble.
    const uint32_t maxMultiplier = maxGenerated + 1u;
    if (m_snappedMultiplier >= 2u && m_snappedMultiplier <= maxMultiplier) {
        const double locked = static_cast<double>(m_snappedMultiplier);
        if (std::abs(desiredRatio - locked) <= kIntegerSnapExitTolerance * locked) {
            m_phaseInitialized = false;
            m_phaseSec = 0.0;
            FillUniformPlan(plan, m_snappedMultiplier - 1u);
            return plan;
        }
        m_snappedMultiplier = 0;
    }

    const double nearestInt = std::round(desiredRatio);
    if (nearestInt >= 2.0 && nearestInt <= static_cast<double>(maxMultiplier)
        && std::abs(desiredRatio - nearestInt) <= kIntegerSnapEnterTolerance * nearestInt) {
        m_snappedMultiplier = static_cast<uint32_t>(nearestInt);
        m_phaseInitialized = false;
        m_phaseSec = 0.0;
        FillUniformPlan(plan, m_snappedMultiplier - 1u);
        return plan;
    }

    // Fractional adaptive credit accumulator:
    // Every real frame contributes 1 real output + (targetHz / sourceFps - 1) generated-frame credit.
    // Midpoint seeding (0.5) prevents an immediate count=0 drop on the first fractional frame.
    (void)rawIntervalSec;
    const double credit = std::max(0.0, desiredRatio - 1.0);
    if (!m_phaseInitialized) {
        m_phaseSec = 0.5;
        m_phaseInitialized = true;
    }
    m_phaseSec += credit;

    uint32_t count = static_cast<uint32_t>(std::floor(m_phaseSec + 1e-6));
    if (count > maxGenerated) {
        count = maxGenerated;
        // Do not bank unbounded credit when capped by maxGenerated.
        m_phaseSec = 0.0;
    } else {
        m_phaseSec = std::max(0.0, m_phaseSec - static_cast<double>(count));
    }

    if (count > 0u)
        FillUniformPlan(plan, count);
    return plan;
}
