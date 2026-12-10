#ifndef ELDER_BOX_FAMILY_HPP
#define ELDER_BOX_FAMILY_HPP

#include <stddef.h>
#include <stdint.h>

namespace elder {

constexpr size_t SmsHexCapacity = 353; // Includes SMSC and the NUL terminator.
constexpr size_t FamilyTextCapacity = 61; // 60 UCS-2 code units plus NUL.

struct SmsDelivery {
  char sender[17];
  uint32_t utcSeconds;
  char16_t text[FamilyTextCapacity];
};

bool normalizePhone(const char* input, char (&normalized)[17]);
bool decodeSmsDeliver(const char* pduHex, SmsDelivery& delivery);
bool encodeSmsSubmit(const char* recipient, const char16_t* text,
                     char (&pduHex)[SmsHexCapacity], uint16_t& tpduOctets);

enum class FamilyMessagePhase : uint8_t { Empty, Pending, Playing, PlaybackReply, StatusReply };

// Stored in a versioned, checksummed FRAM record. All-zero is a valid commissioning state.
struct FamilyState {
  struct Message {
    uint64_t key;
    uint32_t utcSeconds;
    char sender[17];
    char16_t text[FamilyTextCapacity];
    FamilyMessagePhase phase;
  };
  struct Schedule {
    char16_t text[FamilyTextCapacity];
    uint16_t minute;
  };
  struct Receipt {
    uint64_t key;
    uint32_t utcSeconds;
  };

  Message messages[8];
  Schedule schedules[10];
  Receipt receipts[64];
  char16_t lastPlayed[FamilyTextCapacity];
  char lastSender[17];
  uint32_t lastScheduleMinute;
  uint8_t selectedVolume;
};

class FamilyPort {
 public:
  virtual ~FamilyPort() = default;
  // Persists the shared FamilyState immediately; false means the previous valid snapshot remains.
  virtual bool saveFamily() = 0;
  // True means a play command was dispatched. Report its result with playbackCompleted().
  virtual bool familyTts(const char16_t* text, uint8_t volume) = 0;
  // A key already queued/sent must be reported as accepted, not queued twice.
  virtual bool familySms(const char* recipient, const char16_t* text, uint64_t idempotencyKey) = 0;
  // No activity, family numbers, or private content is returned from the remote status query.
  virtual const char16_t* familyStatus() { return u"设备已开机"; }
};

class Family {
 public:
  Family(FamilyState& state, FamilyPort& port);
  void setContacts(const char* const (&phones)[3]);
  bool boot();
  // False: keep the SMS on the modem and retry later. True: safe to delete from modem storage.
  bool ingest(const SmsDelivery& delivery, uint32_t utcSeconds);
  void tick(uint32_t utcSeconds, bool audioAvailable);
  void requestReplay();
  // Defer is for an intentional invalid-clock stop, never an uncertain failure.
  void playbackCompleted(bool completed, bool deferInterruptedMessage = false);
  bool isPlaying() const;
  // Stops on an invalid clock apply to scheduled and SMS playback, not explicit replay.
  bool automaticPlaybackActive() const;
  bool scheduledPlaybackActive() const;
  uint8_t volume() const;

 private:
  enum class Playback : uint8_t { None, Message, Schedule, Replay };
  FamilyState& state_;
  FamilyPort& port_;
  char contacts_[3][17]{};
  char16_t playingText_[FamilyTextCapacity]{};
  Playback playback_{Playback::None};
  uint64_t playingKey_{0};
  bool replayRequested_{false};

  int permission(const char* phone) const;
  bool persist(const FamilyState& previous);
  void clearMessage(size_t index);
  int messageWithKey(uint64_t key) const;
  void startMessage(size_t index);
  void startSchedule(uint32_t utcMinute, const char16_t* text);
};

} // namespace elder
#endif
