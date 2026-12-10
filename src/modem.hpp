#ifndef ELDER_BOX_MODEM_HPP
#define ELDER_BOX_MODEM_HPP

#include <stddef.h>
#include <stdint.h>

namespace elder {

struct ModemOutput {
    virtual ~ModemOutput() {}
    // Nonblocking; 0 means retry on a later tick. Return bytes accepted.
    virtual size_t write(const uint8_t* bytes, size_t count) = 0;
};

enum class ModemCommand : uint8_t {
    None, Initialize, Health, Registration, Dial, Answer, Hangup, QueryCalls,
    ReadSms, DeleteSms, SendSms, PlayTts, StopTts, PlayFarEndTts, StopFarEndTts,
    ListSms, SetTtsVolume, QueryClock, RingTone
};

enum class ModemEventKind : uint8_t {
    Ready, Registration, Ring, IncomingNumber, Call, CallEnded, SmsStored,
    SmsRead, TtsEnded, FarEndTtsEnded, CommandResult, Unresponsive, ProtocolFault,
    SmsListed, RecoveryEligible, Clock
};

enum ModemResult : int {
    ModemError = -1,
    ModemTimeout = -2,        // Timeout before the SMS Ctrl-Z has been accepted by UART.
    ModemBadResponse = -3,
    ModemDeliveryUnknown = -4, // Ctrl-Z sent; never automatically resend this message.
    ModemCancelled = -5
};

struct ModemEvent {
    ModemEventKind kind;
    ModemCommand command;
    bool ok;
    int value;       // Command result / CMGS reference, registration or storage index.
    int callIndex;   // CLCC call identifier.
    int direction;   // CLCC: 0 outgoing, 1 incoming.
    int status;      // CLCC state; SMS-list status (0 unread, 1 read).
    char number[32];
    char pdu[401];   // Raw SMS PDU including SMSC octet, terminated on success.
};

class Modem {
public:
    explicit Modem(ModemOutput& output);
    void begin(uint32_t now);
    void tick(uint32_t now);
    void feed(uint8_t byte, uint32_t now);
    bool pop(ModemEvent& event);

    bool ready() const { return started_ && ready_ && !overflow_; }
    bool registered() const { return ready() && registered_; }
    bool busy() const { return !ready() || command_ != ModemCommand::None; }
    // Parser is between lines; the caller must separately check the transport RX buffer.
    bool rxAtBoundary() const { return started_ && lineLength_ == 0 && !droppingLine_; }
    // True while local playback may still be active, including unconfirmed stop
    // or an unavailable modem. This is not a substitute for hardware isolation.
    bool localAudioInProgress() const {
        return !ready() || localPlaying_ || command_ == ModemCommand::PlayTts ||
               command_ == ModemCommand::StopTts || ttsRecoveryStop_ == ModemCommand::StopTts;
    }

    bool dial(const char* number, uint32_t now);
    bool answer(uint32_t now);
    bool hangup(uint32_t now);
    bool queryCalls(uint32_t now);
    bool readSms(int index, uint32_t now);
    bool deleteSms(int index, uint32_t now);
    // Reconciles both unread and previously read inbound ME entries after reboot.
    // SmsListed records are provisional until the ListSms CommandResult succeeds.
    bool listUnreadSms(uint32_t now);
    bool sendSms(const char* pduHex, size_t tpduBytes, uint32_t now);
    // True only when the in-flight submission is inhibited BEFORE Ctrl-Z.
    bool abortSms(uint32_t now);

    bool playTts(const char* ucs2Hex, uint32_t now);
    bool stopTts(uint32_t now);
    // Caller is responsible for independently verified physical microphone isolation.
    bool playFarEndTts(const char* ucs2Hex, uint32_t now);
    bool stopFarEndTts(uint32_t now);
    bool setTtsVolume(int rawGain, uint32_t now);
    bool queryClock(uint32_t now);
    bool ringTone(bool on, uint32_t now);

private:
    enum class SmsStage : uint8_t { None, Prompt, Payload, Submit, AbortWait, AbortWrite, AbortResult };
    static const uint8_t EventCapacity = 16;
    static const size_t LineCapacity = 600;
    static const size_t TxCapacity = 580;

    ModemOutput& output_;
    ModemCommand command_, ttsRecoveryStop_;
    bool started_, ready_, registered_, overflow_, droppingLine_, badResponse_;
    bool sawProof_, resetAfterTx_, bareAtResponded_, urcRouteWriteTried_;
    bool localPlaying_, farPlaying_, ttsGuard_;
    uint8_t initStep_, head_, tail_, queued_, consecutiveSilentProbes_;
    uint32_t deadline_, actionTimeout_, nextInit_, nextHealth_, nextRegistration_, ttsGuardUntil_, ttsDeadline_;
    char line_[LineCapacity];
    size_t lineLength_;
    char tx_[TxCapacity];
    size_t txLength_, txOffset_;
    ModemEvent events_[EventCapacity];
    SmsStage smsStage_;
    int smsIndex_, smsLength_, smsStatus_, proofValue_, earlyTts_;
    char smsPdu_[sizeof(ModemEvent::pdu)];
    char storedPdu_[sizeof(ModemEvent::pdu)];

    static bool expired(uint32_t now, uint32_t deadline);
    bool start(ModemCommand command, const char* at, uint32_t now, uint32_t timeout);
    void queueTx(const char* bytes, size_t count);
    bool push(const ModemEvent& event);
    void emit(ModemEventKind kind, ModemCommand command, bool ok, int value);
    void onLine(uint32_t now);
    void onPrompt(uint32_t now);
    void finish(bool success, int value, uint32_t now);
    void invalidate(uint32_t now);
    void clearCommandInput(uint32_t now);
    void handleRegistration(char* payload);
    void handleTts(ModemCommand playCommand, bool farEnd, int state);
    bool play(const char* text, bool farEnd, uint32_t now);
};

} // namespace elder
#endif
