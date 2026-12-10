#include "modem.hpp"

#include <stdio.h>
#include <string.h>

namespace elder {
namespace {

const char* const bootCommands[] = {
    "AT", "ATV1", "ATE0", "AT+CMEE=2", "ATS0=0", "ATS0?",
    "AT+QURCCFG=\"urcport\"", "AT+QURCCFG=\"urcport\",\"uart1\"", "AT+QURCCFG=\"urcport\"",
    "AT+CLIP=1", "AT+COLP=0", "AT+CMGF=0", "AT+CPMS=\"ME\",\"ME\",\"ME\"",
    "AT+CNMI=2,1,0,0,0", "AT+CEREG=1", "AT+CEREG?"
};
const uint8_t bootCount = sizeof(bootCommands) / sizeof(bootCommands[0]);
const uint8_t autoAnswerReadStep = 5;
const uint8_t initialUrcRouteStep = 6;
const uint8_t writeUrcRouteStep = 7;
const uint8_t verifyUrcRouteStep = 8;
const int urcMainUart = 1;
const int urcOtherKnown = 2;
const uint8_t bootRegistrationStep = bootCount - 1;
const uint32_t commandMs = 3500;
const uint32_t callMs = 12000;
const uint32_t smsPromptMs = 5000;
const uint32_t smsSubmitMs = 125000;
const uint32_t recoveryGuardMs = 2000;
const uint32_t healthIntervalMs = 10000;
const uint32_t registrationIntervalMs = 30000;
const uint32_t ttsGuardMs = 350;
const uint32_t ttsPlaybackMs = 45000;
const uint8_t physicalRecoveryProbeThreshold = 3;

bool fixedPrefix(const char* string, const char* prefix) {
    return strncmp(string, prefix, strlen(prefix)) == 0;
}

char* trim(char* p) {
    while (*p == ' ' || *p == '\t') ++p;
    size_t n = strlen(p);
    while (n && (p[n - 1] == ' ' || p[n - 1] == '\t')) p[--n] = '\0';
    return p;
}

// CSV from modem responses: quoted fields may contain commas; empty fields count.
int fields(char* p, char** out, int capacity) {
    int count = 0;
    for (;;) {
        if (count == capacity) return -1;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '"') {
            out[count++] = ++p;
            while (*p && *p != '"') ++p;
            if (!*p) return -1;
            *p++ = '\0';
            while (*p == ' ' || *p == '\t') ++p;
            if (!*p) return count;
            if (*p++ != ',') return -1;
        } else {
            char* start = p;
            while (*p && *p != ',') ++p;
            if (*p) {
                *p++ = '\0';
                out[count++] = trim(start);
            } else {
                out[count++] = trim(start);
                return count;
            }
        }
    }
}

bool integer(const char* text, int& destination) {
    int value = 0;
    if (!text || !*text) return false;
    for (const char* p = text; *p; ++p) {
        if (*p < '0' || *p > '9' || value > 99999) return false;
        value = value * 10 + (*p - '0');
    }
    destination = value;
    return true;
}

int hexValue(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

size_t boundedLength(const char* text, size_t capacity) {
    if (!text) return 0;
    size_t n = 0;
    while (n < capacity && text[n]) ++n;
    return n;
}

bool hexText(const char* text, size_t n) {
    if (!text || !n) return false;
    for (size_t i = 0; i < n; ++i) if (hexValue(text[i]) < 0) return false;
    return true;
}

bool validPdu(const char* pdu, size_t tpdu) {
    const size_t maxText = sizeof(ModemEvent::pdu) - 1;
    const size_t n = boundedLength(pdu, maxText + 1);
    if (n < 4 || n > maxText || n % 2 || !hexText(pdu, n) || !tpdu) return false;
    const size_t offset = 1u + 16u * static_cast<unsigned>(hexValue(pdu[0])) +
                          static_cast<unsigned>(hexValue(pdu[1]));
    return offset < n / 2 && n / 2 - offset == tpdu;
}

bool dialNumber(const char* text) {
    const size_t n = boundedLength(text, sizeof(ModemEvent::number));
    if (n == 0 || n >= sizeof(ModemEvent::number)) return false;
    const size_t start = text[0] == '+' ? 1 : 0;
    if (n - start < 3 || n - start > 15) return false;
    for (size_t i = start; i < n; ++i)
        if (text[i] < '0' || text[i] > '9') return false;
    return true;
}

} // namespace

Modem::Modem(ModemOutput& output) : output_(output), started_(false) {}
bool Modem::expired(uint32_t now, uint32_t deadline) {
    return static_cast<uint32_t>(now - deadline) < 0x80000000u;
}

void Modem::begin(uint32_t now) {
    command_ = ttsRecoveryStop_ = ModemCommand::None;
    started_ = true;
    ready_ = registered_ = overflow_ = droppingLine_ = badResponse_ = false;
    sawProof_ = resetAfterTx_ = localPlaying_ = farPlaying_ = ttsGuard_ = bareAtResponded_ = urcRouteWriteTried_ = false;
    initStep_ = head_ = tail_ = queued_ = consecutiveSilentProbes_ = 0;
    deadline_ = actionTimeout_ = nextInit_ = nextHealth_ = nextRegistration_ = ttsGuardUntil_ = now;
    ttsDeadline_ = now;
    lineLength_ = txLength_ = txOffset_ = 0;
    smsStage_ = SmsStage::None;
    smsIndex_ = smsLength_ = -1;
    smsStatus_ = proofValue_ = 0;
    earlyTts_ = -1;
    smsPdu_[0] = storedPdu_[0] = '\0';
}

void Modem::queueTx(const char* bytes, size_t count) {
    if (bytes != tx_) memcpy(tx_, bytes, count);
    txLength_ = count;
    txOffset_ = 0;
}

bool Modem::start(ModemCommand command, const char* at, uint32_t now, uint32_t timeout) {
    if (!started_ || command_ != ModemCommand::None || txLength_ != txOffset_ ||
        (command != ModemCommand::Initialize && !ready())) return false;
    const size_t n = boundedLength(at, sizeof(tx_));
    if (!n || n >= sizeof(tx_) - 1) return false;
    memcpy(tx_, at, n);
    tx_[n] = '\r';
    queueTx(tx_, n + 1);
    command_ = command;
    actionTimeout_ = timeout;
    deadline_ = now + timeout;
    badResponse_ = sawProof_ = resetAfterTx_ = bareAtResponded_ = false;
    proofValue_ = 0;
    earlyTts_ = -1;
    smsLength_ = -1;
    smsStage_ = SmsStage::None;
    return true;
}

bool Modem::push(const ModemEvent& event) {
    if (queued_ == EventCapacity) {
        overflow_ = true;
        return false;
    }
    events_[head_] = event;
    head_ = static_cast<uint8_t>((head_ + 1) % EventCapacity);
    ++queued_;
    return true;
}

void Modem::emit(ModemEventKind kind, ModemCommand command, bool ok, int value) {
    ModemEvent event = {};
    event.kind = kind;
    event.command = command;
    event.ok = ok;
    event.value = value;
    push(event);
}

bool Modem::pop(ModemEvent& event) {
    if (!started_ || !queued_) return false;
    event = events_[tail_];
    tail_ = static_cast<uint8_t>((tail_ + 1) % EventCapacity);
    --queued_;
    return true;
}

void Modem::tick(uint32_t now) {
    if (!started_) return;
    if (overflow_) {
        // Never silently lose a CLCC snapshot or report a successful SMS after overflow.
        const ModemCommand interrupted = command_;
        const bool unknown = interrupted == ModemCommand::SendSms && smsStage_ == SmsStage::Submit;
        head_ = tail_ = queued_ = 0;
        overflow_ = false;
        if (interrupted != ModemCommand::None && interrupted != ModemCommand::Initialize)
            emit(ModemEventKind::CommandResult, interrupted, false,
                 unknown ? ModemDeliveryUnknown : ModemBadResponse);
        emit(ModemEventKind::ProtocolFault, interrupted, false, ModemBadResponse);
        clearCommandInput(now);
        return;
    }
    if (command_ != ModemCommand::None && expired(now, deadline_)) {
        const ModemCommand timedOut = command_;
        const bool finishRecovers = timedOut == ModemCommand::Health || timedOut == ttsRecoveryStop_;
        if (command_ == ModemCommand::SendSms) {
            if (smsStage_ == SmsStage::Submit) {
                finish(false, ModemDeliveryUnknown, now);
            } else if (smsStage_ == SmsStage::AbortWait || smsStage_ == SmsStage::AbortWrite ||
                       smsStage_ == SmsStage::AbortResult) {
                finish(false, ModemTimeout, now);
            } else {
                // An ESC is safe before Ctrl-Z; if the prompt is late, wait briefly for it.
                abortSms(now);
                return;
            }
        } else {
            finish(false, ModemTimeout, now);
        }
        if (finishRecovers) return; // Finish already signalled and schedules resync.
        clearCommandInput(now);
        emit(ModemEventKind::Unresponsive, ModemCommand::Health, false, ModemTimeout);
        return;
    }
    if ((localPlaying_ || farPlaying_) && expired(now, ttsDeadline_)) {
        const bool farEnd = farPlaying_;
        ttsRecoveryStop_ = farEnd ? ModemCommand::StopFarEndTts : ModemCommand::StopTts;
        handleTts(farEnd ? ModemCommand::PlayFarEndTts : ModemCommand::PlayTts, farEnd, ModemTimeout);
    }
    if (txOffset_ < txLength_) {
        const size_t remaining = txLength_ - txOffset_;
        const size_t accepted = output_.write(reinterpret_cast<const uint8_t*>(tx_) + txOffset_, remaining);
        if (accepted > remaining) { overflow_ = true; return; }
        txOffset_ += accepted;
        if (txOffset_ == txLength_ && accepted) {
            deadline_ = now + actionTimeout_;
            if (resetAfterTx_) {
                invalidate(now);
                return;
            }
            if (smsStage_ == SmsStage::Payload) {
                smsStage_ = SmsStage::Submit;
                deadline_ = now + smsSubmitMs;
            } else if (smsStage_ == SmsStage::AbortWrite) {
                smsStage_ = SmsStage::AbortResult;
                deadline_ = now + commandMs;
            }
        }
        return;
    }
    if (command_ != ModemCommand::None) return;
    if (!ready_) {
        if (expired(now, nextInit_) &&
            start(ModemCommand::Initialize, bootCommands[initStep_], now, commandMs) &&
            initStep_ == writeUrcRouteStep) {
            // This modem setting persists. Never rewrite it on a retry loop.
            urcRouteWriteTried_ = true;
        }
    } else if (ttsRecoveryStop_ != ModemCommand::None) {
        if (ttsRecoveryStop_ == ModemCommand::StopFarEndTts) stopFarEndTts(now);
        else stopTts(now);
    } else if (expired(now, nextRegistration_)) {
        start(ModemCommand::Registration, "AT+CEREG?", now, commandMs);
    } else if (expired(now, nextHealth_)) {
        start(ModemCommand::Health, "ATS0?", now, commandMs);
    }
}

void Modem::invalidate(uint32_t now) {
    ready_ = registered_ = localPlaying_ = farPlaying_ = ttsGuard_ = false;
    txLength_ = txOffset_ = lineLength_ = 0;
    droppingLine_ = resetAfterTx_ = false;
    command_ = ttsRecoveryStop_ = ModemCommand::None;
    smsStage_ = SmsStage::None;
    initStep_ = 0;
    nextInit_ = now + recoveryGuardMs;
}

void Modem::clearCommandInput(uint32_t now) {
    invalidate(now);
    // ESC leaves an orphaned CMGS prompt without submitting; CR clears any
    // partially transmitted AT line. Allow its responses to drain before AT.
    queueTx("\x1b\r", 2);
    resetAfterTx_ = true;
}

void Modem::feed(uint8_t byte, uint32_t now) {
    if (!started_ || overflow_) return;
    if (byte == '\r' || byte == '\n') {
        if (droppingLine_) {
            droppingLine_ = false;
            badResponse_ = command_ != ModemCommand::None;
            emit(ModemEventKind::ProtocolFault, command_, false, ModemBadResponse);
        } else if (lineLength_) {
            line_[lineLength_] = '\0';
            onLine(now);
        }
        lineLength_ = 0;
        return;
    }
    if (droppingLine_) return;
    if (byte == '>' && !lineLength_ &&
        (smsStage_ == SmsStage::Prompt || smsStage_ == SmsStage::AbortWait)) {
        onPrompt(now);
        return;
    }
    if (byte == '\0' || lineLength_ >= sizeof(line_) - 1) {
        lineLength_ = 0;
        droppingLine_ = true;
        return;
    }
    if (byte >= ' ' || byte == '\t') line_[lineLength_++] = static_cast<char>(byte);
}

void Modem::onPrompt(uint32_t now) {
    if (command_ != ModemCommand::SendSms || txLength_ != txOffset_) return;
    if (smsStage_ == SmsStage::AbortWait) {
        const char escape = '\x1b';
        smsStage_ = SmsStage::AbortWrite;
        queueTx(&escape, 1);
        actionTimeout_ = commandMs;
        deadline_ = now + commandMs;
    } else {
        const size_t n = strlen(smsPdu_);
        memcpy(tx_, smsPdu_, n);
        tx_[n] = '\x1a';
        queueTx(tx_, n + 1);
        smsStage_ = SmsStage::Payload;
        actionTimeout_ = smsPromptMs;
        deadline_ = now + smsPromptMs;
    }
}

void Modem::handleTts(ModemCommand op, bool farEnd, int state) {
    bool& playing = farEnd ? farPlaying_ : localPlaying_;
    if (state == 1) return; // Reported busy, not completion.
    if (playing) {
        playing = false;
        const bool stopping = command_ == (farEnd ? ModemCommand::StopFarEndTts : ModemCommand::StopTts);
        if (stopping && state == 0) state = ModemCancelled;
        emit(farEnd ? ModemEventKind::FarEndTtsEnded : ModemEventKind::TtsEnded, op, state == 0, state);
    } else if (command_ == op && txOffset_ == txLength_) {
        // Defensive: tolerate a completion URC coalesced before command OK.
        earlyTts_ = state;
    }
}

void Modem::handleRegistration(char* payload) {
    int state = -1;
    // Configuration uses CEREG=1, so URC is <stat>; query is <n>,<stat>.
    char* args[8];
    const int count = fields(payload, args, 8);
    const bool hasMode = count >= 2;
    int mode = -1;
    if (count <= 0 || (hasMode && (!integer(args[0], mode) || mode > 5)) ||
        !integer(args[hasMode ? 1 : 0], state) || state > 10) {
        return;
    }
    if (hasMode && txOffset_ == txLength_ &&
        (command_ == ModemCommand::Registration ||
         (command_ == ModemCommand::Initialize && initStep_ == bootRegistrationStep))) sawProof_ = true;
    const bool newRegistered = state == 1 || state == 5;
    if (hasMode || newRegistered != registered_)
        emit(ModemEventKind::Registration, ModemCommand::Registration, newRegistered, state);
    registered_ = newRegistered;
}

void Modem::onLine(uint32_t now) {
    char* p = trim(line_);
    if (!*p) return;
    const bool bareProbe = command_ == ModemCommand::Initialize && initStep_ == 0 &&
                           txLength_ != 0 && txOffset_ == txLength_;
    if (bareProbe) {
        // A command echo is not AT success, but it disproves serial silence.
        const bool voicedFinal = !strcmp(p, "OK") || !strcmp(p, "ERROR") ||
                                 fixedPrefix(p, "+CME ERROR:") || fixedPrefix(p, "+CMS ERROR:");
        // Before ATV1 the module may use V.25ter numeric result codes.
        const bool numericResult = p[0] >= '0' && p[0] <= '8' && p[1] == '\0';
        if (voicedFinal || numericResult || !strcmp(p, "AT") || !strcmp(p, "RING") ||
            (fixedPrefix(p, "+CRING:") && !strcmp(trim(p + 7), "VOICE")) ||
            !strcmp(p, "NO CARRIER") || !strcmp(p, "BUSY") || !strcmp(p, "NO ANSWER") ||
            !strcmp(p, "NO DIALTONE") || !strcmp(p, "NO DIAL TONE")) {
            bareAtResponded_ = true;
            consecutiveSilentProbes_ = 0;
        }
    }
    if (fixedPrefix(p, "AT")) return; // Echo before ATE0.
    if (!strcmp(p, "RDY") || !strcmp(p, "POWERED DOWN")) {
        consecutiveSilentProbes_ = 0;
        if (ready_) {
            if (command_ != ModemCommand::None) {
                const bool unknown = command_ == ModemCommand::SendSms && smsStage_ == SmsStage::Submit;
                finish(false, unknown ? ModemDeliveryUnknown : ModemBadResponse, now);
            }
            emit(ModemEventKind::Unresponsive, ModemCommand::Health, false, ModemBadResponse);
        }
        invalidate(now); // Volatile settings must be reasserted on real reset.
        return;
    }
    if (!strcmp(p, "RING") || (fixedPrefix(p, "+CRING:") && !strcmp(trim(p + 7), "VOICE"))) {
        emit(ModemEventKind::Ring, ModemCommand::None, true, 0);
        return;
    }
    if (fixedPrefix(p, "+CLIP:")) {
        char* args[10];
        const int count = fields(p + 6, args, 10);
        ModemEvent event = {};
        event.kind = ModemEventKind::IncomingNumber;
        int validity = 0;
        event.ok = count >= 2 && (count < 6 || (integer(args[5], validity) && validity == 0)) &&
                   dialNumber(args[0]);
        if (event.ok) strcpy(event.number, args[0]);
        push(event);
        return;
    }
    if (fixedPrefix(p, "+CEREG:")) { handleRegistration(p + 7); return; }
    if (fixedPrefix(p, "+CMTI:")) {
        char* args[2];
        int index;
        if (fields(p + 6, args, 2) == 2 && !strcmp(args[0], "ME") &&
            integer(args[1], index) && index >= 0)
            emit(ModemEventKind::SmsStored, ModemCommand::None, true, index);
        return;
    }
    if (fixedPrefix(p, "+QTTS:") || fixedPrefix(p, "+QWTTS:")) {
        int status;
        const bool far = p[2] == 'W';
        // Only documented terminal URCs prove the player has stopped. An
        // unknown status cannot clear the conservative local audio interlock.
        if (integer(trim(p + (far ? 7 : 6)), status) && (status == 0 || (far && status == 4111)))
            handleTts(far ? ModemCommand::PlayFarEndTts : ModemCommand::PlayTts, far, status);
        return;
    }
    if (!strcmp(p, "NO CARRIER") || !strcmp(p, "BUSY") || !strcmp(p, "NO ANSWER") ||
        !strcmp(p, "NO DIALTONE") || !strcmp(p, "NO DIAL TONE")) {
        const int reason = !strcmp(p, "BUSY") ? 1 : (!strcmp(p, "NO ANSWER") ? 2 : 0);
        emit(ModemEventKind::CallEnded, ModemCommand::None, true, reason);
        if (farPlaying_) handleTts(ModemCommand::PlayFarEndTts, true, 4111);
        if (txOffset_ == txLength_ && (command_ == ModemCommand::Dial || command_ == ModemCommand::Answer))
            finish(false, ModemError, now);
        return;
    }
    if (command_ == ModemCommand::None) return;
    if (txOffset_ != txLength_) {
        // If the modem rejects the editor while we're still feeding its PDU,
        // discard the untransmitted Ctrl-Z and regain separate AT framing.
        if (command_ == ModemCommand::SendSms && smsStage_ == SmsStage::Payload &&
            (!strcmp(p, "ERROR") || fixedPrefix(p, "+CMS ERROR:") || fixedPrefix(p, "+CME ERROR:"))) {
            int error = ModemError;
            if (p[0] == '+') integer(trim(p + 11), error);
            finish(false, error, now);
            clearCommandInput(now);
        }
        return;
    }

    if (!strcmp(p, "OK") || (command_ == ModemCommand::Initialize && initStep_ == 0 && !strcmp(p, "0"))) {
        if (command_ == ModemCommand::SendSms) {
            if (smsStage_ == SmsStage::AbortWait || smsStage_ == SmsStage::AbortResult)
                finish(false, ModemCancelled, now);
            else if (smsStage_ == SmsStage::Submit)
                finish(sawProof_ && !badResponse_, sawProof_ && !badResponse_ ? proofValue_ : ModemDeliveryUnknown, now);
            else {
                finish(false, ModemBadResponse, now);
                clearCommandInput(now);
            }
            return;
        }
        const bool mandatoryProof = (command_ == ModemCommand::Initialize &&
                                    (initStep_ == autoAnswerReadStep || initStep_ == initialUrcRouteStep ||
                                     initStep_ == verifyUrcRouteStep || initStep_ == bootRegistrationStep)) ||
                                    command_ == ModemCommand::Registration || command_ == ModemCommand::ReadSms ||
                                    command_ == ModemCommand::Health;
        const bool complete = !badResponse_ && smsLength_ == -1 && (!mandatoryProof || sawProof_);
        finish(complete, complete ? 0 : ModemBadResponse, now);
        return;
    }
    if (!strcmp(p, "ERROR") || fixedPrefix(p, "+CME ERROR:") || fixedPrefix(p, "+CMS ERROR:")) {
        int error = ModemError;
        if (p[0] == '+') integer(trim(p + 11), error);
        const bool isAbort = command_ == ModemCommand::SendSms &&
                             (smsStage_ == SmsStage::AbortWait || smsStage_ == SmsStage::AbortResult);
        const bool ambiguous = command_ == ModemCommand::SendSms && smsStage_ == SmsStage::Submit && sawProof_;
        finish(false, isAbort ? ModemCancelled : (ambiguous ? ModemDeliveryUnknown : error), now);
        return;
    }
    if (command_ == ModemCommand::Health ||
        (command_ == ModemCommand::Initialize && initStep_ == autoAnswerReadStep)) {
        int rings;
        if (integer(p, rings)) {
            sawProof_ = rings == 0;
            if (rings != 0) badResponse_ = true;
        }
    }
    if (command_ == ModemCommand::Initialize &&
        (initStep_ == initialUrcRouteStep || initStep_ == verifyUrcRouteStep) && fixedPrefix(p, "+QURCCFG:")) {
        char* args[3];
        const int count = fields(p + sizeof("+QURCCFG:") - 1, args, 3);
        if (sawProof_ || count != 2 || strcmp(args[0], "urcport") != 0) {
            badResponse_ = true;
        } else if (strcmp(args[1], "uart1") == 0) {
            sawProof_ = true;
            proofValue_ = urcMainUart;
        } else if (initStep_ == initialUrcRouteStep &&
                   (!strcmp(args[1], "usbat") || !strcmp(args[1], "usbmodem") ||
                    !strcmp(args[1], "uart2") || !strcmp(args[1], "uart3") ||
                    !strcmp(args[1], "usbnmea") || !strcmp(args[1], "all"))) {
            sawProof_ = true;
            proofValue_ = urcOtherKnown;
        } else {
            badResponse_ = true;
        }
        return;
    }
    if (command_ == ModemCommand::SendSms && fixedPrefix(p, "+CMGS:") && smsStage_ == SmsStage::Submit) {
        int reference;
        if (!sawProof_ && integer(trim(p + 6), reference) && reference <= 255) {
            proofValue_ = reference;
            sawProof_ = true;
        } else badResponse_ = true;
        return;
    }
    if (command_ == ModemCommand::QueryCalls && fixedPrefix(p, "+CLCC:")) {
        char* args[12];
        const int n = fields(p + 6, args, 12);
        ModemEvent event = {};
        event.kind = ModemEventKind::Call;
        event.command = ModemCommand::QueryCalls;
        int mode, multiparty;
        if (n < 5 || !integer(args[0], event.callIndex) || event.callIndex == 0 ||
            !integer(args[1], event.direction) || event.direction > 1 ||
            !integer(args[2], event.status) || event.status > 5 ||
            !integer(args[3], mode) || !integer(args[4], multiparty)) {
            badResponse_ = true;
            return;
        }
        // Quectel's AT manual shows a packet-service pseudo-call in LTE CLCC:
        // 1,0,0,1,0,"",128. It is not a voice leg and cannot open the mic.
        if (mode == 1 && event.direction == 0 && event.status == 0 && multiparty == 0 &&
            (n == 5 || !args[5][0])) return;
        if (mode != 0 || multiparty != 0) { badResponse_ = true; return; }
        event.ok = true;
        if (n >= 6 && dialNumber(args[5])) strcpy(event.number, args[5]);
        if (!push(event)) badResponse_ = true;
        return;
    }
    if (command_ == ModemCommand::ReadSms || command_ == ModemCommand::ListSms) {
        const bool list = command_ == ModemCommand::ListSms;
        if (fixedPrefix(p, list ? "+CMGL:" : "+CMGR:")) {
            char* args[5];
            int length;
            const int n = fields(p + 6, args, 5);
            if (smsLength_ >= 0 || (!list && sawProof_) ||
                n != (list ? 4 : 3) || !integer(args[n - 1], length) || length <= 0 ||
                length >= static_cast<int>(sizeof(storedPdu_) / 2) ||
                !integer(args[list ? 1 : 0], smsStatus_) || smsStatus_ > 4 ||
                (list && (!integer(args[0], smsIndex_) || smsIndex_ < 0))) {
                badResponse_ = true;
                return;
            }
            smsLength_ = length;
            return;
        }
        if (smsLength_ >= 0 && p[0] != '+') {
            if (!validPdu(p, static_cast<size_t>(smsLength_))) {
                badResponse_ = true;
            } else if (list) {
                if (smsStatus_ == 0 || smsStatus_ == 1) {
                    ModemEvent event = {};
                    event.kind = ModemEventKind::SmsListed;
                    event.command = ModemCommand::ListSms;
                    event.ok = true;
                    event.value = smsIndex_;
                    event.status = smsStatus_;
                    if (!push(event)) badResponse_ = true;
                }
            } else {
                strcpy(storedPdu_, p);
                sawProof_ = true;
            }
            smsLength_ = -1;
            return;
        }
    }
    if (command_ == ModemCommand::QueryClock && fixedPrefix(p, "+CCLK:")) {
        char* q = p + 6;
        while (*q == ' ' || *q == '"') ++q;
        ModemEvent event = {};
        event.kind = ModemEventKind::Clock;
        event.command = ModemCommand::QueryClock;
        event.ok = true;
        size_t len = 0;
        while (q[len] && q[len] != '"' && len + 1 < sizeof(event.number)) {
            event.number[len] = q[len];
            ++len;
        }
        event.number[len] = '\0';
        if (len >= 17) push(event);
    }
}

void Modem::finish(bool success, int value, uint32_t now) {
    const ModemCommand op = command_;
    if (op == ModemCommand::Initialize && initStep_ == 0) {
        if (success || bareAtResponded_) {
            consecutiveSilentProbes_ = 0;
        } else if (value == ModemTimeout && txLength_ != 0 && txOffset_ == txLength_) {
            // Only a completely issued, unanswered bare AT probe counts. Failures
            // of optional settings, readiness proofs or registration never count.
            if (++consecutiveSilentProbes_ == physicalRecoveryProbeThreshold) {
                emit(ModemEventKind::RecoveryEligible, ModemCommand::Initialize, true,
                     physicalRecoveryProbeThreshold);
                consecutiveSilentProbes_ = 0;
            }
        }
    }
    command_ = ModemCommand::None;
    txLength_ = txOffset_ = 0;
    smsStage_ = SmsStage::None;
    if (op == ModemCommand::Initialize) {
        if (!success) { invalidate(now); return; }
        if (initStep_ == initialUrcRouteStep) {
            if (proofValue_ == urcMainUart) {
                initStep_ = verifyUrcRouteStep + 1;
            } else if (proofValue_ == urcOtherKnown && !urcRouteWriteTried_) {
                initStep_ = writeUrcRouteStep;
            } else {
                invalidate(now);
            }
            return;
        }
        ++initStep_;
        if (initStep_ == bootCount) {
            ready_ = true;
            nextHealth_ = now + healthIntervalMs;
            nextRegistration_ = now + registrationIntervalMs;
            emit(ModemEventKind::Ready, op, true, 0);
        }
        return;
    }
    if (op == ModemCommand::Registration) {
        nextRegistration_ = now + registrationIntervalMs;
        if (!success) {
            registered_ = false;
            emit(ModemEventKind::Registration, op, false, value);
        }
    }
    if (op == ModemCommand::Health) nextHealth_ = now + healthIntervalMs;
    if (success && op == ModemCommand::ReadSms) {
        ModemEvent event = {};
        event.kind = ModemEventKind::SmsRead;
        event.command = op;
        event.ok = true;
        event.value = smsIndex_;
        event.status = smsStatus_;
        strcpy(event.pdu, storedPdu_);
        push(event);
    }
    emit(ModemEventKind::CommandResult, op, success, value);
    if (op == ModemCommand::Health && !success) {
        emit(ModemEventKind::Unresponsive, op, false, value);
        clearCommandInput(now);
        return;
    }
    if (success && (op == ModemCommand::PlayTts || op == ModemCommand::PlayFarEndTts)) {
        const bool farEnd = op == ModemCommand::PlayFarEndTts;
        if (farEnd) farPlaying_ = true;
        else localPlaying_ = true;
        ttsDeadline_ = now + ttsPlaybackMs;
        if (earlyTts_ >= 0) handleTts(op, farEnd, earlyTts_);
    }
    if (op == ModemCommand::StopTts || op == ModemCommand::StopFarEndTts) {
        if (op == ttsRecoveryStop_ && !success) {
            emit(ModemEventKind::Unresponsive, op, false, value);
            clearCommandInput(now);
            return;
        }
        if (!success) return;
        if (op == ttsRecoveryStop_) ttsRecoveryStop_ = ModemCommand::None;
        if (op == ModemCommand::StopTts) localPlaying_ = false;
        else farPlaying_ = false;
        ttsGuard_ = true;
        ttsGuardUntil_ = now + ttsGuardMs;
    }
}

bool Modem::dial(const char* number, uint32_t now) {
    if (!dialNumber(number) || !registered()) return false;
    const char* target = number;
    if (number[0] == '+' && number[1] == '8' && number[2] == '6' && strlen(number) == 14)
        target = number + 3;
    char at[40];
    snprintf(at, sizeof(at), "ATD%s;", target);
    return start(ModemCommand::Dial, at, now, callMs);
}

bool Modem::answer(uint32_t now) { return start(ModemCommand::Answer, "ATA", now, callMs); }
bool Modem::hangup(uint32_t now) { return start(ModemCommand::Hangup, "AT+CHUP", now, commandMs); }
bool Modem::queryCalls(uint32_t now) { return start(ModemCommand::QueryCalls, "AT+CLCC", now, commandMs); }

bool Modem::readSms(int index, uint32_t now) {
    if (index < 0 || index > 9999) return false;
    char at[24];
    snprintf(at, sizeof(at), "AT+CMGR=%d", index);
    if (!start(ModemCommand::ReadSms, at, now, commandMs)) return false;
    smsIndex_ = index;
    return true;
}

bool Modem::deleteSms(int index, uint32_t now) {
    if (index < 0 || index > 9999) return false;
    char at[24];
    snprintf(at, sizeof(at), "AT+CMGD=%d", index);
    return start(ModemCommand::DeleteSms, at, now, commandMs);
}

bool Modem::listUnreadSms(uint32_t now) { return start(ModemCommand::ListSms, "AT+CMGL=4", now, 10000); }

bool Modem::sendSms(const char* pduHex, size_t tpduBytes, uint32_t now) {
    if (!registered() || tpduBytes > 158 || !validPdu(pduHex, tpduBytes)) return false;
    char at[24];
    snprintf(at, sizeof(at), "AT+CMGS=%u", static_cast<unsigned>(tpduBytes));
    if (!start(ModemCommand::SendSms, at, now, smsPromptMs)) return false;
    strcpy(smsPdu_, pduHex);
    smsStage_ = SmsStage::Prompt;
    return true;
}

bool Modem::abortSms(uint32_t now) {
    if (command_ != ModemCommand::SendSms || smsStage_ == SmsStage::Submit) return false;
    if (smsStage_ == SmsStage::Prompt) {
        if (txOffset_ == 0) {
            finish(false, ModemCancelled, now);
        } else {
            smsStage_ = SmsStage::AbortWait;
            actionTimeout_ = deadline_ - now <= smsPromptMs && !expired(now, deadline_) ? deadline_ - now : commandMs;
            deadline_ = now + actionTimeout_;
        }
        return true;
    }
    if (smsStage_ == SmsStage::Payload) {
        const char escape = '\x1b';
        smsStage_ = SmsStage::AbortWrite;
        queueTx(&escape, 1); // Some hex characters may have gone out, but never Ctrl-Z.
        actionTimeout_ = commandMs;
        deadline_ = now + commandMs;
        return true;
    }
    return smsStage_ == SmsStage::AbortWait || smsStage_ == SmsStage::AbortWrite || smsStage_ == SmsStage::AbortResult;
}

bool Modem::play(const char* text, bool far, uint32_t now) {
    if (!ready() || ttsRecoveryStop_ != ModemCommand::None ||
        (ttsGuard_ && !expired(now, ttsGuardUntil_))) return false;
    ttsGuard_ = false;
    const size_t maxText = 548; // Conservative on-wire limit, verified against module spec.
    const size_t length = boundedLength(text, maxText + 1);
    if (length > maxText || length % 4 || !hexText(text, length) || localPlaying_ || farPlaying_) return false;
    char at[TxCapacity];
    snprintf(at, sizeof(at), far ? "AT+QWTTS=1,0,1,\"%s\"" : "AT+QTTS=1,\"%s\"", text);
    return start(far ? ModemCommand::PlayFarEndTts : ModemCommand::PlayTts, at, now, commandMs);
}

bool Modem::playTts(const char* text, uint32_t now) { return play(text, false, now); }
bool Modem::stopTts(uint32_t now) { return start(ModemCommand::StopTts, "AT+QTTS=0", now, commandMs); }
bool Modem::playFarEndTts(const char* text, uint32_t now) { return play(text, true, now); }
bool Modem::stopFarEndTts(uint32_t now) { return start(ModemCommand::StopFarEndTts, "AT+QWTTS=1,0,0", now, commandMs); }
bool Modem::setTtsVolume(int rawGain, uint32_t now) {
    if (rawGain < -32768 || rawGain > 32767) return false;
    char at[32];
    snprintf(at, sizeof(at), "AT+QTTSETUP=1,2,%d", rawGain);
    return start(ModemCommand::SetTtsVolume, at, now, commandMs);
}

bool Modem::queryClock(uint32_t now) {
    return start(ModemCommand::QueryClock, "AT+CCLK?", now, commandMs);
}

bool Modem::ringTone(bool on, uint32_t now) {
    return start(ModemCommand::RingTone,
                 on ? "AT+QLTONE=1,1000,300,300,2500" : "AT+QLTONE=0",
                 now, commandMs);
}

} // namespace elder
