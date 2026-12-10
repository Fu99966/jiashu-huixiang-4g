#include "family.hpp"

#include <string.h>
#include <type_traits>

namespace elder {
namespace {

constexpr uint32_t kDay = 86400;
constexpr uint32_t kTimezone = 8U * 3600U;
constexpr uint32_t kFutureTolerance = 300;
constexpr uint64_t kFamilyKey = UINT64_C(1) << 63;

static_assert(std::is_trivially_copyable<FamilyState>::value, "FRAM state must be byte-copyable");
static_assert(sizeof(FamilyState) < 4096, "FRAM allocation exceeded");

template <typename T>
size_t boundedLength(const T* text, size_t bound) {
  if (!text) return bound;
  size_t i = 0;
  while (i < bound && text[i]) ++i;
  return i;
}

bool digit(char c) { return c >= '0' && c <= '9'; }
bool digit(char16_t c) { return c >= u'0' && c <= u'9'; }
bool space(char16_t c) { return c == u' ' || c == u'\t' || c == 0x3000; }

bool legalUnit(char16_t c) {
  return c != 0 && !(c >= 0xd800 && c <= 0xdfff) && c < 0xfffe &&
         (c >= 0x20 || c == u'\n' || c == u'\r' || c == u'\t') &&
         !(c >= 0x7f && c <= 0x9f);
}

bool validText(const char16_t* text) {
  const size_t n = boundedLength(text, FamilyTextCapacity);
  if (!n || n >= FamilyTextCapacity) return false;
  for (size_t i = 0; i < n; ++i) if (!legalUnit(text[i])) return false;
  return true;
}

void putText(char16_t (&target)[FamilyTextCapacity], const char16_t* source) {
  size_t n = boundedLength(source, FamilyTextCapacity - 1);
  if (n) memcpy(target, source, n * sizeof(char16_t));
  memset(target + n, 0, (FamilyTextCapacity - n) * sizeof(char16_t));
}

int nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + c - 'a';
  if (c >= 'A' && c <= 'F') return 10 + c - 'A';
  return -1;
}

void hexByte(uint8_t byte, char* out) {
  constexpr char hex[] = "0123456789ABCDEF";
  out[0] = hex[byte >> 4];
  out[1] = hex[byte & 0xf];
}

int semiDecimal(uint8_t byte) {
  const int first = byte & 0xf;
  const int second = byte >> 4;
  return first <= 9 && second <= 9 ? 10 * first + second : -1;
}

bool leapYear(unsigned y) { return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0); }

bool decodeTimestamp(const uint8_t* p, uint32_t& stamp) {
  const int yy = semiDecimal(p[0]);
  const int m = semiDecimal(p[1]);
  const int d = semiDecimal(p[2]);
  const int h = semiDecimal(p[3]);
  const int mm = semiDecimal(p[4]);
  const int s = semiDecimal(p[5]);
  const int offset = semiDecimal(p[6] & 0xf7);
  if (yy < 0 || m < 1 || m > 12 || d < 1 || h < 0 || h > 23 ||
      mm < 0 || mm > 59 || s < 0 || s > 59 || offset < 0 || offset > 56) return false;
  const unsigned year = 2000U + static_cast<unsigned>(yy);
  static constexpr unsigned days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (static_cast<unsigned>(d) > days[m - 1] + (m == 2 && leapYear(year) ? 1U : 0U)) return false;
  uint32_t ordinal = 0;
  for (unsigned y = 1970U; y < year; ++y) ordinal += leapYear(y) ? 366U : 365U;
  for (int month = 1; month < m; ++month) ordinal += days[month - 1] + (month == 2 && leapYear(year) ? 1U : 0U);
  ordinal += static_cast<unsigned>(d - 1);

  int64_t utc = static_cast<int64_t>(ordinal) * kDay + (h * 3600 + mm * 60 + s);
  utc += (p[6] & 8 ? 1 : -1) * offset * 900;
  if (utc <= 0 || utc > UINT32_MAX) return false;
  stamp = static_cast<uint32_t>(utc);
  return true;
}

uint64_t fingerprint(const char* phone, uint32_t stamp, const char16_t* text) {
  uint64_t h = UINT64_C(14695981039346656037);
  auto add = [&h](uint8_t v) { h = (h ^ v) * UINT64_C(1099511628211); };
  for (; *phone; ++phone) add(static_cast<uint8_t>(*phone));
  add(0);
  for (unsigned i = 0; i != 32; i += 8) add(static_cast<uint8_t>(stamp >> i));
  for (; *text; ++text) {
    add(static_cast<uint8_t>(*text >> 8));
    add(static_cast<uint8_t>(*text));
  }
  return h | kFamilyKey;
}

