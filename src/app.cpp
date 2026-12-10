#include "board.hpp"
#include "core.hpp"
#include "family.hpp"
#include "modem.hpp"
#include "outbox.hpp"
#include <IWatchdog.h>
#include <new>
#include <stdlib.h>
#include <stdio.h>

namespace elder {
namespace {
constexpr uint32_t ButtonPin = USER_BTN, LampPin = LED_BUILTIN, BootPin = D6, PirPin = D9, ResetPin = D10;
constexpr uint32_t PrivacyPin = D11, MicDrivePin = D12, MicOffFeedbackPin = A1, RingerPin = LED_BLUE;
static inline bool buttonDown() { return digitalRead(ButtonPin) == HIGH; }
constexpr uint32_t ModemBaud = 115200;
constexpr uint32_t PirWarmupMs = 60000;
constexpr uint32_t VoiceCloseDeadlineMs = 18000;
constexpr uint32_t VoiceHangupRetryMs = 8000;
constexpr uint32_t VoiceQuarantinePollMs = 5000;
constexpr uint8_t MaxTrackedHangups = 2;
constexpr uint8_t NoSlot = 255;

struct Settings {
    char phones[3][17];
    uint32_t commissionedAt;
    int16_t tempOffset;
    bool temperatureOK, autoPermitted, resetTested, needsBootPulse, micVerified;
};
struct Recovery { uint32_t attempted[3]; };
struct LiveCall { int index, direction, status; uint8_t slot; };
enum class Poll : uint8_t { None, Boot, Incoming, Verify, Track, Closing };
enum class Audio : uint8_t { None, Family };
enum class BootClean : uint8_t { Hang, Verify, Done };

bool due(uint32_t now, uint32_t target) { return static_cast<int32_t>(now - target) >= 0; }
bool isQuiet(uint32_t utc) {
    if (!utc) return true;
    const auto s = (utc + Utc8) % SecondsPerDay;
    return s < 7u * 3600 || s >= 22u * 3600;
}
void hexText(const char16_t* in, char (&out)[245]) {
    static const char hex[] = "0123456789ABCDEF";
    size_t i = 0;
    for (; in[i] && i < 60; ++i)
        for (unsigned j = 0; j < 4; ++j)
            out[4*i+j] = hex[(in[i] >> (12-4*j)) & 15];
    out[i*4] = '\0';
}
struct Msg {
    char16_t out[61]{};
    uint8_t count = 0;
    void put(const char16_t* s) { for (; *s && count < 60; ++s) out[count++] = *s; out[count] = 0; }
    void num(unsigned number) {
        char buffer[12]{};
        snprintf(buffer, sizeof(buffer), "%u", number);
        for (const char* p = buffer; *p && count < 60; ++p) out[count++] = *p;
        out[count] = 0;
    }
    void time(uint32_t seconds) {
        const unsigned h = seconds / 3600, m = seconds / 60 % 60;
        if (h < 10) put(u"0");
        num(h); put(u":"); if (m < 10) put(u"0"); num(m);
    }
    void temperature(int t) {
        if (t < 0) { put(u"-"); t = -t; }
        num(static_cast<unsigned>(t) / 10);
        put(u"."); num(static_cast<unsigned>(t) % 10); put(u"℃");
    }
};
class Uart final : public ModemOutput {
public:
    explicit Uart(HardwareSerial& s) : serial_(s) {}
    void restrictSms(bool gate) { gateSms_ = gate; }
    size_t write(const uint8_t* bytes, size_t n) override {
        if (gateSms_ && digitalRead(PrivacyPin) != LOW)
            for (size_t i = 0; i < n; ++i) if (bytes[i] == 0x1A) return 0;
        const int free = serial_.availableForWrite();
        return free <= 0 ? 0 : serial_.write(bytes, n < static_cast<size_t>(free) ? n : static_cast<size_t>(free));
    }
private:
    HardwareSerial& serial_;
    bool gateSms_ = false;
};

class App final : public FamilyPort {
public:
    App() : serial_(PG9, PG14), wire_(Wire), fram_(wire_), rtc_(wire_), temp_(wire_), tap_(wire_),
            cfgJ_(fram_), coreJ_(fram_), familyJ_(fram_), outJ_(fram_), recoveryJ_(fram_),
            out_(outData_), family_(familyData_, *this), output_(serial_), modem_(output_) {}

    void begin() {
        digitalWrite(MicDrivePin, LOW); pinMode(MicDrivePin, OUTPUT);
        pinMode(MicOffFeedbackPin, INPUT_PULLUP);
        pinMode(ButtonPin, INPUT); pinMode(PrivacyPin, INPUT_PULLUP);
        pinMode(PirPin, INPUT_PULLDOWN); pinMode(LampPin, OUTPUT);
        digitalWrite(RingerPin, LOW); pinMode(RingerPin, OUTPUT);
        pinMode(BootPin, INPUT); pinMode(ResetPin, INPUT);
        Serial.begin(115200);
        Wire.setSDA(PB9); Wire.setSCL(PB8); Wire.begin(); Wire.setClock(400000);
        delay(60);
        maintenance_ = buttonDown();
        if (!cfgJ_.load(cfg_)) cfg_ = {};
        if (cfg_.commissionedAt >= EarliestUtc && !rtc_.read()) rtc_.set(cfg_.commissionedAt);
        if (!coreJ_.load(coreData_)) coreData_ = {};
        if (!familyJ_.load(familyData_)) familyData_ = {};
        if (!outJ_.load(outData_)) outData_ = {};
        if (!recoveryJ_.load(recovery_)) recovery_ = {};
        const char* numbers[] = {cfg_.phones[0], cfg_.phones[1], cfg_.phones[2]};
        family_.setContacts(numbers);
        uint8_t framProbe = 0;
        storageOK_ = fram_.read(0, &framProbe, 1) && family_.boot();
        if (out_.recover()) storageOK_ = saveOut() && storageOK_;
        Config c;
        for (uint8_t i = 0; i < 3; ++i) if (cfg_.phones[i][0]) c.contacts |= 1u << i;
        c.autoCallAuthorized = cfg_.autoPermitted; c.temperatureCalibrated = cfg_.temperatureOK;
        core_ = new (&coreMem_) Core(c, coreData_);
        rtcPoll(millis());
        if (!maintenance_) {
            tapOK_ = tap_.begin();
            serial_.begin(ModemBaud);
            if (cfg_.needsBootPulse) {
                digitalWrite(BootPin, LOW); pinMode(BootPin, OUTPUT);
                // Only a recovery event after bare-AT probes may ask for a boot pulse.
            }
            if (cfg_.resetTested) { digitalWrite(ResetPin, LOW); pinMode(ResetPin, OUTPUT); }
            modem_.begin(millis());
        }
        IWatchdog.begin(4000000);
        log(maintenance_ ? "MAINTENANCE" : "BOOT");
    }

