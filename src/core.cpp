#include "core.hpp"

namespace elder {
namespace {
constexpr uint32_t kMorning = 7 * 3600;
constexpr uint32_t kMorningCheck = 10 * 3600;
constexpr uint32_t kNight = 22 * 3600;
constexpr uint32_t kSummary = 20 * 3600 + 30 * 60;
constexpr uint32_t kMotionDedupMs = 120000;
constexpr uint32_t kReminderDelayMs = 30 * 60000;
constexpr uint32_t kReminderLatestMs = 35 * 60000;
constexpr uint32_t kObservationGapMs = 5000;
constexpr uint32_t kTempContinuityMs = 120000;
constexpr uint32_t kTempRunMs = 3600000;
constexpr uint32_t kDialMs = 25000;
// One round shares this total undispatched budget. AT+CMGS may own the modem
// for 125 s after Ctrl-Z; allow its recovery guard and a small startup margin.
constexpr uint32_t kManualQueueBudgetMs = 135000;
constexpr uint32_t kVerifyMs = 3000;
constexpr uint32_t kAnswerMs = 12000;
constexpr uint32_t kAutoConnectedMs = 30000;

bool validWall(const LocalTime& wall) {
    return wall.valid && wall.day && wall.seconds < kSecondsPerDay;
}

uint64_t stamp(const LocalTime& wall) {
    return static_cast<uint64_t>(wall.day) * kSecondsPerDay + wall.seconds;
}

bool isLocalMonitor(ActionKind kind) {
    return kind == ActionKind::DailySummarySms || kind == ActionKind::InactivitySms ||
           kind == ActionKind::TemperatureSms || kind == ActionKind::DialMutedReminder;
}

uint8_t priority(ActionKind kind) {
    if (kind == ActionKind::Hangup) return 0;
    if (kind == ActionKind::DialManual || kind == ActionKind::VerifyIncoming ||
        kind == ActionKind::AnswerIncoming) return 1;
    if (kind == ActionKind::MissedCallSms) return 2;
    if (kind == ActionKind::InactivitySms) return 3;
    if (kind == ActionKind::DialMutedReminder) return 4;
    return 5;
}

TemperatureDirection direction(int16_t tenths) {
    if (tenths < 80) return TemperatureDirection::Low;
    if (tenths > 320) return TemperatureDirection::High;
    return TemperatureDirection::Normal;
}
}  // namespace

Core::Core(Config config, Persistent persistent)
    : config_(config), persistent_(persistent) {
    config_.contacts &= 7;
}

bool Core::contactValid(uint8_t slot) const {
    return slot < 3 && (config_.contacts & (1U << slot)) != 0;
}

uint8_t Core::firstContact() const {
    for (uint8_t i = 0; i < 3; ++i) {
        if (contactValid(i)) return i;
    }
    return kNoContact;
}

uint32_t Core::token() {
    const uint32_t result = nextToken_++;
    if (nextToken_ == 0x80000000UL) nextToken_ = 1;
    return result;
}

Action Core::makeAction(ActionKind kind, uint8_t slot, uint32_t actionToken) const {
    Action result = {};
    result.kind = kind;
    result.slot = slot;
    result.token = actionToken;
    result.wall = wall_;
    result.privacyGeneration = generation_;
    return result;
}

void Core::prune() {
    uint8_t out = 0;
    for (uint8_t i = 0; i < queueSize_; ++i) {
        if (actionPermitted(queue_[i])) queue_[out++] = queue_[i];
    }
    queueSize_ = out;
}

bool Core::enqueue(const Action& action) {
    prune();
    if (queueSize_ == kQueueCapacity) {
        uint8_t worst = 0;
        for (uint8_t i = 1; i < queueSize_; ++i) {
            if (priority(queue_[i].kind) >= priority(queue_[worst].kind)) worst = i;
        }
        if (priority(action.kind) >= priority(queue_[worst].kind)) return false;
        for (uint8_t i = worst + 1; i < queueSize_; ++i) queue_[i - 1] = queue_[i];
        --queueSize_;
    }
    queue_[queueSize_++] = action;
    return true;
}

bool Core::pop(Action& action) {
    prune();
    if (queueSize_ == 0) return false;
    uint8_t best = 0;
    for (uint8_t i = 1; i < queueSize_; ++i) {
        if (priority(queue_[i].kind) < priority(queue_[best].kind)) best = i;
    }
    action = queue_[best];
    for (uint8_t i = best + 1; i < queueSize_; ++i) queue_[i - 1] = queue_[i];
    --queueSize_;
    return true;
}

bool Core::actionPermitted(const Action& action) const {
    if (isLocalMonitor(action.kind) &&
        (!privacy_ || action.privacyGeneration != generation_ ||
         !validWall(wall_) || !validWall(action.wall) || wall_.day != action.wall.day)) {
        return false;
    }
    if (action.kind != ActionKind::Hangup && !contactValid(action.slot)) return false;
    switch (action.kind) {
        case ActionKind::DialManual:
            return state_ == CallState::ManualDial && callToken_ == action.token &&
                   callSlot_ == action.slot;
        case ActionKind::VerifyIncoming:
            return state_ == CallState::Verifying && incomingToken_ == action.token &&
                   incomingSlot_ == action.slot;
        case ActionKind::AnswerIncoming:
            return state_ == CallState::Answering && callToken_ == action.token &&
                   incomingToken_ == action.token && incomingSlot_ == action.slot;
        case ActionKind::Hangup:
            return state_ == CallState::Ending && callToken_ == action.token;
        case ActionKind::MissedCallSms:
            return true;
        case ActionKind::DailySummarySms:
            return wall_.seconds >= kSummary && wall_.seconds < kSummary + 300;
        case ActionKind::InactivitySms:
            return observing_ && daylight() && inactivityPendingDay_ == wall_.day;
        case ActionKind::TemperatureSms:
            return tempValid_ && tempRun_ && action.token == tempAlertToken_ &&
                   temperatureDirection_ == action.temperatureDirection;
        case ActionKind::DialMutedReminder:
            return state_ == CallState::AutoDial && callToken_ == action.token &&
                   callSlot_ == action.slot && autoVerified_ && observing_ && daylight();
    }
    return false;
}

void Core::actionStarted(Action& action, uint32_t nowMs) {
    if (action.started || !actionPermitted(action)) return;
    action.started = true;
    switch (action.kind) {
        case ActionKind::DialManual:
            if (!callStarted_) {
                consumeRoundQueueTime(nowMs);
                callStarted_ = true;
                stateSince_ = nowMs;
            }
            break;
        case ActionKind::DialMutedReminder:
            if (!callStarted_) stateSince_ = nowMs;
            callStarted_ = true;
            break;
        case ActionKind::AnswerIncoming:
            callStarted_ = true;
            break;
        case ActionKind::Hangup:
            stateSince_ = nowMs;
            break;
        default:
            break;
    }
}

void Core::state(CallState next, uint32_t nowMs) {
    state_ = next;
    stateSince_ = nowMs;
}

bool Core::callBusy() const { return state_ != CallState::Idle; }
bool Core::ringing() const { return state_ == CallState::Incoming || state_ == CallState::Verifying; }

void Core::capturePress(uint32_t nowMs) {
    roundStarted_ = wall_;
    if (!validWall(wall_) || static_cast<uint32_t>(nowMs - wallTick_) > 2000) {
        roundStarted_ = LocalTime{};
    }
}

void Core::startRound(uint32_t nowMs) {
    roundQueueRemaining_ = kManualQueueBudgetMs;
    remainingContacts_ = config_.contacts;
    if (remainingContacts_) nextContact(nowMs);
}

void Core::consumeRoundQueueTime(uint32_t nowMs) {
    const uint32_t elapsed = nowMs - stateSince_;
    roundQueueRemaining_ = elapsed < roundQueueRemaining_ ? roundQueueRemaining_ - elapsed : 0;
}

void Core::nextContact(uint32_t nowMs) {
    if (remainingContacts_ && !roundQueueRemaining_) {
        // We could not attempt every configured contact; don't claim they missed a call.
        remainingContacts_ = 0;
        idle(nowMs);
        return;
    }
    for (uint8_t i = 0; i < 3; ++i) {
        if (remainingContacts_ & (1U << i)) {
            remainingContacts_ = static_cast<uint8_t>(remainingContacts_ & ~(1U << i));
            callStarted_ = false;
            callToken_ = token();
            callSlot_ = i;
            state(CallState::ManualDial, nowMs);
            enqueue(makeAction(ActionKind::DialManual, i, callToken_));
            return;
        }
    }
    idle(nowMs);
    const uint32_t eventToken = token();
    for (uint8_t i = 0; i < 3; ++i) {
        if (!contactValid(i)) continue;
        Action sms = makeAction(ActionKind::MissedCallSms, i, eventToken);
        sms.wall = roundStarted_;
        enqueue(sms);
    }
}

void Core::requestEnd(EndReason reason, uint32_t nowMs) {
    if (state_ == CallState::Ending) {
        // A second press cancels the rest of the round, never its hangup.
        if (endReason_ == EndReason::ContinueRound || reason == EndReason::Stop) endReason_ = reason;
        return;
    }
    endReason_ = reason;
    if (!callStarted_) {
        completeEnd(nowMs);
        return;
    }
    endingAutomatic_ = state_ == CallState::AutoDial || state_ == CallState::AutoActive;
    state(CallState::Ending, nowMs);
    endingRetry_ = false;
    enqueue(makeAction(ActionKind::Hangup, callSlot_, callToken_));
}

void Core::completeEnd(uint32_t nowMs) {
    const EndReason reason = endReason_;
    if (incomingToken_) terminalIncomingToken_ = incomingToken_;
    idle(nowMs);
    if (reason == EndReason::ContinueRound) nextContact(nowMs);
    if (reason == EndReason::StartManual) startRound(nowMs);
}

void Core::idle(uint32_t nowMs) {
    callStarted_ = false;
    callToken_ = 0;
    callSlot_ = kNoContact;
    incomingToken_ = 0;
    incomingSlot_ = kNoContact;
    state(CallState::Idle, nowMs);
}

void Core::button(uint32_t nowMs) {
    switch (state_) {
        case CallState::Idle:
            capturePress(nowMs);
            startRound(nowMs);
            break;
        case CallState::Incoming:
            state(CallState::Verifying, nowMs);
            enqueue(makeAction(ActionKind::VerifyIncoming, incomingSlot_, incomingToken_));
            break;
        case CallState::Verifying:
            state(CallState::Incoming, nowMs);
            break;
        case CallState::AutoDial:
        case CallState::AutoActive:
            capturePress(nowMs);
            requestEnd(EndReason::StartManual, nowMs);
            break;
        case CallState::Ending:
            if (endingAutomatic_ && endReason_ == EndReason::Stop) {
                capturePress(nowMs);
                endReason_ = EndReason::StartManual;
                break;
            }
            // A second press cancels the requested manual round.
            remainingContacts_ = 0;
            requestEnd(EndReason::Stop, nowMs);
            break;
        case CallState::ManualDial:
        case CallState::ManualActive:
        case CallState::Answering:
            remainingContacts_ = 0;
            requestEnd(EndReason::Stop, nowMs);
            break;
    }
}

void Core::incoming(uint32_t callToken, uint8_t slot, uint32_t nowMs) {
    if (state_ != CallState::Idle && state_ != CallState::Incoming &&
        state_ != CallState::Verifying &&
        !(state_ == CallState::Answering && !callStarted_)) return;
    if (callToken && callToken == terminalIncomingToken_) return;
    if (!callToken || !contactValid(slot)) {
        if (!callToken && incomingToken_) terminalIncomingToken_ = incomingToken_;
        if (state_ != CallState::Idle) idle(nowMs);
        return;
    }
    if (incomingToken_ == callToken && incomingSlot_ == slot) return;
    if (incomingToken_ && incomingToken_ != callToken) terminalIncomingToken_ = incomingToken_;
    incomingToken_ = callToken;
    incomingSlot_ = slot;
    callToken_ = 0;
    callSlot_ = kNoContact;
    callStarted_ = false;
    state(CallState::Incoming, nowMs);
}

void Core::confirmIncoming(uint32_t callToken, uint8_t slot, uint32_t nowMs) {
    if (state_ != CallState::Verifying || incomingToken_ != callToken || incomingSlot_ != slot ||
        !contactValid(slot) || static_cast<uint32_t>(nowMs - stateSince_) >= kVerifyMs) return;
    callToken_ = callToken;
    callSlot_ = slot;
    state(CallState::Answering, nowMs);
    enqueue(makeAction(ActionKind::AnswerIncoming, slot, callToken));
}

void Core::callFeedback(uint32_t callToken, CallFeedback feedback, uint32_t nowMs) {
    if (!callToken || callToken != callToken_) return;
    if (feedback == CallFeedback::Unconfirmed) {
        remainingContacts_ = 0;
        roundQueueRemaining_ = 0;
        endReason_ = EndReason::Stop;
        if (incomingToken_) terminalIncomingToken_ = incomingToken_;
        idle(nowMs); // no fallback SMS, next contact, or deferred manual request
        return;
    }
    if (feedback == CallFeedback::Active) {
        if (!callStarted_) return;
        if (state_ == CallState::ManualDial || state_ == CallState::Answering) {
            remainingContacts_ = 0;
            state(CallState::ManualActive, nowMs);
        } else if (state_ == CallState::AutoDial) {
            state(CallState::AutoActive, nowMs);
        }
        return;
    }
    if (state_ == CallState::Ending) {
        completeEnd(nowMs);
    } else if (state_ == CallState::ManualDial) {
        if (!callStarted_) {
            if (feedback != CallFeedback::Failed) return;
            if (nowMs - stateSince_ >= roundQueueRemaining_) {
                remainingContacts_ = 0;
                requestEnd(EndReason::Stop, nowMs);
                return;
            }
            consumeRoundQueueTime(nowMs);
        }
        endReason_ = EndReason::ContinueRound;
        completeEnd(nowMs);
    } else if (state_ == CallState::ManualActive || state_ == CallState::AutoDial ||
               state_ == CallState::AutoActive || state_ == CallState::Answering) {
        endReason_ = EndReason::Stop;
        completeEnd(nowMs);
    }
}

void Core::handleCallTimer(uint32_t nowMs) {
    const uint32_t elapsed = nowMs - stateSince_;
    switch (state_) {
        case CallState::ManualDial:
            if (callStarted_) {
                if (elapsed >= kDialMs) requestEnd(EndReason::ContinueRound, nowMs);
            } else if (elapsed >= roundQueueRemaining_) {
                remainingContacts_ = 0;
                requestEnd(EndReason::Stop, nowMs);
            }
            break;
        case CallState::Verifying:
            if (elapsed >= kVerifyMs) state(CallState::Incoming, nowMs);
            break;
        case CallState::Answering:
            if (elapsed >= kAnswerMs) requestEnd(EndReason::Stop, nowMs);
            break;
        case CallState::AutoDial:
            if (elapsed >= kDialMs) requestEnd(EndReason::Stop, nowMs);
            break;
        case CallState::AutoActive:
            if (elapsed >= kAutoConnectedMs) requestEnd(EndReason::Stop, nowMs);
            break;
        case CallState::Ending:
            if (elapsed >= 8000 && !endingRetry_) {
                endingRetry_ = true;
                // Driver must still prove call ended or recover modem; never bluff a new call.
                bool hangupQueued = false;
                for (uint8_t i = 0; i < queueSize_; ++i) {
                    if (queue_[i].kind == ActionKind::Hangup) hangupQueued = true;
                }
                if (!hangupQueued) enqueue(makeAction(ActionKind::Hangup, callSlot_, callToken_));
            }
            break;
        default:
            break;
    }
}

void Core::cancelFollowup(uint32_t nowMs) {
    inactivityFirstSmsToken_ = 0;
    inactivityPendingDay_ = 0;
    inactivityAccepted_ = false;
    if (state_ == CallState::AutoDial || state_ == CallState::AutoActive) {
        requestEnd(EndReason::Stop, nowMs);
    }
}

void Core::resetObservation(uint32_t nowMs) {
    observing_ = false;
    observationWall_ = LocalTime{};
    latestMotionWall_ = LocalTime{};
    cancelFollowup(nowMs);
}

void Core::resetTemperature() {
    tempAlertToken_ = 0;
    tempValid_ = false;
    tempRun_ = false;
    temperatureDirection_ = TemperatureDirection::Normal;
}

void Core::setPrivacy(bool enabled, uint32_t nowMs) {
    if (privacy_ == enabled) return;
    privacy_ = enabled;
    pirReady_ = false;
    if (++generation_ == 0) generation_ = 1;
    resetObservation(nowMs);
    resetTemperature();
    prune();
}

void Core::setPirReady(bool ready, uint32_t nowMs) {
    const bool nextReady = privacy_ && ready;
    if (pirReady_ == nextReady) return;
    pirReady_ = nextReady;
    if (!pirReady_) resetObservation(nowMs);
    else refreshObservation(nowMs);
}

void Core::refreshObservation(uint32_t nowMs) {
    if (privacy_ && pirReady_ && validWall(wall_) && static_cast<uint32_t>(nowMs - wallTick_) <= 2000) {
        if (!observing_) {
            observing_ = true;
            observationAt_ = nowMs;
            observationWall_ = wall_;
            latestMotionWall_ = LocalTime{};
            lastMotionAt_ = 0;
        }
        observed_ = true;
    }
}

void Core::motion(uint32_t nowMs) {
    if (!privacy_ || !pirReady_) return;
    // Even if wall time stopped functioning, a known motion cancels the pending automatic call.
    cancelFollowup(nowMs);
    if (!observing_ || !validWall(wall_) || static_cast<uint32_t>(nowMs - wallTick_) > 2000) return;
    lastMotionAt_ = nowMs;
    latestMotionWall_ = wall_;
    hasLastMotion_ = true;
    lastMotionSeconds_ = wall_.seconds;
    if (!hasCountAt_ || static_cast<uint32_t>(nowMs - lastCountAt_) >= kMotionDedupMs) {
        if (motionCount_ != 65535) ++motionCount_;
        lastCountAt_ = nowMs;
        hasCountAt_ = true;
    }
}

void Core::sampleTemperature(int16_t tenthsC, bool valid, uint32_t nowMs) {
    if (!privacy_ || !config_.temperatureCalibrated || !valid || tenthsC < -450 || tenthsC > 1000) {
        resetTemperature();
        return;
    }
    const TemperatureDirection next = direction(tenthsC);
    if (next == TemperatureDirection::Normal) {
        tempAlertToken_ = 0;
        tempRun_ = false;
    } else if (!tempRun_ || next != temperatureDirection_ ||
               static_cast<uint32_t>(nowMs - tempAt_) > kTempContinuityMs) {
        tempAlertToken_ = 0;
        tempRun_ = true;
        tempRunAt_ = nowMs;
    }
    tempValid_ = true;
    temperatureTenths_ = tenthsC;
    temperatureDirection_ = next;
    tempAt_ = nowMs;
}

void Core::setAutoCallVerified(bool verified) {
    if (autoVerified_ == verified) return;
    autoVerified_ = verified;
    if (!verified) {
        inactivityAccepted_ = false;
        inactivityFirstSmsToken_ = 0;
        if (state_ == CallState::AutoDial || state_ == CallState::AutoActive) {
            requestEnd(EndReason::Stop, lastTick_);
        }
    }
}

void Core::smsResult(uint32_t actionToken, bool accepted, uint32_t nowMs) {
    if (!actionToken || actionToken != inactivityFirstSmsToken_ || !privacy_ || !daylight() ||
        !inactivityPendingDay_ || wall_.day != inactivityPendingDay_ || !observing_) return;
    inactivityFirstSmsToken_ = 0;
    if (accepted && config_.autoCallAuthorized && autoVerified_) {
        inactivityAccepted_ = true;
        inactivitySmsAt_ = nowMs;
    }
}

bool Core::daylight() const {
    return validWall(wall_) && wall_.seconds >= kMorning && wall_.seconds < kNight;
}

bool Core::summarizeNow() const {
    return validWall(wall_) && wall_.seconds >= kSummary && wall_.seconds < kSummary + 60;
}

bool Core::absenceDetected(uint32_t nowMs) const {
    if (!daylight() || !observing_) return false;
    LocalTime start = LocalTime{wall_.day, kMorning, true};
    if (stamp(observationWall_) > stamp(start)) start = observationWall_;
    if (validWall(latestMotionWall_) && stamp(latestMotionWall_) > stamp(start)) start = latestMotionWall_;

    const bool morningEmpty = wall_.seconds >= kMorningCheck &&
                              stamp(observationWall_) <= stamp(LocalTime{wall_.day, kMorning, true}) &&
                              (!validWall(latestMotionWall_) ||
                               stamp(latestMotionWall_) < stamp(LocalTime{wall_.day, kMorning, true}));
    if (morningEmpty) return true;
    // Both independently maintained clocks must support the six-hour claim.
    if (static_cast<uint32_t>(nowMs - observationAt_) < 6U * 3600000U) return false;
    if (validWall(latestMotionWall_) && static_cast<uint32_t>(nowMs - lastMotionAt_) < 6U * 3600000U) {
        return false;
    }
    return stamp(wall_) >= stamp(start) + 6U * 3600U;
}

void Core::schedule(uint32_t nowMs) {
    const uint8_t first = firstContact();
    if (!privacy_ || first == kNoContact || !validWall(wall_)) return;

    if (config_.dailySummary && summarizeNow() && wall_.day > persistent_.summaryDay) {
        const bool complete = observing_ && stamp(observationWall_) <=
                               stamp(LocalTime{wall_.day, 0, true});
        Action action = makeAction(ActionKind::DailySummarySms, first, token());
        action.coverage = complete ? Coverage::Complete : observed_ ? Coverage::Partial : Coverage::None;
        action.motionCount = motionCount_;
        action.hasLastMotion = hasLastMotion_;
        action.lastMotionSeconds = lastMotionSeconds_;
        action.temperatureValid = tempValid_;
        action.temperatureTenths = temperatureTenths_;
        if (enqueue(action)) persistent_.summaryDay = wall_.day;
    }

    if (config_.inactivity && wall_.day > persistent_.inactivityDay && absenceDetected(nowMs)) {
        inactivityPendingDay_ = wall_.day;
        uint8_t recipients = 0;
        for (uint8_t i = 0; i < 3 && recipients < 2; ++i) {
            if (!contactValid(i)) continue;
            Action action = makeAction(ActionKind::InactivitySms, i, token());
            if (enqueue(action)) {
                if (i == first) inactivityFirstSmsToken_ = action.token;
                ++recipients;
            }
        }
        if (recipients) persistent_.inactivityDay = wall_.day;
        else inactivityPendingDay_ = 0;
    }

    const uint32_t sinceSms = nowMs - inactivitySmsAt_;
    if (inactivityAccepted_ && sinceSms >= kReminderLatestMs) inactivityAccepted_ = false;
    if (inactivityPendingDay_ == wall_.day && inactivityAccepted_ &&
        sinceSms >= kReminderDelayMs &&
        config_.autoCallAuthorized && autoVerified_ && state_ == CallState::Idle && absenceDetected(nowMs)) {
        // Clear only follow-up scheduling, not a second recipient's still-pending valid SMS.
        inactivityAccepted_ = false;
        callToken_ = token();
        callSlot_ = first;
        callStarted_ = false;
        state(CallState::AutoDial, nowMs);
        if (!enqueue(makeAction(ActionKind::DialMutedReminder, first, callToken_))) idle(nowMs);
    }

    if (config_.temperatureCalibrated && tempValid_ && tempRun_ &&
        static_cast<uint32_t>(nowMs - tempRunAt_) >= kTempRunMs &&
        wall_.day > persistent_.temperatureDay) {
        Action action = makeAction(ActionKind::TemperatureSms, first, token());
        action.temperatureValid = true;
        action.temperatureTenths = temperatureTenths_;
        action.temperatureDirection = temperatureDirection_;
        if (enqueue(action)) {
            tempAlertToken_ = action.token;
            persistent_.temperatureDay = wall_.day;
        }
    }
}

void Core::tick(uint32_t nowMs, LocalTime wall, bool scheduleImmediately) {
    lastTick_ = nowMs;
    const bool oldValid = validWall(wall_);
    const bool newValid = validWall(wall);
    const bool observationGap = oldValid && nowMs - wallTick_ > kObservationGapMs;
    bool jump = false;
    if (oldValid && newValid) {
        const uint64_t previous = stamp(wall_);
        const uint64_t current = stamp(wall);
        const uint64_t elapsed = static_cast<uint32_t>(nowMs - wallTick_) / 1000;
        jump = current < previous || current > previous + elapsed + 2 ||
               previous + elapsed > current + 2;
    }
    if ((oldValid && !newValid) || jump || observationGap) {
        if (++generation_ == 0) generation_ = 1;
        resetObservation(nowMs);
        resetTemperature();
    }
    if (jump) {
        // Observations taken against a corrected clock cannot be assigned to a day.
        countDay_ = 0;
    }
    // A discontinuous but syntactically-valid RTC reading is ineligible for scheduling
    // on this tick. A following valid sample establishes a fresh observation baseline.
    wall_ = jump ? LocalTime{} : wall;
    wallTick_ = nowMs;
    if (validWall(wall_) && wall_.day != countDay_) {
        countDay_ = wall_.day;
        motionCount_ = 0;
        hasLastMotion_ = false;
        hasCountAt_ = false;
        lastMotionSeconds_ = 0;
        observed_ = false;
        cancelFollowup(nowMs);
    }
    if (tempValid_ && static_cast<uint32_t>(nowMs - tempAt_) > kTempContinuityMs) resetTemperature();
    if (!daylight() && inactivityPendingDay_) cancelFollowup(nowMs);
    refreshObservation(nowMs);
    handleCallTimer(nowMs);
    if (scheduleImmediately) finishTick();
}

void Core::finishTick() {
    schedule(lastTick_);
}

}  // namespace elder