bool tooOld(uint32_t now, uint32_t then) { return now >= then && (now - then) >= kDay; }
bool tooEarly(uint32_t now, uint32_t then) { return then > now && (then - now) > kFutureTolerance; }

const char16_t* skipSpace(const char16_t* text) {
  while (space(*text)) ++text;
  return text;
}

bool nonBlank(const char16_t* text) {
  for (; *text; ++text) if (!space(*text) && *text != u'\n' && *text != u'\r') return true;
  return false;
}

bool match(const char16_t* text, const char16_t* command, const char16_t*& arg) {
  while (*command && *text == *command) { ++text; ++command; }
  if (*command || (*text && !space(*text))) return false;
  arg = skipSpace(text);
  return true;
}

bool parseMinute(const char16_t* text, uint16_t& minute, const char16_t*& after) {
  if (boundedLength(text, 5) != 5 || !digit(text[0]) || !digit(text[1]) ||
      (text[2] != u':' && text[2] != 0xff1a) || !digit(text[3]) || !digit(text[4]) ||
      (text[5] && !space(text[5]))) return false;
  const unsigned hour = 10U * (text[0] - u'0') + (text[1] - u'0');
  const unsigned mins = 10U * (text[3] - u'0') + (text[4] - u'0');
  if (hour > 23 || mins > 59) return false;
  minute = static_cast<uint16_t>(hour * 60U + mins);
  after = skipSpace(text + 5);
  return true;
}

bool daytime(uint16_t minute) { return minute >= 7U * 60U && minute < 22U * 60U; }

} // namespace

bool normalizePhone(const char* input, char (&normalized)[17]) {
  const size_t length = boundedLength(input, 18);
  char result[17]{};
  if (!length || length == 18) { normalized[0] = 0; return false; }

  const char* digits = input;
  size_t count = length;
  bool explicitlyInternational = false;
  if (input[0] == '+') {
    digits = input + 1; count -= 1; explicitlyInternational = true;
  } else if (length >= 2 && input[0] == '0' && input[1] == '0') {
    digits = input + 2; count -= 2; explicitlyInternational = true;
  } else if (length == 13 && input[0] == '8' && input[1] == '6') {
    explicitlyInternational = true;
  }

  if (!explicitlyInternational) {
    if (count != 11 || digits[0] != '1' || digits[1] < '3' || digits[1] > '9') {
      normalized[0] = 0; return false;
    }
    result[1] = '8';
    result[2] = '6';
  }
  if (count < 7 || count > 15 || digits[0] == '0') { normalized[0] = 0; return false; }
  for (size_t i = 0; i < count; ++i) {
    if (!digit(digits[i])) { normalized[0] = 0; return false; }
  }
  if (explicitlyInternational && count >= 2 && digits[0] == '8' && digits[1] == '6' &&
      (count != 13 || digits[2] != '1' || digits[3] < '3' || digits[3] > '9')) {
    normalized[0] = 0; return false;
  }
  result[0] = '+';
  memcpy(result + (explicitlyInternational ? 1 : 3), digits, count);
  memcpy(normalized, result, sizeof(result));
  return true;
}