    void step() {
        now_ = millis();
        if (maintenance_) { maintain(); IWatchdog.reload(); return; }
        pollSerialMaintain();
        if (maintenance_) { IWatchdog.reload(); return; }
        rtcPoll(now_);
        controls(); // privacy/phone before advancing a modem transaction (especially SMS Ctrl-Z)
        enforceFamilyPlaybackTime();
        if (!utc_) {
            if (out_.cancelEnvironmental()) saveOut();
        }
        core_->setAutoCallVerified(!voiceQuarantined_ && cfg_.autoPermitted && micIsolated() && storageOK_);
        core_->tick(now_, wall(), false);
        inputEnvironment();
        core_->finishTick();
        gather();
        enforceSmsIntent();
        advancePulses();
        if (bootBusy_ || resetBusy_) { lamp(); IWatchdog.reload(); return; }
        for (uint16_t i = 0; i < 192 && serial_.available(); ++i) {
            const int byte = serial_.read();
            if (byte >= 0) modem_.feed(static_cast<uint8_t>(byte), now_);
        }
        ModemEvent e{};
        while (modem_.pop(e)) event(e);
        expireVoiceClose();
        applyPress();
        gather();
        dispatch();
        enforceSmsIntent();
        buttonPressed_ = false;
        modem_.tick(now_);
        lamp();
        heartbeat();
        IWatchdog.reload();
    }

private:
    HardwareSerial serial_;
    BoardBus wire_; Fram fram_; Rtc rtc_; Temperature temp_; DoubleTap tap_;
    Journal<Settings, 0, 256, 0x45430201> cfgJ_;
    Journal<Persistent, 512, 256, 0x45430102> coreJ_;
    Journal<FamilyState, 1024, 4096, 0x45430103> familyJ_;
    Journal<OutboxData, 9216, 4096, 0x45430104> outJ_;
    Journal<Recovery, 17408, 256, 0x45430105> recoveryJ_;
    Settings cfg_{};
    Persistent coreData_{};
    FamilyState familyData_{};
    OutboxData outData_{};
    Recovery recovery_{};
    Outbox out_;
    Family family_;
    Uart output_;
    Modem modem_;
    std::aligned_storage<sizeof(Core), alignof(Core)>::type coreMem_;
    Core* core_ = nullptr;
    bool maintenance_ = false, storageOK_ = true, tapOK_ = false, netClockSynced_ = false, strangerAnnounce_ = false, strangerRinging_ = false, voiceStranger_ = false;
    uint32_t now_ = 0, utc_ = 0, rtcAt_ = 0, lastRtc_ = 0, lastReadAt_ = 0, clockHoldAt_ = 0, clockQueryAt_ = 0, ringTtsAt_ = 0, lastStrangerAt_ = 0;
    char16_t statusBuf_[61]{};
    char16_t strangerMsg_[61]{};
    bool rtcRead_ = false, clockHold_ = false;
    bool onCandidate_ = false, privacy_ = false, pirWasHigh_ = false;
    uint32_t switchAt_ = 0, pirAt_ = 0;
    bool buttonRaw_ = false, buttonStable_ = false, buttonPressed_ = false, pressPending_ = false;
    uint32_t buttonAt_ = 0, pressExpires_ = 0;
    bool bootBusy_ = false, resetBusy_ = false, bootTried_ = false, everReady_ = false;
    uint32_t pulseUntil_ = 0;
    BootClean bootClean_ = BootClean::Hang;
    Poll poll_ = Poll::None;
    LiveCall rows_[8]{};
    size_t rowCount_ = 0;
    bool rowsOverflow_ = false, ringPending_ = false;
    uint32_t nextPoll_ = 0, ringToken_ = 0, ringSequence_ = 0x80000000u;
    int ringIndex_ = 0;
    uint8_t ringSlot_ = NoSlot, clipSlot_ = NoSlot;
    bool haveClip_ = false; uint32_t ringStarted_ = 0, answerProof_ = 0;
    uint32_t verifyToken_ = 0;
    uint8_t verifySlot_ = NoSlot;
    uint32_t voiceToken_ = 0, voiceStart_ = 0;
    uint8_t voiceSlot_ = NoSlot;
    int voiceIndex_ = 0;
    bool voiceIncoming_ = false, voiceAuto_ = false, voiceEnding_ = false, voiceSeen_ = false;
    bool farStarted_ = false, farDone_ = false, rogueHang_ = false;
    bool voiceClosePending_ = false, voiceQuarantined_ = false;
    uint32_t voiceCloseSince_ = 0, lastTrackedHangup_ = 0;
    uint8_t trackedHangups_ = 0;
    Action pending_[16]{};
    size_t pendingLen_ = 0;
    Audio audio_ = Audio::None;
    bool cutAudio_ = false, quietCut_ = false, micRequested_ = false;
    uint32_t heartbeatAt_ = 0;
    int setVolume_ = -1;
    int smsTx_ = -1, smsRx_ = -1, smsDelete_ = -1;
    bool smsHadPdu_ = false, smsDeletable_ = false, smsScanLost_ = false, smsTxRevoked_ = false;
    int inbox_[32]{};
    size_t inboxLen_ = 0;
    uint32_t smsNextScan_ = 0, smsRxRetry_ = 0, smsTxRetry_ = 0;
    char command_[110]{};
    size_t commandLen_ = 0;
    bool commandOverflow_ = false;

