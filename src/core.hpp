#ifndef ELDER_BOX_CORE_HPP
#define ELDER_BOX_CORE_HPP

#include <stdint.h>

namespace elder {

constexpr uint8_t kNoContact = 255;
constexpr uint32_t kSecondsPerDay = 86400;

// Sequential local calendar day (nonzero), plus seconds since local midnight.
struct LocalTime {
    uint32_t day;
    uint32_t seconds;
    bool valid;
};

struct Config {
    uint8_t contacts = 0;  // bits 0..2
    bool dailySummary = true;
    bool inactivity = true;
    bool autoCallAuthorized = false;
    bool temperatureCalibrated = false;
};

// Store in durable media before carrying out reservation-backed actions.
// Day zero means never reserved.
struct Persistent {
    uint32_t summaryDay = 0;
    uint32_t inactivityDay = 0;
    uint32_t temperatureDay = 0;
};

enum class ActionKind : uint8_t {
    DialManual,
    VerifyIncoming,
    AnswerIncoming,
    Hangup,
    MissedCallSms,
    DailySummarySms,
    InactivitySms,
    TemperatureSms,
    DialMutedReminder
};

enum class Coverage : uint8_t { None, Partial, Complete };
enum class TemperatureDirection : uint8_t { Normal, Low, High };
// Failed/Ended are definitive: there is no call left to answer or hang up.
// Before a DialManual action starts, only Failed can mark a definitive local failure
// (e.g. the modem has no registration); an undispatched queue timeout is not a failure.
// Unconfirmed drops the current request without claiming a call ended. The
// adapter must keep future call actions gated until it has verified idle.
enum class CallFeedback : uint8_t { Active, Failed, Ended, Unconfirmed };

struct Action {
    ActionKind kind;
    uint32_t token;
    uint8_t slot;
    LocalTime wall;
    Coverage coverage;
    uint16_t motionCount;
    uint32_t lastMotionSeconds;
    bool hasLastMotion;
    int16_t temperatureTenths;
    bool temperatureValid;
    TemperatureDirection temperatureDirection;
    uint32_t privacyGeneration;
    bool started;
};

class Core {
public:
    explicit Core(Config config = Config(), Persistent persistent = Persistent());
    // For adapters reading sensors in this loop, set scheduleImmediately=false,
    // report the inputs, then call finishTick() before exposing or sending actions.
    void tick(uint32_t nowMs, LocalTime wall, bool scheduleImmediately = true);
    void finishTick();
    void setPrivacy(bool enabled, uint32_t nowMs);
    void setPirReady(bool ready, uint32_t nowMs);
    void motion(uint32_t nowMs);
    void sampleTemperature(int16_t tenthsC, bool valid, uint32_t nowMs);
    void button(uint32_t nowMs);
    // Same high-bit token for a single incoming modem call; do not reuse tokens.
    // Core-created outgoing tokens never use the high bit.
    // token == 0 means no inbound call. kNoContact means unverified or unrecognized.
    void incoming(uint32_t callToken, uint8_t slot, uint32_t nowMs);
    void confirmIncoming(uint32_t token, uint8_t slot, uint32_t nowMs);
    void callFeedback(uint32_t token, CallFeedback feedback, uint32_t nowMs);
    void setAutoCallVerified(bool verified);
    void smsResult(uint32_t actionToken, bool accepted, uint32_t nowMs);
    bool pop(Action& action);
    bool actionPermitted(const Action& action) const;
    // Mark only after the driver takes responsibility for an action.
    // If not marked, an invalidated but still pending dial/answer cannot have reached the modem.
    void actionStarted(Action& action, uint32_t nowMs);
    const Persistent& persistent() const { return persistent_; }
    bool callBusy() const;
    bool ringing() const;
    bool monitoring() const { return privacy_; }

private:
    enum class CallState : uint8_t {
        Idle, Incoming, Verifying, Answering, ManualDial, ManualActive,
        AutoDial, AutoActive, Ending
    };
    enum class EndReason : uint8_t { Stop, ContinueRound, StartManual };
    static constexpr uint8_t kQueueCapacity = 12;
    Config config_;
    Persistent persistent_;
    Action queue_[kQueueCapacity] = {};
    uint8_t queueSize_ = 0;
    LocalTime wall_ = {};
    uint32_t wallTick_ = 0;
    uint32_t lastTick_ = 0;
    uint32_t nextToken_ = 1;
    uint32_t callToken_ = 0;
    uint32_t incomingToken_ = 0;
    uint32_t terminalIncomingToken_ = 0;
    uint32_t stateSince_ = 0;
    uint32_t roundQueueRemaining_ = 0;
    uint8_t incomingSlot_ = kNoContact;
    uint8_t callSlot_ = kNoContact;
    uint8_t remainingContacts_ = 0;
    LocalTime roundStarted_ = {};
    CallState state_ = CallState::Idle;
    EndReason endReason_ = EndReason::Stop;
    bool callStarted_ = false;
    bool endingRetry_ = false;
    bool endingAutomatic_ = false;
    bool privacy_ = false;
    bool pirReady_ = false;
    bool autoVerified_ = false;
    uint32_t generation_ = 1;
    uint32_t countDay_ = 0;
    uint16_t motionCount_ = 0;
    uint32_t lastMotionSeconds_ = 0;
    uint32_t lastCountAt_ = 0;
    bool hasLastMotion_ = false;
    bool hasCountAt_ = false;
    bool observed_ = false;
    bool observing_ = false;
    uint32_t observationAt_ = 0;
    uint32_t lastMotionAt_ = 0;
    LocalTime observationWall_ = {};
    LocalTime latestMotionWall_ = {};
    uint32_t inactivityFirstSmsToken_ = 0;
    uint32_t inactivityPendingDay_ = 0;
    uint32_t inactivitySmsAt_ = 0;
    bool inactivityAccepted_ = false;
    bool tempValid_ = false;
    bool tempRun_ = false;
    int16_t temperatureTenths_ = 0;
    uint32_t tempAt_ = 0;
    uint32_t tempRunAt_ = 0;
    uint32_t tempAlertToken_ = 0;
    TemperatureDirection temperatureDirection_ = TemperatureDirection::Normal;

    bool contactValid(uint8_t slot) const;
    uint8_t firstContact() const;
    uint32_t token();
    Action makeAction(ActionKind kind, uint8_t slot, uint32_t actionToken) const;
    bool enqueue(const Action& action);
    void prune();
    void state(CallState next, uint32_t nowMs);
    void handleCallTimer(uint32_t nowMs);
    void capturePress(uint32_t nowMs);
    void startRound(uint32_t nowMs);
    void nextContact(uint32_t nowMs);
    void consumeRoundQueueTime(uint32_t nowMs);
    void requestEnd(EndReason reason, uint32_t nowMs);
    void completeEnd(uint32_t nowMs);
    void idle(uint32_t nowMs);
    void resetObservation(uint32_t nowMs);
    void cancelFollowup(uint32_t nowMs);
    void resetTemperature();
    void refreshObservation(uint32_t nowMs);
    bool daylight() const;
    bool summarizeNow() const;
    bool absenceDetected(uint32_t nowMs) const;
    void schedule(uint32_t nowMs);
};

}  // namespace elder
#endif