// TS 23.040 sections 9.1.2 and 9.2.3: numeric OA, fixed SCTS, bounded UCS-2 UDL.
bool decodeSmsDeliver(const char* pduHex, SmsDelivery& delivery) {
  delivery = {};
  const size_t n = boundedLength(pduHex, SmsHexCapacity);
  if (!n || n >= SmsHexCapacity || n % 2) return false;
  uint8_t pdu[(SmsHexCapacity - 1) / 2]{};
  const size_t len = n / 2;
  for (size_t i = 0; i < len; ++i) {
    const int hi = nibble(pduHex[2 * i]);
    const int lo = nibble(pduHex[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    pdu[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  size_t pos = 1U + pdu[0]; // Skip SMSC length and its optional data.
  if (pdu[0] > 12 || pos > len || len - pos < 3) return false;
  const uint8_t first = pdu[pos++];
  if ((first & 0x03U) != 0 || (first & 0x40U)) return false; // Not SMS-DELIVER or UDH/concatenated.
  const uint8_t digits = pdu[pos++];
  const uint8_t toa = pdu[pos++];
  if (toa != 0x91 && toa != 0x81 && toa != 0xa1) return false;
  if (digits < 7 || digits > 15 || len - pos < (digits + 1U) / 2U + 10U) return false;

  char sender[17]{};
  const size_t plus = toa == 0x91 ? 1U : 0U;
  if (plus) sender[0] = '+';
  for (uint8_t i = 0; i < digits; ++i) {
    const uint8_t v = (pdu[pos + i / 2] >> ((i % 2) * 4)) & 0x0fU;
    if (v > 9) return false;
    sender[plus + i] = static_cast<char>('0' + v);
  }
  if (digits % 2 && (pdu[pos + digits / 2] >> 4) != 0xf) return false;
  pos += (digits + 1U) / 2U;
  if (pdu[pos++] != 0) return false; // Simple short message, not special PID/data.
  const uint8_t dcs = pdu[pos++];
  if (dcs != 0x08 && (dcs < 0x18 || dcs > 0x1b)) return false;
  SmsDelivery candidate{};
  if (!normalizePhone(sender, candidate.sender) || !decodeTimestamp(pdu + pos, candidate.utcSeconds)) return false;
  pos += 7;
  const size_t octets = pdu[pos++];
  if (octets != len - pos || octets == 0 || octets % 2 ||
      octets > (FamilyTextCapacity - 1) * 2) return false;
  for (size_t i = 0; i < octets; i += 2) {
    const char16_t c = static_cast<char16_t>((pdu[pos + i] << 8) | pdu[pos + i + 1]);
    if (!legalUnit(c)) return false;
    candidate.text[i / 2] = c;
  }
  delivery = candidate;
  return true;
}

bool encodeSmsSubmit(const char* recipient, const char16_t* text,
                     char (&pduHex)[SmsHexCapacity], uint16_t& tpduOctets) {
  pduHex[0] = 0;
  tpduOctets = 0;
  char canonical[17]{};
  if (!normalizePhone(recipient, canonical) || !validText(text)) return false;
  const char* digits = canonical + 1;
  const size_t count = strlen(digits);
  const size_t units = boundedLength(text, FamilyTextCapacity);
  size_t pos = 0;
  auto add = [&pduHex, &pos](uint8_t v) { hexByte(v, pduHex + pos * 2); ++pos; };
  add(0); // Use SIM/default SMSC; this byte is excluded from AT+CMGS length.
  add(0x01); // SMS-SUBMIT, no validity-period field or delivery report request.
  add(0);
  add(static_cast<uint8_t>(count));
  add(0x91);
  for (size_t i = 0; i < count; i += 2) {
    const uint8_t hi = i + 1 < count ? static_cast<uint8_t>(digits[i + 1] - '0') : 0xf;
    add(static_cast<uint8_t>((hi << 4) | (digits[i] - '0')));
  }
  add(0); // TP-PID
  add(0x08); // UCS-2
  add(static_cast<uint8_t>(units * 2));
  for (size_t i = 0; i < units; ++i) {
    add(static_cast<uint8_t>(text[i] >> 8));
    add(static_cast<uint8_t>(text[i]));
  }
  pduHex[pos * 2] = 0;
  tpduOctets = static_cast<uint16_t>(pos - 1);
  return true;
}

Family::Family(FamilyState& state, FamilyPort& port) : state_(state), port_(port) {}

void Family::setContacts(const char* const (&phones)[3]) {
  for (size_t i = 0; i < 3; ++i) normalizePhone(phones[i], contacts_[i]);
}

int Family::permission(const char* phone) const {
  for (int i = 0; i < 3; ++i) {
    if (contacts_[i][0] && strcmp(contacts_[i], phone) == 0) return i;
  }
  return -1;
}

bool Family::persist(const FamilyState& previous) {
  if (port_.saveFamily()) return true;
  state_ = previous;
  return false;
}

void Family::clearMessage(size_t index) {
  for (size_t i = index; i + 1 < 8; ++i) state_.messages[i] = state_.messages[i + 1];
  state_.messages[7] = {};
}

bool Family::boot() {
  playback_ = Playback::None;
  playingKey_ = 0;
  replayRequested_ = false;
  bool needsCleanup = false;
  for (const auto& m : state_.messages) {
    if (m.phase == FamilyMessagePhase::Playing) needsCleanup = true;
  }
  if (!needsCleanup) return true;
  const FamilyState previous = state_;
  for (size_t i = 0; i < 8;) {
    if (state_.messages[i].phase == FamilyMessagePhase::Playing) clearMessage(i);
    else ++i;
  }
  return persist(previous);
}

bool Family::ingest(const SmsDelivery& delivery, uint32_t utcSeconds) {
  char phone[17]{};
  if (boundedLength(delivery.sender, sizeof(delivery.sender)) == sizeof(delivery.sender) ||
      !normalizePhone(delivery.sender, phone) || !validText(delivery.text) || !delivery.utcSeconds) return true;
  const int actor = permission(phone);
  if (actor < 0) return true;
  if (!utcSeconds) return false;

  const uint32_t stamp = delivery.utcSeconds;
  // An implausible service-center date must not block other SMS slots indefinitely.
  if (tooOld(utcSeconds, stamp) || tooEarly(utcSeconds, stamp)) return true;
  const char16_t* text = skipSpace(delivery.text);
  const char16_t* arg = nullptr;
  enum class Operation { Play, Query, Schedule, Delete, Volume };
  Operation op;
  if (match(text, u"播", arg) && nonBlank(arg)) op = Operation::Play;
  else if (actor == 0 && match(text, u"查", arg) && !*arg) op = Operation::Query;
  else if (actor == 0 && match(text, u"定", arg)) op = Operation::Schedule;
  else if (actor == 0 && match(text, u"删定", arg)) op = Operation::Delete;
  else if (actor == 0 && match(text, u"音量", arg)) op = Operation::Volume;
  else return true;

  uint16_t minute = 0;
  if (op == Operation::Schedule || op == Operation::Delete) {
    if (!parseMinute(arg, minute, arg)) return true;
    if (op == Operation::Schedule && (!daytime(minute) || !nonBlank(arg))) return true;
    if (op == Operation::Delete && *arg) return true;
  }
  if (op == Operation::Volume && (*arg < u'1' || *arg > u'5' || *skipSpace(arg + 1))) return true;
  const uint64_t key = fingerprint(phone, stamp, delivery.text);
  FamilyState::Receipt* freeReceipt = nullptr;
  for (auto& item : state_.receipts) {
    if (item.key == key && !tooOld(utcSeconds, item.utcSeconds)) return true;
    if (!freeReceipt && (!item.key || tooOld(utcSeconds, item.utcSeconds))) freeReceipt = &item;
  }
  // Do not evict live receipts: otherwise a known duplicate could play again after a reset.
  if (!freeReceipt) return true;

  const FamilyState previous = state_;
  *freeReceipt = {key, stamp};
  switch (op) {
    case Operation::Play:
    case Operation::Query: {
      for (size_t i = 0; i < 8;) {
        const auto& m = state_.messages[i];
        if ((m.phase == FamilyMessagePhase::Pending || m.phase == FamilyMessagePhase::StatusReply ||
             m.phase == FamilyMessagePhase::PlaybackReply) && tooOld(utcSeconds, m.utcSeconds)) clearMessage(i);
        else ++i;
      }
      for (auto& item : state_.messages) {
        if (item.phase != FamilyMessagePhase::Empty) continue;
        item.key = key;
        item.utcSeconds = stamp;
        memcpy(item.sender, phone, sizeof(phone));
        item.phase = op == Operation::Play ? FamilyMessagePhase::Pending : FamilyMessagePhase::StatusReply;
        const char16_t* body = op == Operation::Play ? arg : port_.familyStatus();
        putText(item.text, validText(body) ? body : u"设备状态不可用");
        break; // Full queue records the receipt but does not promise that the message will play.
      }
      break;
    }
    case Operation::Schedule:
    case Operation::Delete: {
      FamilyState::Schedule* slot = nullptr;
      FamilyState::Schedule* empty = nullptr;
      for (auto& item : state_.schedules) {
        if (item.text[0] && item.minute == minute) slot = &item;
        if (!item.text[0] && !empty) empty = &item;
      }
      if (op == Operation::Schedule) {
        if (!slot) slot = empty;
        if (slot) {
          slot->minute = minute;
          putText(slot->text, arg);
        }
      } else if (slot) {
        *slot = {};
      }
      break;
    }
    case Operation::Volume:
      state_.selectedVolume = static_cast<uint8_t>(*arg - u'0');
      break;
  }
  return persist(previous);
}

int Family::messageWithKey(uint64_t key) const {
  for (size_t i = 0; i < 8; ++i) {
    if (state_.messages[i].phase != FamilyMessagePhase::Empty && state_.messages[i].key == key)
      return static_cast<int>(i);
  }
  return -1;
}

void Family::startMessage(size_t index) {
  const FamilyState previous = state_;
  auto& entry = state_.messages[index];
  entry.phase = FamilyMessagePhase::Playing;
  if (!persist(previous)) return;

  const uint64_t key = entry.key;
  putText(playingText_, entry.text);
  // Set the state before dispatch so an intentionally synchronous test double is safe too.
  playback_ = Playback::Message;
  playingKey_ = key;
  if (port_.familyTts(playingText_, volume())) return;
  playback_ = Playback::None;
  playingKey_ = 0;

  const int current = messageWithKey(key);
  if (current < 0) return;
  const FamilyState reserved = state_;
  state_.messages[current].phase = FamilyMessagePhase::Pending;
  persist(reserved);
}

void Family::startSchedule(uint32_t utcMinute, const char16_t* text) {
  const FamilyState previous = state_;
  state_.lastScheduleMinute = utcMinute;
  if (!persist(previous)) return;

  putText(playingText_, text);
  playback_ = Playback::Schedule;
  if (port_.familyTts(playingText_, volume())) return;

  playback_ = Playback::None;
  // Dispatch never happened. Permit another attempt in the current minute only.
  const FamilyState reserved = state_;
  state_.lastScheduleMinute = previous.lastScheduleMinute;
  persist(reserved);
}

void Family::tick(uint32_t utcSeconds, bool audioAvailable) {
  const bool replay = replayRequested_;
  replayRequested_ = false;
  if (utcSeconds) {
    // At most one housekeeping mutation/offer per tick so downstream I/O is bounded.
    for (size_t i = 0; i < 8; ++i) {
      const auto& m = state_.messages[i];
      if (m.phase == FamilyMessagePhase::Empty) break;
      if (m.phase == FamilyMessagePhase::Playing) continue;
      if (tooOld(utcSeconds, m.utcSeconds) || permission(m.sender) < 0) {
        const FamilyState previous = state_;
        clearMessage(i);
        persist(previous);
        break;
      }
      if (m.phase == FamilyMessagePhase::PlaybackReply || m.phase == FamilyMessagePhase::StatusReply) {
        const bool played = m.phase == FamilyMessagePhase::PlaybackReply;
        if (port_.familySms(m.sender, played ? u"已播报" : m.text, m.key)) {
          const FamilyState previous = state_;
          clearMessage(i);
          persist(previous);
        }
        break;
      }
    }
  }

  if (isPlaying() || !audioAvailable) return;
  if (replay && state_.lastPlayed[0] && permission(state_.lastSender) >= 0) {
    putText(playingText_, state_.lastPlayed);
    playback_ = Playback::Replay;
    if (!port_.familyTts(playingText_, volume())) playback_ = Playback::None;
    return;
  }
  if (!utcSeconds) return;
  const uint32_t utcMinute = utcSeconds / 60U;
  const uint16_t localMinute = static_cast<uint16_t>((utcMinute + kTimezone / 60U) % 1440);
  // The quiet window applies only to scheduled reminders, not addressed SMS.
  if (daytime(localMinute) && utcMinute > state_.lastScheduleMinute) {
    for (const auto& schedule : state_.schedules) {
      if (schedule.text[0] && schedule.minute == localMinute) {
        startSchedule(utcMinute, schedule.text);
        return;
      }
    }
  }
  for (size_t i = 0; i < 8; ++i) {
    const auto& message = state_.messages[i];
    if (message.phase == FamilyMessagePhase::Pending && permission(message.sender) >= 0 &&
        !tooOld(utcSeconds, message.utcSeconds)) {
      startMessage(i);
      return;
    }
  }
}

void Family::requestReplay() {
  if (!isPlaying()) replayRequested_ = true;
}

void Family::playbackCompleted(bool completed, bool deferInterruptedMessage) {
  if (!isPlaying()) return;
  const Playback finished = playback_;
  const uint64_t key = playingKey_;
  playback_ = Playback::None;
  playingKey_ = 0;
  if (finished != Playback::Message) return;

  const int index = messageWithKey(key);
  if (index < 0) return;
  const FamilyState previous = state_;
  auto& message = state_.messages[index];
  if (completed && permission(message.sender) >= 0) {
    putText(state_.lastPlayed, message.text);
    memcpy(state_.lastSender, message.sender, sizeof(state_.lastSender));
    message.phase = FamilyMessagePhase::PlaybackReply;
    // Keep only the last useful playback body, rather than indefinite message history.
    memset(message.text, 0, sizeof(message.text));
  } else if (!completed && deferInterruptedMessage && permission(message.sender) >= 0) {
    // Preserve receipt identity and SCTS; the original 24h expiry still controls next-day delivery.
    message.phase = FamilyMessagePhase::Pending;
  } else {
    clearMessage(static_cast<size_t>(index));
  }
  persist(previous);
}

bool Family::isPlaying() const { return playback_ != Playback::None; }

bool Family::automaticPlaybackActive() const {
  return playback_ == Playback::Message || playback_ == Playback::Schedule;
}

bool Family::scheduledPlaybackActive() const { return playback_ == Playback::Schedule; }

uint8_t Family::volume() const {
  const uint8_t v = state_.selectedVolume;
  return v >= 1 && v <= 5 ? v : 3;
}

} // namespace elder