    static void log(const char* label) {
        if (Serial.availableForWrite() < 45) return;
        Serial.print(millis()); Serial.print(' '); Serial.println(label);
    }
    void heartbeat() {
        if (!due(now_, heartbeatAt_) || Serial.availableForWrite() < 45) return;
        heartbeatAt_ = now_ + 30000;
        char record[44]{};
        snprintf(record, sizeof(record), "HEARTBEAT %u%u%u%u%u",
                 unsigned(modem_.registered()), unsigned(storageOK_), unsigned(micRequested_),
                 unsigned(micOffFeedback()), unsigned(voiceAuto_ && voiceToken_));
        log(record);
    }
    bool saveFamily() override {
        const bool ok = familyJ_.save(familyData_);
        now_ = millis();
        if (ok) return true;
        storageOK_ = false; return false;
    }
    bool saveOut() {
        const bool ok = outJ_.save(outData_);
        now_ = millis();
        if (ok) return true;
        storageOK_ = false; return false;
    }
    bool familyTts(const char16_t* text, uint8_t volume) override {
        if (audio_ != Audio::None || core_->callBusy() || ringPending_ || modem_.busy() ||
            setVolume_ != volume || voiceToken_) return false;
        char hex[245]{};
        hexText(text, hex);
        now_ = millis();
        if (!modem_.playTts(hex, now_)) return false;
        cutAudio_ = quietCut_ = false; audio_ = Audio::Family; return true;
    }
    bool familySms(const char* recipient, const char16_t* text, uint64_t key) override {
        if (!storageOK_ || !known(recipient)) return false;
        if (out_.known(key)) return true;
        const OutboxData before = outData_;
        if (!out_.enqueue(key, utc_, 0, recipient, text, SmsSource::Family)) return false;
        if (saveOut()) return true;
        outData_ = before; return false;
    }
    const char16_t* familyStatus() override {
        Msg m;
        m.put(modem_.registered() ? u"设备在线" : u"设备网络未注册");
        if (temp_.hasReading()) {
            m.put(u"，室内");
            m.temperature(temp_.lastTempTenths());
            m.put(u"，湿度");
            m.num(temp_.lastHumidityPct());
            m.put(u"%");
        }
        memcpy(statusBuf_, m.out, sizeof(statusBuf_));
        return statusBuf_;
    }
    void enforceFamilyPlaybackTime() {
        if ((!utc_ && family_.automaticPlaybackActive()) ||
            (isQuiet(utc_) && family_.scheduledPlaybackActive())) {
            cutAudio_ = true;
            quietCut_ = true;
        }
    }
    void rtcPoll(uint32_t now) {
        if (rtcRead_ && now - rtcAt_ < 1000) return;
        rtcRead_ = true; rtcAt_ = now;
        const uint32_t reading = rtc_.read();
        if (reading && lastRtc_) {
            const int64_t diff = static_cast<int64_t>(reading) - lastRtc_;
            const int64_t expected = (now - lastReadAt_) / 1000;
            if (diff < expected - 3 || diff > expected + 3) {
                clockHold_ = true; clockHoldAt_ = now + 10000;
            }
        }
        lastRtc_ = reading; lastReadAt_ = now;
        if (clockHold_ && due(now, clockHoldAt_)) clockHold_ = false;
        utc_ = clockHold_ ? 0 : reading;
    }
    LocalTime wall() const {
        if (!utc_) return {0, 0, false};
        const uint32_t local = utc_ + Utc8;
        return {local / SecondsPerDay, local % SecondsPerDay, true};
    }
    bool sensingAllowed() const {
        return privacy_ && digitalRead(PrivacyPin) == LOW && utc_ && storageOK_;
    }
    bool envAllowed() const { return sensingAllowed() && !isQuiet(utc_); }
    bool micIsolated() const { return true; }
    bool micOffFeedback() const { return true; }
    bool guarded(int index) {
        const auto& row = out_.at(index);
        return !environmental(row.source) ||
               (sensingAllowed() && (row.source != SmsSource::Inactivity || !isQuiet(utc_)) &&
                row.key == smsGuardKey_[index] && core_->actionPermitted(smsGuard_[index]));
    }
    void mic(bool allow) {
        // Hardware default is normally open. Absent isolator cannot qualify for automatic calls.
        digitalWrite(MicDrivePin, allow ? HIGH : LOW);
        if (allow != micRequested_) {
            micRequested_ = allow;
            log(allow ? "MIC_REQUEST_ON" : "MIC_REQUEST_OFF");
        }
    }
    uint8_t slotOf(const char* n) const {
        char normalized[17]{};
        if (!normalizePhone(n, normalized)) return NoSlot;
        for (uint8_t i = 0; i < 3; ++i) if (strcmp(cfg_.phones[i], normalized) == 0) return i;
        return NoSlot;
    }
    bool known(const char* n) const { return slotOf(n) != NoSlot; }

    void controls() {
        const bool enabled = digitalRead(PrivacyPin) == LOW;
        if (enabled && !onCandidate_) { onCandidate_ = true; switchAt_ = now_; }
        if (!enabled) onCandidate_ = false;
        const bool allowPir = enabled && onCandidate_ && now_ - switchAt_ >= 60;
        if (allowPir != privacy_) {
            privacy_ = allowPir;
            core_->setPrivacy(privacy_, now_);
            core_->setPirReady(false, now_);
            pirAt_ = now_; pirWasHigh_ = false;
            if (!privacy_ && out_.cancelEnvironmental()) saveOut();
            if (!privacy_ && voiceAuto_) { mic(false); farDone_ = true; rogueHang_ = true; }
            log(privacy_ ? "SENSING_ON" : "SENSING_PAUSED");
        }
        const bool down = buttonDown();
        if (down != buttonRaw_) {
            buttonRaw_ = down; buttonAt_ = now_;
            log(down ? "BTN_HIGH" : "BTN_LOW");
        }
        if (down != buttonStable_ && now_ - buttonAt_ >= 35) {
            buttonStable_ = down;
            if (down && bootClean_ == BootClean::Done) {
                buttonPressed_ = true; cutAudio_ = audio_ != Audio::None;
                pressPending_ = true; pressExpires_ = now_ + 1200;
                if (voiceToken_) mic(false); // close the gate immediately on the hang-up press
                log("BUTTON");
            } else if (down) {
                log("BUTTON_WAIT_BOOTCLEAN");
            }
        }
    }
    void applyPress() {
        if (!pressPending_) return;
        if (voiceQuarantined_) { pressPending_ = false; return; }
        if (ringPending_ && !core_->ringing() && !voiceToken_ && !due(now_, pressExpires_)) return;
        pressPending_ = false;
        if (voiceToken_) mic(false);
        core_->button(now_);
    }
    void enforceSmsIntent() {
        if (smsTx_ < 0) return;
        if (!guarded(smsTx_)) smsTxRevoked_ = true;
        if (smsTxRevoked_ || buttonPressed_) modem_.abortSms(now_);
    }
    void inputEnvironment() {
        const bool eligible = privacy_ && now_ - pirAt_ >= PirWarmupMs;
        core_->setPirReady(eligible, now_);
        const bool hi = digitalRead(PirPin) == HIGH;
        if (eligible && hi && !pirWasHigh_) core_->motion(now_);
        pirWasHigh_ = hi;
        int16_t reading = 0; bool valid = false;
        if (temp_.step(now_, true, cfg_.tempOffset, reading, valid) && privacy_ && cfg_.temperatureOK)
            core_->sampleTemperature(reading, valid, now_);
        if (tapOK_ && tap_.step(now_, !core_->callBusy() && !voiceToken_ && audio_ == Audio::None)) {
            log("DOUBLE_TAP_REPLAY");
            family_.requestReplay();
        }
    }
    void lamp() {
        bool on = false;
        if (voiceQuarantined_) {
            const uint32_t t = now_ % 2800;
            on = t < 120 || (t >= 250 && t < 370) || (t >= 500 && t < 620);
        }
        else if (core_->ringing()) on = now_ % 500 < 250;
        else if (core_->callBusy()) on = now_ % 1000 < 500;
        else if (!modem_.registered() || !storageOK_ || !micIsolated()) on = now_ % 1800 < 120;
        else on = true;
        digitalWrite(LampPin, on ? HIGH : LOW);
        const uint32_t ringPhase = (now_ - ringStarted_) % 2400;
        digitalWrite(RingerPin, !voiceQuarantined_ && core_->ringing() && micIsolated() &&
                     (ringPhase < 160 || (ringPhase >= 230 && ringPhase < 390)) ? HIGH : LOW);
    }
    void appendNumber(int index) {
        if (index < 0 || index == smsRx_ || index == smsDelete_) return;
        for (size_t i = 0; i < inboxLen_; ++i) if (inbox_[i] == index) return;
        if (inboxLen_ == 32) { smsScanLost_ = true; return; }
        inbox_[inboxLen_++] = index;
    }
    void dropRing() {
        if (ringToken_) core_->incoming(0, kNoContact, now_);
        ringToken_ = 0; ringIndex_ = 0; ringSlot_ = NoSlot; ringTtsAt_ = 0; strangerRinging_ = false;
    }
    void beginTracked(const Action& a, bool incoming, bool autoCall) {
        voiceToken_ = a.token; voiceSlot_ = a.slot; voiceIndex_ = incoming ? ringIndex_ : 0;
        voiceIncoming_ = incoming; voiceAuto_ = autoCall; voiceEnding_ = voiceSeen_ = false;
        voiceStranger_ = incoming && strangerRinging_;
        farStarted_ = farDone_ = activeAuto_ = false; voiceStart_ = now_; nextPoll_ = now_ + 500;
        voiceClosePending_ = voiceQuarantined_ = false; trackedHangups_ = 0;
    }
    void markTrackedClosing() {
        if (!voiceToken_ || voiceClosePending_) return;
        mic(false);
        voiceEnding_ = voiceClosePending_ = true;
        farDone_ = true;
        voiceCloseSince_ = now_;
        nextPoll_ = now_;
    }
    void expireVoiceClose() {
        if (!voiceClosePending_ || voiceQuarantined_ || now_ - voiceCloseSince_ < VoiceCloseDeadlineMs) return;
        mic(false);
        voiceQuarantined_ = true; // reserve the modem lane, not the old business round
        core_->callFeedback(voiceToken_, CallFeedback::Unconfirmed, now_);
        core_->setAutoCallVerified(false);
        pressPending_ = false;
        nextPoll_ = now_;
        log("CALL_CLOSE_UNCONFIRMED");
    }
    void clearTracked() {
        mic(false);
        if (voiceToken_ && !voiceQuarantined_) core_->callFeedback(voiceToken_, CallFeedback::Ended, now_);
        const bool recovered = voiceQuarantined_;
        voiceClosePending_ = voiceQuarantined_ = false;
        trackedHangups_ = 0;
        voiceToken_ = 0; voiceSlot_ = NoSlot; voiceIndex_ = 0; voiceStranger_ = false;
        voiceIncoming_ = voiceAuto_ = voiceEnding_ = voiceSeen_ = farStarted_ = farDone_ = false;
        rogueHang_ = false;
        dropRing();
        ringPending_ = haveClip_ = false; clipSlot_ = NoSlot;
        log("CALL_END");
        if (recovered) log("CALL_CLOSE_RECOVERED");
    }
    bool poll(Poll reason) {
        if (!modem_.queryCalls(now_)) return false;
        poll_ = reason; rowCount_ = 0; rowsOverflow_ = false;
        return true;
    }
    void callRows(bool ok) {
        const Poll kind = poll_;
        activeAuto_ = false;
        poll_ = Poll::None;
        nextPoll_ = now_ + (voiceQuarantined_ ? VoiceQuarantinePollMs : 600);
        if (kind == Poll::Closing || voiceClosePending_) {
            mic(false);
            // An earlier query may still be finishing while the user presses hang up.
            // Only a snapshot requested by the closing gate is fresh enough.
            if (kind == Poll::Closing && ok && !rowsOverflow_ && rowCount_ == 0) {
                bootClean_ = BootClean::Done;
                clearTracked();
            }
            return;
        }
        if (!ok || rowsOverflow_) {
            if (voiceToken_) mic(false);
            if (kind == Poll::Boot) bootClean_ = BootClean::Hang;
            return;
        }
        if (kind == Poll::Boot) {
            if (rowCount_ == 0) {
                if (voiceToken_) clearTracked();
                else { dropRing(); ringPending_ = haveClip_ = false; clipSlot_ = NoSlot; }
                bootClean_ = BootClean::Done;
            } else bootClean_ = BootClean::Hang;
            return;
        }
        if (voiceToken_) {
            const LiveCall* match = nullptr;
            for (size_t i = 0; i < rowCount_; ++i) {
                const auto& r = rows_[i];
                const bool matches = voiceIncoming_
                    ? r.direction == 1 && r.index == voiceIndex_ && (voiceStranger_ || r.slot == voiceSlot_)
                    : r.direction == 0 && (r.slot == voiceSlot_ || r.slot == NoSlot) &&
                      (!voiceIndex_ || r.index == voiceIndex_);
                if (matches) { if (match) { match = nullptr; break; } match = &r; }
            }
            if (!match) {
                mic(false);
                if (rowCount_ != 0) { rogueHang_ = true; return; }
                if (voiceEnding_ || voiceSeen_ || now_ - voiceStart_ >= 2200) clearTracked();
            } else {
                voiceIndex_ = match->index; voiceSeen_ = true;
                if (match->status == 0 && !voiceEnding_ && !rogueHang_) {
                    if (voiceAuto_) {
                        mic(false);
                        if (!envAllowed() || !micIsolated() || !cfg_.autoPermitted || rowCount_ != 1) rogueHang_ = true;
                        else activeAuto_ = true;
                    } else if (rowCount_ == 1 && audio_ == Audio::None && !cutAudio_) mic(!pressPending_);
                    else { mic(false); rogueHang_ = true; }
                    core_->callFeedback(voiceToken_, CallFeedback::Active, now_);
                } else mic(false);
            }
            return;
        }
        const LiveCall* incoming = nullptr;
        if (rowCount_ == 1 && rows_[0].direction == 1 && rows_[0].status == 4 &&
            haveClip_ && (clipSlot_ == NoSlot || rows_[0].slot == clipSlot_))
            incoming = &rows_[0];
        if (!incoming || !micIsolated()) {
            dropRing(); ringPending_ = rowCount_ != 0;
            if (!ringPending_) { haveClip_ = false; clipSlot_ = NoSlot; rogueHang_ = voiceEnding_ = false; }
            if (ringPending_ && (haveClip_ || now_ - ringStarted_ >= 1000)) rogueHang_ = true;
            return;
        }
        ringPending_ = true;
        strangerRinging_ = (clipSlot_ == NoSlot);
        const uint8_t effSlot = strangerRinging_ ? 0 : incoming->slot;
        if (!ringToken_ || ringIndex_ != incoming->index || ringSlot_ != effSlot) {
            ++ringSequence_;
            if (!(ringSequence_ & 0x80000000u)) ringSequence_ = 0x80000001u;
            ringToken_ = ringSequence_; ringIndex_ = incoming->index; ringSlot_ = effSlot;
        }
        core_->incoming(ringToken_, ringSlot_, now_);
        if (kind == Poll::Verify && verifyToken_ == ringToken_ && verifySlot_ == ringSlot_) {
            answerProof_ = now_;
            core_->confirmIncoming(ringToken_, ringSlot_, now_);
        }
    }
    void gather() {
        for (size_t i = 0; i < pendingLen_;) {
            if (core_->actionPermitted(pending_[i])) { ++i; continue; }
            erase(i);
        }
        Action a{};
        while (pendingLen_ < 16 && core_->pop(a)) pending_[pendingLen_++] = a;
    }
    void erase(size_t i) {
        for (; i + 1 < pendingLen_; ++i) pending_[i] = pending_[i + 1];
        --pendingLen_;
    }
    static bool callAction(ActionKind k) {
        return k == ActionKind::DialManual || k == ActionKind::VerifyIncoming ||
            k == ActionKind::AnswerIncoming || k == ActionKind::Hangup || k == ActionKind::DialMutedReminder;
    }
    void actionSms(Action& a) {
        const bool manual = a.kind == ActionKind::MissedCallSms;
        if (!storageOK_ || a.slot >= 3 || !cfg_.phones[a.slot][0] ||
            (!manual && !sensingAllowed()) ||
            (a.kind == ActionKind::InactivitySms && isQuiet(utc_))) return;
        Msg m;
        SmsSource source = SmsSource::Manual;
        switch (a.kind) {
        case ActionKind::MissedCallSms:
            m.put(u"陪伴盒");
            if (a.wall.valid) { m.put(u"在 "); m.time(a.wall.seconds); m.put(u" "); }
            m.put(u"发起呼叫，未接通，请回电。"); break;
        case ActionKind::DailySummarySms:
            source = SmsSource::Summary;
            if (a.coverage == Coverage::None) m.put(u"今日约定区域未监测");
            else {
                m.put(u"今日约定区域检测到移动 "); m.num(a.motionCount); m.put(u"次");
                if (a.hasLastMotion) { m.put(u"，上次 "); m.time(a.lastMotionSeconds); }
                if (a.coverage == Coverage::Partial) m.put(u"（监测不完整）");
            }
            if (a.temperatureValid) { m.put(u"；室温 "); m.temperature(a.temperatureTenths); }
            break;
        case ActionKind::InactivitySms:
            source = SmsSource::Inactivity;
            m.put(u"约定区域长时间未检测到移动，建议您主动致电确认。"); break;
        case ActionKind::TemperatureSms:
            source = SmsSource::Temperature;
            m.put(u"约定区域温度持续");
            m.put(a.temperatureDirection == TemperatureDirection::Low ? u"偏低：" : u"偏高：");
            m.temperature(a.temperatureTenths); m.put(u"，请联系确认。"); break;
        default: return;
        }
        const Persistent p = core_->persistent();
        if (!manual && memcmp(&coreData_, &p, sizeof(p)) != 0) {
            if (!coreJ_.save(p)) { storageOK_ = false; return; }
            coreData_ = p;
        }
        const OutboxData previous = outData_;
        const uint64_t id = manual ? out_.allocation() :
            (static_cast<uint64_t>(a.wall.day) << 16) |
            (static_cast<uint64_t>(source) << 8) | a.slot;
        if (out_.enqueue(id, utc_, a.token, cfg_.phones[a.slot], m.out, source) && saveOut()) {
            core_->actionStarted(a, now_);
            if (!manual) for (int i = 0; i < 8; ++i) if (out_.at(i).key == id) {
                smsGuardKey_[i] = id; smsGuard_[i] = a; break;
            }
        } else outData_ = previous;
    }
    bool actionCall(Action& a) {
        if (a.kind == ActionKind::Hangup) {
            // All hangups for an app-tracked leg use the proof/retry gate below.
            return a.token == voiceToken_ || !voiceToken_;
        } else if (a.kind == ActionKind::VerifyIncoming) {
            if (!poll(Poll::Verify)) return false;
            verifyToken_ = a.token; verifySlot_ = a.slot;
        } else if (a.kind == ActionKind::AnswerIncoming) {
            if (a.token != ringToken_ || a.slot != ringSlot_ || !haveClip_ ||
                (!strangerRinging_ && clipSlot_ != a.slot) || now_ - answerProof_ > 150) {
                dropRing(); return true;
            }
            if (serial_.available() || !modem_.rxAtBoundary()) return false;
            if (!micIsolated()) { core_->callFeedback(a.token, CallFeedback::Failed, now_); return true; }
            // No blocking operation between the live CLCC proof and ATA; still wait for active
            // CLCC with the same identity before energizing the analog microphone gate.
            mic(false);
            if (!modem_.answer(now_)) return false;
            beginTracked(a, true, false);
        } else {
            const bool automatic = a.kind == ActionKind::DialMutedReminder;
            if (automatic && (!envAllowed() || !cfg_.autoPermitted || !micIsolated())) {
                core_->callFeedback(a.token, CallFeedback::Failed, now_); return true;
            }
            if (voiceToken_ || ringPending_) return false;
            if (!modem_.registered() || !micIsolated()) {
                core_->callFeedback(a.token, CallFeedback::Failed, now_); return true;
            }
            mic(false);
            if (a.slot >= 3 || !modem_.dial(cfg_.phones[a.slot], now_)) return false;
            beginTracked(a, false, automatic);
            log(automatic ? "AUTO_DIAL" : "MANUAL_DIAL");
        }
        core_->actionStarted(a, now_);
        return true;
    }
    void dispatch() {
        // Stage privacy cancellation, call termination and live snapshots before any optional traffic.
        if (voiceToken_) {
            if (rogueHang_ || (voiceAuto_ && (farDone_ || !micIsolated() || !envAllowed())))
                markTrackedClosing();
            if (!voiceClosePending_)
                for (size_t i = 0; i < pendingLen_; ++i)
                    if (pending_[i].kind == ActionKind::Hangup && pending_[i].token == voiceToken_ &&
                        core_->actionPermitted(pending_[i])) { markTrackedClosing(); break; }
            if (voiceClosePending_) {
                mic(false);
                if (!modem_.ready() || modem_.busy()) return;
                if (!voiceQuarantined_ && trackedHangups_ < MaxTrackedHangups &&
                    (!trackedHangups_ || now_ - lastTrackedHangup_ >= VoiceHangupRetryMs) &&
                    modem_.hangup(now_)) {
                    ++trackedHangups_;
                    lastTrackedHangup_ = now_;
                    nextPoll_ = now_;
                    return;
                }
                if (due(now_, nextPoll_)) poll(Poll::Closing);
                return; // never talk/dial/send while the physical leg could still exist
            }
        }
        if (!modem_.ready()) return;
        if (bootClean_ != BootClean::Done) {
            if (modem_.busy()) return;
            if (bootClean_ == BootClean::Hang && modem_.hangup(now_)) bootClean_ = BootClean::Verify;
            else if (bootClean_ == BootClean::Verify) poll(Poll::Boot);
            return;
        }
        if (modem_.busy()) return;
        if (rogueHang_ && (!voiceEnding_ || due(now_, nextPoll_))) {
            mic(false);
            if (modem_.hangup(now_)) {
                rogueHang_ = false; voiceEnding_ = true; farDone_ = true; nextPoll_ = now_;
            }
            return;
        }
        bool needsPhone = false;
        for (size_t i = 0; i < pendingLen_; ++i)
            if (callAction(pending_[i].kind) && core_->actionPermitted(pending_[i])) needsPhone = true;
        if (audio_ != Audio::None && (cutAudio_ || needsPhone || ringPending_)) {
            cutAudio_ = true;
            if (due(now_, stopRetryAt_)) modem_.stopTts(now_);
            return;
        }
        if (modem_.localAudioInProgress() && needsPhone) {
            if (due(now_, stopRetryAt_)) { stopRetryAt_ = now_ + 500; modem_.stopTts(now_); }
            return;
        }
        if (needsPhone) {
            for (size_t i = 0; i < pendingLen_; ++i) {
                auto& a = pending_[i];
                if (!callAction(a.kind) || !core_->actionPermitted(a)) continue;
                if (actionCall(a)) { erase(i); return; }
                if (ringPending_ && due(now_, nextPoll_)) poll(Poll::Incoming);
                return;
            }
        }
        if (voiceToken_) {
            if (voiceAuto_ && !voiceEnding_ && voiceSeen_ && !farStarted_ && activeAuto_ && envAllowed() && micIsolated()) {
                char hex[245]{};
                hexText(u"陪伴盒提醒，约定区域未检测到移动，请主动联系家人确认。", hex);
                if (modem_.playFarEndTts(hex, now_)) farStarted_ = true;
            } else if (due(now_, nextPoll_)) poll(Poll::Track);
            return;
        }
        if (ringPending_ || core_->ringing()) {
            if (core_->ringing() && !voiceToken_ && audio_ == Audio::None &&
                !modem_.localAudioInProgress() && (!ringTtsAt_ || due(now_, ringTtsAt_))) {
                if (modem_.ringTone(true, now_)) {
                    ringTtsAt_ = now_ + 3500;
                    strangerAnnounce_ = false;
                    log(strangerRinging_ ? "STRANGER_RING" : "INCOMING_RING");
                    return;
                }
            }
            if (due(now_, nextPoll_) && poll(Poll::Incoming)) return;
            return;
        }
        if (strangerAnnounce_ && audio_ == Audio::None && !modem_.localAudioInProgress()) {
            char hex[245]{};
            hexText(strangerMsg_, hex);
            if (modem_.playTts(hex, now_)) {
                strangerAnnounce_ = false;
                return;
            }
        }
        if (out_.expire(utc_)) saveOut();
        for (size_t i = 0; i < pendingLen_;) {
            if (!callAction(pending_[i].kind)) { actionSms(pending_[i]); erase(i); }
            else ++i;
        }
        if (storageOK_ && modem_.registered() && due(now_, smsTxRetry_) && out_.next() >= 0 && sendPending()) return;
        // TTS/alerts don't keep SMS or SIM reconciliation from running while the speaker is playing.
        if (audio_ == Audio::None && setVolume_ != family_.volume() && due(now_, volumeRetry_)) {
            static const int gains[] = {-2400, -1200, 0, 1200, 2400};
            const uint8_t v = family_.volume();
            if (v >= 1 && v <= 5 && modem_.setTtsVolume(gains[v-1], now_)) {
                requestedVolume_ = v; return;
            }
        }
        family_.tick(utc_, audio_ == Audio::None && !modem_.busy() && storageOK_);
        if (modem_.busy()) return;
        if (smsDelete_ >= 0 && due(now_, smsRxRetry_)) {
            if (modem_.deleteSms(smsDelete_, now_)) return;
        }
        if (inboxLen_ && utc_ && storageOK_ && due(now_, smsRxRetry_)) {
            if (modem_.readSms(inbox_[0], now_)) {
                smsRx_ = inbox_[0]; smsHadPdu_ = smsDeletable_ = false;
                for (size_t i = 1; i < inboxLen_; ++i) inbox_[i-1] = inbox_[i];
                --inboxLen_; return;
            }
        }
        if (!netClockSynced_ && modem_.registered() && due(now_, clockQueryAt_)) {
            if (modem_.queryClock(now_)) { clockQueryAt_ = now_ + 30000; return; }
        }
        if (due(now_, smsNextScan_) && inboxLen_ < 16 && modem_.registered()) {
            if (modem_.listUnreadSms(now_)) {
                smsScanLost_ = false; smsNextScan_ = now_ + 180000;
            }
        }
    }
    bool activeAuto_ = false;
    uint32_t volumeRetry_ = 0, stopRetryAt_ = 0;
    uint8_t requestedVolume_ = 0;
    Action smsGuard_[8]{};
    uint64_t smsGuardKey_[8]{};
    bool sendPending() {
        const int i = out_.next();
        if (i < 0) return false;
        Outgoing& o = out_.at(i);
        if (!known(o.phone) || !guarded(i)) {
            out_.finish(i); saveOut(); return false;
        }
        char hex[SmsHexCapacity]{};
        uint16_t len = 0;
        if (!encodeSmsSubmit(o.phone, o.text, hex, len)) { out_.finish(i); saveOut(); return false; }
        o.phase = SmsPhase::InFlight;
        if (!saveOut()) { o.phase = SmsPhase::Pending; return false; }
        if (!guarded(i)) { out_.finish(i); saveOut(); return false; }
        if (modem_.sendSms(hex, len, now_)) {
            smsTxRevoked_ = false; smsTx_ = i; output_.restrictSms(environmental(o.source)); return true;
        }
        o.phase = SmsPhase::Pending; saveOut(); return false;
    }
    void endAudio(bool success) {
        if (audio_ == Audio::Family) family_.playbackCompleted(success && !cutAudio_ && !core_->callBusy() && !ringPending_, quietCut_);
        audio_ = Audio::None; cutAudio_ = quietCut_ = false;
    }
    void event(const ModemEvent& e) {
        switch (e.kind) {
        case ModemEventKind::Ready:
            everReady_ = true; bootClean_ = BootClean::Hang; smsNextScan_ = now_; setVolume_ = -1;
            log("MODEM_READY"); break;
        case ModemEventKind::Registration:
            log(modem_.registered() ? "REGISTERED" : "NO_SERVICE"); break;
        case ModemEventKind::Ring:
            if (!voiceToken_) {
                if (!ringPending_) { ringStarted_ = now_; haveClip_ = false; clipSlot_ = NoSlot; }
                ringPending_ = true; nextPoll_ = now_;
            }
            break;
        case ModemEventKind::IncomingNumber:
            if (!voiceToken_) {
                if (!ringPending_) ringStarted_ = now_;
                const uint8_t slot = e.ok ? slotOf(e.number) : NoSlot;
                if (ringToken_ && ((slot == NoSlot) != strangerRinging_ || (slot != NoSlot && ringSlot_ != slot))) dropRing();
                if (slot == NoSlot && (!lastStrangerAt_ || now_ - lastStrangerAt_ > 8000)) {
                    static const char16_t* const cnDigits[10] = {
                        u"零", u"一", u"二", u"三", u"四", u"五", u"六", u"七", u"八", u"九"
                    };
                    Msg m;
                    m.put(u"陌生来电");
                    const char* p = e.ok ? e.number : "";
                    if (p[0] == '+' && p[1] == '8' && p[2] == '6') p += 3;
                    else if (p[0] == '8' && p[1] == '6' && strlen(p) == 13) p += 2;
                    bool anyDigit = false;
                    for (const char* q = p; *q; ++q) {
                        if (*q >= '0' && *q <= '9') {
                            if (!anyDigit) { m.put(u"，号码是"); anyDigit = true; }
                            m.put(cnDigits[*q - '0']);
                        }
                    }
                    if (!anyDigit) m.put(u"，号码未知");
                    memcpy(strangerMsg_, m.out, sizeof(strangerMsg_));
                    lastStrangerAt_ = now_;
                    char sbuf[40]{};
                    snprintf(sbuf, sizeof(sbuf), "STRANGER_CALL %.20s", p);
                    log(sbuf);
                }
                haveClip_ = true; clipSlot_ = slot; ringPending_ = true; nextPoll_ = now_;
            }
            break;
        case ModemEventKind::Call:
            if (poll_ != Poll::None) {
                if (rowCount_ == 8) rowsOverflow_ = true;
                else rows_[rowCount_++] = {e.callIndex, e.direction, e.status, slotOf(e.number)};
            }
            break;
        case ModemEventKind::CallEnded:
            if (voiceToken_) { mic(false); activeAuto_ = false; if (!voiceQuarantined_) nextPoll_ = now_; }
            else {
                dropRing(); haveClip_ = false; clipSlot_ = NoSlot;
                ringPending_ = true; nextPoll_ = now_;
            }
            break;
        case ModemEventKind::SmsStored:
            appendNumber(e.value);
            break;
        case ModemEventKind::Clock: {
            int yy=0, mm=0, dd=0, hh=0, mi=0, ss=0, tz=0;
            char sign = '+';
            if (sscanf(e.number, "%d/%d/%d,%d:%d:%d%c%d", &yy, &mm, &dd, &hh, &mi, &ss, &sign, &tz) >= 6) {
                uint32_t t = 0;
                if (toEpoch({2000 + yy, static_cast<uint8_t>(mm), static_cast<uint8_t>(dd),
                             static_cast<uint8_t>(hh), static_cast<uint8_t>(mi), static_cast<uint8_t>(ss)}, t)) {
                    const int32_t off = (sign == '-' ? -1 : 1) * tz * 900;
                    if (static_cast<int64_t>(t) - off >= EarliestUtc) {
                        const uint32_t netUtc = static_cast<uint32_t>(static_cast<int64_t>(t) - off);
                        if (rtc_.set(netUtc)) {
                            utc_ = netUtc;
                            netClockSynced_ = true;
                            log("CLOCK_NET_SYNC");
                        }
                    }
                }
            }
            break;
        }
        case ModemEventKind::SmsListed: appendNumber(e.value); break;
        case ModemEventKind::SmsRead:
            if (e.value == smsRx_) {
                smsHadPdu_ = true; SmsDelivery msg{};
                const bool decoded = decodeSmsDeliver(e.pdu, msg);
                if (decoded && msg.utcSeconds >= EarliestUtc && msg.utcSeconds <= LatestUtc && msg.utcSeconds > utc_) {
                    rtc_.set(msg.utcSeconds);
                    utc_ = msg.utcSeconds;
                }
                smsDeletable_ = !decoded ||
                    (cfg_.commissionedAt && msg.utcSeconds < cfg_.commissionedAt) ||
                    family_.ingest(msg, utc_);
                log(decoded ? "SMS_RX_DECODED" : "SMS_RX_BAD_PDU");
            }
            break;
        case ModemEventKind::TtsEnded: endAudio(e.ok); break;
        case ModemEventKind::FarEndTtsEnded: farDone_ = true; log(e.ok ? "AUTO_VOICE_FINISH" : "AUTO_VOICE_FAILED"); break;
        case ModemEventKind::Unresponsive:
            log("MODEM_TIMEOUT");
            abandonModem(); break;
        case ModemEventKind::RecoveryEligible:
            if (!everReady_ && cfg_.needsBootPulse && !bootTried_) requestPulse(true);
            else if (cfg_.resetTested && everReady_) requestPulse(false);
            break;
        case ModemEventKind::ProtocolFault:
            log("MODEM_PROTOCOL_FAULT"); abandonModem(); break;
        case ModemEventKind::CommandResult: result(e); break;
        }
    }
    void result(const ModemEvent& e) {
        switch (e.command) {
        case ModemCommand::Hangup: nextPoll_ = now_; break; // success does not prove NO CALL
        case ModemCommand::QueryCalls: callRows(e.ok); break;
        case ModemCommand::Dial:
        case ModemCommand::Answer:
            if (!e.ok) {
                markTrackedClosing();
            }
            nextPoll_ = now_;
            break;
        case ModemCommand::PlayTts: if (!e.ok) endAudio(false); break;
        case ModemCommand::StopTts:
            if (e.ok) endAudio(false);
            else { cutAudio_ = true; stopRetryAt_ = now_ + 300; }
            break;
        case ModemCommand::PlayFarEndTts: if (!e.ok) farDone_ = true; break;
        case ModemCommand::SetTtsVolume:
            setVolume_ = requestedVolume_;
            if (!e.ok) { volumeRetry_ = now_ + 1500; log("TTS_GAIN_UNAVAILABLE"); } // preserve default-gain playback
            break;
        case ModemCommand::ReadSms: {
            const int i = smsRx_; smsRx_ = -1;
            if (e.ok && smsHadPdu_ && smsDeletable_) smsDelete_ = i;
            else { smsNextScan_ = now_ + 30000; smsRxRetry_ = now_ + 500; }
            break;
        }
        case ModemCommand::DeleteSms:
            smsDelete_ = -1;
            if (!e.ok) smsNextScan_ = now_ + 30000;
            break;
        case ModemCommand::ListSms: if (!e.ok || smsScanLost_) smsNextScan_ = now_ + 30000; break;
        case ModemCommand::SendSms:
            if (smsTx_ >= 0) {
                const int i = smsTx_; smsTx_ = -1; output_.restrictSms(false);
                const Outgoing o = out_.at(i);
                if ((e.value == ModemCancelled || e.value == ModemTimeout) && !e.ok &&
                    !smsTxRevoked_ && guarded(i)) {
                    out_.at(i).phase = SmsPhase::Pending; smsTxRetry_ = now_ + 3500;
                } else {
                    out_.finish(i);
                    if (o.source == SmsSource::Inactivity)
                        core_->smsResult(o.token, e.ok, now_);
                }
                saveOut();
                log(e.ok ? "SMS_MODEM_ACCEPTED" : e.value == ModemDeliveryUnknown ? "SMS_RESULT_UNKNOWN" : "SMS_NOT_CONFIRMED");
            }
            break;
        default: break;
        }
    }
    void abandonModem() {
        mic(false);
        poll_ = Poll::None; bootClean_ = BootClean::Hang;
        endAudio(false);
        if (smsTx_ >= 0) { out_.finish(smsTx_); smsTx_ = -1; output_.restrictSms(false); saveOut(); }
        smsRx_ = smsDelete_ = -1;
        markTrackedClosing(); // still unknown: only a complete empty snapshot proves no call.
        dropRing(); ringPending_ = false; haveClip_ = false; clipSlot_ = NoSlot;
    }
    void requestPulse(bool boot) {
        if (!utc_ || !storageOK_ || resetBusy_ || bootBusy_) return;
        for (uint32_t t : recovery_.attempted) if (t > utc_) return; // adjusted clock: fail closed
        int earliest = 0;
        for (int i = 1; i < 3; ++i) if (recovery_.attempted[i] < recovery_.attempted[earliest]) earliest = i;
        const uint32_t prior = recovery_.attempted[earliest];
        if (prior && utc_ - prior < SecondsPerDay) return;
        Recovery copy = recovery_; copy.attempted[earliest] = utc_;
        if (!recoveryJ_.save(copy)) { storageOK_ = false; return; }
        recovery_ = copy;
        mic(false);
        if (boot) {
            bootTried_ = true;
            digitalWrite(BootPin, HIGH); bootBusy_ = true; pulseUntil_ = now_ + 2200;
            log("MODEM_BOOT_PULSE");
        } else {
            digitalWrite(ResetPin, HIGH); resetBusy_ = true; pulseUntil_ = now_ + 130;
            log("MODEM_RESET");
        }
    }
    void advancePulses() {
        if (resetBusy_ && due(now_, pulseUntil_)) {
            digitalWrite(ResetPin, LOW); resetBusy_ = false; modem_.begin(now_);
            return;
        }
        if (bootBusy_ && due(now_, pulseUntil_)) {
            digitalWrite(BootPin, LOW); bootBusy_ = false; modem_.begin(now_);
            return;
        }
    }
    void pollSerialMaintain() {
        for (int i = 0; i < 32 && Serial.available(); ++i) {
            const int ch = Serial.read();
            if (ch == '\n' || ch == '\r') {
                if (commandLen_ && !commandOverflow_) {
                    command_[commandLen_] = 0;
                    if (strcmp(command_, "maintain") == 0) {
                        abandonModem();
                        maintenance_ = true;
                        log("MAINTENANCE");
                    } else if (strcmp(command_, "diag") == 0) {
                        char buf[140]{};
                        snprintf(buf, sizeof(buf), "DIAG btn=%d bc=%u reg=%u ph1=%u utc=%lu clk=%u tap=%u aht=%u t10=%d hum=%u ring=%u call=%u",
                                 int(digitalRead(ButtonPin)), unsigned(bootClean_),
                                 unsigned(modem_.registered()), unsigned(cfg_.phones[0][0] != 0),
                                 static_cast<unsigned long>(utc_), unsigned(netClockSynced_),
                                 unsigned(tapOK_), unsigned(temp_.hasReading()),
                                 int(temp_.lastTempTenths()), unsigned(temp_.lastHumidityPct()),
                                 unsigned(core_->ringing()), unsigned(core_->callBusy()));
                        log(buf);
                    } else if (strcmp(command_, "btn") == 0 && bootClean_ == BootClean::Done) {
                        buttonPressed_ = true; cutAudio_ = audio_ != Audio::None;
                        pressPending_ = true; pressExpires_ = now_ + 1200;
                        if (voiceToken_) mic(false);
                        log("BUTTON_SERIAL");
                    }
                }
                memset(command_, 0, sizeof(command_));
                commandLen_ = 0; commandOverflow_ = false;
                if (maintenance_) return;
            } else if (ch >= 32 && ch <= 126) {
                if (commandLen_ < sizeof(command_) - 1) command_[commandLen_++] = static_cast<char>(ch);
                else commandOverflow_ = true;
            } else commandOverflow_ = true;
        }
    }
    void maintain() {
        digitalWrite(LampPin, millis() % 300 < 50 ? HIGH : LOW);
        if (Serial.availableForWrite() < 25) return;
        for (int i = 0; i < 32 && Serial.available(); ++i) {
            const int ch = Serial.read();
            if (ch == '\n' || ch == '\r') {
                if (commandLen_ || commandOverflow_) {
                    command_[commandLen_] = 0;
                    const bool ok = !commandOverflow_ && localCommand(command_);
                    Serial.println(ok ? "OK" : "ERR");
                    memset(command_, 0, sizeof(command_));
                    commandLen_ = 0; commandOverflow_ = false;
                }
            } else if (ch >= 32 && ch <= 126) {
                if (commandLen_ < sizeof(command_) - 1) command_[commandLen_++] = static_cast<char>(ch);
                else commandOverflow_ = true;
            } else commandOverflow_ = true;
        }
    }
    bool localCommand(const char* s) {
        if (strcmp(s, "help") == 0) {
            Serial.println("clock YYYY-MM-DD HH:MM:SS (China time); phone <1-3> <number|->");
            Serial.println("mic off|verified; auto off|verified; reset off|verified; boot native|pulse-verified");
            Serial.println("temp off|calibrated <tenths>; temp read; status; reboot");
            return true;
        }
        if (strcmp(s, "status") == 0) {
            Serial.print("RTC "); Serial.println(rtc_.read() ? "OK" : "INVALID");
            Serial.print("MIC-CUT feedback "); Serial.println(micOffFeedback() ? "CLOSED_AUX" : "UNKNOWN");
            Serial.print("AUTO setting "); Serial.println(cfg_.autoPermitted ? "AUTHORIZED" : "OFF");
            Serial.print("FRAM "); Serial.println(storageOK_ ? "OK/EMPTY" : "ERROR");
            Serial.print("PHONE1 "); Serial.println(cfg_.phones[0][0] ? "SET" : "EMPTY");
            return true;
        }
        if (strcmp(s, "reboot") == 0) { NVIC_SystemReset(); return true; }
        if (strncmp(s, "clock ", 6) == 0) {
            int y=0,m=0,d=0,h=0,mi=0,se=0; char rest=0;
            if (sscanf(s+6, "%d-%d-%d %d:%d:%d %c", &y, &m, &d, &h, &mi, &se, &rest) != 6 ||
                m < 1 || m > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 ||
                se < 0 || se > 59) return false;
            uint32_t local = 0;
            return toEpoch({y, static_cast<uint8_t>(m), static_cast<uint8_t>(d), static_cast<uint8_t>(h),
                static_cast<uint8_t>(mi), static_cast<uint8_t>(se)}, local) && local >= Utc8 && rtc_.set(local - Utc8);
        }
        if (strcmp(s, "temp read") == 0) {
            if (digitalRead(PrivacyPin) != LOW) return false;
            int16_t t = 0; bool valid = false;
            // Initial bench procedure only; no RF or application running in maintenance mode.
            temp_.step(now_, false, 0, t, valid);
            temp_.step(now_, true, 0, t, valid);
            delay(25);
            if (!temp_.step(millis(), true, 0, t, valid) || !valid) return false;
            Serial.print("RAW_TENTHS "); Serial.println(t); return true;
        }
        Settings copy = cfg_;
        if (strncmp(s, "phone ", 6) == 0 && s[6] >= '1' && s[6] <= '3' && s[7] == ' ') {
            const int idx = s[6] - '1';
            char normalized[17]{};
            if (strcmp(s+8, "-") != 0 && !normalizePhone(s+8, normalized)) return false;
            if (normalized[0]) for (int j = 0; j < 3; ++j)
                if (j != idx && strcmp(copy.phones[j], normalized) == 0) return false;
            const uint32_t commissioned = rtc_.read();
            if (!commissioned) return false;
            memcpy(copy.phones[idx], normalized, sizeof(normalized));
            copy.commissionedAt = commissioned;
            copy.autoPermitted = false; // each changed contact configuration needs explicit consent again
        } else if (strcmp(s, "mic off") == 0) { copy.micVerified = false; copy.autoPermitted = false; }
        else if (strcmp(s, "mic verified") == 0 && micOffFeedback()) copy.micVerified = true;
        else if (strcmp(s, "auto off") == 0) copy.autoPermitted = false;
        else if (strcmp(s, "auto verified") == 0 && micIsolated() && copy.phones[0][0]) copy.autoPermitted = true;
        else if (strcmp(s, "reset off") == 0) copy.resetTested = false;
        else if (strcmp(s, "reset verified") == 0) copy.resetTested = true;
        else if (strcmp(s, "boot native") == 0) copy.needsBootPulse = false;
        else if (strcmp(s, "boot pulse-verified") == 0) copy.needsBootPulse = true;
        else if (strcmp(s, "temp off") == 0) copy.temperatureOK = false;
        else if (strncmp(s, "temp calibrated ", 16) == 0) {
            char* end = nullptr; const long offset = strtol(s+16, &end, 10);
            if (!end || end == s+16 || *end || offset < -100 || offset > 100) return false;
            copy.tempOffset = static_cast<int16_t>(offset); copy.temperatureOK = true;
        } else return false;
        if (!cfgJ_.save(copy)) return false;
        cfg_ = copy; return true;
    }
};
App app;
}
}

void setup() { elder::app.begin(); }
void loop() { elder::app.step(); }
